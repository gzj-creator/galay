#include "http_header.h"
#include "parse_utils.h"
#include <algorithm>
#include <array>
#include <charconv>
#include <string_view>

namespace galay::http
{
    namespace {

    inline char to_lower_ascii_char(char ch)
    {
        if (ch >= 'A' && ch <= 'Z') {
            return static_cast<char>(ch + ('a' - 'A'));
        }
        return ch;
    }

    // RFC 9110 §5.6.2 token character (tchar) lookup table for HTTP header field names.
    constexpr std::array<bool, 256> make_http_tchar_table() noexcept
    {
        std::array<bool, 256> table{};
        for (int c = '0'; c <= '9'; ++c) table[static_cast<size_t>(c)] = true;
        for (int c = 'A'; c <= 'Z'; ++c) table[static_cast<size_t>(c)] = true;
        for (int c = 'a'; c <= 'z'; ++c) table[static_cast<size_t>(c)] = true;
        constexpr std::string_view kExtra = "!#$%&'*+-.^_`|~";
        for (char c : kExtra) {
            table[static_cast<unsigned char>(c)] = true;
        }
        return table;
    }

    constexpr auto kHttpTcharTable = make_http_tchar_table();

    inline bool is_http_tchar(char ch) noexcept
    {
        return kHttpTcharTable[static_cast<unsigned char>(ch)];
    }

    bool parse_http_status_code(std::string_view text, HttpStatusCode& code)
    {
        if (text.size() != 3) {
            return false;
        }
        for (const unsigned char ch : text) {
            if (ch < '0' || ch > '9') {
                return false;
            }
        }

        const int parsed = (text[0] - '0') * 100 + (text[1] - '0') * 10 + (text[2] - '0');
        if (parsed < 100 || parsed > 999) {
            return false;
        }

        code = static_cast<HttpStatusCode>(parsed);
        return true;
    }

    // 快速匹配常见 header（大小写不敏感，零分配）
    inline bool equals_lower_literal_ascii(std::string_view raw, std::string_view lower_lit) noexcept {
        if (raw.size() != lower_lit.size()) return false;
        for (size_t i = 0; i < raw.size(); ++i) {
            if (to_lower_ascii_char(raw[i]) != lower_lit[i]) return false;
        }
        return true;
    }

    CommonHeaderIndex match_common_header(std::string_view key) noexcept {
        const size_t len = key.size();
        if (len < 4 || len > 17) return CommonHeaderIndex::NotCommon;

        switch (to_lower_ascii_char(key[0])) {
        case 'h':
            if (len == 4 && equals_lower_literal_ascii(key, "host"))
                return CommonHeaderIndex::Host;
            break;

        case 'c':
            if (len == 14 && equals_lower_literal_ascii(key, "content-length"))
                return CommonHeaderIndex::ContentLength;
            if (len == 12 && equals_lower_literal_ascii(key, "content-type"))
                return CommonHeaderIndex::ContentType;
            if (len == 10 && equals_lower_literal_ascii(key, "connection"))
                return CommonHeaderIndex::Connection;
            if (len == 13 && equals_lower_literal_ascii(key, "cache-control"))
                return CommonHeaderIndex::CacheControl;
            if (len == 6 && equals_lower_literal_ascii(key, "cookie"))
                return CommonHeaderIndex::Cookie;
            break;

        case 'u':
            if (len == 10 && equals_lower_literal_ascii(key, "user-agent"))
                return CommonHeaderIndex::UserAgent;
            break;

        case 'a':
            if (len == 6 && equals_lower_literal_ascii(key, "accept"))
                return CommonHeaderIndex::Accept;
            if (len == 15) {
                if (equals_lower_literal_ascii(key, "accept-encoding"))
                    return CommonHeaderIndex::AcceptEncoding;
                if (equals_lower_literal_ascii(key, "accept-language"))
                    return CommonHeaderIndex::AcceptLanguage;
            }
            if (len == 13 && equals_lower_literal_ascii(key, "authorization"))
                return CommonHeaderIndex::Authorization;
            break;

        case 'i':
            if (len == 17 && equals_lower_literal_ascii(key, "if-modified-since"))
                return CommonHeaderIndex::IfModifiedSince;
            if (len == 13 && equals_lower_literal_ascii(key, "if-none-match"))
                return CommonHeaderIndex::IfNoneMatch;
            break;

        case 'r':
            if (len == 7 && equals_lower_literal_ascii(key, "referer"))
                return CommonHeaderIndex::Referer;
            if (len == 5 && equals_lower_literal_ascii(key, "range"))
                return CommonHeaderIndex::Range;
            break;
        }

        return CommonHeaderIndex::NotCommon;
    }

    // 获取常见 header 的标准名称（小写）
    std::string_view get_common_header_name(CommonHeaderIndex idx) noexcept {
        static constexpr std::array<std::string_view, 15> names = {
            "host",
            "content-length",
            "content-type",
            "user-agent",
            "accept",
            "accept-encoding",
            "connection",
            "cache-control",
            "cookie",
            "authorization",
            "if-modified-since",
            "if-none-match",
            "referer",
            "accept-language",
            "range"
        };
        return names[static_cast<size_t>(idx)];
    }

    inline char to_upper_ascii_char(char ch) noexcept
    {
        if (ch >= 'a' && ch <= 'z') {
            return static_cast<char>(ch - ('a' - 'A'));
        }
        return ch;
    }

    void assign_lower_ascii(std::string& dst, std::string_view value)
    {
        dst.resize(value.size());
        for (size_t i = 0; i < value.size(); ++i) {
            dst[i] = to_lower_ascii_char(value[i]);
        }
    }

    void assign_canonical_header_key(std::string& dst, std::string_view value)
    {
        dst.resize(value.size());
        bool word_start = true;
        for (size_t i = 0; i < value.size(); ++i) {
            const char ch = word_start ? to_upper_ascii_char(value[i])
                                       : to_lower_ascii_char(value[i]);
            dst[i] = ch;
            word_start = (ch == '-');
        }
    }

    bool equals_ignore_case_ascii(std::string_view lhs, std::string_view rhs) noexcept
    {
        if (lhs.size() != rhs.size()) {
            return false;
        }

        for (size_t i = 0; i < lhs.size(); ++i) {
            if (to_lower_ascii_char(lhs[i]) != to_lower_ascii_char(rhs[i])) {
                return false;
            }
        }
        return true;
    }

    inline char normalize_header_key_char(char ch, HeaderPair::Mode mode) noexcept
    {
        if (mode == HeaderPair::Mode::ServerSide) {
            return to_lower_ascii_char(ch);
        }
        return ch;
    }

    inline void reserve_if_unset(std::string& text, size_t capacity_hint)
    {
        if (text.capacity() == 0) {
            text.reserve(capacity_hint);
        }
    }

    bool contains_comma_separated_header_value(std::string_view value, std::string_view expected)
    {
        if (value.empty() || expected.empty()) {
            return false;
        }

        size_t start = 0;
        while (start < value.size()) {
            size_t end = value.find(',', start);
            if (end == std::string_view::npos) {
                end = value.size();
            }

            size_t left = start;
            while (left < end && detail::is_ows(value[left])) {
                ++left;
            }
            size_t right = end;
            while (right > left && detail::is_ows(value[right - 1])) {
                --right;
            }

            if (right > left && equals_ignore_case_ascii(value.substr(left, right - left), expected)) {
                return true;
            }

            start = end + 1;
        }

        return false;
    }

    HttpMethod parse_http_method_fast(std::string_view method)
    {
        if (method == "GET") {
            return HttpMethod::GET;
        }
        if (method == "POST") {
            return HttpMethod::POST;
        }
        if (method == "HEAD") {
            return HttpMethod::HEAD;
        }
        if (method == "PUT") {
            return HttpMethod::PUT;
        }
        if (method == "DELETE") {
            return HttpMethod::DELETE;
        }
        if (method == "TRACE") {
            return HttpMethod::TRACE;
        }
        if (method == "OPTIONS") {
            return HttpMethod::OPTIONS;
        }
        if (method == "CONNECT") {
            return HttpMethod::CONNECT;
        }
        if (method == "PATCH") {
            return HttpMethod::PATCH;
        }
        if (method == "PRI") {
            return HttpMethod::PRI;
        }
        return HttpMethod::UNKNOWN;
    }

    HttpVersion parse_http_version_fast(std::string_view version)
    {
        if (version == "HTTP/1.1") {
            return HttpVersion::HttpVersion_1_1;
        }
        if (version == "HTTP/1.0") {
            return HttpVersion::HttpVersion_1_0;
        }
        if (version == "HTTP/2.0") {
            return HttpVersion::HttpVersion_2_0;
        }
        if (version == "HTTP/3.0") {
            return HttpVersion::HttpVersion_3_0;
        }
        return HttpVersion::HttpVersion_Unknown;
    }

    bool is_hex_digit_ascii(char ch) noexcept
    {
        return (ch >= '0' && ch <= '9') ||
               (ch >= 'A' && ch <= 'F') ||
               (ch >= 'a' && ch <= 'f');
    }

    void append_percent_hex_byte(std::string& out, unsigned char byte)
    {
        static constexpr char kHex[] = "0123456789ABCDEF";
        out.push_back('%');
        out.push_back(kHex[(byte >> 4) & 0x0F]);
        out.push_back(kHex[byte & 0x0F]);
    }

    void append_encoded_query_component(std::string& out, std::string_view value)
    {
        for (const char raw_ch : value) {
            const auto ch = static_cast<unsigned char>(raw_ch);
            if (ch <= 0x20 || ch >= 0x7F ||
                raw_ch == '%' || raw_ch == '&' || raw_ch == '=' ||
                raw_ch == '+' || raw_ch == '?' || raw_ch == '#') {
                append_percent_hex_byte(out, ch);
            } else {
                out.push_back(raw_ch);
            }
        }
    }

    void append_encoded_path_with_args(std::string& out, std::string_view path)
    {
        for (const char raw_ch : path) {
            const auto ch = static_cast<unsigned char>(raw_ch);
            if (ch <= 0x20 || ch >= 0x7F ||
                raw_ch == '%' || raw_ch == '?' || raw_ch == '#') {
                append_percent_hex_byte(out, ch);
            } else {
                out.push_back(raw_ch);
            }
        }
    }

    void append_sanitized_client_target(std::string& out, std::string_view target)
    {
        for (size_t i = 0; i < target.size(); ++i) {
            const char raw_ch = target[i];
            const auto ch = static_cast<unsigned char>(raw_ch);
            if (raw_ch == '%') {
                if (i + 2 < target.size() &&
                    is_hex_digit_ascii(target[i + 1]) &&
                    is_hex_digit_ascii(target[i + 2])) {
                    out.append(target.data() + i, 3);
                    i += 2;
                    continue;
                }
                if (i + 5 < target.size() && target[i + 1] == 'u' &&
                    is_hex_digit_ascii(target[i + 2]) &&
                    is_hex_digit_ascii(target[i + 3]) &&
                    is_hex_digit_ascii(target[i + 4]) &&
                    is_hex_digit_ascii(target[i + 5])) {
                    out.append(target.data() + i, 6);
                    i += 5;
                    continue;
                }
                append_percent_hex_byte(out, ch);
                continue;
            }
            if (ch <= 0x20 || ch >= 0x7F || raw_ch == '#') {
                append_percent_hex_byte(out, ch);
            } else {
                out.push_back(raw_ch);
            }
        }
    }

    } // namespace

