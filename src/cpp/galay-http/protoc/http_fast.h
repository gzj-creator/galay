/**
 * @file http_fast.h
 * @brief HTTP/1.1 零拷贝请求视图、连续缓冲区高速解析器与直写响应序列化器
 * @author galay-http
 * @version 1.0.0
 *
 * @details
 * 为同步快速路由 (`HttpFastHandler`) 和 route-mode 连接热循环提供零堆分配、
 * 零 `std::string` 拷贝的 HTTP/1.1 解析与响应直写能力：
 * - `HttpRequestView`: 直接切片连接读缓冲，所有 path/query/header/body 为 `std::string_view`
 * - `parse_http1_request_fast`: 基于 memchr/定长字匹配的连续缓冲区单遍解析器
 * - `HttpResponseWriter`: 将 HTTP/1.1 响应直接序列化到连接写缓冲（支持 pipelining 批量写）
 */

#ifndef GALAY_HTTP_FAST_H
#define GALAY_HTTP_FAST_H

#include "http_base.h"
#include "http_error.h"
#include "http_header.h"
#include "http_response.h"
#include "route_params.h"
#include "../server/http_policy.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace galay::http
{

namespace fast_detail
{

inline char to_lower_ascii(char ch) noexcept
{
    return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch + ('a' - 'A')) : ch;
}

inline bool equals_ignore_case_ascii(std::string_view lhs, std::string_view rhs) noexcept
{
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (size_t i = 0; i < lhs.size(); ++i) {
        if (to_lower_ascii(lhs[i]) != to_lower_ascii(rhs[i])) {
            return false;
        }
    }
    return true;
}

inline bool equals_lower_literal(std::string_view raw, std::string_view lower_literal) noexcept
{
    if (raw.size() != lower_literal.size()) {
        return false;
    }
    for (size_t i = 0; i < raw.size(); ++i) {
        if (to_lower_ascii(raw[i]) != lower_literal[i]) {
            return false;
        }
    }
    return true;
}

inline CommonHeaderIndex match_common_header_icase(std::string_view raw_key) noexcept
{
    const size_t len = raw_key.size();
    if (len < 4 || len > 17) {
        return CommonHeaderIndex::NotCommon;
    }
    switch (to_lower_ascii(raw_key[0])) {
    case 'h':
        if (len == 4 && equals_lower_literal(raw_key, "host")) {
            return CommonHeaderIndex::Host;
        }
        break;
    case 'c':
        if (len == 14 && equals_lower_literal(raw_key, "content-length")) {
            return CommonHeaderIndex::ContentLength;
        }
        if (len == 12 && equals_lower_literal(raw_key, "content-type")) {
            return CommonHeaderIndex::ContentType;
        }
        if (len == 10 && equals_lower_literal(raw_key, "connection")) {
            return CommonHeaderIndex::Connection;
        }
        if (len == 13 && equals_lower_literal(raw_key, "cache-control")) {
            return CommonHeaderIndex::CacheControl;
        }
        if (len == 6 && equals_lower_literal(raw_key, "cookie")) {
            return CommonHeaderIndex::Cookie;
        }
        break;
    case 'u':
        if (len == 10 && equals_lower_literal(raw_key, "user-agent")) {
            return CommonHeaderIndex::UserAgent;
        }
        break;
    case 'a':
        if (len == 6 && equals_lower_literal(raw_key, "accept")) {
            return CommonHeaderIndex::Accept;
        }
        if (len == 15) {
            if (equals_lower_literal(raw_key, "accept-encoding")) {
                return CommonHeaderIndex::AcceptEncoding;
            }
            if (equals_lower_literal(raw_key, "accept-language")) {
                return CommonHeaderIndex::AcceptLanguage;
            }
        }
        if (len == 13 && equals_lower_literal(raw_key, "authorization")) {
            return CommonHeaderIndex::Authorization;
        }
        break;
    case 'i':
        if (len == 17 && equals_lower_literal(raw_key, "if-modified-since")) {
            return CommonHeaderIndex::IfModifiedSince;
        }
        if (len == 13 && equals_lower_literal(raw_key, "if-none-match")) {
            return CommonHeaderIndex::IfNoneMatch;
        }
        break;
    case 'r':
        if (len == 7 && equals_lower_literal(raw_key, "referer")) {
            return CommonHeaderIndex::Referer;
        }
        if (len == 5 && equals_lower_literal(raw_key, "range")) {
            return CommonHeaderIndex::Range;
        }
        break;
    default:
        break;
    }
    return CommonHeaderIndex::NotCommon;
}

inline bool is_ascii_space(char ch) noexcept
{
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\v' || ch == '\f';
}

inline std::string_view trim_ascii(std::string_view value) noexcept
{
    size_t begin = 0;
    size_t end = value.size();
    while (begin < end && is_ascii_space(value[begin])) {
        ++begin;
    }
    while (end > begin && is_ascii_space(value[end - 1])) {
        --end;
    }
    return value.substr(begin, end - begin);
}

inline bool contains_token_icase(std::string_view value, std::string_view token) noexcept
{
    size_t start = 0;
    while (start < value.size()) {
        const size_t comma = value.find(',', start);
        const size_t end = (comma == std::string_view::npos) ? value.size() : comma;
        const std::string_view part = trim_ascii(value.substr(start, end - start));
        if (equals_lower_literal(part, token)) {
            return true;
        }
        if (comma == std::string_view::npos) {
            break;
        }
        start = comma + 1;
    }
    return false;
}

inline std::optional<size_t> parse_decimal_size_strict(std::string_view value) noexcept
{
    const std::string_view trimmed = trim_ascii(value);
    if (trimmed.empty()) {
        return std::nullopt;
    }
    size_t parsed = 0;
    const char* first = trimmed.data();
    const char* last = first + trimmed.size();
    const auto [ptr, ec] = std::from_chars(first, last, parsed);
    if (ec != std::errc{} || ptr != last) {
        return std::nullopt;
    }
    return parsed;
}

inline bool hex_digit_value(char ch, int& out) noexcept
{
    if (ch >= '0' && ch <= '9') {
        out = ch - '0';
        return true;
    }
    if (ch >= 'A' && ch <= 'F') {
        out = ch - 'A' + 10;
        return true;
    }
    if (ch >= 'a' && ch <= 'f') {
        out = ch - 'a' + 10;
        return true;
    }
    return false;
}

inline bool decode_hex_chars(std::string_view s, size_t offset, size_t count, int& out) noexcept
{
    if (offset >= s.size() || count > s.size() - offset) {
        return false;
    }
    int acc = 0;
    for (size_t i = 0; i < count; ++i) {
        int digit = 0;
        if (!hex_digit_value(s[offset + i], digit)) {
            return false;
        }
        acc = (acc << 4) | digit;
    }
    out = acc;
    return true;
}

inline size_t encode_utf8(int code, char* out) noexcept
{
    if (code < 0) {
        return 0;
    }
    if (code < 0x80) {
        out[0] = static_cast<char>(code);
        return 1;
    }
    if (code < 0x800) {
        out[0] = static_cast<char>(0xC0 | ((code >> 6) & 0x1F));
        out[1] = static_cast<char>(0x80 | (code & 0x3F));
        return 2;
    }
    if (code < 0xD800) {
        out[0] = static_cast<char>(0xE0 | ((code >> 12) & 0x0F));
        out[1] = static_cast<char>(0x80 | ((code >> 6) & 0x3F));
        out[2] = static_cast<char>(0x80 | (code & 0x3F));
        return 3;
    }
    if (code < 0xE000) {
        return 0;
    }
    if (code < 0x10000) {
        out[0] = static_cast<char>(0xE0 | ((code >> 12) & 0x0F));
        out[1] = static_cast<char>(0x80 | ((code >> 6) & 0x3F));
        out[2] = static_cast<char>(0x80 | (code & 0x3F));
        return 3;
    }
    if (code < 0x110000) {
        out[0] = static_cast<char>(0xF0 | ((code >> 18) & 0x07));
        out[1] = static_cast<char>(0x80 | ((code >> 12) & 0x3F));
        out[2] = static_cast<char>(0x80 | ((code >> 6) & 0x3F));
        out[3] = static_cast<char>(0x80 | (code & 0x3F));
        return 4;
    }
    return 0;
}

inline constexpr bool is_http_tchar(unsigned char c) noexcept
{
    if ((c >= '0' && c <= '9') ||
        (c >= 'A' && c <= 'Z') ||
        (c >= 'a' && c <= 'z')) {
        return true;
    }
    switch (c) {
        case '!': case '#': case '$': case '%': case '&': case '\'':
        case '*': case '+': case '-': case '.': case '^': case '_':
        case '`': case '|': case '~':
            return true;
        default:
            return false;
    }
}

inline bool is_valid_http_header_name(std::string_view name) noexcept
{
    if (name.empty() || name.size() > 256) {
        return false;
    }
    for (const char ch : name) {
        if (!is_http_tchar(static_cast<unsigned char>(ch))) {
            return false;
        }
    }
    return true;
}

inline bool validate_percent_uri(std::string_view input) noexcept
{
    for (size_t i = 0; i < input.size(); ++i) {
        if (input[i] != '%') {
            continue;
        }
        if (i + 1 >= input.size()) {
            return false;
        }
        if (input[i + 1] == 'u') {
            int code = 0;
            if (!decode_hex_chars(input, i + 2, 4, code)) {
                return false;
            }
            char utf8[4];
            if (encode_utf8(code, utf8) == 0) {
                return false;
            }
            i += 5;
        } else {
            int byte_val = 0;
            if (!decode_hex_chars(input, i + 1, 2, byte_val)) {
                return false;
            }
            i += 2;
        }
    }
    return true;
}

inline bool append_decoded_percent_uri(std::string_view input, std::string& out)
{
    for (size_t i = 0; i < input.size(); ++i) {
        if (input[i] != '%') {
            out.push_back(input[i]);
            continue;
        }
        if (i + 1 >= input.size()) {
            return false;
        }
        if (input[i + 1] == 'u') {
            int code = 0;
            if (!decode_hex_chars(input, i + 2, 4, code)) {
                return false;
            }
            char utf8[4];
            const size_t n = encode_utf8(code, utf8);
            if (n == 0) {
                return false;
            }
            out.append(utf8, n);
            i += 5;
        } else {
            int byte_val = 0;
            if (!decode_hex_chars(input, i + 1, 2, byte_val)) {
                return false;
            }
            out.push_back(static_cast<char>(byte_val));
            i += 2;
        }
    }
    return true;
}

inline bool decode_percent_uri(std::string_view input, std::string& out)
{
    out.clear();
    out.reserve(input.size());
    return append_decoded_percent_uri(input, out);
}

inline void append_uint_decimal(std::string& out, size_t value)
{
    char buf[32];
    const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value);
    if (ec == std::errc{}) {
        out.append(buf, static_cast<size_t>(ptr - buf));
    }
}

