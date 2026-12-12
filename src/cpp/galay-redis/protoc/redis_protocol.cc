#include "redis_protocol.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>

#if defined(__SSE2__)
#include <immintrin.h>
#endif
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace galay::redis::protocol
{
    namespace
    {
        constexpr int64_t kMaxRespBulkLength = 512LL * 1024LL * 1024LL;
        constexpr size_t kMaxConsecutiveRespAttributes = 16;
        constexpr size_t kMaxIncrementalLineBytes = 1024U * 1024U;
        constexpr size_t kMaxEagerBulkReserve = 64U * 1024U;
        constexpr size_t kMaxEagerAggregateReserve = 4096U;

        const char* find_crlf_simd(const char* begin, const char* end)
        {
#if defined(__SSE2__)
            const __m128i cr = _mm_set1_epi8('\r');
            const char* p = begin;
            while (p + 16 <= end) {
                const __m128i block = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
                int mask = _mm_movemask_epi8(_mm_cmpeq_epi8(block, cr));
                while (mask != 0) {
                    const int idx = __builtin_ctz(mask);
                    const char* candidate = p + idx;
                    if (candidate + 1 < end && candidate[1] == '\n') {
                        return candidate;
                    }
                    mask &= (mask - 1);
                }
                p += 16;
            }
            return p;
#elif defined(__ARM_NEON)
            const uint8x16_t cr = vdupq_n_u8(static_cast<uint8_t>('\r'));
            const char* p = begin;
            while (p + 16 <= end) {
                const uint8x16_t block = vld1q_u8(reinterpret_cast<const uint8_t*>(p));
                const uint8x16_t eq = vceqq_u8(block, cr);
                const uint64x2_t lanes = vreinterpretq_u64_u8(eq);
                if ((vgetq_lane_u64(lanes, 0) | vgetq_lane_u64(lanes, 1)) != 0) {
                    for (int i = 0; i < 16; ++i) {
                        const char* candidate = p + i;
                        if (candidate + 1 >= end) {
                            break;
                        }
                        if (candidate[0] == '\r' && candidate[1] == '\n') {
                            return candidate;
                        }
                    }
                }
                p += 16;
            }
            return p;
#else
            return begin;
#endif
        }

        constexpr bool add_would_overflow(size_t lhs, size_t rhs) noexcept
        {
            return lhs > std::numeric_limits<size_t>::max() - rhs;
        }

        constexpr char ascii_tolower(char ch) noexcept
        {
            return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
        }

        bool iequals_ascii(std::string_view lhs, std::string_view rhs) noexcept
        {
            if (lhs.size() != rhs.size()) {
                return false;
            }
            for (size_t i = 0; i < lhs.size(); ++i) {
                if (ascii_tolower(lhs[i]) != rhs[i]) {
                    return false;
                }
            }
            return true;
        }

        constexpr bool is_valid_verbatim_prefix(const char* payload, size_t len) noexcept
        {
            if (len < 4 || payload[3] != ':') {
                return false;
            }
            for (size_t i = 0; i < 3; ++i) {
                const unsigned char ch = static_cast<unsigned char>(payload[i]);
                if (ch <= 0x20U || ch >= 0x7FU || ch == ':') {
                    return false;
                }
            }
            return true;
        }

        bool validate_big_number_payload(const char* payload, size_t len) noexcept
        {
            if (len == 0) {
                return false;
            }
            size_t idx = (payload[0] == '+' || payload[0] == '-') ? 1U : 0U;
            if (idx >= len) {
                return false;
            }
            for (; idx < len; ++idx) {
                if (payload[idx] < '0' || payload[idx] > '9') {
                    return false;
                }
            }
            return true;
        }

        /**
         * @brief 当 std::from_chars 返回 result_out_of_range 时，精确区分下溢到 0 与上溢
         */
        bool is_decimal_float_underflow(std::string_view num) noexcept
        {
            if (!num.empty() && (num.front() == '-' || num.front() == '+')) {
                num.remove_prefix(1);
            }
            const size_t exp_pos = num.find_first_of("eE");
            const std::string_view mantissa =
                (exp_pos == std::string_view::npos) ? num : num.substr(0, exp_pos);
            const std::string_view exp_part =
                (exp_pos == std::string_view::npos) ? std::string_view{} : num.substr(exp_pos + 1);

            const size_t dot_pos = mantissa.find('.');
            const std::string_view int_part =
                (dot_pos == std::string_view::npos) ? mantissa : mantissa.substr(0, dot_pos);
            const std::string_view frac_part =
                (dot_pos == std::string_view::npos) ? std::string_view{} : mantissa.substr(dot_pos + 1);

            int64_t first_sig_power = 0;
            bool found_nonzero = false;
            size_t sig_int_start = 0;
            while (sig_int_start < int_part.size() && int_part[sig_int_start] == '0') {
                ++sig_int_start;
            }
            if (sig_int_start < int_part.size()) {
                found_nonzero = true;
                first_sig_power = static_cast<int64_t>(int_part.size() - sig_int_start - 1);
            } else {
                for (size_t i = 0; i < frac_part.size(); ++i) {
                    if (frac_part[i] != '0') {
                        found_nonzero = true;
                        first_sig_power = -static_cast<int64_t>(i + 1);
                        break;
                    }
                }
            }
            if (!found_nonzero) {
                return true;
            }

            int64_t exp_val = 0;
            if (!exp_part.empty()) {
                bool neg_exp = false;
                std::string_view digits = exp_part;
                if (digits.front() == '-' || digits.front() == '+') {
                    neg_exp = (digits.front() == '-');
                    digits.remove_prefix(1);
                }
                int64_t parsed_exp = 0;
                const auto [ptr, ec] =
                    std::from_chars(digits.data(), digits.data() + digits.size(), parsed_exp);
                if (ec == std::errc::result_out_of_range) {
                    return neg_exp;
                }
                if (ec != std::errc{} || ptr != digits.data() + digits.size()) {
                    return false;
                }
                exp_val = neg_exp ? -parsed_exp : parsed_exp;
            }

            if (exp_val < -1000000LL) {
                return first_sig_power < 1000000LL;
            }
            if (exp_val > 1000000LL) {
                return false;
            }
            return (first_sig_power + exp_val) < 0;
        }
    } // namespace

    // ======================== RedisReply ========================

    RedisReply::RedisReply()
        : m_data(std::monostate{})
        , m_type(RespType::Null)
    {
    }

    RedisReply::RedisReply(RespType type, RespData data)
        : m_data(std::move(data))
        , m_type(type)
    {
    }

    RedisReply::RedisReply(RedisReply&& other) noexcept
        : m_data(std::move(other.m_data))
        , m_type(other.m_type)
    {
    }

    RedisReply& RedisReply::operator=(RedisReply&& other) noexcept
    {
        if (this != &other) {
            m_type = other.m_type;
            m_data = std::move(other.m_data);
        }
        return *this;
    }

    RedisReply RedisReply::clone() const
    {
        if (const auto* str = std::get_if<std::string>(&m_data)) {
            return RedisReply(m_type, *str);
        }
        if (const auto* integer = std::get_if<int64_t>(&m_data)) {
            return RedisReply(m_type, *integer);
        }
        if (const auto* number = std::get_if<double>(&m_data)) {
            return RedisReply(m_type, *number);
        }
        if (const auto* boolean = std::get_if<bool>(&m_data)) {
            return RedisReply(m_type, *boolean);
        }
        if (const auto* array = std::get_if<std::vector<RedisReply>>(&m_data)) {
            std::vector<RedisReply> cloned_array;
            cloned_array.reserve(array->size());
            for (const auto& elem : *array) {
                cloned_array.push_back(elem.clone());
            }
            return RedisReply(m_type, std::move(cloned_array));
        }
        if (const auto* map = std::get_if<std::vector<std::pair<RedisReply, RedisReply>>>(&m_data)) {
            std::vector<std::pair<RedisReply, RedisReply>> cloned_map;
            cloned_map.reserve(map->size());
            for (const auto& [key, value] : *map) {
                cloned_map.emplace_back(key.clone(), value.clone());
            }
            return RedisReply(m_type, std::move(cloned_map));
        }
        return RedisReply(m_type, std::monostate{});
    }

    void RedisReply::assign_string(RespType type, const char* data, size_t length)
    {
        m_type = type;
        m_data.emplace<std::string>(data, length);
    }

    std::string RedisReply::as_string() const
    {
        if (const auto* str = std::get_if<std::string>(&m_data)) {
            return *str;
        }
        return {};
    }

    std::string_view RedisReply::as_string_view() const noexcept
    {
        if (const auto* str = std::get_if<std::string>(&m_data)) {
            return *str;
        }
        return {};
    }

    std::string_view RedisReply::verbatim_format() const noexcept
    {
        if (m_type != RespType::VerbatimString) {
            return {};
        }
        const auto sv = as_string_view();
        return (sv.size() >= 4 && sv[3] == ':') ? sv.substr(0, 3) : std::string_view{};
    }

    std::string_view RedisReply::verbatim_payload() const noexcept
    {
        if (m_type != RespType::VerbatimString) {
            return {};
        }
        const auto sv = as_string_view();
        return (sv.size() >= 4 && sv[3] == ':') ? sv.substr(4) : sv;
    }

    int64_t RedisReply::as_integer() const noexcept
    {
        if (const auto* val = std::get_if<int64_t>(&m_data)) {
            return *val;
        }
        return 0;
    }

    double RedisReply::as_double() const noexcept
    {
        if (const auto* val = std::get_if<double>(&m_data)) {
            return *val;
        }
        return 0.0;
    }

    bool RedisReply::as_boolean() const noexcept
    {
        if (const auto* val = std::get_if<bool>(&m_data)) {
            return *val;
        }
        return false;
    }

    const std::vector<RedisReply>& RedisReply::as_array() const noexcept
    {
        static const std::vector<RedisReply> empty;
        if (const auto* arr = std::get_if<std::vector<RedisReply>>(&m_data)) {
            return *arr;
        }
        return empty;
    }

    const std::vector<std::pair<RedisReply, RedisReply>>& RedisReply::as_map() const noexcept
    {
        static const std::vector<std::pair<RedisReply, RedisReply>> empty;
        if (const auto* map = std::get_if<std::vector<std::pair<RedisReply, RedisReply>>>(&m_data)) {
            return *map;
        }
        return empty;
    }

    std::string RedisReply::take_string()
    {
        if (auto* str = std::get_if<std::string>(&m_data)) {
            return std::move(*str);
        }
        return {};
    }

    std::vector<RedisReply> RedisReply::take_array()
    {
        if (auto* arr = std::get_if<std::vector<RedisReply>>(&m_data)) {
            return std::move(*arr);
        }
        return {};
    }

    std::vector<std::pair<RedisReply, RedisReply>> RedisReply::take_map()
    {
        if (auto* map = std::get_if<std::vector<std::pair<RedisReply, RedisReply>>>(&m_data)) {
            return std::move(*map);
        }
        return {};
    }

    // ======================== RespParser ========================

    RespParser::AggregateFrame RespParser::AggregateFrame::clone() const
    {
        AggregateFrame copy;
        copy.kind = kind;
        copy.type = type;
        copy.remaining = remaining;
        copy.saved_attr_count = saved_attr_count;
        copy.awaiting_map_value = awaiting_map_value;
        copy.is_attribute = is_attribute;
        copy.pending_key = pending_key.clone();
        copy.elements.reserve(elements.size());
        for (const auto& elem : elements) {
            copy.elements.push_back(elem.clone());
        }
        copy.map_entries.reserve(map_entries.size());
        for (const auto& [k, v] : map_entries) {
            copy.map_entries.emplace_back(k.clone(), v.clone());
        }
        return copy;
    }

    RespParser::RespParser() = default;

    RespParser::RespParser(const RespParser& other)
        : m_stream_state(other.m_stream_state)
        , m_pending_bulk_type(other.m_pending_bulk_type)
        , m_in_streamed_bulk(other.m_in_streamed_bulk)
        , m_bulk_remaining(other.m_bulk_remaining)
        , m_consecutive_attrs(other.m_consecutive_attrs)
        , m_line_buf(other.m_line_buf)
        , m_bulk_buf(other.m_bulk_buf)
    {
        if (!other.m_frames.empty()) {
            m_frames.reserve(other.m_frames.size());
            for (const auto& frame : other.m_frames) {
                m_frames.push_back(frame.clone());
            }
        }
    }

    RespParser& RespParser::operator=(const RespParser& other)
    {
        if (this != &other) {
            m_stream_state = other.m_stream_state;
            m_pending_bulk_type = other.m_pending_bulk_type;
            m_in_streamed_bulk = other.m_in_streamed_bulk;
            m_bulk_remaining = other.m_bulk_remaining;
            m_consecutive_attrs = other.m_consecutive_attrs;
            m_line_buf = other.m_line_buf;
            m_bulk_buf = other.m_bulk_buf;
            m_frames.clear();
            if (!other.m_frames.empty()) {
                m_frames.reserve(other.m_frames.size());
                for (const auto& frame : other.m_frames) {
                    m_frames.push_back(frame.clone());
                }
            }
        }
        return *this;
    }

    RespParser::~RespParser() = default;

    bool RespParser::has_pending_state() const noexcept
    {
        return m_stream_state != StreamState::kReadLine ||
               !m_line_buf.empty() ||
               !m_frames.empty() ||
               m_consecutive_attrs != 0 ||
               m_in_streamed_bulk;
    }

    void RespParser::reset() noexcept
    {
        m_stream_state = StreamState::kReadLine;
        m_pending_bulk_type = RespType::BulkString;
        m_in_streamed_bulk = false;
        m_bulk_remaining = 0;
        m_consecutive_attrs = 0;
        m_line_buf.clear();
        m_bulk_buf.clear();
        m_frames.clear();
    }

    std::optional<size_t> RespParser::find_crlf(const char* data, size_t length, size_t offset)
    {
        if (offset >= length || length < 2) {
            return std::nullopt;
        }
        const char* begin = data + offset;
        const char* end = data + length;

        if (static_cast<size_t>(end - begin) < 64U) {
            for (const char* p = begin; p + 1 < end; ++p) {
                if (p[0] == '\r' && p[1] == '\n') {
                    return static_cast<size_t>(p - data);
                }
            }
            return std::nullopt;
        }

        const char* p = find_crlf_simd(begin, end);
        while (p + 1 < end) {
            const void* found = std::memchr(p, '\r', static_cast<size_t>(end - p - 1));
            if (!found) {
                return std::nullopt;
            }
            const char* candidate = static_cast<const char*>(found);
            if (candidate[1] == '\n') {
                return static_cast<size_t>(candidate - data);
            }
            p = candidate + 1;
        }
        return std::nullopt;
    }

    std::expected<int64_t, ParseError> RespParser::parse_integer_value(const char* data, size_t length)
    {
        if (length == 0) {
            return std::unexpected(ParseError::kInvalidFormat);
        }
        int64_t result = 0;
        const char* begin = data;
        const char* end = data + length;
        auto [ptr, ec] = std::from_chars(begin, end, result);
        if (ec != std::errc() || ptr != end) {
            return std::unexpected(ParseError::kInvalidFormat);
        }
        return result;
    }

    std::expected<double, ParseError> RespParser::parse_double_value(const char* data, size_t length)
    {
        constexpr size_t kMaxRespDoubleTextLength = 255;
        if (length == 0 || length > kMaxRespDoubleTextLength) {
            return std::unexpected(ParseError::kInvalidFormat);
        }

        const std::string_view raw(data, length);
        if (iequals_ascii(raw, "inf") || iequals_ascii(raw, "+inf")) {
            return std::numeric_limits<double>::infinity();
        }
        if (iequals_ascii(raw, "-inf")) {
            return -std::numeric_limits<double>::infinity();
        }
        if (iequals_ascii(raw, "nan") || iequals_ascii(raw, "+nan") || iequals_ascii(raw, "-nan")) {
            return std::numeric_limits<double>::quiet_NaN();
        }

        const bool has_leading_minus = (raw.front() == '-');
        std::string_view num_view = raw;
        if (num_view.front() == '+') {
            num_view.remove_prefix(1);
            if (num_view.empty() || num_view.front() == '-' || num_view.front() == '+') {
                return std::unexpected(ParseError::kInvalidFormat);
            }
        }
        // Reject non-RESP3 words such as "infinity" or "nan(123)" accepted by general from_chars.
        const char lead = (num_view.front() == '-') ? (num_view.size() > 1 ? num_view[1] : '\0') : num_view.front();
        if (!((lead >= '0' && lead <= '9') || lead == '.')) {
            return std::unexpected(ParseError::kInvalidFormat);
        }

        double value = 0.0;
        const char* begin = num_view.data();
        const char* end = num_view.data() + num_view.size();
        const auto [ptr, ec] = std::from_chars(begin, end, value, std::chars_format::general);
        if (ptr != end) {
            return std::unexpected(ParseError::kInvalidFormat);
        }
        if (ec == std::errc{}) {
            if (!std::isfinite(value)) {
                return std::unexpected(ParseError::kInvalidFormat);
            }
            return value;
        }
        if (ec == std::errc::result_out_of_range && is_decimal_float_underflow(raw)) {
            return has_leading_minus ? -0.0 : 0.0;
        }
        return std::unexpected(ParseError::kInvalidFormat);
    }

    ParseError RespParser::emit_incremental_reply(RedisReply&& reply,
                                                  RedisReply* out,
                                                  bool& completed)
    {
        completed = false;
        const size_t max_map_pairs = m_max_aggregate_elements / 2;
        while (!m_frames.empty()) {
            auto& top = m_frames.back();
            if (top.kind == AggregateKind::kArray || top.kind == AggregateKind::kStreamedArray) {
                if (top.kind == AggregateKind::kStreamedArray &&
                    top.elements.size() >= m_max_aggregate_elements) {
                    return ParseError::kInvalidLength;
                }
                top.elements.push_back(std::move(reply));
                if (top.kind == AggregateKind::kStreamedArray) {
                    return ParseError::kSuccess;
                }
                --top.remaining;
                if (top.remaining > 0) {
                    return ParseError::kSuccess;
                }
                reply = RedisReply(top.type, std::move(top.elements));
                m_frames.pop_back();
                continue;
            }

            if (!top.awaiting_map_value) {
                if (top.kind == AggregateKind::kStreamedMap &&
                    top.map_entries.size() >= max_map_pairs) {
                    return ParseError::kInvalidLength;
                }
                top.pending_key = std::move(reply);
                top.awaiting_map_value = true;
                return ParseError::kSuccess;
            }

            if (top.kind == AggregateKind::kStreamedMap &&
                top.map_entries.size() >= max_map_pairs) {
                return ParseError::kInvalidLength;
            }
            top.map_entries.emplace_back(std::move(top.pending_key), std::move(reply));
            top.awaiting_map_value = false;
            if (top.kind == AggregateKind::kStreamedMap) {
                return ParseError::kSuccess;
            }
            --top.remaining;
            if (top.remaining > 0) {
                return ParseError::kSuccess;
            }
            if (top.is_attribute) {
                m_consecutive_attrs = top.saved_attr_count + 1;
                m_frames.pop_back();
                return ParseError::kSuccess;
            }
            reply = RedisReply(top.type, std::move(top.map_entries));
            m_frames.pop_back();
        }

        *out = std::move(reply);
        completed = true;
        return ParseError::kSuccess;
    }

    ParseError RespParser::consume_streamed_bulk_header_line(
        const char* line_data,
        size_t line_len,
        RedisReply* out,
        bool& completed)
    {
        if (line_len < 2 || line_data[0] != ';') {
            return ParseError::kInvalidFormat;
        }
        auto len_res = parse_integer_value(line_data + 1, line_len - 1);
        if (!len_res) {
            return len_res.error();
        }
        const int64_t chunk_len = *len_res;
        if (chunk_len < 0 || chunk_len > kMaxRespBulkLength) {
            return ParseError::kInvalidLength;
        }
        const size_t chunk_size = static_cast<size_t>(chunk_len);
        if (add_would_overflow(m_bulk_buf.size(), chunk_size) ||
            m_bulk_buf.size() + chunk_size > static_cast<size_t>(kMaxRespBulkLength)) {
            return ParseError::kInvalidLength;
        }
        if (chunk_size == 0) {
            m_in_streamed_bulk = false;
            m_stream_state = StreamState::kReadLine;
            RedisReply reply(RespType::BulkString, std::move(m_bulk_buf));
            m_bulk_buf.clear();
            return emit_incremental_reply(std::move(reply), out, completed);
        }
        m_bulk_remaining = chunk_size;
        m_stream_state = StreamState::kBulkPayload;
        return ParseError::kSuccess;
    }

    ParseError RespParser::consume_header_line(
        const char* line_data,
        size_t line_len,
        const char* chunk_data,
        size_t chunk_len,
        size_t& chunk_pos,
        RedisReply* out,
        bool& completed)
    {
        if (line_len == 0) {
            return ParseError::kInvalidType;
        }

        const char prefix = line_data[0];
        if (prefix == '.') {
            if (m_frames.empty()) {
                return ParseError::kInvalidType;
            }
            if (line_len != 1 || m_consecutive_attrs != 0) {
                return ParseError::kInvalidFormat;
            }
            auto& top = m_frames.back();
            if (top.kind == AggregateKind::kStreamedArray) {
                RedisReply reply(top.type, std::move(top.elements));
                m_frames.pop_back();
                return emit_incremental_reply(std::move(reply), out, completed);
            }
            if (top.kind == AggregateKind::kStreamedMap && !top.awaiting_map_value) {
                RedisReply reply(top.type, std::move(top.map_entries));
                m_frames.pop_back();
                return emit_incremental_reply(std::move(reply), out, completed);
            }
            return ParseError::kInvalidFormat;
        }

        if (prefix == '|') {
            if (m_frames.size() >= kMaxRespDepth || m_consecutive_attrs >= kMaxConsecutiveRespAttributes) {
                return ParseError::kInvalidFormat;
            }
            auto len_res = parse_integer_value(line_data + 1, line_len - 1);
            if (!len_res) {
                return len_res.error();
            }
            const int64_t attr_pairs = *len_res;
            if (attr_pairs < 0 || static_cast<uint64_t>(attr_pairs) > (m_max_aggregate_elements / 2)) {
                return ParseError::kInvalidLength;
            }
            if (attr_pairs == 0) {
                ++m_consecutive_attrs;
                return ParseError::kSuccess;
            }
            AggregateFrame frame;
            frame.kind = AggregateKind::kMap;
            frame.type = RespType::Attribute;
            frame.remaining = static_cast<size_t>(attr_pairs);
            frame.saved_attr_count = m_consecutive_attrs;
            frame.is_attribute = true;
            frame.map_entries.reserve(std::min<size_t>(frame.remaining, kMaxEagerAggregateReserve));
            m_consecutive_attrs = 0;
            m_frames.push_back(std::move(frame));
            return ParseError::kSuccess;
        }

        m_consecutive_attrs = 0;
        const char* payload = line_data + 1;
        const size_t payload_len = line_len - 1;

        switch (prefix) {
        case '+': {
            if (std::memchr(payload, '\r', payload_len) != nullptr ||
                std::memchr(payload, '\n', payload_len) != nullptr) {
                return ParseError::kInvalidFormat;
            }
            RedisReply reply;
            reply.assign_string(RespType::SimpleString, payload, payload_len);
            return emit_incremental_reply(std::move(reply), out, completed);
        }
        case '-': {
            if (std::memchr(payload, '\r', payload_len) != nullptr ||
                std::memchr(payload, '\n', payload_len) != nullptr) {
                return ParseError::kInvalidFormat;
            }
            RedisReply reply;
            reply.assign_string(RespType::Error, payload, payload_len);
            return emit_incremental_reply(std::move(reply), out, completed);
        }
        case '(': {
            if (!validate_big_number_payload(payload, payload_len)) {
                return ParseError::kInvalidFormat;
            }
            RedisReply reply;
            reply.assign_string(RespType::BigNumber, payload, payload_len);
            return emit_incremental_reply(std::move(reply), out, completed);
        }
        case ':': {
            auto int_res = parse_integer_value(payload, payload_len);
            if (!int_res) {
                return int_res.error();
            }
            return emit_incremental_reply(RedisReply(RespType::Integer, *int_res), out, completed);
        }
        case '_': {
            if (payload_len != 0) {
                return ParseError::kInvalidFormat;
            }
            return emit_incremental_reply(RedisReply(RespType::Null, std::monostate{}), out, completed);
        }
        case '#': {
            if (payload_len != 1 || (payload[0] != 't' && payload[0] != 'f')) {
                return ParseError::kInvalidFormat;
            }
            return emit_incremental_reply(RedisReply(RespType::Boolean, payload[0] == 't'), out, completed);
        }
        case ',': {
            auto dbl_res = parse_double_value(payload, payload_len);
            if (!dbl_res) {
                return dbl_res.error();
            }
            return emit_incremental_reply(RedisReply(RespType::Double, *dbl_res), out, completed);
        }
        case '$':
        case '!':
        case '=': {
            const RespType target_type = (prefix == '$')
                ? RespType::BulkString
                : (prefix == '!' ? RespType::BlobError : RespType::VerbatimString);
            if (prefix == '$' && payload_len == 1 && payload[0] == '?') {
                m_pending_bulk_type = RespType::BulkString;
                m_in_streamed_bulk = true;
                m_bulk_buf.clear();
                m_stream_state = StreamState::kStreamedBulkHeader;
                return ParseError::kSuccess;
            }
            auto len_res = parse_integer_value(payload, payload_len);
            if (!len_res) {
                return len_res.error();
            }
            const int64_t str_len = *len_res;
            if (str_len == -1 && target_type == RespType::BulkString) {
                return emit_incremental_reply(RedisReply(RespType::Null, std::monostate{}), out, completed);
            }
            if (str_len < 0 || str_len > kMaxRespBulkLength) {
                return ParseError::kInvalidLength;
            }
            const size_t str_size = static_cast<size_t>(str_len);
            if (target_type == RespType::VerbatimString && str_size < 4) {
                return ParseError::kInvalidFormat;
            }
            const size_t avail = chunk_len - chunk_pos;
            if (!add_would_overflow(str_size, 2) && avail >= str_size + 2) {
                const char* body = chunk_data + chunk_pos;
                if (body[str_size] != '\r' || body[str_size + 1] != '\n') {
                    return ParseError::kInvalidFormat;
                }
                if (target_type == RespType::VerbatimString && !is_valid_verbatim_prefix(body, str_size)) {
                    return ParseError::kInvalidFormat;
                }
                RedisReply reply;
                reply.assign_string(target_type, body, str_size);
                chunk_pos += str_size + 2;
                return emit_incremental_reply(std::move(reply), out, completed);
            }
            m_pending_bulk_type = target_type;
            m_in_streamed_bulk = false;
            m_bulk_buf.clear();
            m_bulk_buf.reserve(std::min<size_t>(str_size, kMaxEagerBulkReserve));
            m_bulk_remaining = str_size;
            m_stream_state = (str_size > 0) ? StreamState::kBulkPayload : StreamState::kBulkCr;
            return ParseError::kSuccess;
        }
        case '*':
        case '>':
        case '~': {
            if (m_frames.size() >= kMaxRespDepth) {
                return ParseError::kInvalidFormat;
            }
            const RespType target_type = (prefix == '*')
                ? RespType::Array
                : (prefix == '>' ? RespType::Push : RespType::Set);
            if ((prefix == '*' || prefix == '~') && payload_len == 1 && payload[0] == '?') {
                AggregateFrame frame;
                frame.kind = AggregateKind::kStreamedArray;
                frame.type = target_type;
                m_frames.push_back(std::move(frame));
                return ParseError::kSuccess;
            }
            auto len_res = parse_integer_value(payload, payload_len);
            if (!len_res) {
                return len_res.error();
            }
            const int64_t arr_len = *len_res;
            if (arr_len == -1 && target_type == RespType::Array) {
                return emit_incremental_reply(RedisReply(RespType::Null, std::monostate{}), out, completed);
            }
            if (arr_len < 0 || static_cast<uint64_t>(arr_len) > m_max_aggregate_elements) {
                return ParseError::kInvalidLength;
            }
            if (arr_len == 0) {
                return emit_incremental_reply(
                    RedisReply(target_type, std::vector<RedisReply>{}), out, completed);
            }
            AggregateFrame frame;
            frame.kind = AggregateKind::kArray;
            frame.type = target_type;
            frame.remaining = static_cast<size_t>(arr_len);
            const size_t avail_hint = (chunk_len - chunk_pos) / 3;
            frame.elements.reserve(
                std::min<size_t>(frame.remaining, std::min<size_t>(avail_hint, kMaxEagerAggregateReserve)));
            m_frames.push_back(std::move(frame));
            return ParseError::kSuccess;
        }
        case '%': {
            if (m_frames.size() >= kMaxRespDepth) {
                return ParseError::kInvalidFormat;
            }
            if (payload_len == 1 && payload[0] == '?') {
                AggregateFrame frame;
                frame.kind = AggregateKind::kStreamedMap;
                frame.type = RespType::Map;
                m_frames.push_back(std::move(frame));
                return ParseError::kSuccess;
            }
            auto len_res = parse_integer_value(payload, payload_len);
            if (!len_res) {
                return len_res.error();
            }
            const int64_t map_len = *len_res;
            if (map_len < 0 || static_cast<uint64_t>(map_len) > (m_max_aggregate_elements / 2)) {
                return ParseError::kInvalidLength;
            }
            if (map_len == 0) {
                return emit_incremental_reply(
                    RedisReply(RespType::Map, std::vector<std::pair<RedisReply, RedisReply>>{}), out, completed);
            }
            AggregateFrame frame;
            frame.kind = AggregateKind::kMap;
            frame.type = RespType::Map;
            frame.remaining = static_cast<size_t>(map_len);
            const size_t avail_hint = (chunk_len - chunk_pos) / 6;
            frame.map_entries.reserve(
                std::min<size_t>(frame.remaining, std::min<size_t>(avail_hint, kMaxEagerAggregateReserve)));
            m_frames.push_back(std::move(frame));
            return ParseError::kSuccess;
        }
        default:
            return ParseError::kInvalidType;
        }
    }

    IncrementalParseResult RespParser::parse_incremental(
        const char* data,
        size_t length,
        RedisReply* out)
    {
        if (out == nullptr) {
            reset();
            return IncrementalParseResult{0, IncrementalParseState::kError, ParseError::kInvalidFormat};
        }
        if (data == nullptr || length == 0) {
            return IncrementalParseResult{0, IncrementalParseState::kIncomplete, ParseError::kIncomplete};
        }

        size_t pos = 0;
        while (pos < length) {
            switch (m_stream_state) {
            case StreamState::kReadLine:
            case StreamState::kStreamedBulkHeader: {
                const char* line_ptr = nullptr;
                size_t line_len = 0;
                bool used_line_buf = false;

                if (m_line_buf.empty()) {
                    const auto crlf = find_crlf(data, length, pos);
                    if (!crlf.has_value()) {
                        const size_t rem = length - pos;
                        if (rem > kMaxIncrementalLineBytes) {
                            reset();
                            return IncrementalParseResult{
                                pos, IncrementalParseState::kError, ParseError::kBufferOverflow};
                        }
                        m_line_buf.append(data + pos, rem);
                        pos = length;
                        return IncrementalParseResult{
                            pos, IncrementalParseState::kIncomplete, ParseError::kIncomplete};
                    }
                    line_ptr = data + pos;
                    line_len = *crlf - pos;
                    if (line_len > kMaxIncrementalLineBytes) {
                        reset();
                        return IncrementalParseResult{
                            pos, IncrementalParseState::kError, ParseError::kBufferOverflow};
                    }
                    pos = *crlf + 2;
                } else {
                    if (m_line_buf.back() == '\r' && data[pos] == '\n') {
                        ++pos;
                        m_line_buf.pop_back();
                        line_ptr = m_line_buf.data();
                        line_len = m_line_buf.size();
                        used_line_buf = true;
                    } else {
                        const auto crlf = find_crlf(data, length, pos);
                        if (!crlf.has_value()) {
                            const size_t rem = length - pos;
                            if (m_line_buf.size() + rem > kMaxIncrementalLineBytes) {
                                reset();
                                return IncrementalParseResult{
                                    pos, IncrementalParseState::kError, ParseError::kBufferOverflow};
                            }
                            m_line_buf.append(data + pos, rem);
                            pos = length;
                            return IncrementalParseResult{
                                pos, IncrementalParseState::kIncomplete, ParseError::kIncomplete};
                        }
                        const size_t seg_len = *crlf - pos;
                        if (m_line_buf.size() + seg_len > kMaxIncrementalLineBytes) {
                            reset();
                            return IncrementalParseResult{
                                pos, IncrementalParseState::kError, ParseError::kBufferOverflow};
                        }
                        m_line_buf.append(data + pos, seg_len);
                        pos = *crlf + 2;
                        line_ptr = m_line_buf.data();
                        line_len = m_line_buf.size();
                        used_line_buf = true;
                    }
                }

                bool completed = false;
                const ParseError err = (m_stream_state == StreamState::kStreamedBulkHeader)
                    ? consume_streamed_bulk_header_line(line_ptr, line_len, out, completed)
                    : consume_header_line(line_ptr, line_len, data, length, pos, out, completed);
                if (used_line_buf) {
                    m_line_buf.clear();
                }
                if (err != ParseError::kSuccess) {
                    reset();
                    return IncrementalParseResult{pos, IncrementalParseState::kError, err};
                }
                if (completed) {
                    return IncrementalParseResult{pos, IncrementalParseState::kComplete, ParseError::kSuccess};
                }
                break;
            }
            case StreamState::kBulkPayload: {
                const size_t avail = length - pos;
                const size_t to_copy = std::min(avail, m_bulk_remaining);
                m_bulk_buf.append(data + pos, to_copy);
                pos += to_copy;
                m_bulk_remaining -= to_copy;
                if (m_bulk_remaining == 0) {
                    m_stream_state = StreamState::kBulkCr;
                }
                break;
            }
            case StreamState::kBulkCr: {
                if (data[pos] != '\r') {
                    reset();
                    return IncrementalParseResult{
                        pos, IncrementalParseState::kError, ParseError::kInvalidFormat};
                }
                ++pos;
                m_stream_state = StreamState::kBulkLf;
                break;
            }
            case StreamState::kBulkLf: {
                if (data[pos] != '\n') {
                    reset();
                    return IncrementalParseResult{
                        pos, IncrementalParseState::kError, ParseError::kInvalidFormat};
                }
                ++pos;
                if (m_in_streamed_bulk) {
                    m_stream_state = StreamState::kStreamedBulkHeader;
                    break;
                }
                if (m_pending_bulk_type == RespType::VerbatimString &&
                    !is_valid_verbatim_prefix(m_bulk_buf.data(), m_bulk_buf.size())) {
                    reset();
                    return IncrementalParseResult{
                        pos, IncrementalParseState::kError, ParseError::kInvalidFormat};
                }
                m_stream_state = StreamState::kReadLine;
                RedisReply reply(m_pending_bulk_type, std::move(m_bulk_buf));
                m_bulk_buf.clear();
                bool completed = false;
                const auto emit_err = emit_incremental_reply(std::move(reply), out, completed);
                if (emit_err != ParseError::kSuccess) {
                    reset();
                    return IncrementalParseResult{pos, IncrementalParseState::kError, emit_err};
                }
                if (completed) {
                    return IncrementalParseResult{pos, IncrementalParseState::kComplete, ParseError::kSuccess};
                }
                break;
            }
            }
        }

        return IncrementalParseResult{pos, IncrementalParseState::kIncomplete, ParseError::kIncomplete};
    }

    std::expected<std::pair<size_t, RedisReply>, ParseError>
    RespParser::parse(const char* data, size_t length)
    {
        RedisReply reply;
        auto fast_result = parse_fast(data, length, &reply);
        if (!fast_result) {
            return std::unexpected(fast_result.error());
        }
        return std::make_pair(fast_result.value(), std::move(reply));
    }

    std::expected<size_t, ParseError>
    RespParser::parse_fast(const char* data, size_t length, RedisReply* out)
    {
        return parse_fast_impl(data, length, out, 0);
    }

    std::expected<size_t, ParseError>
    RespParser::parse_fast_impl(const char* data, size_t length, RedisReply* out, size_t depth)
    {
        if (out == nullptr) {
            return std::unexpected(ParseError::kInvalidFormat);
        }
        if (length < 1) {
            return std::unexpected(ParseError::kIncomplete);
        }

        size_t offset = 0;
        size_t attr_count = 0;
        while (offset < length && data[offset] == '|') {
            if (depth >= kMaxRespDepth || attr_count >= kMaxConsecutiveRespAttributes) {
                return std::unexpected(ParseError::kInvalidFormat);
            }
            RedisReply discarded_attr;
            auto attr_consumed = parse_map_fast(
                data + offset, length - offset, &discarded_attr, RespType::Attribute, depth);
            if (!attr_consumed) {
                return std::unexpected(attr_consumed.error());
            }
            offset += attr_consumed.value();
            ++attr_count;
        }

        if (offset >= length) {
            return std::unexpected(ParseError::kIncomplete);
        }

        const char* value_data = data + offset;
        const size_t value_length = length - offset;
        std::expected<size_t, ParseError> value_consumed = std::unexpected(ParseError::kInvalidType);
        switch (value_data[0]) {
            case '+':
                value_consumed = parse_simple_string_fast(value_data, value_length, out, RespType::SimpleString);
                break;
            case '-':
                value_consumed = parse_error_fast(value_data, value_length, out);
                break;
            case ':':
                value_consumed = parse_integer_fast(value_data, value_length, out);
                break;
            case '$':
                value_consumed = parse_bulk_string_fast(value_data, value_length, out, RespType::BulkString);
                break;
            case '*':
                value_consumed = parse_array_fast(value_data, value_length, out, RespType::Array, depth);
                break;
            case '_':
                value_consumed = parse_null_fast(value_data, value_length, out);
                break;
            case ',':
                value_consumed = parse_double_fast(value_data, value_length, out);
                break;
            case '#':
                value_consumed = parse_boolean_fast(value_data, value_length, out);
                break;
            case '%':
                value_consumed = parse_map_fast(value_data, value_length, out, RespType::Map, depth);
                break;
            case '~':
                value_consumed = parse_set_fast(value_data, value_length, out, depth);
                break;
            case '>':
                value_consumed = parse_array_fast(value_data, value_length, out, RespType::Push, depth);
                break;
            case '=':
                value_consumed = parse_bulk_string_fast(value_data, value_length, out, RespType::VerbatimString);
                break;
            case '(':
                value_consumed = parse_simple_string_fast(value_data, value_length, out, RespType::BigNumber);
                break;
            case '!':
                value_consumed = parse_bulk_string_fast(value_data, value_length, out, RespType::BlobError);
                break;
            default:
                return std::unexpected(ParseError::kInvalidType);
        }

        if (!value_consumed) {
            return std::unexpected(value_consumed.error());
        }
        return offset + value_consumed.value();
    }

    std::expected<size_t, ParseError>
    RespParser::parse_simple_string_fast(const char* data, size_t length, RedisReply* out, RespType type)
    {
        if (type == RespType::SimpleString && length >= 5 &&
            data[1] != '\r' && data[1] != '\n' &&
            data[2] != '\r' && data[2] != '\n' &&
            data[3] == '\r' && data[4] == '\n') {
            out->assign_string(type, data + 1, 2);
            return 5;
        }

        auto crlf_pos = find_crlf(data, length, 1);
        if (!crlf_pos) {
            return std::unexpected(ParseError::kIncomplete);
        }

        const size_t payload_len = *crlf_pos - 1;
        if (std::memchr(data + 1, '\r', payload_len) != nullptr ||
            std::memchr(data + 1, '\n', payload_len) != nullptr) {
            return std::unexpected(ParseError::kInvalidFormat);
        }

        if (type == RespType::BigNumber && !validate_big_number_payload(data + 1, payload_len)) {
            return std::unexpected(ParseError::kInvalidFormat);
        }

        out->assign_string(type, data + 1, payload_len);
        return *crlf_pos + 2;
    }

    std::expected<size_t, ParseError>
    RespParser::parse_error_fast(const char* data, size_t length, RedisReply* out)
    {
        auto crlf_pos = find_crlf(data, length, 1);
        if (!crlf_pos) {
            return std::unexpected(ParseError::kIncomplete);
        }

        const size_t payload_len = *crlf_pos - 1;
        if (std::memchr(data + 1, '\r', payload_len) != nullptr ||
            std::memchr(data + 1, '\n', payload_len) != nullptr) {
            return std::unexpected(ParseError::kInvalidFormat);
        }

        out->assign_string(RespType::Error, data + 1, payload_len);
        return *crlf_pos + 2;
    }

    std::expected<size_t, ParseError>
    RespParser::parse_integer_fast(const char* data, size_t length, RedisReply* out)
    {
        auto crlf_pos = find_crlf(data, length, 1);
        if (!crlf_pos) {
            return std::unexpected(ParseError::kIncomplete);
        }

        auto int_result = parse_integer_value(data + 1, *crlf_pos - 1);
        if (!int_result) {
            return std::unexpected(int_result.error());
        }

        *out = RedisReply(RespType::Integer, *int_result);
        return *crlf_pos + 2;
    }

    std::expected<size_t, ParseError>
    RespParser::parse_streamed_bulk_fast(const char* data, size_t length, size_t offset, RedisReply* out)
    {
        std::string result;
        while (true) {
            if (offset >= length) {
                return std::unexpected(ParseError::kIncomplete);
            }
            if (data[offset] != ';') {
                return std::unexpected(ParseError::kInvalidFormat);
            }
            auto crlf_pos = find_crlf(data, length, offset + 1);
            if (!crlf_pos) {
                return std::unexpected(ParseError::kIncomplete);
            }
            auto len_res = parse_integer_value(data + offset + 1, *crlf_pos - (offset + 1));
            if (!len_res) {
                return std::unexpected(len_res.error());
            }
            const int64_t chunk_len = *len_res;
            if (chunk_len < 0 || chunk_len > kMaxRespBulkLength) {
                return std::unexpected(ParseError::kInvalidLength);
            }
            offset = *crlf_pos + 2;
            if (chunk_len == 0) {
                *out = RedisReply(RespType::BulkString, std::move(result));
                return offset;
            }
            const size_t chunk_size = static_cast<size_t>(chunk_len);
            if (add_would_overflow(result.size(), chunk_size) ||
                result.size() + chunk_size > static_cast<size_t>(kMaxRespBulkLength) ||
                add_would_overflow(offset, chunk_size) ||
                add_would_overflow(offset + chunk_size, 2)) {
                return std::unexpected(ParseError::kBufferOverflow);
            }
            if (offset + chunk_size + 2 > length) {
                return std::unexpected(ParseError::kIncomplete);
            }
            if (data[offset + chunk_size] != '\r' || data[offset + chunk_size + 1] != '\n') {
                return std::unexpected(ParseError::kInvalidFormat);
            }
            result.append(data + offset, chunk_size);
            offset += chunk_size + 2;
        }
    }

    std::expected<size_t, ParseError>
    RespParser::parse_bulk_string_fast(const char* data, size_t length, RedisReply* out, RespType type)
    {
        auto crlf_pos = find_crlf(data, length, 1);
        if (!crlf_pos) {
            return std::unexpected(ParseError::kIncomplete);
        }

        if (type == RespType::BulkString && *crlf_pos == 2 && data[1] == '?') {
            return parse_streamed_bulk_fast(data, length, *crlf_pos + 2, out);
        }

        auto len_result = parse_integer_value(data + 1, *crlf_pos - 1);
        if (!len_result) {
            return std::unexpected(len_result.error());
        }

        const int64_t str_len = *len_result;
        if (str_len == -1 && type == RespType::BulkString) {
            *out = RedisReply(RespType::Null, std::monostate{});
            return *crlf_pos + 2;
        }
        if (str_len < 0 || str_len > kMaxRespBulkLength) {
            return std::unexpected(ParseError::kInvalidLength);
        }

        const size_t content_start = *crlf_pos + 2;
        const size_t str_size = static_cast<size_t>(str_len);
        if (add_would_overflow(content_start, str_size)) {
            return std::unexpected(ParseError::kBufferOverflow);
        }
        const size_t content_end = content_start + str_size;
        if (add_would_overflow(content_end, 2)) {
            return std::unexpected(ParseError::kBufferOverflow);
        }
        if (str_size > length - content_start || content_end + 2 > length) {
            return std::unexpected(ParseError::kIncomplete);
        }
        if (data[content_end] != '\r' || data[content_end + 1] != '\n') {
            return std::unexpected(ParseError::kInvalidFormat);
        }
        if (type == RespType::VerbatimString && !is_valid_verbatim_prefix(data + content_start, str_size)) {
            return std::unexpected(ParseError::kInvalidFormat);
        }

        out->assign_string(type, data + content_start, str_size);
        return content_end + 2;
    }

    std::expected<size_t, ParseError>
    RespParser::parse_array_fast(const char* data,
                                 size_t length,
                                 RedisReply* out,
                                 RespType type,
                                 size_t depth)
    {
        if (depth >= kMaxRespDepth) {
            return std::unexpected(ParseError::kInvalidFormat);
        }
        auto crlf_pos = find_crlf(data, length, 1);
        if (!crlf_pos) {
            return std::unexpected(ParseError::kIncomplete);
        }

        if (type == RespType::Array && *crlf_pos == 2 && data[1] == '?') {
            size_t offset = *crlf_pos + 2;
            std::vector<RedisReply> elements;
            while (true) {
                if (offset >= length) {
                    return std::unexpected(ParseError::kIncomplete);
                }
                if (data[offset] == '.') {
                    if (offset + 3 > length) {
                        return std::unexpected(ParseError::kIncomplete);
                    }
                    if (data[offset + 1] != '\r' || data[offset + 2] != '\n') {
                        return std::unexpected(ParseError::kInvalidFormat);
                    }
                    *out = RedisReply(type, std::move(elements));
                    return offset + 3;
                }
                if (elements.size() >= m_max_aggregate_elements) {
                    return std::unexpected(ParseError::kInvalidLength);
                }
                RedisReply element;
                auto elem_consumed = parse_fast_impl(data + offset, length - offset, &element, depth + 1);
                if (!elem_consumed) {
                    return std::unexpected(elem_consumed.error());
                }
                offset += elem_consumed.value();
                elements.push_back(std::move(element));
            }
        }

        auto len_result = parse_integer_value(data + 1, *crlf_pos - 1);
        if (!len_result) {
            return std::unexpected(len_result.error());
        }

        const int64_t array_len = *len_result;
        if (array_len == -1 && type == RespType::Array) {
            *out = RedisReply(RespType::Null, std::monostate{});
            return *crlf_pos + 2;
        }
        if (array_len < 0 || static_cast<uint64_t>(array_len) > m_max_aggregate_elements) {
            return std::unexpected(ParseError::kInvalidLength);
        }

        size_t offset = *crlf_pos + 2;
        const size_t remaining = length > offset ? length - offset : 0;
        std::vector<RedisReply> elements;
        elements.reserve(std::min<size_t>(static_cast<size_t>(array_len), remaining / 3));

        for (int64_t i = 0; i < array_len; ++i) {
            if (offset >= length) {
                return std::unexpected(ParseError::kIncomplete);
            }
            RedisReply element;
            auto elem_consumed = parse_fast_impl(data + offset, length - offset, &element, depth + 1);
            if (!elem_consumed) {
                return std::unexpected(elem_consumed.error());
            }
            offset += elem_consumed.value();
            elements.push_back(std::move(element));
        }

        *out = RedisReply(type, std::move(elements));
        return offset;
    }

    std::expected<size_t, ParseError>
    RespParser::parse_null_fast(const char* data, size_t length, RedisReply* out)
    {
        if (length < 3) {
            return std::unexpected(ParseError::kIncomplete);
        }
        if (data[1] != '\r' || data[2] != '\n') {
            return std::unexpected(ParseError::kInvalidFormat);
        }
        *out = RedisReply(RespType::Null, std::monostate{});
        return 3;
    }

    std::expected<size_t, ParseError>
    RespParser::parse_double_fast(const char* data, size_t length, RedisReply* out)
    {
        auto crlf_pos = find_crlf(data, length, 1);
        if (!crlf_pos) {
            return std::unexpected(ParseError::kIncomplete);
        }

        auto parsed = parse_double_value(data + 1, *crlf_pos - 1);
        if (!parsed) {
            return std::unexpected(parsed.error());
        }

        *out = RedisReply(RespType::Double, *parsed);
        return *crlf_pos + 2;
    }

    std::expected<size_t, ParseError>
    RespParser::parse_boolean_fast(const char* data, size_t length, RedisReply* out)
    {
        if (length < 4) {
            return std::unexpected(ParseError::kIncomplete);
        }

        bool value = false;
        if (data[1] == 't') {
            value = true;
        } else if (data[1] == 'f') {
            value = false;
        } else {
            return std::unexpected(ParseError::kInvalidFormat);
        }
        if (data[2] != '\r' || data[3] != '\n') {
            return std::unexpected(ParseError::kInvalidFormat);
        }

        *out = RedisReply(RespType::Boolean, value);
        return 4;
    }

    std::expected<size_t, ParseError>
    RespParser::parse_map_fast(const char* data,
                               size_t length,
                               RedisReply* out,
                               RespType type,
                               size_t depth)
    {
        if (depth >= kMaxRespDepth) {
            return std::unexpected(ParseError::kInvalidFormat);
        }
        auto crlf_pos = find_crlf(data, length, 1);
        if (!crlf_pos) {
            return std::unexpected(ParseError::kIncomplete);
        }

        if (type == RespType::Map && *crlf_pos == 2 && data[1] == '?') {
            size_t offset = *crlf_pos + 2;
            std::vector<std::pair<RedisReply, RedisReply>> map_data;
            while (true) {
                if (offset >= length) {
                    return std::unexpected(ParseError::kIncomplete);
                }
                if (data[offset] == '.') {
                    if (offset + 3 > length) {
                        return std::unexpected(ParseError::kIncomplete);
                    }
                    if (data[offset + 1] != '\r' || data[offset + 2] != '\n') {
                        return std::unexpected(ParseError::kInvalidFormat);
                    }
                    *out = RedisReply(type, std::move(map_data));
                    return offset + 3;
                }
                if (map_data.size() >= (m_max_aggregate_elements / 2)) {
                    return std::unexpected(ParseError::kInvalidLength);
                }
                RedisReply key_reply;
                auto key_consumed = parse_fast_impl(data + offset, length - offset, &key_reply, depth + 1);
                if (!key_consumed) {
                    return std::unexpected(key_consumed.error());
                }
                offset += key_consumed.value();
                if (offset >= length) {
                    return std::unexpected(ParseError::kIncomplete);
                }
                if (data[offset] == '.') {
                    return std::unexpected(ParseError::kInvalidFormat);
                }
                RedisReply value_reply;
                auto value_consumed = parse_fast_impl(data + offset, length - offset, &value_reply, depth + 1);
                if (!value_consumed) {
                    return std::unexpected(value_consumed.error());
                }
                offset += value_consumed.value();
                map_data.emplace_back(std::move(key_reply), std::move(value_reply));
            }
        }

        auto len_result = parse_integer_value(data + 1, *crlf_pos - 1);
        if (!len_result) {
            return std::unexpected(len_result.error());
        }

        const int64_t map_size = *len_result;
        if (map_size < 0 || static_cast<uint64_t>(map_size) > (m_max_aggregate_elements / 2)) {
            return std::unexpected(ParseError::kInvalidLength);
        }

        size_t offset = *crlf_pos + 2;
        const size_t remaining = length > offset ? length - offset : 0;
        std::vector<std::pair<RedisReply, RedisReply>> map_data;
        map_data.reserve(std::min<size_t>(static_cast<size_t>(map_size), remaining / 6));

        for (int64_t i = 0; i < map_size; ++i) {
            if (offset >= length) {
                return std::unexpected(ParseError::kIncomplete);
            }
            RedisReply key_reply;
            auto key_consumed = parse_fast_impl(data + offset, length - offset, &key_reply, depth + 1);
            if (!key_consumed) {
                return std::unexpected(key_consumed.error());
            }
            offset += key_consumed.value();

            if (offset >= length) {
                return std::unexpected(ParseError::kIncomplete);
            }
            RedisReply value_reply;
            auto value_consumed = parse_fast_impl(data + offset, length - offset, &value_reply, depth + 1);
            if (!value_consumed) {
                return std::unexpected(value_consumed.error());
            }
            offset += value_consumed.value();
            map_data.emplace_back(std::move(key_reply), std::move(value_reply));
        }

        *out = RedisReply(type, std::move(map_data));
        return offset;
    }

    std::expected<size_t, ParseError>
    RespParser::parse_set_fast(const char* data, size_t length, RedisReply* out, size_t depth)
    {
        if (depth >= kMaxRespDepth) {
            return std::unexpected(ParseError::kInvalidFormat);
        }
        auto crlf_pos = find_crlf(data, length, 1);
        if (!crlf_pos) {
            return std::unexpected(ParseError::kIncomplete);
        }

        if (*crlf_pos == 2 && data[1] == '?') {
            size_t offset = *crlf_pos + 2;
            std::vector<RedisReply> set_data;
            while (true) {
                if (offset >= length) {
                    return std::unexpected(ParseError::kIncomplete);
                }
                if (data[offset] == '.') {
                    if (offset + 3 > length) {
                        return std::unexpected(ParseError::kIncomplete);
                    }
                    if (data[offset + 1] != '\r' || data[offset + 2] != '\n') {
                        return std::unexpected(ParseError::kInvalidFormat);
                    }
                    *out = RedisReply(RespType::Set, std::move(set_data));
                    return offset + 3;
                }
                if (set_data.size() >= m_max_aggregate_elements) {
                    return std::unexpected(ParseError::kInvalidLength);
                }
                RedisReply element;
                auto elem_consumed = parse_fast_impl(data + offset, length - offset, &element, depth + 1);
                if (!elem_consumed) {
                    return std::unexpected(elem_consumed.error());
                }
                offset += elem_consumed.value();
                set_data.push_back(std::move(element));
            }
        }

        auto len_result = parse_integer_value(data + 1, *crlf_pos - 1);
        if (!len_result) {
            return std::unexpected(len_result.error());
        }

        const int64_t set_size = *len_result;
        if (set_size < 0 || static_cast<uint64_t>(set_size) > m_max_aggregate_elements) {
            return std::unexpected(ParseError::kInvalidLength);
        }

        size_t offset = *crlf_pos + 2;
        const size_t remaining = length > offset ? length - offset : 0;
        std::vector<RedisReply> set_data;
        set_data.reserve(std::min<size_t>(static_cast<size_t>(set_size), remaining / 3));

        for (int64_t i = 0; i < set_size; ++i) {
            if (offset >= length) {
                return std::unexpected(ParseError::kIncomplete);
            }
            RedisReply element;
            auto elem_consumed = parse_fast_impl(data + offset, length - offset, &element, depth + 1);
            if (!elem_consumed) {
                return std::unexpected(elem_consumed.error());
            }
            offset += elem_consumed.value();
            set_data.push_back(std::move(element));
        }

        *out = RedisReply(RespType::Set, std::move(set_data));
        return offset;
    }

    // ======================== RespEncoder ========================

    RespEncoder::RespEncoder() = default;
    RespEncoder::~RespEncoder() = default;

    std::string RespEncoder::encode_simple_string(const std::string& str)
    {
        std::string result;
        result.reserve(1 + str.size() + 2);
        result.push_back('+');
        result.append(str);
        result.append("\r\n", 2);
        return result;
    }

    std::string RespEncoder::encode_error(const std::string& error)
    {
        std::string result;
        result.reserve(1 + error.size() + 2);
        result.push_back('-');
        result.append(error);
        result.append("\r\n", 2);
        return result;
    }

    std::string RespEncoder::encode_integer(int64_t value)
    {
        std::string result;
        result.reserve(24);
        result.push_back(':');
        append_signed_decimal(result, value);
        result.append("\r\n", 2);
        return result;
    }

    std::string RespEncoder::encode_bulk_string(const std::string& str)
    {
        std::string result;
        result.reserve(estimate_bulk_string_bytes(str.size()));
        append_bulk_string(result, str);
        return result;
    }

    std::string RespEncoder::encode_null()
    {
        return "$-1\r\n";
    }

    std::string RespEncoder::encode_array(const std::vector<std::string>& elements)
    {
        size_t estimated = 1 + decimal_digits(elements.size()) + 2;
        for (const auto& elem : elements) {
            estimated += estimate_bulk_string_bytes(elem.size());
        }

        std::string result;
        result.reserve(estimated);
        result.push_back('*');
        append_unsigned_decimal(result, elements.size());
        result.append("\r\n", 2);
        for (const auto& elem : elements) {
            append_bulk_string(result, elem);
        }
        return result;
    }

    std::string RespEncoder::encode_command(std::initializer_list<std::string> cmd_parts)
    {
        if (cmd_parts.size() == 0) {
            return "*0\r\n";
        }

        size_t estimated = 1 + decimal_digits(cmd_parts.size()) + 2;
        for (const auto& part : cmd_parts) {
            estimated += estimate_bulk_string_bytes(part.size());
        }

        std::string result;
        result.reserve(estimated);
        result.push_back('*');
        append_unsigned_decimal(result, cmd_parts.size());
        result.append("\r\n", 2);
        for (const auto& part : cmd_parts) {
            append_bulk_string(result, part);
        }
        return result;
    }

    void RespEncoder::append(std::string& out, const std::vector<std::string>& cmd_parts) const
    {
        if (cmd_parts.empty()) {
            out += "*0\r\n";
            return;
        }

        size_t estimated = out.size() + 1 + decimal_digits(cmd_parts.size()) + 2;
        for (const auto& part : cmd_parts) {
            estimated += estimate_bulk_string_bytes(part.size());
        }
        out.reserve(estimated);

        out.push_back('*');
        append_unsigned_decimal(out, cmd_parts.size());
        out.append("\r\n", 2);
        for (const auto& part : cmd_parts) {
            append_bulk_string(out, part);
        }
    }

    void RespEncoder::append(std::string& out,
                             std::string_view cmd,
                             const std::vector<std::string>& args) const
    {
        const size_t arg_count = 1 + args.size();
        size_t estimated = out.size() + 1 + decimal_digits(arg_count) + 2 + estimate_bulk_string_bytes(cmd.size());
        for (const auto& arg : args) {
            estimated += estimate_bulk_string_bytes(arg.size());
        }
        out.reserve(estimated);

        out.push_back('*');
        append_unsigned_decimal(out, arg_count);
        out.append("\r\n", 2);
        append_bulk_string(out, cmd);
        for (const auto& arg : args) {
            append_bulk_string(out, arg);
        }
    }

    void RespEncoder::append(std::string& out,
                             std::string_view cmd,
                             std::span<const std::string_view> args) const
    {
        const size_t arg_count = 1 + args.size();
        size_t estimated = out.size() + 1 + decimal_digits(arg_count) + 2 + estimate_bulk_string_bytes(cmd.size());
        for (const auto& arg : args) {
            estimated += estimate_bulk_string_bytes(arg.size());
        }
        out.reserve(estimated);

        out.push_back('*');
        append_unsigned_decimal(out, arg_count);
        out.append("\r\n", 2);
        append_bulk_string(out, cmd);
        for (const auto& arg : args) {
            append_bulk_string(out, arg);
        }
    }

    void RespEncoder::append(std::string& out,
                             std::string_view cmd,
                             std::initializer_list<std::string_view> args) const
    {
        append(out, cmd, std::span<const std::string_view>(args.begin(), args.size()));
    }

    std::string RespEncoder::encode_command(const std::string& cmd, std::initializer_list<std::string> args)
    {
        const size_t arg_count = 1 + args.size();
        size_t estimated = 1 + decimal_digits(arg_count) + 2 + estimate_bulk_string_bytes(cmd.size());
        for (const auto& arg : args) {
            estimated += estimate_bulk_string_bytes(arg.size());
        }

        std::string result;
        result.reserve(estimated);
        result.push_back('*');
        append_unsigned_decimal(result, arg_count);
        result.append("\r\n", 2);
        append_bulk_string(result, cmd);
        for (const auto& arg : args) {
            append_bulk_string(result, arg);
        }
        return result;
    }

    std::string RespEncoder::encode_double(double value)
    {
        char buf[64];
        auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value, std::chars_format::general);
        std::string result;
        if (ec == std::errc()) {
            const size_t len = static_cast<size_t>(ptr - buf);
            result.reserve(1 + len + 2);
            result.push_back(',');
            result.append(buf, len);
            result.append("\r\n", 2);
        }
        return result;
    }

    std::string RespEncoder::encode_boolean(bool value)
    {
        return value ? "#t\r\n" : "#f\r\n";
    }

} // namespace galay::redis::protocol