    HeaderPair::HeaderPair(Mode mode)
        : m_inlineCommonCount(0)
        , m_inlineHeaderCount(0)
        , m_commonHeaderMask(0)
        , m_mode(mode)
    {
        m_commonSlots.fill(kNoCommonSlot);
    }

    HeaderPair HeaderPair::clone() const
    {
        HeaderPair copy(m_mode);
        copy.m_commonSlots = m_commonSlots;
        copy.m_inlineCommonCount = m_inlineCommonCount;
        copy.m_commonHeaderMask = m_commonHeaderMask;
        for (size_t i = 0; i < m_inlineCommonCount; ++i) {
            copy.m_inlineCommonValues[i] = m_inlineCommonValues[i];
        }
        copy.m_overflowCommonValues = m_overflowCommonValues;
        copy.m_inlineHeaderCount = m_inlineHeaderCount;
        for (size_t i = 0; i < m_inlineHeaderCount; ++i) {
            copy.m_inlineHeaders[i] = m_inlineHeaders[i];
        }
        copy.m_overflowHeaders = m_overflowHeaders;
        return copy;
    }

    HeaderPair::HeaderPair(HeaderPair&& other) noexcept
        : m_inlineCommonValues(std::move(other.m_inlineCommonValues))
        , m_overflowCommonValues(std::move(other.m_overflowCommonValues))
        , m_inlineHeaders(std::move(other.m_inlineHeaders))
        , m_overflowHeaders(std::move(other.m_overflowHeaders))
        , m_commonSlots(other.m_commonSlots)
        , m_inlineCommonCount(std::exchange(other.m_inlineCommonCount, 0))
        , m_inlineHeaderCount(std::exchange(other.m_inlineHeaderCount, 0))
        , m_commonHeaderMask(std::exchange(other.m_commonHeaderMask, 0))
        , m_mode(other.m_mode)
    {
        other.m_commonSlots.fill(kNoCommonSlot);
    }

    HeaderPair& HeaderPair::operator=(HeaderPair&& other) noexcept
    {
        if (this != &other) {
            m_mode = other.m_mode;
            m_inlineCommonValues = std::move(other.m_inlineCommonValues);
            m_overflowCommonValues = std::move(other.m_overflowCommonValues);
            m_inlineHeaders = std::move(other.m_inlineHeaders);
            m_overflowHeaders = std::move(other.m_overflowHeaders);
            m_commonSlots = other.m_commonSlots;
            m_inlineCommonCount = std::exchange(other.m_inlineCommonCount, 0);
            m_inlineHeaderCount = std::exchange(other.m_inlineHeaderCount, 0);
            m_commonHeaderMask = std::exchange(other.m_commonHeaderMask, 0);
            other.m_commonSlots.fill(kNoCommonSlot);
        }
        return *this;
    }

    std::string* HeaderPair::find_common_mutable(size_t common_idx) noexcept
    {
        if (common_idx >= kCommonHeaderCount) {
            return nullptr;
        }
        const uint8_t slot = m_commonSlots[common_idx];
        if (slot == kNoCommonSlot) {
            return nullptr;
        }
        if (slot < kInlineCommonCapacity) {
            return &m_inlineCommonValues[slot];
        }
        const size_t overflow_idx = static_cast<size_t>(slot) - kInlineCommonCapacity;
        return overflow_idx < m_overflowCommonValues.size()
            ? &m_overflowCommonValues[overflow_idx]
            : nullptr;
    }

    const std::string* HeaderPair::find_common_const(size_t common_idx) const noexcept
    {
        if (common_idx >= kCommonHeaderCount) {
            return nullptr;
        }
        const uint8_t slot = m_commonSlots[common_idx];
        if (slot == kNoCommonSlot) {
            return nullptr;
        }
        if (slot < kInlineCommonCapacity) {
            return &m_inlineCommonValues[slot];
        }
        const size_t overflow_idx = static_cast<size_t>(slot) - kInlineCommonCapacity;
        return overflow_idx < m_overflowCommonValues.size()
            ? &m_overflowCommonValues[overflow_idx]
            : nullptr;
    }

    std::string& HeaderPair::ensure_common_slot(size_t common_idx)
    {
        if (std::string* existing = find_common_mutable(common_idx); existing != nullptr) {
            return *existing;
        }
        uint8_t slot = 0;
        std::string* target = nullptr;
        if (m_inlineCommonCount < kInlineCommonCapacity) {
            slot = m_inlineCommonCount++;
            target = &m_inlineCommonValues[slot];
        } else {
            slot = static_cast<uint8_t>(kInlineCommonCapacity + m_overflowCommonValues.size());
            m_overflowCommonValues.emplace_back();
            target = &m_overflowCommonValues.back();
        }
        m_commonSlots[common_idx] = slot;
        m_commonHeaderMask = static_cast<uint16_t>(m_commonHeaderMask | (uint16_t{1} << common_idx));
        return *target;
    }

    void HeaderPair::erase_common_slot(size_t common_idx) noexcept
    {
        if (common_idx >= kCommonHeaderCount) {
            return;
        }
        const uint8_t removed_slot = m_commonSlots[common_idx];
        if (removed_slot == kNoCommonSlot) {
            return;
        }
        m_commonSlots[common_idx] = kNoCommonSlot;
        m_commonHeaderMask = static_cast<uint16_t>(m_commonHeaderMask & ~(uint16_t{1} << common_idx));

        const uint8_t last_slot = !m_overflowCommonValues.empty()
            ? static_cast<uint8_t>(kInlineCommonCapacity + m_overflowCommonValues.size() - 1)
            : static_cast<uint8_t>(m_inlineCommonCount - 1);

        if (removed_slot != last_slot) {
            std::string& dst = removed_slot < kInlineCommonCapacity
                ? m_inlineCommonValues[removed_slot]
                : m_overflowCommonValues[removed_slot - kInlineCommonCapacity];
            std::string& src = last_slot < kInlineCommonCapacity
                ? m_inlineCommonValues[last_slot]
                : m_overflowCommonValues[last_slot - kInlineCommonCapacity];
            dst = std::move(src);
            for (size_t c = 0; c < kCommonHeaderCount; ++c) {
                if (m_commonSlots[c] == last_slot) {
                    m_commonSlots[c] = removed_slot;
                    break;
                }
            }
        }

        if (!m_overflowCommonValues.empty()) {
            m_overflowCommonValues.pop_back();
        } else if (m_inlineCommonCount > 0) {
            m_inlineCommonValues[--m_inlineCommonCount].clear();
        }
    }

    HeaderPair::Entry* HeaderPair::find_uncommon_mutable(std::string_view key) noexcept
    {
        for (size_t i = 0; i < m_inlineHeaderCount; ++i) {
            if (equals_ignore_case_ascii(m_inlineHeaders[i].first, key)) {
                return &m_inlineHeaders[i];
            }
        }
        for (auto& entry : m_overflowHeaders) {
            if (equals_ignore_case_ascii(entry.first, key)) {
                return &entry;
            }
        }
        return nullptr;
    }

    const HeaderPair::Entry* HeaderPair::find_uncommon_const(std::string_view key) const noexcept
    {
        for (size_t i = 0; i < m_inlineHeaderCount; ++i) {
            if (equals_ignore_case_ascii(m_inlineHeaders[i].first, key)) {
                return &m_inlineHeaders[i];
            }
        }
        for (const auto& entry : m_overflowHeaders) {
            if (equals_ignore_case_ascii(entry.first, key)) {
                return &entry;
            }
        }
        return nullptr;
    }

    void HeaderPair::emplace_uncommon_entry(std::string_view key, std::string_view value)
    {
        if (m_inlineHeaderCount < kInlineUncommonCapacity) {
            Entry& slot = m_inlineHeaders[m_inlineHeaderCount++];
            if (m_mode == Mode::ServerSide) {
                assign_lower_ascii(slot.first, key);
            } else {
                assign_canonical_header_key(slot.first, key);
            }
            slot.second.assign(value.data(), value.size());
            return;
        }
        std::string normalized;
        if (m_mode == Mode::ServerSide) {
            assign_lower_ascii(normalized, key);
        } else {
            assign_canonical_header_key(normalized, key);
        }
        m_overflowHeaders.emplace_back(std::move(normalized), std::string(value));
    }

    void HeaderPair::emplace_uncommon_entry_move(std::string normalized_key, std::string value)
    {
        if (m_inlineHeaderCount < kInlineUncommonCapacity) {
            Entry& slot = m_inlineHeaders[m_inlineHeaderCount++];
            slot.first = std::move(normalized_key);
            slot.second = std::move(value);
            return;
        }
        m_overflowHeaders.emplace_back(std::move(normalized_key), std::move(value));
    }

    bool HeaderPair::has_key(std::string_view key) const
    {
        return get_value_ptr(key) != nullptr;
    }

    std::string HeaderPair::get_value(std::string_view key) const
    {
        if (const auto* value = get_value_ptr(key); value != nullptr) {
            return *value;
        }
        return {};
    }

    const std::string* HeaderPair::get_value_ptr(std::string_view key) const
    {
        // ServerSide 模式：零分配大小写不敏感匹配常见头。
        if (m_mode == Mode::ServerSide) {
            const CommonHeaderIndex idx = match_common_header(key);
            if (idx != CommonHeaderIndex::NotCommon) {
                return find_common_const(static_cast<size_t>(idx));
            }
        }

        if (const Entry* entry = find_uncommon_const(key); entry != nullptr) {
            return &entry->second;
        }
        return nullptr;
    }

    HttpErrorCode HeaderPair::remove_header_pair(std::string_view key)
    {
        if (m_mode == Mode::ServerSide) {
            const CommonHeaderIndex idx = match_common_header(key);
            if (idx != CommonHeaderIndex::NotCommon) {
                const size_t i = static_cast<size_t>(idx);
                if (has_common_header(idx)) {
                    erase_common_slot(i);
                    return kNoError;
                }
                return kHeaderPairNotExist;
            }
        }

        bool removed_any = false;
        for (size_t i = 0; i < m_inlineHeaderCount;) {
            if (equals_ignore_case_ascii(m_inlineHeaders[i].first, key)) {
                if (!m_overflowHeaders.empty()) {
                    m_inlineHeaders[i] = std::move(m_overflowHeaders.back());
                    m_overflowHeaders.pop_back();
                } else {
                    if (i + 1 < m_inlineHeaderCount) {
                        m_inlineHeaders[i] = std::move(m_inlineHeaders[m_inlineHeaderCount - 1]);
                    }
                    m_inlineHeaders[m_inlineHeaderCount - 1].first.clear();
                    m_inlineHeaders[m_inlineHeaderCount - 1].second.clear();
                    --m_inlineHeaderCount;
                }
                removed_any = true;
                continue;
            }
            ++i;
        }
        for (size_t i = 0; i < m_overflowHeaders.size();) {
            if (equals_ignore_case_ascii(m_overflowHeaders[i].first, key)) {
                if (i + 1 < m_overflowHeaders.size()) {
                    m_overflowHeaders[i] = std::move(m_overflowHeaders.back());
                }
                m_overflowHeaders.pop_back();
                removed_any = true;
                continue;
            }
            ++i;
        }
        return removed_any ? kNoError : kHeaderPairNotExist;
    }