inline HttpErrorCode decode_chunked_body_contiguous(const char* data,
                                                    size_t len,
                                                    size_t max_body_size,
                                                    std::string& body_out,
                                                    size_t& consumed_out)
{
    body_out.clear();
    size_t pos = 0;
    while (true) {
        const void* cr_void = std::memchr(data + pos, '\r', len - pos);
        if (cr_void == nullptr) {
            return kIncomplete;
        }
        const size_t cr_pos = static_cast<size_t>(static_cast<const char*>(cr_void) - data);
        if (cr_pos + 1 >= len) {
            return kIncomplete;
        }
        if (data[cr_pos + 1] != '\n') {
            return kInvalidChunkFormat;
        }

        std::string_view size_line(data + pos, cr_pos - pos);
        if (const size_t semi = size_line.find(';'); semi != std::string_view::npos) {
            size_line = size_line.substr(0, semi);
        }
        size_line = trim_ascii(size_line);
        if (size_line.empty()) {
            return kInvalidChunkLength;
        }
        size_t chunk_size = 0;
        const auto [ptr, ec] = std::from_chars(size_line.data(),
                                               size_line.data() + size_line.size(),
                                               chunk_size,
                                               16);
        if (ec != std::errc{} || ptr != size_line.data() + size_line.size()) {
            return kInvalidChunkLength;
        }

        pos = cr_pos + 2;
        if (chunk_size == 0) {
            // Skip optional trailers until empty CRLF line
            while (true) {
                if (pos + 2 > len) {
                    return kIncomplete;
                }
                if (data[pos] == '\r' && data[pos + 1] == '\n') {
                    consumed_out = pos + 2;
                    return kNoError;
                }
                const void* tcr_void = std::memchr(data + pos, '\r', len - pos);
                if (tcr_void == nullptr) {
                    return kIncomplete;
                }
                const size_t tcr = static_cast<size_t>(static_cast<const char*>(tcr_void) - data);
                if (tcr + 1 >= len) {
                    return kIncomplete;
                }
                if (data[tcr + 1] != '\n') {
                    return kInvalidChunkFormat;
                }
                pos = tcr + 2;
            }
        }

        if (max_body_size != 0 &&
            (chunk_size > max_body_size || body_out.size() > max_body_size - chunk_size)) {
            return kRequestEntityTooLarge;
        }
        if (chunk_size > len - pos || len - pos - chunk_size < 2) {
            return kIncomplete;
        }
        if (data[pos + chunk_size] != '\r' || data[pos + chunk_size + 1] != '\n') {
            return kInvalidChunkFormat;
        }
        if (body_out.size() > std::numeric_limits<size_t>::max() - chunk_size ||
            chunk_size > body_out.max_size() - body_out.size()) {
            return kRequestEntityTooLarge;
        }
        body_out.append(data + pos, chunk_size);
        pos += chunk_size + 2;
    }
}

} // namespace fast_detail

/**
 * @brief 零拷贝查询参数视图（延迟单遍解析，前 16 项栈上内联，零堆分配）
 */
class QueryView
{
public:
    using Entry = std::pair<std::string_view, std::string_view>;
    static constexpr size_t kInlineCapacity = 16;

    class ConstIterator
    {
    public:
        ConstIterator(const QueryView* owner, size_t index) noexcept
            : m_owner(owner), m_index(index) {}

        const Entry& operator*() const noexcept { return m_owner->at_index(m_index); }
        const Entry* operator->() const noexcept { return &m_owner->at_index(m_index); }
        ConstIterator& operator++() noexcept { ++m_index; return *this; }
        bool operator==(const ConstIterator& other) const noexcept { return m_index == other.m_index; }
        bool operator!=(const ConstIterator& other) const noexcept { return m_index != other.m_index; }

    private:
        const QueryView* m_owner;
        size_t m_index;
    };

