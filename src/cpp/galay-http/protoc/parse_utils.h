/**
 * @file parse_utils.h
 * @brief HTTP 协议解析辅助工具函数
 * @author galay-http
 * @version 1.0.0
 *
 * @details 提供大小写转换、Header 值 token 匹配、数值解析、
 *          iovec 切片等底层解析工具，供内部模块使用。
 */

#ifndef GALAY_HTTP_PARSE_UTILS_H
#define GALAY_HTTP_PARSE_UTILS_H

#include "http_header.h"
#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>
#include <sys/uio.h>

namespace galay::http::detail
{

/**
 * @brief 将 ASCII 大写字母转换为小写
 * @param ch 输入字符
 * @return 转换后的字符
 */
inline char to_lower_ascii_char(char ch)
{
    if (ch >= 'A' && ch <= 'Z') {
        return static_cast<char>(ch + ('a' - 'A'));
    }
    return ch;
}

/**
 * @brief 将 ASCII 小写字母转换为大写
 * @param ch 输入字符
 * @return 转换后的字符
 */
inline char to_upper_ascii_char(char ch)
{
    if (ch >= 'a' && ch <= 'z') {
        return static_cast<char>(ch - ('a' - 'A'));
    }
    return ch;
}

/**
 * @brief RFC 9110 §5.6.2 token character (tchar) 查表判断
 */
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

inline constexpr auto kHttpTcharTable = make_http_tchar_table();

constexpr bool is_tchar(unsigned char ch) noexcept
{
    return kHttpTcharTable[ch];
}

constexpr bool is_tchar(char ch) noexcept
{
    return kHttpTcharTable[static_cast<unsigned char>(ch)];
}

/**
 * @brief 校验 HTTP chunked trailer 字段行（RFC 9112 §7.1.2）
 */
inline bool is_valid_chunk_trailer_line(std::string_view line) noexcept
{
    const size_t colon = line.find(':');
    if (colon == std::string_view::npos || colon == 0 || colon > 256) {
        return false;
    }
    for (size_t i = 0; i < colon; ++i) {
        if (!is_tchar(static_cast<unsigned char>(line[i]))) {
            return false;
        }
    }
    for (size_t i = colon + 1; i < line.size(); ++i) {
        if (is_invalid_field_byte(static_cast<unsigned char>(line[i]))) {
            return false;
        }
    }
    return true;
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

inline bool validate_percent_uri(std::string_view input) noexcept
{
    for (size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '\0') {
            return false;
        }
        if (input[i] != '%') {
            continue;
        }
        if (i + 1 >= input.size()) {
            return false;
        }
        if (input[i + 1] == 'u') {
            int code = 0;
            if (!decode_hex_chars(input, i + 2, 4, code) || code == 0) {
                return false;
            }
            char utf8[4];
            if (encode_utf8(code, utf8) == 0) {
                return false;
            }
            i += 5;
        } else {
            int byte_val = 0;
            if (!decode_hex_chars(input, i + 1, 2, byte_val) || byte_val == 0) {
                return false;
            }
            i += 2;
        }
    }
    return true;
}

inline bool append_decoded_uri(std::string_view input,
                               std::string& out,
                               bool convert_plus_to_space = false)
{
    for (size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '\0') {
            return false;
        }
        if (input[i] == '%') {
            if (i + 1 >= input.size()) {
                return false;
            }
            if (input[i + 1] == 'u') {
                int code = 0;
                if (!decode_hex_chars(input, i + 2, 4, code) || code == 0) {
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
                if (!decode_hex_chars(input, i + 1, 2, byte_val) || byte_val == 0) {
                    return false;
                }
                out.push_back(static_cast<char>(byte_val));
                i += 2;
            }
        } else if (convert_plus_to_space && input[i] == '+') {
            out.push_back(' ');
        } else {
            out.push_back(input[i]);
        }
    }
    return true;
}

/**
 * @brief 将 Unix 秒级时间戳格式化为 29 字节 RFC 9110 §5.6.7 IMF-fixdate ("Sun, 06 Nov 1994 08:49:37 GMT")
 * @return 年份在 [0, 9999] 且 unix_sec >= 0 时写入 out 并返回 true，越界返回 false
 */
inline bool format_rfc9110_date_29(std::time_t unix_sec, char out[29]) noexcept
{
    if (unix_sec < 0) {
        return false;
    }
    static constexpr const char kWeekdays[7][4] = {
        "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static constexpr const char kMonths[12][4] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

    int64_t sec = static_cast<int64_t>(unix_sec);
    int64_t days = sec / 86400;
    int64_t rem = sec % 86400;
    if (rem < 0) {
        rem += 86400;
        --days;
    }
    int64_t wday = (days + 4) % 7;
    if (wday < 0) {
        wday += 7;
    }

    const int64_t z = days + 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t y = static_cast<int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const unsigned day = doy - (153 * mp + 2) / 5 + 1;
    const unsigned month = mp < 10 ? mp + 3 : mp - 9;
    const int64_t year = y + (month <= 2 ? 1 : 0);
    if (year < 0 || year > 9999) {
        return false;
    }

    const unsigned hour = static_cast<unsigned>(rem / 3600);
    rem %= 3600;
    const unsigned minute = static_cast<unsigned>(rem / 60);
    const unsigned second = static_cast<unsigned>(rem % 60);

    std::memcpy(out, kWeekdays[wday], 3);
    out[3] = ',';
    out[4] = ' ';
    out[5] = static_cast<char>('0' + (day / 10));
    out[6] = static_cast<char>('0' + (day % 10));
    out[7] = ' ';
    std::memcpy(out + 8, kMonths[month - 1], 3);
    out[11] = ' ';
    out[12] = static_cast<char>('0' + ((year / 1000) % 10));
    out[13] = static_cast<char>('0' + ((year / 100) % 10));
    out[14] = static_cast<char>('0' + ((year / 10) % 10));
    out[15] = static_cast<char>('0' + (year % 10));
    out[16] = ' ';
    out[17] = static_cast<char>('0' + (hour / 10));
    out[18] = static_cast<char>('0' + (hour % 10));
    out[19] = ':';
    out[20] = static_cast<char>('0' + (minute / 10));
    out[21] = static_cast<char>('0' + (minute % 10));
    out[22] = ':';
    out[23] = static_cast<char>('0' + (second / 10));
    out[24] = static_cast<char>('0' + (second % 10));
    std::memcpy(out + 25, " GMT", 4);
    return true;
}

/**
 * @brief 忽略大小写比较两个 ASCII 字符串
 * @param lhs 左操作数
 * @param rhs 右操作数
 * @return 相等返回 true
 */
inline bool equals_ignore_case_ascii(std::string_view lhs, std::string_view rhs)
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

/**
 * @brief 检查 Header 值中是否包含指定 token（逗号分隔，忽略大小写）
 * @param value Header 值字符串
 * @param token 要查找的 token
 * @return 包含返回 true
 */
inline bool header_value_contains_token(std::string_view value, std::string_view token)
{
    if (value.empty() || token.empty()) {
        return false;
    }

    size_t start = 0;
    while (start < value.size()) {
        size_t end = value.find(',', start);
        if (end == std::string_view::npos) {
            end = value.size();
        }

        size_t left = start;
        while (left < end && is_ows(value[left])) {
            ++left;
        }
        size_t right = end;
        while (right > left && is_ows(value[right - 1])) {
            --right;
        }

        if (right > left && equals_ignore_case_ascii(value.substr(left, right - left), token)) {
            return true;
        }
        start = end + 1;
    }

    return false;
}

/**
 * @brief 校验 HTTP 响应 Transfer-Encoding 编码链（RFC 9112 §6.1 / §6.3）
 * @details chunked 最多只能出现一次；若出现 chunked，必须是最后一个编码 token。
 */
inline bool validate_response_transfer_encoding(std::string_view value, bool& is_chunked_out) noexcept
{
    is_chunked_out = false;
    size_t chunked_count = 0;
    size_t token_count = 0;
    bool last_is_chunked = false;

    size_t start = 0;
    while (start <= value.size()) {
        size_t end = value.find(',', start);
        if (end == std::string_view::npos) {
            end = value.size();
        }
        size_t left = start;
        while (left < end && is_ows(value[left])) {
            ++left;
        }
        size_t right = end;
        while (right > left && is_ows(value[right - 1])) {
            --right;
        }
        if (right > left) {
            ++token_count;
            const std::string_view tok = value.substr(left, right - left);
            if (equals_ignore_case_ascii(tok, "chunked")) {
                ++chunked_count;
                last_is_chunked = true;
            } else {
                last_is_chunked = false;
            }
        }
        if (end == value.size()) {
            break;
        }
        start = end + 1;
    }

    if (token_count == 0 || chunked_count > 1) {
        return false;
    }
    if (chunked_count == 1 && !last_is_chunked) {
        return false;
    }
    is_chunked_out = (chunked_count == 1);
    return true;
}

/**
 * @brief 宽松模式获取 Header 值指针
 * @param headers HeaderPair 对象
 * @param key 头部键名
 * @return 值指针，不存在时返回 nullptr
 */
inline const std::string* get_header_value_ptr_loose(const HeaderPair& headers, std::string_view key)
{
    return headers.get_value_ptr(key);
}

/**
 * @brief 严格解析字符串为 size_t（不允许多余字符）
 * @param input 输入字符串
 * @return 解析成功返回值，失败返回 std::nullopt
 */
inline std::optional<size_t> parse_size_t_strict(std::string_view input)
{
    input = trim_ows(input);
    if (input.empty()) {
        return std::nullopt;
    }

    size_t value = 0;
    const char* first = input.data();
    const char* last = first + input.size();
    auto [ptr, ec] = std::from_chars(first, last, value);
    if (ec != std::errc{} || ptr != last) {
        return std::nullopt;
    }
    return value;
}

template <size_t N = 4>
inline std::span<const iovec> slice_iovecs_view(std::span<const iovec> iovecs,
                                                size_t skip_bytes,
                                                std::array<iovec, N>& scratch,
                                                std::vector<iovec>& overflow)
{
    if (skip_bytes == 0) {
        return iovecs;
    }
    if (iovecs.size() <= N) {
        size_t count = 0;
        size_t skip = skip_bytes;
        for (const auto& iov : iovecs) {
            if (skip >= iov.iov_len) {
                skip -= iov.iov_len;
                continue;
            }
            const char* base = static_cast<const char*>(iov.iov_base);
            scratch[count++] = iovec{const_cast<char*>(base + skip), iov.iov_len - skip};
            skip = 0;
        }
        return std::span<const iovec>(scratch.data(), count);
    }
    overflow.clear();
    overflow.reserve(iovecs.size());
    size_t skip = skip_bytes;
    for (const auto& iov : iovecs) {
        if (skip >= iov.iov_len) {
            skip -= iov.iov_len;
            continue;
        }
        const char* base = static_cast<const char*>(iov.iov_base);
        overflow.push_back(iovec{const_cast<char*>(base + skip), iov.iov_len - skip});
        skip = 0;
    }
    return std::span<const iovec>(overflow.data(), overflow.size());
}

/**
 * @brief 宽松模式移除 Header（尝试多种大小写变体）
 * @param headers HeaderPair 对象
 * @param key 头部键名
 * @return 无返回值
 * @details 依次尝试原始键名、全小写、全大写、首字母大写等形式进行移除
 */
inline void remove_header_pair_loose(HeaderPair& headers, std::string_view key)
{
    (void)headers.remove_header_pair(key);
}

} // namespace galay::http::detail

#endif // GALAY_HTTP_PARSE_UTILS_H