    HttpErrorCode HeaderPair::add_header_pair_if_not_exist(std::string_view key, std::string_view value)
    {
        if (m_mode == Mode::ServerSide) {
            const CommonHeaderIndex idx = match_common_header(key);
            if (idx != CommonHeaderIndex::NotCommon) {
                if (has_common_header(idx)) {
                    return kHeaderPairExist;
                }
                ensure_common_slot(static_cast<size_t>(idx)).assign(value.data(), value.size());
                return kNoError;
            }
        }

        if (find_uncommon_const(key) != nullptr) {
            return kHeaderPairExist;
        }
        emplace_uncommon_entry(key, value);
        return kNoError;
    }

    HttpErrorCode HeaderPair::add_header_pair(std::string_view key, std::string_view value)
    {
        if (equals_ignore_case_ascii(key, "set-cookie")) {
            emplace_uncommon_entry(key, value);
            return kNoError;
        }

        if (m_mode == Mode::ServerSide) {
            const CommonHeaderIndex idx = match_common_header(key);
            if (idx != CommonHeaderIndex::NotCommon) {
                set_common_header_view(idx, value);
                return kNoError;
            }
        }

        if (Entry* existing = find_uncommon_mutable(key); existing != nullptr) {
            if (match_common_header(key) == CommonHeaderIndex::Cookie) {
                existing->second.append("; ", 2);
                existing->second.append(value.data(), value.size());
            } else {
                existing->second.assign(value.data(), value.size());
            }
            return kNoError;
        }
        emplace_uncommon_entry(key, value);
        return kNoError;
    }

    HttpErrorCode HeaderPair::merge_wire_header_pair(std::string_view key, std::string_view value)
    {
        if (equals_ignore_case_ascii(key, "set-cookie")) {
            emplace_uncommon_entry(key, value);
            return kNoError;
        }

        if (m_mode == Mode::ServerSide) {
            const CommonHeaderIndex idx = match_common_header(key);
            if (idx != CommonHeaderIndex::NotCommon) {
                set_common_header_view(idx, value);
                return kNoError;
            }
        }

        if (Entry* existing = find_uncommon_mutable(key); existing != nullptr) {
            const char* sep = (match_common_header(key) == CommonHeaderIndex::Cookie) ? "; " : ", ";
            existing->second.append(sep, 2);
            existing->second.append(value.data(), value.size());
            return kNoError;
        }
        emplace_uncommon_entry(key, value);
        return kNoError;
    }

    HttpErrorCode HeaderPair::set_header_pair(std::string_view key, std::string_view value)
    {
        if (equals_ignore_case_ascii(key, "set-cookie")) {
            (void)remove_header_pair(key);
            emplace_uncommon_entry(key, value);
            return kNoError;
        }
        if (m_mode == Mode::ServerSide) {
            const CommonHeaderIndex idx = match_common_header(key);
            if (idx != CommonHeaderIndex::NotCommon) {
                ensure_common_slot(static_cast<size_t>(idx)).assign(value.data(), value.size());
                return kNoError;
            }
        }
        if (Entry* existing = find_uncommon_mutable(key); existing != nullptr) {
            existing->second.assign(value.data(), value.size());
            return kNoError;
        }
        emplace_uncommon_entry(key, value);
        return kNoError;
    }

    std::vector<std::string_view> HeaderPair::get_values(std::string_view key) const
    {
        std::vector<std::string_view> values;
        if (m_mode == Mode::ServerSide) {
            const CommonHeaderIndex idx = match_common_header(key);
            if (idx != CommonHeaderIndex::NotCommon) {
                if (const std::string* val = find_common_const(static_cast<size_t>(idx)); val != nullptr) {
                    values.push_back(*val);
                }
                return values;
            }
        }
        for (size_t i = 0; i < m_inlineHeaderCount; ++i) {
            if (equals_ignore_case_ascii(m_inlineHeaders[i].first, key)) {
                values.push_back(m_inlineHeaders[i].second);
            }
        }
        for (const auto& entry : m_overflowHeaders) {
            if (equals_ignore_case_ascii(entry.first, key)) {
                values.push_back(entry.second);
            }
        }
        return values;
    }

    HttpErrorCode HeaderPair::add_normalized_header_pair(std::string key, std::string value)
    {
        if (equals_ignore_case_ascii(key, "set-cookie")) {
            emplace_uncommon_entry_move(std::move(key), std::move(value));
            return kNoError;
        }
        if (m_mode == Mode::ServerSide) {
            const CommonHeaderIndex idx = match_common_header(key);
            if (idx != CommonHeaderIndex::NotCommon) {
                ensure_common_slot(static_cast<size_t>(idx)) = std::move(value);
                return kNoError;
            }
        }

        set_normalized_uncommon_header_pair(std::move(key), std::move(value));
        return kNoError;
    }

    void HeaderPair::set_normalized_uncommon_header_pair(std::string key, std::string value)
    {
        if (equals_ignore_case_ascii(key, "set-cookie")) {
            emplace_uncommon_entry_move(std::move(key), std::move(value));
            return;
        }
        if (Entry* existing = find_uncommon_mutable(key); existing != nullptr) {
            existing->second = std::move(value);
            return;
        }
        emplace_uncommon_entry_move(std::move(key), std::move(value));
    }

    void HeaderPair::merge_normalized_uncommon_header_pair(std::string key, std::string value)
    {
        if (equals_ignore_case_ascii(key, "set-cookie")) {
            emplace_uncommon_entry_move(std::move(key), std::move(value));
            return;
        }
        if (Entry* existing = find_uncommon_mutable(key); existing != nullptr) {
            const char* sep = (match_common_header(key) == CommonHeaderIndex::Cookie) ? "; " : ", ";
            existing->second.append(sep, 2);
            existing->second.append(value);
            return;
        }
        emplace_uncommon_entry_move(std::move(key), std::move(value));
    }

    size_t HeaderPair::estimated_serialized_size() const
    {
        size_t estimated_size = 0;

        if (m_commonHeaderMask != 0) {
            for (size_t i = 0; i < kCommonHeaderCount; ++i) {
                if (const std::string* val = find_common_const(i); val != nullptr) {
                    estimated_size += get_common_header_name(static_cast<CommonHeaderIndex>(i)).size();
                    estimated_size += val->size();
                    estimated_size += 4; // ": " + "\r\n"
                }
            }
        }

        for (size_t i = 0; i < m_inlineHeaderCount; ++i) {
            estimated_size += m_inlineHeaders[i].first.size() + m_inlineHeaders[i].second.size() + 4;
        }
        for (const auto& [k, v] : m_overflowHeaders) {
            estimated_size += k.size() + v.size() + 4;
        }
        return estimated_size;
    }

    void HeaderPair::append_to(std::string& out) const
    {
        if (m_commonHeaderMask != 0) {
            for (size_t i = 0; i < kCommonHeaderCount; ++i) {
                if (const std::string* val = find_common_const(i); val != nullptr) {
                    const std::string_view name = get_common_header_name(static_cast<CommonHeaderIndex>(i));
                    out.append(name.data(), name.size());
                    out.append(": ", 2);
                    out.append(*val);
                    out.append("\r\n", 2);
                }
            }
        }

        for (size_t i = 0; i < m_inlineHeaderCount; ++i) {
            out.append(m_inlineHeaders[i].first);
            out.append(": ", 2);
            out.append(m_inlineHeaders[i].second);
            out.append("\r\n", 2);
        }
        for (const auto& [k, v] : m_overflowHeaders) {
            out.append(k);
            out.append(": ", 2);
            out.append(v);
            out.append("\r\n", 2);
        }
    }

    std::string HeaderPair::to_string() const
    {
        if (m_inlineHeaderCount == 0 && m_overflowHeaders.empty() && m_commonHeaderMask == 0) {
            return "";
        }

        std::string result;
        result.reserve(estimated_serialized_size());
        append_to(result);
        return result;
    }

    void HeaderPair::clear()
    {
        if (m_commonHeaderMask != 0) {
            for (size_t i = 0; i < m_inlineCommonCount; ++i) {
                m_inlineCommonValues[i].clear();
            }
            m_inlineCommonCount = 0;
            if (!m_overflowCommonValues.empty()) {
                m_overflowCommonValues.clear();
            }
            m_commonSlots.fill(kNoCommonSlot);
            m_commonHeaderMask = 0;
        }
        for (size_t i = 0; i < m_inlineHeaderCount; ++i) {
            m_inlineHeaders[i].first.clear();
            m_inlineHeaders[i].second.clear();
        }
        m_inlineHeaderCount = 0;
        if (!m_overflowHeaders.empty()) {
            m_overflowHeaders.clear();
        }
    }

    void HeaderPair::set_common_header(CommonHeaderIndex idx, std::string value)
    {
        const size_t i = static_cast<size_t>(idx);
        if (i >= kCommonHeaderCount) {
            return;
        }

        if (std::string* existing = find_common_mutable(i); existing != nullptr) {
            const char* sep = (idx == CommonHeaderIndex::Cookie) ? "; " : ", ";
            existing->append(sep, 2);
            existing->append(value);
        } else {
            ensure_common_slot(i) = std::move(value);
        }
    }

    void HeaderPair::set_common_header_view(CommonHeaderIndex idx, std::string_view value)
    {
        const size_t i = static_cast<size_t>(idx);
        if (i >= kCommonHeaderCount) {
            return;
        }

        if (std::string* existing = find_common_mutable(i); existing != nullptr) {
            const char* sep = (idx == CommonHeaderIndex::Cookie) ? "; " : ", ";
            existing->append(sep, 2);
            existing->append(value.data(), value.size());
        } else {
            ensure_common_slot(i).assign(value.data(), value.size());
        }
    }

    std::string_view HeaderPair::get_common_header(CommonHeaderIndex idx) const
    {
        if (const std::string* val = find_common_const(static_cast<size_t>(idx)); val != nullptr) {
            return *val;
        }
        return {};
    }

    bool HeaderPair::has_common_header(CommonHeaderIndex idx) const
    {
        const size_t i = static_cast<size_t>(idx);
        return i < kCommonHeaderCount && (m_commonHeaderMask & (uint16_t{1} << i)) != 0;
    }

    void HeaderPair::for_each_header(std::function<void(std::string_view, std::string_view)> callback) const
    {
        if (m_mode == Mode::ServerSide && m_commonHeaderMask != 0) {
            for (size_t i = 0; i < kCommonHeaderCount; ++i) {
                if (const std::string* val = find_common_const(i); val != nullptr) {
                    callback(get_common_header_name(static_cast<CommonHeaderIndex>(i)), *val);
                }
            }
        }
        for (size_t i = 0; i < m_inlineHeaderCount; ++i) {
            callback(m_inlineHeaders[i].first, m_inlineHeaders[i].second);
        }
        for (const auto& [k, v] : m_overflowHeaders) {
            callback(k, v);
        }
    }

    HttpMethod& HttpRequestHeader::method()
    {
        return this->m_method;
    }

    std::string& HttpRequestHeader::uri()
    {
        return this->m_uri;
    }

    HttpVersion& HttpRequestHeader::version()
    {
        return this->m_version;
    }

    QueryParams& HttpRequestHeader::args()
    {
        return this->m_argList;
    }