    void reset(std::string_view raw_query = {}) noexcept
    {
        m_raw = raw_query;
        m_inline_size = 0;
        m_overflow.clear();
        m_decoded_storage.clear();
        m_parsed = raw_query.empty();
    }

    std::string_view raw() const noexcept { return m_raw; }

    bool empty() const noexcept
    {
        ensure_parsed();
        return size() == 0;
    }

    size_t size() const noexcept
    {
        ensure_parsed();
        return m_inline_size + m_overflow.size();
    }

    std::optional<std::string_view> find(std::string_view key) const noexcept
    {
        ensure_parsed();
        for (size_t i = 0; i < m_inline_size; ++i) {
            if (m_inline[i].first == key) {
                return m_inline[i].second;
            }
        }
        for (const auto& entry : m_overflow) {
            if (entry.first == key) {
                return entry.second;
            }
        }
        return std::nullopt;
    }

    std::string_view get(std::string_view key, std::string_view default_value = {}) const noexcept
    {
        const auto found = find(key);
        return found.has_value() ? *found : default_value;
    }

    bool has(std::string_view key) const noexcept { return find(key).has_value(); }

    ConstIterator begin() const noexcept
    {
        ensure_parsed();
        return ConstIterator(this, 0);
    }

    ConstIterator end() const noexcept
    {
        ensure_parsed();
        return ConstIterator(this, size());
    }

private:
    const Entry& at_index(size_t index) const noexcept
    {
        return index < m_inline_size ? m_inline[index] : m_overflow[index - m_inline_size];
    }

    void upsert(std::string_view key, std::string_view value) const
    {
        for (size_t i = 0; i < m_inline_size; ++i) {
            if (m_inline[i].first == key) {
                m_inline[i].second = value;
                return;
            }
        }
        for (auto& entry : m_overflow) {
            if (entry.first == key) {
                entry.second = value;
                return;
            }
        }
        if (m_inline_size < kInlineCapacity) {
            m_inline[m_inline_size++] = {key, value};
            return;
        }
        m_overflow.emplace_back(key, value);
    }

    void ensure_parsed() const noexcept
    {
        if (m_parsed) {
            return;
        }
        m_parsed = true;
        const bool has_percent =
            std::memchr(m_raw.data(), '%', m_raw.size()) != nullptr;
        if (has_percent) {
            m_decoded_storage.clear();
            m_decoded_storage.reserve(m_raw.size());
        }
        auto decode_component = [&](std::string_view comp) -> std::string_view {
            if (!has_percent || std::memchr(comp.data(), '%', comp.size()) == nullptr) {
                return comp;
            }
            const size_t start = m_decoded_storage.size();
            if (!fast_detail::append_decoded_percent_uri(comp, m_decoded_storage)) {
                m_decoded_storage.resize(start);
                return comp;
            }
            return std::string_view(m_decoded_storage.data() + start,
                                    m_decoded_storage.size() - start);
        };
        const char* p = m_raw.data();
        const char* const end = p + m_raw.size();
        while (p < end) {
            const char* amp = static_cast<const char*>(std::memchr(p, '&', static_cast<size_t>(end - p)));
            const char* seg_end = amp ? amp : end;
            const char* eq = static_cast<const char*>(std::memchr(p, '=', static_cast<size_t>(seg_end - p)));
            if (eq != nullptr) {
                const std::string_view raw_k(p, static_cast<size_t>(eq - p));
                const std::string_view raw_v(eq + 1, static_cast<size_t>(seg_end - (eq + 1)));
                upsert(decode_component(raw_k), decode_component(raw_v));
            }
            if (amp == nullptr) {
                break;
            }
            p = amp + 1;
        }
    }

    std::string_view m_raw;
    mutable std::array<Entry, kInlineCapacity> m_inline{};
    mutable std::vector<Entry> m_overflow;
    mutable std::string m_decoded_storage;
    mutable size_t m_inline_size = 0;
    mutable bool m_parsed = true;
};

/**
 * @brief 零拷贝 HTTP 头部视图（前 32 项栈上内联 + 15 个常见头部 O(1) 直访）
 */
class HeadersView
{
public:
    using Entry = std::pair<std::string_view, std::string_view>;
    static constexpr size_t kInlineCapacity = 32;

    void clear() noexcept
    {
        m_common_mask = 0;
        m_inline_size = 0;
        m_overflow.clear();
    }

    void add(std::string_view name, std::string_view value)
    {
        add(name, value, fast_detail::match_common_header_icase(name));
    }

    void add(std::string_view name, std::string_view value, CommonHeaderIndex common_idx)
    {
        if (common_idx != CommonHeaderIndex::NotCommon) {
            const size_t idx = static_cast<size_t>(common_idx);
            m_common_values[idx] = value;
            m_common_mask |= (uint16_t{1} << idx);
        }
        if (m_inline_size < kInlineCapacity) {
            m_inline[m_inline_size++] = {name, value};
            return;
        }
        m_overflow.emplace_back(name, value);
    }

    bool has_common(CommonHeaderIndex idx) const noexcept
    {
        return (m_common_mask & (uint16_t{1} << static_cast<size_t>(idx))) != 0;
    }

    std::string_view get_common(CommonHeaderIndex idx) const noexcept
    {
        return has_common(idx) ? m_common_values[static_cast<size_t>(idx)] : std::string_view{};
    }

    std::optional<std::string_view> find(std::string_view key) const noexcept
    {
        const CommonHeaderIndex common = fast_detail::match_common_header_icase(key);
        if (common != CommonHeaderIndex::NotCommon) {
            return has_common(common) ? std::optional<std::string_view>(m_common_values[static_cast<size_t>(common)])
                                      : std::nullopt;
        }
        for (size_t i = 0; i < m_inline_size; ++i) {
            if (fast_detail::equals_ignore_case_ascii(m_inline[i].first, key)) {
                return m_inline[i].second;
            }
        }
        for (const auto& entry : m_overflow) {
            if (fast_detail::equals_ignore_case_ascii(entry.first, key)) {
                return entry.second;
            }
        }
        return std::nullopt;
    }

    std::string_view get(std::string_view key, std::string_view default_value = {}) const noexcept
    {
        const auto found = find(key);
        return found.has_value() ? *found : default_value;
    }

    bool has(std::string_view key) const noexcept { return find(key).has_value(); }

    size_t size() const noexcept { return m_inline_size + m_overflow.size(); }
    bool empty() const noexcept { return size() == 0; }

    const Entry& at(size_t index) const noexcept
    {
        return index < m_inline_size ? m_inline[index] : m_overflow[index - m_inline_size];
    }

private:
    std::array<std::string_view, 15> m_common_values{};
    std::array<Entry, kInlineCapacity> m_inline{};
    std::vector<Entry> m_overflow;
    size_t m_inline_size = 0;
    uint16_t m_common_mask = 0;
};

/**
 * @brief 零拷贝 HTTP/1.1 请求视图（仅在同步回调生命周期内有效）
 */
class HttpRequestView
{
public:
    void reset() noexcept
    {
        m_method = HttpMethod::UNKNOWN;
        m_version = HttpVersion::HttpVersion_Unknown;
        m_raw_target = {};
        m_path = {};
        m_raw_query = {};
        m_body = {};
        m_query.reset({});
        m_headers.clear();
        m_route_params.clear();
        m_content_length = 0;
        m_header_length = 0;
        m_keep_alive = false;
        m_connection_close = false;
        m_is_chunked = false;
        m_has_content_length = false;
    }

