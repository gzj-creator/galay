#include "redis_protocol.h"
#include <algorithm>
#include <cstring>
#include <charconv>
#include <cerrno>
#include <cstdlib>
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
        constexpr int64_t kMaxRespAggregateLength = 512LL * 1024LL * 1024LL;
        constexpr int64_t kMaxRespMapPairs = kMaxRespAggregateLength / 2;
        constexpr size_t kMaxConsecutiveRespAttributes = 16;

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

        bool add_would_overflow(size_t lhs, size_t rhs)
        {
            return lhs > std::numeric_limits<size_t>::max() - rhs;
        }
    }

    // RedisReply实现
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
        if (auto* str = std::get_if<std::string>(&m_data)) {
            return *str;
        }
        return "";
    }

    int64_t RedisReply::as_integer() const
    {
        if (auto* val = std::get_if<int64_t>(&m_data)) {
            return *val;
        }
        return 0;
    }

    double RedisReply::as_double() const
    {
        if (auto* val = std::get_if<double>(&m_data)) {
            return *val;
        }
        return 0.0;
    }

    bool RedisReply::as_boolean() const
    {
        if (auto* val = std::get_if<bool>(&m_data)) {
            return *val;
        }
        return false;
    }

    const std::vector<RedisReply>& RedisReply::as_array() const
    {
        static std::vector<RedisReply> empty;
        if (auto* arr = std::get_if<std::vector<RedisReply>>(&m_data)) {
            return *arr;
        }
        return empty;
    }

    const std::vector<std::pair<RedisReply, RedisReply>>& RedisReply::as_map() const
    {
        static std::vector<std::pair<RedisReply, RedisReply>> empty;
        if (auto* map = std::get_if<std::vector<std::pair<RedisReply, RedisReply>>>(&m_data)) {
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

    // RespParser实现
    RespParser::RespParser()
    {
    }

    RespParser::~RespParser()
    {
    }

    void RespParser::reset()
    {
    }

    std::optional<size_t> RespParser::find_crlf(const char* data, size_t length, size_t offset)
    {
        if (offset >= length || length < 2) {
            return std::nullopt;
        }
        const char* begin = data + offset;
        const char* end = data + length;

        // For short messages, scalar scan is cheaper than SIMD setup.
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
            const void* found = memchr(p, '\r', static_cast<size_t>(end - p - 1));
            if (!found) return std::nullopt;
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
            case '+':  // Simple String
                value_consumed = parse_simple_string_fast(value_data, value_length, out, RespType::SimpleString);
                break;
            case '-':  // Error
                value_consumed = parse_error_fast(value_data, value_length, out);
                break;
            case ':':  // Integer
                value_consumed = parse_integer_fast(value_data, value_length, out);
                break;
            case '$':  // Bulk String
                value_consumed = parse_bulk_string_fast(value_data, value_length, out, RespType::BulkString);
                break;
            case '*':  // Array
                value_consumed = parse_array_fast(value_data, value_length, out, RespType::Array, depth);
                break;
            case '_':  // Null (RESP3)
                value_consumed = parse_null_fast(value_data, value_length, out);
                break;
            case ',':  // Double (RESP3)
                value_consumed = parse_double_fast(value_data, value_length, out);
                break;
            case '#':  // Boolean (RESP3)
                value_consumed = parse_boolean_fast(value_data, value_length, out);
                break;
            case '%':  // Map (RESP3)
                value_consumed = parse_map_fast(value_data, value_length, out, RespType::Map, depth);
                break;
            case '~':  // Set (RESP3)
                value_consumed = parse_set_fast(value_data, value_length, out, depth);
                break;
            case '>':  // Push (RESP3)
                value_consumed = parse_array_fast(value_data, value_length, out, RespType::Push, depth);
                break;
            case '=':  // VerbatimString (RESP3)
                value_consumed = parse_bulk_string_fast(value_data, value_length, out, RespType::VerbatimString);
                break;
            case '(':  // BigNumber (RESP3)
                value_consumed = parse_simple_string_fast(value_data, value_length, out, RespType::BigNumber);
                break;
            case '!':  // BlobError (RESP3)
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
        // Hot path for short status replies such as "+OK\r\n".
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

        if (type == RespType::BigNumber) {
            if (payload_len == 0) {
                return std::unexpected(ParseError::kInvalidFormat);
            }
            size_t idx = (data[1] == '+' || data[1] == '-') ? 1U : 0U;
            if (idx >= payload_len) {
                return std::unexpected(ParseError::kInvalidFormat);
            }
            for (; idx < payload_len; ++idx) {
                const char ch = data[1 + idx];
                if (ch < '0' || ch > '9') {
                    return std::unexpected(ParseError::kInvalidFormat);
                }
            }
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
    RespParser::parse_bulk_string_fast(const char* data, size_t length, RedisReply* out, RespType type)
    {
        auto crlf_pos = find_crlf(data, length, 1);
        if (!crlf_pos) {
            return std::unexpected(ParseError::kIncomplete);
        }

        auto len_result = parse_integer_value(data + 1, *crlf_pos - 1);
        if (!len_result) {
            return std::unexpected(len_result.error());
        }

        int64_t str_len = *len_result;
        if (str_len == -1 && type == RespType::BulkString) {
            *out = RedisReply(RespType::Null, std::monostate{});
            return *crlf_pos + 2;
        }
        if (str_len < 0) {
            return std::unexpected(ParseError::kInvalidLength);
        }
        if (str_len > kMaxRespBulkLength) {
            return std::unexpected(ParseError::kInvalidLength);
        }

        size_t content_start = *crlf_pos + 2;
        const size_t str_size = static_cast<size_t>(str_len);
        if (add_would_overflow(content_start, str_size)) {
            return std::unexpected(ParseError::kBufferOverflow);
        }
        size_t content_end = content_start + str_size;
        if (add_would_overflow(content_end, 2)) {
            return std::unexpected(ParseError::kBufferOverflow);
        }
        if (str_size > length - content_start || content_end + 2 > length) {
            return std::unexpected(ParseError::kIncomplete);
        }
        if (data[content_end] != '\r' || data[content_end + 1] != '\n') {
            return std::unexpected(ParseError::kInvalidFormat);
        }
        if (type == RespType::VerbatimString &&
            (str_size < 4 || data[content_start + 3] != ':')) {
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

        auto len_result = parse_integer_value(data + 1, *crlf_pos - 1);
        if (!len_result) {
            return std::unexpected(len_result.error());
        }

        int64_t array_len = *len_result;
        if (array_len == -1 && type == RespType::Array) {
            *out = RedisReply(RespType::Null, std::monostate{});
            return *crlf_pos + 2;
        }
        if (array_len < 0) {
            return std::unexpected(ParseError::kInvalidLength);
        }
        if (array_len > kMaxRespAggregateLength) {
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
        // 当前 libc++ 未提供 std::from_chars(double)（重载被删除），故用 strtod 解析；
        // strtod 需要 NUL 结尾缓冲区，这里限制文本长度并拷贝到栈缓冲。
        constexpr size_t kMaxRespDoubleTextLength = 127;
        const size_t double_text_length = *crlf_pos - 1;
        if (double_text_length == 0 || double_text_length > kMaxRespDoubleTextLength) {
            return std::unexpected(ParseError::kInvalidFormat);
        }
        std::array<char, kMaxRespDoubleTextLength + 1> number_text{};
        std::memcpy(number_text.data(), data + 1, double_text_length);
        number_text[double_text_length] = '\0';

        errno = 0;
        char* parsed_end = nullptr;
        const double value = std::strtod(number_text.data(), &parsed_end);
        if (errno == ERANGE ||
            parsed_end != number_text.data() + double_text_length) {
            return std::unexpected(ParseError::kInvalidFormat);
        }

        *out = RedisReply(RespType::Double, value);
        return *crlf_pos + 2;
    }

    std::expected<size_t, ParseError>
    RespParser::parse_boolean_fast(const char* data, size_t length, RedisReply* out)
    {
        if (length < 4) {  // #t\r\n or #f\r\n
            return std::unexpected(ParseError::kIncomplete);
        }

        bool value;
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

        auto len_result = parse_integer_value(data + 1, *crlf_pos - 1);
        if (!len_result) {
            return std::unexpected(len_result.error());
        }

        int64_t map_size = *len_result;
        if (map_size < 0) {
            return std::unexpected(ParseError::kInvalidLength);
        }
        if (map_size > kMaxRespMapPairs) {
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

        auto len_result = parse_integer_value(data + 1, *crlf_pos - 1);
        if (!len_result) {
            return std::unexpected(len_result.error());
        }

        int64_t set_size = *len_result;
        if (set_size < 0) {
            return std::unexpected(ParseError::kInvalidLength);
        }
        if (set_size > kMaxRespAggregateLength) {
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

    // RespEncoder实现
    RespEncoder::RespEncoder()
    {
    }

    RespEncoder::~RespEncoder()
    {
    }

    std::string RespEncoder::encode_simple_string(const std::string& str)
    {
        return "+" + str + "\r\n";
    }

    std::string RespEncoder::encode_error(const std::string& error)
    {
        return "-" + error + "\r\n";
    }

    std::string RespEncoder::encode_integer(int64_t value)
    {
        return ":" + std::to_string(value) + "\r\n";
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
        result += "\r\n";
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
        result += "\r\n";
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
        out += "\r\n";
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
        out += "\r\n";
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
        out += "\r\n";
        append_bulk_string(out, cmd);
        for (const auto& arg : args) {
            append_bulk_string(out, arg);
        }
    }

    void RespEncoder::append(std::string& out,
                                    std::string_view cmd,
                                    std::initializer_list<std::string_view> args) const
    {
        const size_t arg_count = 1 + args.size();
        size_t estimated = out.size() + 1 + decimal_digits(arg_count) + 2 + estimate_bulk_string_bytes(cmd.size());
        for (const auto& arg : args) {
            estimated += estimate_bulk_string_bytes(arg.size());
        }
        out.reserve(estimated);

        out.push_back('*');
        append_unsigned_decimal(out, arg_count);
        out += "\r\n";
        append_bulk_string(out, cmd);
        for (const auto& arg : args) {
            append_bulk_string(out, arg);
        }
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
        result += "\r\n";
        append_bulk_string(result, cmd);
        for (const auto& arg : args) {
            append_bulk_string(result, arg);
        }
        return result;
    }

    std::string RespEncoder::encode_double(double value)
    {
        return "," + std::to_string(value) + "\r\n";
    }

    std::string RespEncoder::encode_boolean(bool value)
    {
        return value ? "#t\r\n" : "#f\r\n";
    }

} // namespace galay::redis::protocol