    const QueryParams& HttpRequestHeader::args() const
    {
        return this->m_argList;
    }

    HttpErrorCode HttpRequestHeader::set_request_target(std::string_view target)
    {
        if (target.empty()) return kBadRequest;
        if (m_maxUriSize != 0 && target.size() > m_maxUriSize) return kUriTooLong;
        if (target.find('\0') != std::string_view::npos) return kUriEncodeError;
        m_uri.clear();
        m_rawTarget.clear();
        m_argList.clear();
        m_uriDecodeError = false;

        // 先按原始 '?' 拆分 path 与 query，避免编码后的 %3F/%26/%3D 破坏路径边界或注入查询参数。
        const size_t qpos = target.find('?');
        const std::string_view raw_path =
            (qpos == std::string_view::npos) ? target : target.substr(0, qpos);
        const std::string_view raw_query =
            (qpos == std::string_view::npos) ? std::string_view{} : target.substr(qpos + 1);

        if (raw_path.find('%') == std::string_view::npos) {
            m_uri.assign(raw_path.data(), raw_path.size());
        } else {
            auto decoded_path = convert_from_uri(raw_path, false);
            if (m_uriDecodeError) return kUriEncodeError;
            m_uri = std::move(decoded_path);
        }

        if (raw_query.empty()) {
            m_rawTarget.assign(target.data(), target.size());
            return kNoError;
        }

        size_t pos = 0;
        while (pos < raw_query.size()) {
            const size_t amp = raw_query.find('&', pos);
            const size_t seg_end = (amp == std::string_view::npos) ? raw_query.size() : amp;
            const std::string_view segment = raw_query.substr(pos, seg_end - pos);
            if (const size_t eq = segment.find('='); eq != std::string_view::npos) {
                const std::string_view raw_k = segment.substr(0, eq);
                const std::string_view raw_v = segment.substr(eq + 1);
                std::string decoded_k;
                std::string decoded_v;
                std::string_view final_k = raw_k;
                std::string_view final_v = raw_v;
                if (raw_k.find('%') != std::string_view::npos) {
                    decoded_k = convert_from_uri(raw_k, false);
                    if (m_uriDecodeError) return kUriEncodeError;
                    final_k = decoded_k;
                }
                if (raw_v.find('%') != std::string_view::npos) {
                    decoded_v = convert_from_uri(raw_v, false);
                    if (m_uriDecodeError) return kUriEncodeError;
                    final_v = decoded_v;
                }
                if (!this->m_argList.emplace(final_k, final_v)) {
                    return kBadRequest;
                }
            } else if (segment.find('%') != std::string_view::npos) {
                const std::string decoded_seg = convert_from_uri(segment, false);
                if (m_uriDecodeError) return kUriEncodeError;
                if (decoded_seg.empty() && !segment.empty()) return kUriEncodeError;
            }
            if (amp == std::string_view::npos) {
                break;
            }
            pos = amp + 1;
        }
        m_rawTarget.assign(target.data(), target.size());
        return kNoError;
    }

    HeaderPair& HttpRequestHeader::header_pairs()
    {
        return this->m_headerPairs;
    }

    const HeaderPair& HttpRequestHeader::header_pairs() const
    {
        return this->m_headerPairs;
    }

    HttpRequestHeader HttpRequestHeader::clone() const
    {
        HttpRequestHeader copy;
        copy.m_uri = m_uri;
        copy.m_rawTarget = m_rawTarget;
        copy.m_argList = m_argList.clone();
        copy.m_headerPairs = m_headerPairs.clone();
        copy.m_parseMethodStr = m_parseMethodStr;
        copy.m_parseUriStr = m_parseUriStr;
        copy.m_parseVersionStr = m_parseVersionStr;
        copy.m_parseHeaderKey = m_parseHeaderKey;
        copy.m_parseHeaderValue = m_parseHeaderValue;
        copy.m_parsedBytes = m_parsedBytes;
        copy.m_maxHeaderCount = m_maxHeaderCount;
        copy.m_maxHeaderLineSize = m_maxHeaderLineSize;
        copy.m_maxUriSize = m_maxUriSize;
        copy.m_headerCount = m_headerCount;
        copy.m_contentLengthValue = m_contentLengthValue;
        copy.m_method = m_method;
        copy.m_version = m_version;
        copy.m_parseState = m_parseState;
        copy.m_currentCommonHeaderIdx = m_currentCommonHeaderIdx;
        copy.m_uriDecodeError = m_uriDecodeError;
        copy.m_hasContentLength = m_hasContentLength;
        copy.m_hasHost = m_hasHost;
        return copy;
    }

    void HttpRequestHeader::set_parse_limits(size_t max_header_count,
                                           size_t max_header_line_size,
                                           size_t max_uri_size)
    {
        m_maxHeaderCount = max_header_count;
        m_maxHeaderLineSize = max_header_line_size;
        m_maxUriSize = max_uri_size;
    }

    HttpErrorCode HttpRequestHeader::commit_parsed_header_pair()
    {
        const size_t line_size = m_parseHeaderKey.size() + 2 + m_parseHeaderValue.size();
        if (m_maxHeaderLineSize != 0 && line_size > m_maxHeaderLineSize) {
            return kHeaderTooLarge;
        }

        ++m_headerCount;
        if (m_maxHeaderCount != 0 && m_headerCount > m_maxHeaderCount) {
            return kHeaderTooLarge;
        }

        if (m_parseHeaderKey == "content-length") {
            auto parsed_length = detail::parse_size_t_strict(m_parseHeaderValue);
            if (!parsed_length.has_value()) {
                return kBadRequest;
            }
            if (m_hasContentLength) {
                return kBadRequest;
            }
            m_hasContentLength = true;
            m_contentLengthValue = parsed_length.value();
        }

        const bool is_host_header =
            (m_headerPairs.mode() == HeaderPair::Mode::ServerSide)
                ? (m_currentCommonHeaderIdx == CommonHeaderIndex::Host)
                : equals_ignore_case_ascii(m_parseHeaderKey, "host");
        if (is_host_header) {
            if (m_hasHost) {
                return kBadRequest;
            }
            m_hasHost = true;
        }

        if (m_headerPairs.mode() == HeaderPair::Mode::ServerSide) {
            // Server 端：使用 fast path
            if (m_currentCommonHeaderIdx != CommonHeaderIndex::NotCommon) {
                m_headerPairs.set_common_header(
                    m_currentCommonHeaderIdx,
                    std::move(m_parseHeaderValue)
                );
            } else {
                // 罕见 header，key 已经是小写；重复字段按逗号合并，供请求层做严格协议校验。
                m_headerPairs.merge_normalized_uncommon_header_pair(
                    std::move(m_parseHeaderKey),
                    std::move(m_parseHeaderValue)
                );
            }
        } else {
            // Client 端：保留原始大小写但按 RFC 9110 §5.3 合并同名 wire 头（Set-Cookie 除外）
            const HttpErrorCode add_err =
                m_headerPairs.merge_wire_header_pair(m_parseHeaderKey, m_parseHeaderValue);
            if (add_err != kNoError) {
                return add_err;
            }
        }

        m_parseHeaderKey.clear();
        m_parseHeaderValue.clear();
        m_currentCommonHeaderIdx = CommonHeaderIndex::NotCommon;
        return kNoError;
    }

    HttpErrorCode HttpRequestHeader::parse_char(char c)
    {
        switch (m_parseState) {
        case RequestParseState::Method:
            if (c == ' ') {
                m_method = string_to_http_method(m_parseMethodStr);
                m_parseState = RequestParseState::MethodSP;
            } else if (c == '\r' || c == '\n') {
                return kBadRequest;
            } else {
                m_parseMethodStr += c;
            }
            break;

        case RequestParseState::MethodSP:
            if (c == ' ') {
                // skip extra spaces
            } else if (c == '\r' || c == '\n') {
                return kBadRequest;
            } else {
                m_parseUriStr += c;
                if (m_maxUriSize != 0 && m_parseUriStr.size() > m_maxUriSize) {
                    return kUriTooLong;
                }
                m_parseState = RequestParseState::Uri;
            }
            break;

        case RequestParseState::Uri:
            if (c == ' ') {
                if (const auto error = set_request_target(m_parseUriStr); error != kNoError) return error;
                m_parseState = RequestParseState::UriSP;
            } else if (c == '\r' || c == '\n') {
                return kBadRequest;
            } else {
                m_parseUriStr += c;
                if (m_maxUriSize != 0 && m_parseUriStr.size() > m_maxUriSize) {
                    return kUriTooLong;
                }
            }
            break;

        case RequestParseState::UriSP:
            if (c == ' ') {
                // skip extra spaces
            } else if (c == '\r' || c == '\n') {
                return kBadRequest;
            } else {
                m_parseVersionStr += c;
                m_parseState = RequestParseState::Version;
            }
            break;

        case RequestParseState::Version:
            if (c == '\r') {
                m_version = string_to_http_version(m_parseVersionStr);
                if (m_version == HttpVersion::HttpVersion_Unknown) {
                    return kVersionNotSupport;
                }
                // 只支持 HTTP/1.0 和 HTTP/1.1
                if (m_version != HttpVersion::HttpVersion_1_0 && m_version != HttpVersion::HttpVersion_1_1) {
                    return kVersionNotSupport;
                }
                m_parseState = RequestParseState::VersionCR;
            } else if (c == '\n') {
                return kBadRequest;
            } else {
                m_parseVersionStr += c;
            }
            break;

        case RequestParseState::VersionCR:
            if (c == '\n') {
                m_parseState = RequestParseState::VersionLF;
            } else {
                return kBadRequest;
            }
            break;

        case RequestParseState::VersionLF:
            if (c == '\r') {
                m_parseState = RequestParseState::HeaderEndCR;
            } else if (!is_http_tchar(c)) {
                return kBadRequest;
            } else {
                m_parseHeaderKey += normalize_header_key_char(c, m_headerPairs.mode());
                m_parseState = RequestParseState::HeaderKey;
            }
            break;

        case RequestParseState::HeaderKey:
            if (c == ':') {
                if (m_parseHeaderKey.empty() || m_parseHeaderKey.size() > 256) {
                    return kBadRequest;
                }
                // Server 端：尝试匹配常见 header
                if (m_headerPairs.mode() == HeaderPair::Mode::ServerSide) {
                    m_currentCommonHeaderIdx = match_common_header(m_parseHeaderKey);
                }
                m_parseState = RequestParseState::HeaderColon;
            } else if (!is_http_tchar(c)) {
                return kBadRequest;
            } else {
                if (m_parseHeaderKey.size() >= 256) {
                    return kBadRequest;
                }
                // Server 端：边解析边转小写
                if (m_headerPairs.mode() == HeaderPair::Mode::ServerSide) {
                    m_parseHeaderKey += to_lower_ascii_char(c);
                } else {
                    m_parseHeaderKey += normalize_header_key_char(c, m_headerPairs.mode());
                }
            }
            break;

        case RequestParseState::HeaderColon:
            if (c == ' ' || c == '\t') {
                m_parseState = RequestParseState::HeaderSpace;
            } else if (c == '\r') {
                if (auto err = commit_parsed_header_pair(); err != kNoError) {
                    return err;
                }
                m_parseState = RequestParseState::HeaderCR;
            } else if (detail::is_invalid_field_byte(c)) {
                return kBadRequest;
            } else {
                m_parseHeaderValue += c;
                m_parseState = RequestParseState::HeaderValue;
            }
            break;

        case RequestParseState::HeaderSpace:
            if (c == ' ' || c == '\t') {
                // skip extra OWS
            } else if (c == '\r') {
                if (auto err = commit_parsed_header_pair(); err != kNoError) {
                    return err;
                }
                m_parseState = RequestParseState::HeaderCR;
            } else if (detail::is_invalid_field_byte(c)) {
                return kBadRequest;
            } else {
                m_parseHeaderValue += c;
                m_parseState = RequestParseState::HeaderValue;
            }
            break;

        case RequestParseState::HeaderValue:
            if (c == '\r') {
                while (!m_parseHeaderValue.empty() &&
                       (m_parseHeaderValue.back() == ' ' || m_parseHeaderValue.back() == '\t')) {
                    m_parseHeaderValue.pop_back();
                }
                if (auto err = commit_parsed_header_pair(); err != kNoError) {
                    return err;
                }
                m_parseState = RequestParseState::HeaderCR;
            } else if (detail::is_invalid_field_byte(c)) {
                return kBadRequest;
            } else {
                m_parseHeaderValue += c;
            }
            break;

        case RequestParseState::HeaderCR:
            if (c == '\n') {
                m_parseState = RequestParseState::HeaderLF;
            } else {
                return kBadRequest;
            }
            break;

        case RequestParseState::HeaderLF:
            if (c == '\r') {
                m_parseState = RequestParseState::HeaderEndCR;
            } else if (!is_http_tchar(c)) {
                return kBadRequest;
            } else {
                m_parseHeaderKey += normalize_header_key_char(c, m_headerPairs.mode());
                m_parseState = RequestParseState::HeaderKey;
            }
            break;

        case RequestParseState::HeaderEndCR:
            if (c == '\n') {
                m_parseState = RequestParseState::Done;
                return kIncomplete; // 解析完成
            } else {
                return kBadRequest;
            }
            break;

        case RequestParseState::Done:
            return kIncomplete;
        }
        return kNoError;
    }