    HttpMethod method() const noexcept { return m_method; }
    HttpVersion version() const noexcept { return m_version; }
    std::string_view raw_target() const noexcept { return m_raw_target; }
    std::string_view path() const noexcept { return m_path; }
    std::string_view uri() const noexcept { return m_path; }
    std::string_view raw_query() const noexcept { return m_raw_query; }
    const QueryView& query() const noexcept { return m_query; }
    const HeadersView& headers() const noexcept { return m_headers; }
    HeadersView& mutable_headers() noexcept { return m_headers; }
    const RouteParamsView& route_params() const noexcept { return m_route_params; }
    RouteParamsView& mutable_route_params() noexcept { return m_route_params; }
    std::string_view body() const noexcept { return m_body; }

    void populate_from(HttpMethod method,
                       HttpVersion version,
                       std::string_view raw_target,
                       std::string_view path,
                       std::string_view raw_query,
                       std::string_view body,
                       bool keep_alive,
                       bool connection_close,
                       bool is_chunked) noexcept
    {
        reset();
        m_method = method;
        m_version = version;
        m_raw_target = raw_target;
        m_path = path;
        m_raw_query = raw_query;
        m_query.reset(m_raw_query);
        m_body = body;
        m_content_length = body.size();
        m_has_content_length = !is_chunked;
        m_keep_alive = keep_alive;
        m_connection_close = connection_close;
        m_is_chunked = is_chunked;
    }

    std::string_view query_param(std::string_view key, std::string_view default_value = {}) const noexcept
    {
        return m_query.get(key, default_value);
    }

    std::string_view header(std::string_view key, std::string_view default_value = {}) const noexcept
    {
        return m_headers.get(key, default_value);
    }

    std::string_view route_param(std::string_view key, std::string_view default_value = {}) const noexcept
    {
        return m_route_params.get(key, default_value);
    }

    size_t content_length() const noexcept { return m_content_length; }
    size_t header_length() const noexcept { return m_header_length; }
    bool is_keep_alive() const noexcept { return m_keep_alive; }
    bool is_connection_close() const noexcept { return m_connection_close; }
    bool is_chunked() const noexcept { return m_is_chunked; }

private:
    friend std::pair<HttpErrorCode, size_t> parse_http1_request_fast(
        const char* data,
        size_t len,
        const HttpRequestLimits& limits,
        HttpRequestView& out,
        std::string& uri_decode_scratch,
        std::string& chunk_body_scratch,
        bool& header_complete_out);

    HttpMethod m_method = HttpMethod::UNKNOWN;
    HttpVersion m_version = HttpVersion::HttpVersion_Unknown;
    std::string_view m_raw_target;
    std::string_view m_path;
    std::string_view m_raw_query;
    std::string_view m_body;
    QueryView m_query;
    HeadersView m_headers;
    RouteParamsView m_route_params;
    size_t m_content_length = 0;
    size_t m_header_length = 0;
    bool m_keep_alive = false;
    bool m_connection_close = false;
    bool m_is_chunked = false;
    bool m_has_content_length = false;
};

/**
 * @brief 从连续读缓冲区高速单遍解析完整 HTTP/1.1 请求（零堆分配）
 * @return {kNoError, consumed_bytes} 表示完整请求已解析；
 *         {kIncomplete, 0} 表示需要更多数据；
 *         其他错误码表示协议或限制错误。
 */