    std::pair<HttpErrorCode, ssize_t> HttpRequestHeader::from_string(std::string_view str)
    {
        if (m_parseState == RequestParseState::Done) {
            return {kNoError, 0};
        }
        ssize_t consumed = 0;
        for (char c : str) {
            HttpErrorCode err = parse_char(c);
            ++consumed;
            if (err == kIncomplete) {
                return {kNoError, consumed}; // 解析完成
            } else if (err != kNoError) {
                return {err, -1}; // 解析错误
            }
        }
        return {kNoError, 0}; // 数据不完整
    }

    std::pair<HttpErrorCode, ssize_t> HttpRequestHeader::from_io_vec(const std::vector<iovec>& iovecs)
    {
        if (m_parseState == RequestParseState::Done) {
            return {kNoError, 0};
        }

        auto append_header_key_chunk = [&](const char* begin, size_t len) {
            if (len == 0) {
                return;
            }
            reserve_if_unset(m_parseHeaderKey, 32);
            if (m_headerPairs.mode() == HeaderPair::Mode::ServerSide) {
                const size_t old_size = m_parseHeaderKey.size();
                m_parseHeaderKey.resize(old_size + len);
                for (size_t i = 0; i < len; ++i) {
                    m_parseHeaderKey[old_size + i] = to_lower_ascii_char(begin[i]);
                }
                return;
            }
            m_parseHeaderKey.append(begin, len);
        };

        // 调用方保证每次传入的buffer都是新数据（已consume过的）
        size_t total_consumed = 0;
        for (size_t iov_idx = 0; iov_idx < iovecs.size(); ++iov_idx) {
            const char* data = static_cast<const char*>(iovecs[iov_idx].iov_base);
            const size_t len = iovecs[iov_idx].iov_len;
            size_t i = 0;

            while (i < len) {
                switch (m_parseState) {
                case RequestParseState::Method: {
                    const size_t start = i;
                    while (i < len && data[i] != ' ' && data[i] != '\r' && data[i] != '\n') {
                        ++i;
                    }
                    if (i > start) {
                        reserve_if_unset(m_parseMethodStr, 16);
                        m_parseMethodStr.append(data + start, i - start);
                    }
                    if (i == len) {
                        break;
                    }

                    const char c = data[i++];
                    if (c != ' ') {
                        return {kBadRequest, -1};
                    }
                    m_method = string_to_http_method(m_parseMethodStr);
                    m_parseState = RequestParseState::MethodSP;
                    break;
                }

                case RequestParseState::MethodSP: {
                    while (i < len && data[i] == ' ') {
                        ++i;
                    }
                    if (i == len) {
                        break;
                    }

                    const char c = data[i++];
                    if (c == '\r' || c == '\n') {
                        return {kBadRequest, -1};
                    }
                    reserve_if_unset(m_parseUriStr, 64);
                    m_parseUriStr.push_back(c);
                    if (m_maxUriSize != 0 && m_parseUriStr.size() > m_maxUriSize) {
                        return {kUriTooLong, -1};
                    }
                    m_parseState = RequestParseState::Uri;
                    break;
                }

                case RequestParseState::Uri: {
                    const size_t start = i;
                    while (i < len && data[i] != ' ' && data[i] != '\r' && data[i] != '\n') {
                        ++i;
                    }
                    if (i > start) {
                        reserve_if_unset(m_parseUriStr, 64);
                        m_parseUriStr.append(data + start, i - start);
                        if (m_maxUriSize != 0 && m_parseUriStr.size() > m_maxUriSize) {
                            return {kUriTooLong, -1};
                        }
                    }
                    if (i == len) {
                        break;
                    }

                    const char c = data[i++];
                    if (c != ' ') {
                        return {kBadRequest, -1};
                    }

                    if (const auto error = set_request_target(m_parseUriStr); error != kNoError) return {error, -1};
                    m_parseState = RequestParseState::UriSP;
                    break;
                }

                case RequestParseState::UriSP: {
                    while (i < len && data[i] == ' ') {
                        ++i;
                    }
                    if (i == len) {
                        break;
                    }

                    const char c = data[i++];
                    if (c == '\r' || c == '\n') {
                        return {kBadRequest, -1};
                    }
                    reserve_if_unset(m_parseVersionStr, 16);
                    m_parseVersionStr.push_back(c);
                    m_parseState = RequestParseState::Version;
                    break;
                }

                case RequestParseState::Version: {
                    const size_t start = i;
                    while (i < len && data[i] != '\r' && data[i] != '\n') {
                        ++i;
                    }
                    if (i > start) {
                        reserve_if_unset(m_parseVersionStr, 16);
                        m_parseVersionStr.append(data + start, i - start);
                    }
                    if (i == len) {
                        break;
                    }

                    const char c = data[i++];
                    if (c == '\n') {
                        return {kBadRequest, -1};
                    }

                    m_version = string_to_http_version(m_parseVersionStr);
                    if (m_version == HttpVersion::HttpVersion_Unknown) {
                        return {kVersionNotSupport, -1};
                    }
                    if (m_version != HttpVersion::HttpVersion_1_0 &&
                        m_version != HttpVersion::HttpVersion_1_1) {
                        return {kVersionNotSupport, -1};
                    }
                    m_parseState = RequestParseState::VersionCR;
                    break;
                }

                case RequestParseState::VersionCR:
                    if (i == len) {
                        break;
                    }
                    if (data[i++] != '\n') {
                        return {kBadRequest, -1};
                    }
                    m_parseState = RequestParseState::VersionLF;
                    break;

                case RequestParseState::VersionLF:
                    if (i == len) {
                        break;
                    }
                    if (data[i] == '\r') {
                        ++i;
                        m_parseState = RequestParseState::HeaderEndCR;
                        break;
                    }
                    if (!is_http_tchar(data[i])) {
                        return {kBadRequest, -1};
                    }
                    reserve_if_unset(m_parseHeaderKey, 32);
                    m_parseHeaderKey.push_back(normalize_header_key_char(data[i], m_headerPairs.mode()));
                    ++i;
                    m_parseState = RequestParseState::HeaderKey;
                    break;

                case RequestParseState::HeaderKey: {
                    const size_t start = i;
                    while (i < len && is_http_tchar(data[i])) {
                        ++i;
                    }
                    if (m_parseHeaderKey.size() + (i - start) > 256) {
                        return {kBadRequest, -1};
                    }
                    append_header_key_chunk(data + start, i - start);
                    if (i == len) {
                        break;
                    }
                    if (data[i++] != ':' || m_parseHeaderKey.empty()) {
                        return {kBadRequest, -1};
                    }
                    // Server 端：尝试匹配常见 header
                    if (m_headerPairs.mode() == HeaderPair::Mode::ServerSide) {
                        m_currentCommonHeaderIdx = match_common_header(m_parseHeaderKey);
                    }
                    m_parseState = RequestParseState::HeaderColon;
                    break;
                }

                case RequestParseState::HeaderColon:
                    if (i == len) {
                        break;
                    }
                    if (data[i] == ' ' || data[i] == '\t') {
                        ++i;
                        m_parseState = RequestParseState::HeaderSpace;
                        break;
                    }
                    if (data[i] == '\r') {
                        ++i;
                        if (auto err = commit_parsed_header_pair(); err != kNoError) {
                            return {err, -1};
                        }
                        m_parseState = RequestParseState::HeaderCR;
                        break;
                    }
                    if (detail::is_invalid_field_byte(data[i])) {
                        return {kBadRequest, -1};
                    }
                    reserve_if_unset(m_parseHeaderValue, 64);
                    m_parseHeaderValue.push_back(data[i]);
                    ++i;
                    m_parseState = RequestParseState::HeaderValue;
                    break;

                case RequestParseState::HeaderSpace:
                    while (i < len && (data[i] == ' ' || data[i] == '\t')) {
                        ++i;
                    }
                    if (i == len) {
                        break;
                    }
                    if (data[i] == '\r') {
                        ++i;
                        if (auto err = commit_parsed_header_pair(); err != kNoError) {
                            return {err, -1};
                        }
                        m_parseState = RequestParseState::HeaderCR;
                        break;
                    }
                    if (detail::is_invalid_field_byte(data[i])) {
                        return {kBadRequest, -1};
                    }
                    reserve_if_unset(m_parseHeaderValue, 64);
                    m_parseHeaderValue.push_back(data[i]);
                    ++i;
                    m_parseState = RequestParseState::HeaderValue;
                    break;

                case RequestParseState::HeaderValue: {
                    const size_t start = i;
                    while (i < len && !detail::is_invalid_field_byte(data[i])) {
                        ++i;
                    }
                    if (i < len && data[i] != '\r') {
                        return {kBadRequest, -1};
                    }
                    if (i > start) {
                        reserve_if_unset(m_parseHeaderValue, 64);
                        m_parseHeaderValue.append(data + start, i - start);
                    }
                    if (i == len) {
                        break;
                    }
                    ++i; // consume '\r'
                    while (!m_parseHeaderValue.empty() &&
                           (m_parseHeaderValue.back() == ' ' || m_parseHeaderValue.back() == '\t')) {
                        m_parseHeaderValue.pop_back();
                    }
                    if (auto err = commit_parsed_header_pair(); err != kNoError) {
                        return {err, -1};
                    }
                    m_parseState = RequestParseState::HeaderCR;
                    break;
                }

                case RequestParseState::HeaderCR:
                    if (i == len) {
                        break;
                    }
                    if (data[i++] != '\n') {
                        return {kBadRequest, -1};
                    }
                    m_parseState = RequestParseState::HeaderLF;
                    break;

                case RequestParseState::HeaderLF:
                    if (i == len) {
                        break;
                    }
                    if (data[i] == '\r') {
                        ++i;
                        m_parseState = RequestParseState::HeaderEndCR;
                        break;
                    }
                    if (!is_http_tchar(data[i])) {
                        return {kBadRequest, -1};
                    }
                    reserve_if_unset(m_parseHeaderKey, 32);
                    m_parseHeaderKey.push_back(normalize_header_key_char(data[i], m_headerPairs.mode()));
                    ++i;
                    m_parseState = RequestParseState::HeaderKey;
                    break;

                case RequestParseState::HeaderEndCR:
                    if (i == len) {
                        break;
                    }
                    if (data[i++] != '\n') {
                        return {kBadRequest, -1};
                    }
                    m_parseState = RequestParseState::Done;
                    total_consumed += i;
                    m_parsedBytes += i;
                    return {kNoError, static_cast<ssize_t>(total_consumed)};

                case RequestParseState::Done:
                    total_consumed += i;
                    m_parsedBytes += i;
                    return {kNoError, static_cast<ssize_t>(total_consumed)};
                }
            }

            total_consumed += i;
            m_parsedBytes += i;
        }
        return {kIncomplete, static_cast<ssize_t>(total_consumed)};
    }

    void HttpRequestHeader::append_to(std::string& out) const
    {
        const std::string_view method_str = http_method_to_string_view(this->m_method);
        const std::string_view version_str = http_version_to_string_view(this->m_version);
        const size_t headers_size = m_headerPairs.estimated_serialized_size();

        size_t uri_estimate = m_uri.size();
        if (!m_argList.empty()) {
            uri_estimate += 1;
            for (const auto& [k, v] : m_argList) {
                uri_estimate += k.size() + v.size() + 2;
            }
        }

        const size_t estimated_size = method_str.size() + 1 + uri_estimate + 1 +
                                      version_str.size() + 2 + headers_size + 2;
        if (out.capacity() - out.size() < estimated_size) {
            out.reserve(out.size() + estimated_size);
        }

        out.append(method_str.data(), method_str.size());
        out.push_back(' ');
        if (!m_argList.empty())
        {
            append_encoded_path_with_args(out, m_uri);
            out.push_back('?');
            size_t idx = 0;
            for (const auto& [k, v] : m_argList)
            {
                if (idx++ > 0) {
                    out.push_back('&');
                }
                append_encoded_query_component(out, k);
                out.push_back('=');
                append_encoded_query_component(out, v);
            }
        }
        else
        {
            append_sanitized_client_target(out, m_uri);
        }
        out.push_back(' ');
        out.append(version_str.data(), version_str.size());
        out.append("\r\n", 2);
        m_headerPairs.append_to(out);
        out.append("\r\n", 2);
    }

    std::string HttpRequestHeader::to_string() const
    {
        std::string result;
        append_to(result);
        return result;
    }

    bool HttpRequestHeader::is_keep_alive() const
    {
        const auto* conn = m_headerPairs.get_value_ptr("connection");
        if (conn == nullptr || conn->empty()) {
            return m_version == HttpVersion::HttpVersion_1_1;
        }
        if (contains_comma_separated_header_value(*conn, "close")) {
            return false;
        }
        if (contains_comma_separated_header_value(*conn, "keep-alive")) {
            return true;
        }
        return m_version == HttpVersion::HttpVersion_1_1;
    }

    bool HttpRequestHeader::is_chunked() const
    {
        if (const auto* te = m_headerPairs.get_value_ptr("transfer-encoding"); te != nullptr) {
            return contains_comma_separated_header_value(*te, "chunked");
        }
        return false;
    }

    bool HttpRequestHeader::is_connection_close() const
    {
        if (const auto* conn = m_headerPairs.get_value_ptr("connection"); conn != nullptr) {
            return contains_comma_separated_header_value(*conn, "close");
        }
        return false;
    }

    void HttpRequestHeader::copy_from(const HttpRequestHeader& header)
    {
        this->m_method = header.m_method;
        this->m_uri = header.m_uri;
        this->m_rawTarget = header.m_rawTarget;
        this->m_version = header.m_version;
        this->m_argList = header.m_argList.clone();
        this->m_headerPairs = header.m_headerPairs.clone();
        this->m_hasHost = header.m_hasHost;
    }

    void HttpRequestHeader::reset()
    {
        m_version = HttpVersion::HttpVersion_Unknown;
        m_method = HttpMethod::UNKNOWN;
        if(!m_uri.empty()) m_uri.clear();
        if(!m_rawTarget.empty()) m_rawTarget.clear();
        if(!m_argList.empty()) m_argList.clear();
        m_headerPairs.clear();
        // 重置解析状态
        m_parseState = RequestParseState::Method;
        m_parseMethodStr.clear();
        m_parseUriStr.clear();
        m_parseVersionStr.clear();
        m_parseHeaderKey.clear();
        m_parseHeaderValue.clear();
        m_parsedBytes = 0;
        m_uriDecodeError = false;
        m_currentCommonHeaderIdx = CommonHeaderIndex::NotCommon;
        m_headerCount = 0;
        m_hasContentLength = false;
        m_contentLengthValue = 0;
        m_hasHost = false;
    }

    void HttpRequestHeader::parse_args(std::string_view uri)
    {
        const size_t qpos = uri.find('?');
        if (qpos == std::string_view::npos) {
            return;
        }

        const std::string_view path_part = uri.substr(0, qpos);
        this->m_uri.assign(path_part.data(), path_part.size());

        const std::string_view query = uri.substr(qpos + 1);
        size_t pos = 0;
        while (pos < query.size()) {
            const size_t amp = query.find('&', pos);
            const size_t seg_end = (amp == std::string_view::npos) ? query.size() : amp;
            const std::string_view segment = query.substr(pos, seg_end - pos);
            if (const size_t eq = segment.find('='); eq != std::string_view::npos) {
                (void)this->m_argList.emplace(segment.substr(0, eq), segment.substr(eq + 1));
            }
            if (amp == std::string_view::npos) {
                break;
            }
            pos = amp + 1;
        }
    }

    std::string HttpRequestHeader::convert_from_uri(std::string_view url, bool convert_plus_to_space)
    {
        std::string result;
        m_uriDecodeError = false;
        for (size_t i = 0; i < url.size(); i++)
        {
            if (url[i] == '\0') {
                m_uriDecodeError = true;
                return {};
            }
            if (url[i] == '%')
            {
                if (i + 1 >= url.size()) {
                    m_uriDecodeError = true;
                    return {};
                }

                if (url[i + 1] == 'u')
                {
                    auto val = 0;
                    if (!from_hex_to_i(url, i + 2, 4, val) || val == 0) {
                        m_uriDecodeError = true;
                        return {};
                    }
                    char buff[4];
                    size_t len = to_utf8(val, buff);
                    if (len == 0) {
                        m_uriDecodeError = true;
                        return {};
                    }
                    result.append(buff, len);
                    i += 5;
                }
                else
                {
                    auto val = 0;
                    if (!from_hex_to_i(url, i + 1, 2, val) || val == 0) {
                        m_uriDecodeError = true;
                        return {};
                    }
                    result += static_cast<char>(val);
                    i += 2;
                }
            }
            else if (convert_plus_to_space && url[i] == '+')
            {
                result += ' ';
            }
            else
            {
                result += url[i];
            }
        }

        return result;
    }

    std::string HttpRequestHeader::convert_to_uri(std::string&& url) const
    {
        std::string result;
        result.reserve(url.size());
        append_sanitized_client_target(result, url);
        return result;
    }

    bool HttpRequestHeader::is_hex(const char c, int& v)
    {
        if (0x20 <= c && isdigit(c))
        {
            v = c - '0';
            return true;
        }
        else if ('A' <= c && c <= 'F')
        {
            v = c - 'A' + 10;
            return true;
        }
        else if ('a' <= c && c <= 'f')
        {
            v = c - 'a' + 10;
            return true;
        }
        return false;
    }

    size_t HttpRequestHeader::to_utf8(const int code, char* buff)
    {
        if (code < 0x0080)
        {
            buff[0] = static_cast<char>(code & 0x7F);
            return 1;
        }
        else if (code < 0x0800)
        {
            buff[0] = static_cast<char>(0xC0 | ((code >> 6) & 0x1F));
            buff[1] = static_cast<char>(0x80 | (code & 0x3F));
            return 2;
        }
        else if (code < 0xD800)
        {
            buff[0] = static_cast<char>(0xE0 | ((code >> 12) & 0xF));
            buff[1] = static_cast<char>(0x80 | ((code >> 6) & 0x3F));
            buff[2] = static_cast<char>(0x80 | (code & 0x3F));
            return 3;
        }
        else if (code < 0xE000)
        {
            return 0;
        }
        else if (code < 0x10000)
        {
            buff[0] = static_cast<char>(0xE0 | ((code >> 12) & 0xF));
            buff[1] = static_cast<char>(0x80 | ((code >> 6) & 0x3F));
            buff[2] = static_cast<char>(0x80 | (code & 0x3F));
            return 3;
        }
        else if (code < 0x110000)
        {
            buff[0] = static_cast<char>(0xF0 | ((code >> 18) & 0x7));
            buff[1] = static_cast<char>(0x80 | ((code >> 12) & 0x3F));
            buff[2] = static_cast<char>(0x80 | ((code >> 6) & 0x3F));
            buff[3] = static_cast<char>(0x80 | (code & 0x3F));
            return 4;
        }
        return 0;
    }

    bool HttpRequestHeader::from_hex_to_i(const std::string_view& s, size_t i, size_t cnt, int& val)
    {
        if (i >= s.size() || cnt > s.size() - i)
        {
            return false;
        }

        val = 0;
        for (; cnt; i++, --cnt)
        {
            auto v = 0;
            if (is_hex(s[i], v))
            {
                val = val * 16 + v;
            }
            else
            {
                return false;
            }
        }
        return true;
    }

    HttpVersion& HttpResponseHeader::version()
    {
        return this->m_version;
    }

    HttpStatusCode& HttpResponseHeader::code()
    {
        return this->m_code;
    }

    HeaderPair& HttpResponseHeader::header_pairs()
    {
        return this->m_headerPairs;
    }

    HttpResponseHeader HttpResponseHeader::clone() const
    {
        HttpResponseHeader copy;
        copy.m_headerPairs = m_headerPairs.clone();
        copy.m_parseVersionStr = m_parseVersionStr;
        copy.m_parseCodeStr = m_parseCodeStr;
        copy.m_parseHeaderKey = m_parseHeaderKey;
        copy.m_parseHeaderValue = m_parseHeaderValue;
        copy.m_parsedBytes = m_parsedBytes;
        copy.m_code = m_code;
        copy.m_version = m_version;
        copy.m_parseState = m_parseState;
        copy.m_currentCommonHeaderIdx = m_currentCommonHeaderIdx;
        copy.m_hasContentLength = m_hasContentLength;
        copy.m_duplicateContentLength = m_duplicateContentLength;
        copy.m_forceClose = m_forceClose;
        return copy;
    }