inline std::pair<HttpErrorCode, size_t> parse_http1_request_fast(
    const char* data,
    size_t len,
    const HttpRequestLimits& limits,
    HttpRequestView& out,
    std::string& uri_decode_scratch,
    std::string& chunk_body_scratch,
    bool& header_complete_out)
{
    header_complete_out = false;
    if (len == 0) {
        return {kIncomplete, 0};
    }

    const char* p = data;
    const char* const end = data + len;

    // 1. Method (fast path on common 3-4 byte prefixes)
    HttpMethod method = HttpMethod::UNKNOWN;
    if (len >= 4 && std::memcmp(p, "GET ", 4) == 0) {
        method = HttpMethod::GET;
        p += 4;
    } else if (len >= 5 && std::memcmp(p, "POST ", 5) == 0) {
        method = HttpMethod::POST;
        p += 5;
    } else if (len >= 5 && std::memcmp(p, "HEAD ", 5) == 0) {
        method = HttpMethod::HEAD;
        p += 5;
    } else if (len >= 4 && std::memcmp(p, "PUT ", 4) == 0) {
        method = HttpMethod::PUT;
        p += 4;
    } else {
        const char* sp = static_cast<const char*>(std::memchr(p, ' ', static_cast<size_t>(end - p)));
        if (sp == nullptr) {
            if (std::memchr(p, '\r', len) != nullptr || std::memchr(p, '\n', len) != nullptr) {
                return {kBadRequest, 0};
            }
            if (len > 16) {
                return {kBadRequest, 0};
            }
            return {kIncomplete, 0};
        }
        const size_t mlen = static_cast<size_t>(sp - p);
        if (mlen == 0 ||
            std::memchr(p, '\r', mlen) != nullptr ||
            std::memchr(p, '\n', mlen) != nullptr) {
            return {kBadRequest, 0};
        }
        method = string_to_http_method(std::string_view(p, mlen));
        p = sp + 1;
    }

    while (p < end && *p == ' ') {
        ++p;
    }
    if (p >= end) {
        return {kIncomplete, 0};
    }
    if (*p == '\r' || *p == '\n') {
        return {kBadRequest, 0};
    }

    // 2. Request target (URI)
    const char* const uri_begin = p;
    const char* const line_cr = static_cast<const char*>(std::memchr(p, '\r', static_cast<size_t>(end - p)));
    if (line_cr == nullptr) {
        if (std::memchr(p, '\n', static_cast<size_t>(end - p)) != nullptr) {
            return {kBadRequest, 0};
        }
        if (limits.max_uri_size != 0 && static_cast<size_t>(end - uri_begin) > limits.max_uri_size) {
            return {kUriTooLong, 0};
        }
        if (limits.max_header_size != 0 && len >= limits.max_header_size) {
            return {kHeaderTooLarge, 0};
        }
        return {kIncomplete, 0};
    }
    if (line_cr + 1 >= end) {
        return {kIncomplete, 0};
    }
    if (line_cr[1] != '\n') {
        return {kBadRequest, 0};
    }

    const char* uri_end = static_cast<const char*>(std::memchr(uri_begin, ' ', static_cast<size_t>(line_cr - uri_begin)));
    if (uri_end == nullptr) {
        return {kBadRequest, 0};
    }
    const size_t uri_len = static_cast<size_t>(uri_end - uri_begin);
    if (uri_len == 0 || std::memchr(uri_begin, '\n', uri_len) != nullptr) {
        return {kBadRequest, 0};
    }
    if (limits.max_uri_size != 0 && uri_len > limits.max_uri_size) {
        return {kUriTooLong, 0};
    }

    // 3. HTTP version
    const char* ver_begin = uri_end + 1;
    while (ver_begin < line_cr && *ver_begin == ' ') {
        ++ver_begin;
    }
    const size_t ver_len = static_cast<size_t>(line_cr - ver_begin);
    HttpVersion version = HttpVersion::HttpVersion_Unknown;
    if (ver_len == 8 && std::memcmp(ver_begin, "HTTP/1.1", 8) == 0) {
        version = HttpVersion::HttpVersion_1_1;
    } else if (ver_len == 8 && std::memcmp(ver_begin, "HTTP/1.0", 8) == 0) {
        version = HttpVersion::HttpVersion_1_0;
    } else {
        if (ver_len == 0 || std::memchr(ver_begin, '\n', ver_len) != nullptr) {
            return {kBadRequest, 0};
        }
        return {kVersionNotSupport, 0};
    }

    out.reset();
    out.m_method = method;
    out.m_version = version;
    out.m_raw_target = std::string_view(uri_begin, uri_len);

    // Split raw target at first '?' BEFORE percent-decoding so %3F/%26/%3D never corrupt path/query boundaries
    std::string_view raw_path = out.m_raw_target;
    std::string_view raw_query{};
    if (const char* qmark = static_cast<const char*>(std::memchr(uri_begin, '?', uri_len));
        qmark != nullptr) {
        const size_t qpos = static_cast<size_t>(qmark - uri_begin);
        raw_path = out.m_raw_target.substr(0, qpos);
        raw_query = out.m_raw_target.substr(qpos + 1);
    }
    if (std::memchr(raw_path.data(), '%', raw_path.size()) != nullptr) {
        if (!fast_detail::decode_percent_uri(raw_path, uri_decode_scratch)) {
            return {kUriEncodeError, 0};
        }
        out.m_path = uri_decode_scratch;
    } else {
        out.m_path = raw_path;
    }
    if (!raw_query.empty() &&
        std::memchr(raw_query.data(), '%', raw_query.size()) != nullptr &&
        !fast_detail::validate_percent_uri(raw_query)) {
        return {kUriEncodeError, 0};
    }
    out.m_raw_query = raw_query;
    out.m_query.reset(raw_query);

    // 4. Headers
    p = line_cr + 2;
    size_t header_count = 0;
    bool has_transfer_encoding = false;
    bool saw_conn_close = false;
    bool saw_conn_keepalive = false;

    while (true) {
        if (p >= end) {
            if (limits.max_header_size != 0 && len >= limits.max_header_size) {
                return {kHeaderTooLarge, 0};
            }
            return {kIncomplete, 0};
        }
        if (*p == '\r') {
            if (p + 1 >= end) {
                return {kIncomplete, 0};
            }
            if (p[1] != '\n') {
                return {kBadRequest, 0};
            }
            p += 2;
            break;
        }
        if (*p == '\n') {
            return {kBadRequest, 0};
        }

        const char* hcr = static_cast<const char*>(std::memchr(p, '\r', static_cast<size_t>(end - p)));
        if (hcr == nullptr) {
            if (limits.max_header_size != 0 && len >= limits.max_header_size) {
                return {kHeaderTooLarge, 0};
            }
            return {kIncomplete, 0};
        }
        if (hcr + 1 >= end) {
            return {kIncomplete, 0};
        }
        if (hcr[1] != '\n') {
            return {kBadRequest, 0};
        }

        const char* colon = static_cast<const char*>(std::memchr(p, ':', static_cast<size_t>(hcr - p)));
        if (colon == nullptr) {
            return {kBadRequest, 0};
        }
        const size_t key_len = static_cast<size_t>(colon - p);
        const std::string_view key_sv(p, key_len);
        if (!fast_detail::is_valid_http_header_name(key_sv)) {
            return {kBadRequest, 0};
        }

        const char* val_begin = colon + 1;
        while (val_begin < hcr && (*val_begin == ' ' || *val_begin == '\t')) {
            ++val_begin;
        }
        const size_t val_len = static_cast<size_t>(hcr - val_begin);
        if (std::memchr(val_begin, '\n', val_len) != nullptr ||
            std::memchr(val_begin, '\0', val_len) != nullptr) {
            return {kBadRequest, 0};
        }
        const size_t line_size = key_len + 2 + val_len;
        if (limits.max_header_line_size != 0 && line_size > limits.max_header_line_size) {
            return {kHeaderTooLarge, 0};
        }
        ++header_count;
        if (limits.max_header_count != 0 && header_count > limits.max_header_count) {
            return {kHeaderTooLarge, 0};
        }

        const std::string_view val_sv(val_begin, val_len);
        const CommonHeaderIndex common = fast_detail::match_common_header_icase(key_sv);

        if (common == CommonHeaderIndex::ContentLength) {
            const auto parsed = fast_detail::parse_decimal_size_strict(val_sv);
            if (!parsed.has_value()) {
                return {kBadRequest, 0};
            }
            if (out.m_has_content_length && out.m_content_length != *parsed) {
                return {kBadRequest, 0};
            }
            out.m_has_content_length = true;
            out.m_content_length = *parsed;
        } else if (common == CommonHeaderIndex::Connection) {
            if (fast_detail::contains_token_icase(val_sv, "close")) {
                saw_conn_close = true;
            }
            if (fast_detail::contains_token_icase(val_sv, "keep-alive")) {
                saw_conn_keepalive = true;
            }
        } else if (key_len == 17 && fast_detail::equals_lower_literal(key_sv, "transfer-encoding")) {
            has_transfer_encoding = true;
            const std::string_view trimmed_te = fast_detail::trim_ascii(val_sv);
            if (trimmed_te.find(',') != std::string_view::npos ||
                !fast_detail::equals_lower_literal(trimmed_te, "chunked")) {
                return {kBadRequest, 0};
            }
            out.m_is_chunked = true;
        }

        out.m_headers.add(key_sv, val_sv, common);
        p = hcr + 2;
    }

    const size_t header_length = static_cast<size_t>(p - data);
    if (limits.max_header_size != 0 && header_length > limits.max_header_size) {
        return {kHeaderTooLarge, 0};
    }

    out.m_header_length = header_length;
    header_complete_out = true;

    if (has_transfer_encoding && out.m_has_content_length) {
        return {kBadRequest, 0};
    }

    out.m_connection_close = saw_conn_close;
    if (saw_conn_close) {
        out.m_keep_alive = false;
    } else if (saw_conn_keepalive) {
        out.m_keep_alive = true;
    } else {
        out.m_keep_alive = (version == HttpVersion::HttpVersion_1_1);
    }

    // 5. Body
    if (out.m_is_chunked) {
        size_t chunk_consumed = 0;
        const HttpErrorCode chunk_err = fast_detail::decode_chunked_body_contiguous(
            p,
            static_cast<size_t>(end - p),
            limits.max_body_size,
            chunk_body_scratch,
            chunk_consumed);
        if (chunk_err != kNoError) {
            return {chunk_err, 0};
        }
        out.m_body = chunk_body_scratch;
        out.m_content_length = chunk_body_scratch.size();
        return {kNoError, header_length + chunk_consumed};
    }

    if (out.m_content_length == 0) {
        out.m_body = {};
        return {kNoError, header_length};
    }

    if (limits.max_body_size != 0 && out.m_content_length > limits.max_body_size) {
        return {kRequestEntityTooLarge, 0};
    }

    const size_t avail_body = static_cast<size_t>(end - p);
    if (avail_body < out.m_content_length) {
        return {kIncomplete, 0};
    }

    out.m_body = std::string_view(p, out.m_content_length);
    return {kNoError, header_length + out.m_content_length};
}

/**
 * @brief 从连续读缓冲区高速单遍解析 HTTP/1.1 响应（跳过逐字符状态机与临时解析字符串）
 * @details
 * - 头部未完整时返回 `{kIncomplete, 0}` 且不修改 `out`
 * - 头部完整时立即提交响应头，并尽可能在单遍中完成定长正文或完整 chunked 正文解析
 * - 对超出当前缓冲的大正文或未收齐的 chunked 正文，返回已消费的字节数并置位 `is_header_parsed()`，
 *   调用方后续可无缝通过 `HttpResponse::from_io_vec` 继续增量读取剩余正文
 */