    HttpErrorCode HttpResponseHeader::commit_parsed_header_pair()
    {
        const bool is_content_length =
            (m_headerPairs.mode() == HeaderPair::Mode::ServerSide)
                ? (m_currentCommonHeaderIdx == CommonHeaderIndex::ContentLength)
                : (m_parseHeaderKey.size() == 14 &&
                   equals_lower_literal_ascii(m_parseHeaderKey, "content-length"));
        if (is_content_length) {
            if (m_hasContentLength) {
                m_duplicateContentLength = true;
            } else {
                m_hasContentLength = true;
            }
        }
        if (m_headerPairs.mode() == HeaderPair::Mode::ServerSide) {
            // Server 端：使用 fast path
            if (m_currentCommonHeaderIdx != CommonHeaderIndex::NotCommon) {
                m_headerPairs.set_common_header(
                    m_currentCommonHeaderIdx,
                    std::move(m_parseHeaderValue)
                );
            } else {
                // 罕见 header，key 已经是小写；Set-Cookie 保留多条，其余标准头按逗号折叠
                m_headerPairs.merge_normalized_uncommon_header_pair(
                    std::move(m_parseHeaderKey),
                    std::move(m_parseHeaderValue)
                );
            }
        } else {
            // Client 端：保留原始大小写但按 RFC 9110 §5.3 合并同名 wire 头（Set-Cookie 除外）
            const HttpErrorCode merge_err =
                m_headerPairs.merge_wire_header_pair(m_parseHeaderKey, m_parseHeaderValue);
            if (merge_err != kNoError) {
                return merge_err;
            }
        }

        m_parseHeaderKey.clear();
        m_parseHeaderValue.clear();
        m_currentCommonHeaderIdx = CommonHeaderIndex::NotCommon;
        return kNoError;
    }

    bool HttpResponseHeader::is_keep_alive() const
    {
        if (m_forceClose) {
            return false;
        }
        const auto* conn = m_headerPairs.get_value_ptr("connection");
        if (conn == nullptr || conn->empty()) {
            return m_version == HttpVersion::HttpVersion_1_1;
        }
        if (contains_comma_separated_header_value(*conn, "close")) {
            return false;
        }
        if (contains_comma_separated_header_value(*conn, "keep-alive")) {
            return true;
        }
        return m_version == HttpVersion::HttpVersion_1_1;
    }

    bool HttpResponseHeader::is_chunked() const
    {
        if (const auto* te = m_headerPairs.get_value_ptr("transfer-encoding"); te != nullptr) {
            return contains_comma_separated_header_value(*te, "chunked");
        }
        return false;
    }

    bool HttpResponseHeader::is_connection_close() const
    {
        if (const auto* conn = m_headerPairs.get_value_ptr("connection"); conn != nullptr) {
            return contains_comma_separated_header_value(*conn, "close");
        }
        return false;
    }

    void HttpResponseHeader::append_to(std::string& out) const
    {
        const std::string_view version_str = http_version_to_string_view(m_version);
        char code_buf[16];
        const auto [code_end, ec] = std::to_chars(
            code_buf, code_buf + sizeof(code_buf), static_cast<int>(this->m_code));
        const std::string_view code_str = (ec == std::errc{})
            ? std::string_view(code_buf, static_cast<size_t>(code_end - code_buf))
            : std::string_view("500");
        const std::string_view status_str = http_status_code_to_string_view(m_code);
        const size_t headers_size = m_headerPairs.estimated_serialized_size();

        const size_t estimated_size = version_str.size() + 1 + code_str.size() + 1 +
                                      status_str.size() + 2 + headers_size + 2;
        if (out.capacity() - out.size() < estimated_size) {
            out.reserve(out.size() + estimated_size);
        }

        out.append(version_str.data(), version_str.size());
        out.push_back(' ');
        out.append(code_str.data(), code_str.size());
        out.push_back(' ');
        out.append(status_str.data(), status_str.size());
        out.append("\r\n", 2);
        m_headerPairs.append_to(out);
        out.append("\r\n", 2);
    }

    std::string HttpResponseHeader::to_string() const
    {
        std::string result;
        append_to(result);
        return result;
    }

    HttpErrorCode HttpResponseHeader::parse_char(char c)
    {
        switch (m_parseState) {
        case ResponseParseState::Version:
            if (c == ' ') {
                m_version = string_to_http_version(m_parseVersionStr);
                if (m_version != HttpVersion::HttpVersion_1_0 && m_version != HttpVersion::HttpVersion_1_1) {
                    return kVersionNotSupport;
                }
                m_parseState = ResponseParseState::VersionSP;
            } else if (c == '\r' || c == '\n') {
                return kBadRequest;
            } else {
                m_parseVersionStr += c;
            }
            break;

        case ResponseParseState::VersionSP:
            if (c == ' ') {
                // skip extra spaces
            } else if (c == '\r' || c == '\n') {
                return kBadRequest;
            } else {
                m_parseCodeStr += c;
                m_parseState = ResponseParseState::Code;
            }
            break;

        case ResponseParseState::Code:
            if (c == ' ') {
                if (!parse_http_status_code(m_parseCodeStr, m_code)) {
                    return kHttpCodeInvalid;
                }
                m_parseState = ResponseParseState::CodeSP;
            } else if (c == '\r') {
                // HTTP/1.1 200\r\n (no status text)
                if (!parse_http_status_code(m_parseCodeStr, m_code)) {
                    return kHttpCodeInvalid;
                }
                m_parseState = ResponseParseState::StatusCR;
            } else if (c == '\n') {
                return kBadRequest;
            } else {
                m_parseCodeStr += c;
            }
            break;

        case ResponseParseState::CodeSP:
            if (c == ' ') {
                // skip extra spaces
            } else if (c == '\r') {
                m_parseState = ResponseParseState::StatusCR;
            } else if (c == '\n') {
                return kBadRequest;
            } else {
                m_parseState = ResponseParseState::Status;
            }
            break;

        case ResponseParseState::Status:
            if (c == '\r') {
                m_parseState = ResponseParseState::StatusCR;
            } else if (c == '\n') {
                return kBadRequest;
            }
            // ignore status text
            break;

        case ResponseParseState::StatusCR:
            if (c == '\n') {
                m_parseState = ResponseParseState::StatusLF;
            } else {
                return kBadRequest;
            }
            break;

        case ResponseParseState::StatusLF:
            if (c == '\r') {
                m_parseState = ResponseParseState::HeaderEndCR;
            } else if (!is_http_tchar(c)) {
                return kBadRequest;
            } else {
                // Server 端：边解析边转小写
                if (m_headerPairs.mode() == HeaderPair::Mode::ServerSide) {
                    m_parseHeaderKey += to_lower_ascii_char(c);
                } else {
                    m_parseHeaderKey += normalize_header_key_char(c, m_headerPairs.mode());
                }
                m_parseState = ResponseParseState::HeaderKey;
            }
            break;

        case ResponseParseState::HeaderKey:
            if (c == ':') {
                if (m_parseHeaderKey.empty() || m_parseHeaderKey.size() > 256) {
                    return kBadRequest;
                }
                // Server 端：尝试匹配常见 header
                if (m_headerPairs.mode() == HeaderPair::Mode::ServerSide) {
                    m_currentCommonHeaderIdx = match_common_header(m_parseHeaderKey);
                }
                m_parseState = ResponseParseState::HeaderColon;
            } else if (!is_http_tchar(c)) {
                return kBadRequest;
            } else {
                if (m_parseHeaderKey.size() >= 256) {
                    return kBadRequest;
                }
                // Server 端：边解析边转小写
                if (m_headerPairs.mode() == HeaderPair::Mode::ServerSide) {
                    m_parseHeaderKey += to_lower_ascii_char(c);
                } else {
                    m_parseHeaderKey += normalize_header_key_char(c, m_headerPairs.mode());
                }
            }
            break;

        case ResponseParseState::HeaderColon:
            if (c == ' ' || c == '\t') {
                m_parseState = ResponseParseState::HeaderSpace;
            } else if (c == '\r') {
                if (const auto err = commit_parsed_header_pair(); err != kNoError) {
                    return err;
                }
                m_parseState = ResponseParseState::HeaderCR;
            } else if (detail::is_invalid_field_byte(c)) {
                return kBadRequest;
            } else {
                m_parseHeaderValue += c;
                m_parseState = ResponseParseState::HeaderValue;
            }
            break;

        case ResponseParseState::HeaderSpace:
            if (c == ' ' || c == '\t') {
                // skip extra OWS
            } else if (c == '\r') {
                if (const auto err = commit_parsed_header_pair(); err != kNoError) {
                    return err;
                }
                m_parseState = ResponseParseState::HeaderCR;
            } else if (detail::is_invalid_field_byte(c)) {
                return kBadRequest;
            } else {
                m_parseHeaderValue += c;
                m_parseState = ResponseParseState::HeaderValue;
            }
            break;

        case ResponseParseState::HeaderValue:
            if (c == '\r') {
                while (!m_parseHeaderValue.empty() &&
                       (m_parseHeaderValue.back() == ' ' || m_parseHeaderValue.back() == '\t')) {
                    m_parseHeaderValue.pop_back();
                }
                if (const auto err = commit_parsed_header_pair(); err != kNoError) {
                    return err;
                }
                m_parseState = ResponseParseState::HeaderCR;
            } else if (detail::is_invalid_field_byte(c)) {
                return kBadRequest;
            } else {
                m_parseHeaderValue += c;
            }
            break;

        case ResponseParseState::HeaderCR:
            if (c == '\n') {
                m_parseState = ResponseParseState::HeaderLF;
            } else {
                return kBadRequest;
            }
            break;

        case ResponseParseState::HeaderLF:
            if (c == '\r') {
                m_parseState = ResponseParseState::HeaderEndCR;
            } else if (!is_http_tchar(c)) {
                return kBadRequest;
            } else {
                // Server 端：边解析边转小写
                if (m_headerPairs.mode() == HeaderPair::Mode::ServerSide) {
                    m_parseHeaderKey += to_lower_ascii_char(c);
                } else {
                    m_parseHeaderKey += normalize_header_key_char(c, m_headerPairs.mode());
                }
                m_parseState = ResponseParseState::HeaderKey;
            }
            break;

        case ResponseParseState::HeaderEndCR:
            if (c == '\n') {
                m_parseState = ResponseParseState::Done;
                return kIncomplete; // 解析完成
            } else {
                return kBadRequest;
            }
            break;

        case ResponseParseState::Done:
            return kIncomplete;
        }
        return kNoError;
    }

    std::pair<HttpErrorCode, ssize_t> HttpResponseHeader::from_string(std::string_view str)
    {
        if (m_parseState == ResponseParseState::Done) {
            return {kNoError, 0};
        }
        ssize_t consumed = 0;
        for (char c : str) {
            HttpErrorCode err = parse_char(c);
            ++consumed;
            if (err == kIncomplete) {
                return {kNoError, consumed}; // 解析完成
            } else if (err != kNoError) {
                return {err, -1}; // 解析错误
            }
        }
        return {kNoError, 0}; // 数据不完整
    }

    std::pair<HttpErrorCode, ssize_t> HttpResponseHeader::from_io_vec(const std::vector<iovec>& iovecs)
    {
        if (m_parseState == ResponseParseState::Done) {
            return {kNoError, 0};
        }

        auto append_header_key_chunk = [&](const char* begin, size_t len) {
            if (len == 0) {
                return;
            }
            reserve_if_unset(m_parseHeaderKey, 32);
            if (m_headerPairs.mode() == HeaderPair::Mode::ServerSide) {
                const size_t old_size = m_parseHeaderKey.size();
                m_parseHeaderKey.resize(old_size + len);
                for (size_t i = 0; i < len; ++i) {
                    m_parseHeaderKey[old_size + i] = to_lower_ascii_char(begin[i]);
                }
                return;
            }
            m_parseHeaderKey.append(begin, len);
        };

        auto parse_status_code = [&]() -> bool {
            return parse_http_status_code(m_parseCodeStr, m_code);
        };

        // 调用方保证每次传入的buffer都是新数据（已consume过的）
        size_t total_consumed = 0;
        for (size_t iov_idx = 0; iov_idx < iovecs.size(); ++iov_idx) {
            const char* data = static_cast<const char*>(iovecs[iov_idx].iov_base);
            const size_t len = iovecs[iov_idx].iov_len;
            size_t i = 0;

            while (i < len) {
                switch (m_parseState) {
                case ResponseParseState::Version: {
                    const size_t start = i;
                    while (i < len && data[i] != ' ' && data[i] != '\r' && data[i] != '\n') {
                        ++i;
                    }
                    if (i > start) {
                        reserve_if_unset(m_parseVersionStr, 16);
                        m_parseVersionStr.append(data + start, i - start);
                    }
                    if (i == len) {
                        break;
                    }

                    const char c = data[i++];
                    if (c != ' ') {
                        return {kBadRequest, -1};
                    }
                    m_version = string_to_http_version(m_parseVersionStr);
                    if (m_version != HttpVersion::HttpVersion_1_0 && m_version != HttpVersion::HttpVersion_1_1) {
                        return {kVersionNotSupport, -1};
                    }
                    m_parseState = ResponseParseState::VersionSP;
                    break;
                }

                case ResponseParseState::VersionSP: {
                    while (i < len && data[i] == ' ') {
                        ++i;
                    }
                    if (i == len) {
                        break;
                    }

                    const char c = data[i++];
                    if (c == '\r' || c == '\n') {
                        return {kBadRequest, -1};
                    }
                    reserve_if_unset(m_parseCodeStr, 4);
                    m_parseCodeStr.push_back(c);
                    m_parseState = ResponseParseState::Code;
                    break;
                }

                case ResponseParseState::Code: {
                    const size_t start = i;
                    while (i < len && data[i] != ' ' && data[i] != '\r' && data[i] != '\n') {
                        ++i;
                    }
                    if (i > start) {
                        reserve_if_unset(m_parseCodeStr, 4);
                        m_parseCodeStr.append(data + start, i - start);
                    }
                    if (i == len) {
                        break;
                    }

                    const char c = data[i++];
                    if (c == '\n') {
                        return {kBadRequest, -1};
                    }
                    if (!parse_status_code()) {
                        return {kHttpCodeInvalid, -1};
                    }
                    m_parseState = (c == '\r') ? ResponseParseState::StatusCR
                                               : ResponseParseState::CodeSP;
                    break;
                }

                case ResponseParseState::CodeSP:
                    while (i < len && data[i] == ' ') {
                        ++i;
                    }
                    if (i == len) {
                        break;
                    }
                    if (data[i] == '\r') {
                        ++i;
                        m_parseState = ResponseParseState::StatusCR;
                        break;
                    }
                    if (data[i] == '\n') {
                        return {kBadRequest, -1};
                    }
                    ++i; // consume first status-text char (ignored)
                    m_parseState = ResponseParseState::Status;
                    break;

                case ResponseParseState::Status:
                    while (i < len && data[i] != '\r' && data[i] != '\n') {
                        ++i;
                    }
                    if (i == len) {
                        break;
                    }
                    if (data[i++] == '\n') {
                        return {kBadRequest, -1};
                    }
                    m_parseState = ResponseParseState::StatusCR;
                    break;

                case ResponseParseState::StatusCR:
                    if (i == len) {
                        break;
                    }
                    if (data[i++] != '\n') {
                        return {kBadRequest, -1};
                    }
                    m_parseState = ResponseParseState::StatusLF;
                    break;

                case ResponseParseState::StatusLF:
                    if (i == len) {
                        break;
                    }
                    if (data[i] == '\r') {
                        ++i;
                        m_parseState = ResponseParseState::HeaderEndCR;
                        break;
                    }
                    if (!is_http_tchar(data[i])) {
                        return {kBadRequest, -1};
                    }
                    reserve_if_unset(m_parseHeaderKey, 32);
                    // Server 端：边解析边转小写
                    if (m_headerPairs.mode() == HeaderPair::Mode::ServerSide) {
                        m_parseHeaderKey.push_back(to_lower_ascii_char(data[i]));
                    } else {
                        m_parseHeaderKey.push_back(normalize_header_key_char(data[i], m_headerPairs.mode()));
                    }
                    ++i;
                    m_parseState = ResponseParseState::HeaderKey;
                    break;

                case ResponseParseState::HeaderKey: {
                    const size_t start = i;
                    while (i < len && is_http_tchar(data[i])) {
                        ++i;
                    }
                    if (m_parseHeaderKey.size() + (i - start) > 256) {
                        return {kBadRequest, -1};
                    }
                    append_header_key_chunk(data + start, i - start);
                    if (i == len) {
                        break;
                    }
                    if (data[i++] != ':' || m_parseHeaderKey.empty()) {
                        return {kBadRequest, -1};
                    }
                    // Server 端：尝试匹配常见 header
                    if (m_headerPairs.mode() == HeaderPair::Mode::ServerSide) {
                        m_currentCommonHeaderIdx = match_common_header(m_parseHeaderKey);
                    }
                    m_parseState = ResponseParseState::HeaderColon;
                    break;
                }

                case ResponseParseState::HeaderColon:
                    if (i == len) {
                        break;
                    }
                    if (data[i] == ' ' || data[i] == '\t') {
                        ++i;
                        m_parseState = ResponseParseState::HeaderSpace;
                        break;
                    }
                    if (data[i] == '\r') {
                        ++i;
                        if (const auto err = commit_parsed_header_pair(); err != kNoError) {
                            return {err, -1};
                        }
                        m_parseState = ResponseParseState::HeaderCR;
                        break;
                    }
                    if (detail::is_invalid_field_byte(data[i])) {
                        return {kBadRequest, -1};
                    }
                    reserve_if_unset(m_parseHeaderValue, 64);
                    m_parseHeaderValue.push_back(data[i]);
                    ++i;
                    m_parseState = ResponseParseState::HeaderValue;
                    break;

                case ResponseParseState::HeaderSpace:
                    while (i < len && (data[i] == ' ' || data[i] == '\t')) {
                        ++i;
                    }
                    if (i == len) {
                        break;
                    }
                    if (data[i] == '\r') {
                        ++i;
                        if (const auto err = commit_parsed_header_pair(); err != kNoError) {
                            return {err, -1};
                        }
                        m_parseState = ResponseParseState::HeaderCR;
                        break;
                    }
                    if (detail::is_invalid_field_byte(data[i])) {
                        return {kBadRequest, -1};
                    }
                    reserve_if_unset(m_parseHeaderValue, 64);
                    m_parseHeaderValue.push_back(data[i]);
                    ++i;
                    m_parseState = ResponseParseState::HeaderValue;
                    break;

                case ResponseParseState::HeaderValue: {
                    const size_t start = i;
                    while (i < len && !detail::is_invalid_field_byte(data[i])) {
                        ++i;
                    }
                    if (i < len && data[i] != '\r') {
                        return {kBadRequest, -1};
                    }
                    if (i > start) {
                        reserve_if_unset(m_parseHeaderValue, 64);
                        m_parseHeaderValue.append(data + start, i - start);
                    }
                    if (i == len) {
                        break;
                    }
                    ++i; // consume '\r'
                    while (!m_parseHeaderValue.empty() &&
                           (m_parseHeaderValue.back() == ' ' || m_parseHeaderValue.back() == '\t')) {
                        m_parseHeaderValue.pop_back();
                    }
                    if (const auto err = commit_parsed_header_pair(); err != kNoError) {
                        return {err, -1};
                    }
                    m_parseState = ResponseParseState::HeaderCR;
                    break;
                }

                case ResponseParseState::HeaderCR:
                    if (i == len) {
                        break;
                    }
                    if (data[i++] != '\n') {
                        return {kBadRequest, -1};
                    }
                    m_parseState = ResponseParseState::HeaderLF;
                    break;

                case ResponseParseState::HeaderLF:
                    if (i == len) {
                        break;
                    }
                    if (data[i] == '\r') {
                        ++i;
                        m_parseState = ResponseParseState::HeaderEndCR;
                        break;
                    }
                    if (!is_http_tchar(data[i])) {
                        return {kBadRequest, -1};
                    }
                    reserve_if_unset(m_parseHeaderKey, 32);
                    // Server 端：边解析边转小写
                    if (m_headerPairs.mode() == HeaderPair::Mode::ServerSide) {
                        m_parseHeaderKey.push_back(to_lower_ascii_char(data[i]));
                    } else {
                        m_parseHeaderKey.push_back(normalize_header_key_char(data[i], m_headerPairs.mode()));
                    }
                    ++i;
                    m_parseState = ResponseParseState::HeaderKey;
                    break;

                case ResponseParseState::HeaderEndCR:
                    if (i == len) {
                        break;
                    }
                    if (data[i++] != '\n') {
                        return {kBadRequest, -1};
                    }
                    m_parseState = ResponseParseState::Done;
                    total_consumed += i;
                    m_parsedBytes += i;
                    return {kNoError, static_cast<ssize_t>(total_consumed)};

                case ResponseParseState::Done:
                    total_consumed += i;
                    m_parsedBytes += i;
                    return {kNoError, static_cast<ssize_t>(total_consumed)};
                }
            }

            total_consumed += i;
            m_parsedBytes += i;
        }
        return {kIncomplete, static_cast<ssize_t>(total_consumed)};
    }

    void HttpResponseHeader::reset()
    {
        m_code = static_cast<HttpStatusCode>(0);
        m_version = HttpVersion::HttpVersion_Unknown;
        m_headerPairs.clear();
        // 重置解析状态
        m_parseState = ResponseParseState::Version;
        m_parseVersionStr.clear();
        m_parseCodeStr.clear();
        m_parseHeaderKey.clear();
        m_parseHeaderValue.clear();
        m_parsedBytes = 0;
        m_currentCommonHeaderIdx = CommonHeaderIndex::NotCommon;
        m_hasContentLength = false;
        m_duplicateContentLength = false;
        m_forceClose = false;
    }

    void HttpResponseHeader::copy_from(const HttpResponseHeader &header)
    {
        this->m_code = header.m_code;
        this->m_version = header.m_version;
        this->m_headerPairs = header.m_headerPairs.clone();
        this->m_forceClose = header.m_forceClose;
    }
}