inline std::pair<HttpErrorCode, size_t> parse_http1_response_fast(
    const char* data,
    size_t len,
    size_t max_body_size,
    HttpMethod request_method,
    HttpResponse& out,
    size_t max_header_size = 0)
{
    static constexpr size_t kMaxResponseHeaderCount = 1024;
    static constexpr size_t kMaxResponseHeaderLineSize = 65536;

    if (len == 0) {
        return {kIncomplete, 0};
    }

    const char* p = data;
    const char* const end = data + len;

    // 1. HTTP version
    HttpVersion version = HttpVersion::HttpVersion_Unknown;
    if (len >= 9 && std::memcmp(p, "HTTP/1.1 ", 9) == 0) {
        version = HttpVersion::HttpVersion_1_1;
        p += 9;
    } else if (len >= 9 && std::memcmp(p, "HTTP/1.0 ", 9) == 0) {
        version = HttpVersion::HttpVersion_1_0;
        p += 9;
    } else {
        const char* sp = static_cast<const char*>(std::memchr(p, ' ', static_cast<size_t>(end - p)));
        if (sp == nullptr) {
            if (std::memchr(p, '\r', len) != nullptr || std::memchr(p, '\n', len) != nullptr) {
                return {kBadRequest, 0};
            }
            if (len > 16) {
                return {kVersionNotSupport, 0};
            }
            return {kIncomplete, 0};
        }
        const size_t vlen = static_cast<size_t>(sp - p);
        if (vlen == 0 ||
            std::memchr(p, '\r', vlen) != nullptr ||
            std::memchr(p, '\n', vlen) != nullptr) {
            return {kBadRequest, 0};
        }
        version = string_to_http_version(std::string_view(p, vlen));
        if (version != HttpVersion::HttpVersion_1_0 && version != HttpVersion::HttpVersion_1_1) {
            return {kVersionNotSupport, 0};
        }
        p = sp + 1;
    }

    while (p < end && *p == ' ') {
        ++p;
    }
    if (p >= end) {
        return {kIncomplete, 0};
    }
    if (*p == '\r' || *p == '\n') {
        return {kBadRequest, 0};
    }

    // 2. Status code & optional reason phrase
    const char* const line_cr = static_cast<const char*>(std::memchr(p, '\r', static_cast<size_t>(end - p)));
    if (line_cr == nullptr) {
        if (std::memchr(p, '\n', static_cast<size_t>(end - p)) != nullptr) {
            return {kBadRequest, 0};
        }
        if (max_header_size != 0 && len >= max_header_size) {
            return {kHeaderTooLarge, 0};
        }
        return {kIncomplete, 0};
    }
    if (line_cr + 1 >= end) {
        return {kIncomplete, 0};
    }
    if (line_cr[1] != '\n') {
        return {kBadRequest, 0};
    }
    if (std::memchr(p, '\n', static_cast<size_t>(line_cr - p)) != nullptr) {
        return {kBadRequest, 0};
    }

    const char* code_end = static_cast<const char*>(std::memchr(p, ' ', static_cast<size_t>(line_cr - p)));
    if (code_end == nullptr) {
        code_end = line_cr;
    }
    if (code_end == p) {
        return {kHttpCodeInvalid, 0};
    }
    int status_int = 0;
    const auto [code_ptr, code_ec] = std::from_chars(p, code_end, status_int);
    if (code_ec != std::errc{} || code_ptr != code_end || status_int < 100 || status_int > 999) {
        return {kHttpCodeInvalid, 0};
    }

    // 3. Headers scan into stack buffer first (zero mutation to `out` if incomplete!)
    struct ScannedHeader {
        std::string_view key;
        std::string_view value;
        CommonHeaderIndex common;
    };
    std::array<ScannedHeader, 32> inline_headers{};
    std::vector<ScannedHeader> overflow_headers;
    size_t inline_count = 0;
    size_t header_count = 0;

    bool has_transfer_encoding = false;
    bool is_chunked = false;
    bool has_content_length = false;
    bool duplicate_content_length = false;
    std::string_view content_length_sv;

    p = line_cr + 2;
    while (true) {
        if (p >= end) {
            if (max_header_size != 0 && len >= max_header_size) {
                return {kHeaderTooLarge, 0};
            }
            return {kIncomplete, 0};
        }
        if (*p == '\r') {
            if (p + 1 >= end) {
                return {kIncomplete, 0};
            }
            if (p[1] != '\n') {
                return {kBadRequest, 0};
            }
            p += 2;
            break;
        }
        if (*p == '\n') {
            return {kBadRequest, 0};
        }

        const char* hcr = static_cast<const char*>(std::memchr(p, '\r', static_cast<size_t>(end - p)));
        if (hcr == nullptr) {
            if (max_header_size != 0 && len >= max_header_size) {
                return {kHeaderTooLarge, 0};
            }
            if (static_cast<size_t>(end - p) > kMaxResponseHeaderLineSize) {
                return {kHeaderTooLarge, 0};
            }
            return {kIncomplete, 0};
        }
        if (hcr + 1 >= end) {
            return {kIncomplete, 0};
        }
        if (hcr[1] != '\n') {
            return {kBadRequest, 0};
        }

        const char* colon = static_cast<const char*>(std::memchr(p, ':', static_cast<size_t>(hcr - p)));
        if (colon == nullptr) {
            return {kBadRequest, 0};
        }
        const size_t key_len = static_cast<size_t>(colon - p);
        const std::string_view key_sv(p, key_len);
        if (!fast_detail::is_valid_http_header_name(key_sv)) {
            return {kBadRequest, 0};
        }

        const char* val_begin = colon + 1;
        while (val_begin < hcr && (*val_begin == ' ' || *val_begin == '\t')) {
            ++val_begin;
        }
        const size_t val_len = static_cast<size_t>(hcr - val_begin);
        const size_t line_size = key_len + 2 + val_len;
        if (line_size > kMaxResponseHeaderLineSize) {
            return {kHeaderTooLarge, 0};
        }
        ++header_count;
        if (header_count > kMaxResponseHeaderCount) {
            return {kHeaderTooLarge, 0};
        }

        const std::string_view val_sv(val_begin, val_len);
        if (std::memchr(val_begin, '\n', val_len) != nullptr ||
            std::memchr(val_begin, '\0', val_len) != nullptr) {
            return {kBadRequest, 0};
        }
        const CommonHeaderIndex common = fast_detail::match_common_header_icase(key_sv);

        if (common == CommonHeaderIndex::ContentLength) {
            if (has_content_length) {
                duplicate_content_length = true;
            } else {
                has_content_length = true;
                content_length_sv = val_sv;
            }
        } else if (key_len == 17 && fast_detail::equals_lower_literal(key_sv, "transfer-encoding")) {
            has_transfer_encoding = true;
            if (fast_detail::contains_token_icase(val_sv, "chunked")) {
                is_chunked = true;
            }
        }

        if (inline_count < inline_headers.size()) {
            inline_headers[inline_count++] = ScannedHeader{key_sv, val_sv, common};
        } else {
            overflow_headers.push_back(ScannedHeader{key_sv, val_sv, common});
        }

        p = hcr + 2;
    }

    const size_t header_length = static_cast<size_t>(p - data);
    if (max_header_size != 0 && header_length > max_header_size) {
        return {kHeaderTooLarge, 0};
    }

    if (has_transfer_encoding && has_content_length) {
        return {kBadRequest, 0};
    }

    const bool body_suppressed =
        (request_method == HttpMethod::HEAD) ||
        (status_int >= 100 && status_int < 200) ||
        status_int == 204 ||
        status_int == 304;

    size_t content_length = 0;
    if (has_content_length) {
        if (duplicate_content_length) {
            return {kBadRequest, 0};
        }
        const auto parsed_len = fast_detail::parse_decimal_size_strict(content_length_sv);
        if (!parsed_len.has_value()) {
            return {kBadRequest, 0};
        }
        if (!body_suppressed) {
            content_length = *parsed_len;
            if (max_body_size != 0 && content_length > max_body_size) {
                return {kRequestEntityTooLarge, 0};
            }
        }
    }

    // 4. Commit parsed header to `out`
    out.reset();
    out.m_header.m_version = version;
    out.m_header.m_code = static_cast<HttpStatusCode>(status_int);
    out.m_header.m_parseState = ResponseParseState::Done;
    out.m_header.m_parsedBytes = header_length;
    out.m_headerLength = header_length;
    out.m_headerParsed = true;
    out.m_body_suppressed = body_suppressed;

    auto& pairs = out.m_header.m_headerPairs;
    const bool server_mode = (pairs.mode() == HeaderPair::Mode::ServerSide);
    auto store_header = [&](const ScannedHeader& h) -> HttpErrorCode {
        if (server_mode && h.common != CommonHeaderIndex::NotCommon) {
            pairs.set_common_header_view(h.common, h.value);
            return kNoError;
        }
        return pairs.add_header_pair(h.key, h.value);
    };
    for (size_t i = 0; i < inline_count; ++i) {
        if (const HttpErrorCode hdr_err = store_header(inline_headers[i]); hdr_err != kNoError) {
            return {hdr_err, 0};
        }
    }
    for (const auto& h : overflow_headers) {
        if (const HttpErrorCode hdr_err = store_header(h); hdr_err != kNoError) {
            return {hdr_err, 0};
        }
    }

    if (body_suppressed) {
        return {kNoError, header_length};
    }

    // 5. Body
    const size_t avail_body = static_cast<size_t>(end - p);
    if (is_chunked) {
        if (avail_body == 0) {
            return {kNoError, header_length};
        }
        size_t chunk_consumed = 0;
        const HttpErrorCode chunk_err = fast_detail::decode_chunked_body_contiguous(
            p, avail_body, max_body_size, out.m_body, chunk_consumed);
        if (chunk_err == kNoError) {
            const HttpErrorCode rm_te_err = pairs.remove_header_pair("transfer-encoding");
            if (rm_te_err != kNoError && rm_te_err != kHeaderPairNotExist) {
                return {rm_te_err, 0};
            }
            const HttpErrorCode rm_cl_err = pairs.remove_header_pair("content-length");
            if (rm_cl_err != kNoError && rm_cl_err != kHeaderPairNotExist) {
                return {rm_cl_err, 0};
            }
            char len_buf[32];
            const auto [ptr, ec] = std::to_chars(len_buf, len_buf + sizeof(len_buf), out.m_body.size());
            if (ec == std::errc{}) {
                const std::string_view len_sv(len_buf, static_cast<size_t>(ptr - len_buf));
                if (server_mode) {
                    pairs.set_common_header_view(CommonHeaderIndex::ContentLength, len_sv);
                } else {
                    const HttpErrorCode cl_err = pairs.add_header_pair("content-length", len_sv);
                    if (cl_err != kNoError) {
                        return {cl_err, 0};
                    }
                }
            }
            out.m_contentLength = out.m_body.size();
            out.m_bodyParsed = out.m_contentLength;
            return {kNoError, header_length + chunk_consumed};
        }
        if (chunk_err == kIncomplete) {
            // Keep parsed header committed; caller will resume incremental chunk parsing via from_io_vec.
            out.m_body.clear();
            return {kNoError, header_length};
        }
        return {chunk_err, 0};
    }

    out.m_contentLength = content_length;
    if (content_length == 0) {
        return {kNoError, header_length};
    }

    if (avail_body >= content_length) {
        out.m_body.assign(p, content_length);
        out.m_bodyParsed = content_length;
        return {kNoError, header_length + content_length};
    }

    constexpr size_t kInitialBodyReserveLimit = 64 * 1024;
    out.m_body.reserve(std::min(content_length, kInitialBodyReserveLimit));
    out.m_body.assign(p, avail_body);
    out.m_bodyParsed = avail_body;
    return {kNoError, header_length + avail_body};
}

struct HttpBodyCaptureTag {};

/**
 * @brief 零分配 HTTP/1.1 响应直写器（直接追加到连接写缓冲，或按 HttpBodyCaptureTag 捕获状态头与正文供 HTTP/2 直发）
 */
class HttpResponseWriter
{
public:
    HttpResponseWriter(std::string& out, bool keep_alive, bool head_only = false) noexcept
        : m_out(&out)
        , m_keep_alive(keep_alive)
        , m_head_only(head_only) {}

    HttpResponseWriter(std::string& body_out, bool head_only, HttpBodyCaptureTag) noexcept
        : m_out(&body_out)
        , m_keep_alive(true)
        , m_head_only(head_only)
        , m_capture_body_only(true) {}

    HttpResponseWriter& status(HttpStatusCode code) noexcept
    {
        m_status = code;
        return *this;
    }

    HttpResponseWriter& status(int code) noexcept
    {
        m_status = static_cast<HttpStatusCode>(code);
        return *this;
    }

    HttpResponseWriter& content_type(std::string_view value) noexcept
    {
        m_content_type = value;
        return *this;
    }

    HttpResponseWriter& header(std::string_view key, std::string_view value)
    {
        if (m_extra_header_count < m_extra_headers.size()) {
            m_extra_headers[m_extra_header_count++] = {key, value};
        } else {
            m_overflow_headers.emplace_back(key, value);
        }
        return *this;
    }

    HttpResponseWriter& close_connection() noexcept
    {
        m_keep_alive = false;
        return *this;
    }

    void write_text(HttpStatusCode code, std::string_view payload)
    {
        m_status = code;
        m_content_type = "text/plain; charset=utf-8";
        body(payload);
    }

    void write_json(HttpStatusCode code, std::string_view payload)
    {
        m_status = code;
        m_content_type = "application/json; charset=utf-8";
        body(payload);
    }

    void write_html(HttpStatusCode code, std::string_view payload)
    {
        m_status = code;
        m_content_type = "text/html; charset=utf-8";
        body(payload);
    }

    void write_body(HttpStatusCode code, std::string_view ct, std::string_view payload)
    {
        m_status = code;
        m_content_type = ct;
        body(payload);
    }

    void text(std::string_view payload)
    {
        m_content_type = "text/plain; charset=utf-8";
        body(payload);
    }

    void json(std::string_view payload)
    {
        m_content_type = "application/json; charset=utf-8";
        body(payload);
    }

    void html(std::string_view payload)
    {
        m_content_type = "text/html; charset=utf-8";
        body(payload);
    }

    void body(std::string_view payload)
    {
        if (m_committed) {
            return;
        }
        m_committed = true;

        if (m_capture_body_only) {
            if (!m_head_only &&
                m_status != HttpStatusCode::NoContent_204 &&
                m_status != HttpStatusCode::NotModified_304 &&
                !payload.empty()) {
                m_out->assign(payload.data(), payload.size());
            }
            return;
        }

        // Ultra-fast single-append path for common 200 OK text/plain with no extra headers
        if (m_status == HttpStatusCode::OK_200 &&
            m_extra_header_count == 0 &&
            m_overflow_headers.empty() &&
            m_keep_alive &&
            !m_head_only &&
            m_content_type == "text/plain; charset=utf-8") {
            static constexpr std::string_view kPrefix =
                "HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: ";
            m_out->reserve(m_out->size() + kPrefix.size() + 24 + payload.size());
            m_out->append(kPrefix);
            fast_detail::append_uint_decimal(*m_out, payload.size());
            m_out->append("\r\n\r\n", 4);
            m_out->append(payload.data(), payload.size());
            return;
        }

        const int status_int = static_cast<int>(m_status);
        const bool is_1xx_or_204 = (status_int >= 100 && status_int < 200) || status_int == 204;
        const bool bodiless_status = is_1xx_or_204 || status_int == 304;

        write_status_line();
        if (!m_content_type.empty() && !bodiless_status) {
            m_out->append("Content-Type: ", 14);
            m_out->append(m_content_type.data(), m_content_type.size());
            m_out->append("\r\n", 2);
        }
        for (size_t i = 0; i < m_extra_header_count; ++i) {
            if (is_1xx_or_204 &&
                fast_detail::match_common_header_icase(m_extra_headers[i].first) ==
                    CommonHeaderIndex::ContentLength) {
                continue;
            }
            m_out->append(m_extra_headers[i].first.data(), m_extra_headers[i].first.size());
            m_out->append(": ", 2);
            m_out->append(m_extra_headers[i].second.data(), m_extra_headers[i].second.size());
            m_out->append("\r\n", 2);
        }
        for (const auto& [k, v] : m_overflow_headers) {
            if (is_1xx_or_204 &&
                fast_detail::match_common_header_icase(k) == CommonHeaderIndex::ContentLength) {
                continue;
            }
            m_out->append(k.data(), k.size());
            m_out->append(": ", 2);
            m_out->append(v.data(), v.size());
            m_out->append("\r\n", 2);
        }
        if (!bodiless_status) {
            m_out->append("Content-Length: ", 16);
            fast_detail::append_uint_decimal(*m_out, payload.size());
            m_out->append("\r\n", 2);
        }
        if (!m_keep_alive) {
            m_out->append("Connection: close\r\n", 19);
        }
        m_out->append("\r\n", 2);
        if (!m_head_only && !bodiless_status && !payload.empty()) {
            m_out->append(payload.data(), payload.size());
        }
    }

    void finish()
    {
        if (!m_committed) {
            body({});
        }
    }

    void write_raw(std::string_view raw_http_response)
    {
        if (m_committed) {
            return;
        }
        m_committed = true;
        m_raw_mode = true;
        m_out->append(raw_http_response.data(), raw_http_response.size());
    }

    bool is_committed() const noexcept { return m_committed; }
    bool wants_close() const noexcept { return !m_keep_alive; }
    bool used_raw_response() const noexcept { return m_raw_mode; }
    HttpStatusCode status_code() const noexcept { return m_status; }
    std::string_view content_type_view() const noexcept { return m_content_type; }

    template<typename Fn>
    void for_each_header(Fn&& fn) const
    {
        for (size_t i = 0; i < m_extra_header_count; ++i) {
            fn(m_extra_headers[i].first, m_extra_headers[i].second);
        }
        for (const auto& [k, v] : m_overflow_headers) {
            fn(std::string_view(k), std::string_view(v));
        }
    }

private:
    void write_status_line()
    {
        if (m_status == HttpStatusCode::OK_200) {
            m_out->append("HTTP/1.1 200 OK\r\n", 17);
            return;
        }
        m_out->append("HTTP/1.1 ", 9);
        fast_detail::append_uint_decimal(*m_out, static_cast<size_t>(static_cast<int>(m_status)));
        m_out->push_back(' ');
        const std::string_view reason = http_status_code_to_string_view(m_status);
        m_out->append(reason.data(), reason.size());
        m_out->append("\r\n", 2);
    }

    std::string* m_out;
    std::string_view m_content_type;
    std::array<std::pair<std::string_view, std::string_view>, 8> m_extra_headers{};
    std::vector<std::pair<std::string_view, std::string_view>> m_overflow_headers;
    size_t m_extra_header_count = 0;
    HttpStatusCode m_status = HttpStatusCode::OK_200;
    bool m_keep_alive = true;
    bool m_head_only = false;
    bool m_committed = false;
    bool m_capture_body_only = false;
    bool m_raw_mode = false;
};

/**
 * @brief 将 owning `HttpResponse` 直接序列化到连接写缓冲（零临时 header 字符串分配）
 */
inline void append_http_response_to_buffer(std::string& out,
                                           HttpResponse& response,
                                           bool keep_alive,
                                           bool head_only)
{
    auto& header = response.header();
    auto& pairs = header.header_pairs();
    const int status_int = static_cast<int>(header.code());
    const bool is_1xx_or_204 =
        (status_int >= 100 && status_int < 200) || status_int == 204;
    const bool bodiless_status = is_1xx_or_204 || status_int == 304;
    const bool suppress_body = head_only || bodiless_status;
    const std::string& body_str = response.body_str();

    if (is_1xx_or_204 && pairs.has_key("content-length")) {
        // RFC 9110 §8.6: 1xx/204 响应禁止发送 Content-Length；remove_header_pair 失败时无须中止序列化。
        const HttpErrorCode rm_err = pairs.remove_header_pair("content-length");
        if (rm_err != kNoError && rm_err != kHeaderPairNotExist) {
            return;
        }
    }

    const HttpErrorCode conn_err =
        pairs.add_header_pair("Connection", keep_alive ? "keep-alive" : "close");
    if (conn_err != kNoError) {
        return;
    }
    if (!suppress_body && !header.is_chunked() && !pairs.has_key("content-length")) {
        char len_buf[32];
        const auto [ptr, ec] = std::to_chars(len_buf, len_buf + sizeof(len_buf), body_str.size());
        if (ec == std::errc{}) {
            const HttpErrorCode cl_err = pairs.add_header_pair(
                "Content-Length",
                std::string_view(len_buf, static_cast<size_t>(ptr - len_buf)));
            if (cl_err != kNoError) {
                return;
            }
        }
    }

    const std::string_view version_sv = http_version_to_string_view(header.version());
    const std::string_view reason_sv = http_status_code_to_string_view(header.code());
    const size_t est = version_sv.size() + 1 + 3 + 1 + reason_sv.size() + 2 +
                       pairs.estimated_serialized_size() + 2 +
                       (suppress_body ? 0 : body_str.size());
    out.reserve(out.size() + est);

    out.append(version_sv.data(), version_sv.size());
    out.push_back(' ');
    fast_detail::append_uint_decimal(out, static_cast<size_t>(static_cast<int>(header.code())));
    out.push_back(' ');
    out.append(reason_sv.data(), reason_sv.size());
    out.append("\r\n", 2);
    pairs.append_to(out);
    out.append("\r\n", 2);
    if (!suppress_body && !body_str.empty()) {
        out.append(body_str.data(), body_str.size());
    }
}

} // namespace galay::http

#endif // GALAY_HTTP_FAST_H
