/**
 * @file etcd_internal.h
 * @brief etcd 客户端内部工具函数集
 * @author galay-etcd
 * @version 1.0.0
 *
 * @details 提供 etcd 客户端内部使用的辅助函数，包括：
 *          - JSON 解析与字段提取（基于 serde 模块，零热路径错误上下文构造）
 *          - 单缓冲区直写 Base64 + JSON + HTTP POST 报文编码
 *          - 端点地址解析
 *          - etcd v3 REST API 请求体构建与鉴权辅助
 *          - etcd v3 REST API 响应体解析与 Watch 事件流解析
 *          这些函数仅供内部实现使用，不对外暴露。
 */

#ifndef GALAY_ETCD_INTERNAL_H
#define GALAY_ETCD_INTERNAL_H

#include "etcd_error.h"
#include "etcd_types.h"
#include "etcd_value.h"

#include "../../galay-utils/encoding/base64.hpp"
#include <serde/json/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace galay::etcd::internal
{

inline std::string_view trim_ascii(std::string_view value)
{
    size_t begin = 0;
    while (begin < value.size() && std::isspace(static_cast<unsigned char>(value[begin]))) {
        ++begin;
    }
    size_t end = value.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1]))) {
        --end;
    }
    return value.substr(begin, end - begin);
}

inline char to_lower_ascii(char ch)
{
    return static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
}

inline bool equals_ascii_ignore_case(std::string_view lhs, std::string_view rhs)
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

inline bool contains_ascii_substring_ignore_case(std::string_view haystack,
                                                 std::string_view needle) noexcept
{
    if (needle.empty()) {
        return true;
    }
    if (haystack.size() < needle.size()) {
        return false;
    }
    const size_t limit = haystack.size() - needle.size();
    for (size_t i = 0; i <= limit; ++i) {
        if (equals_ascii_ignore_case(haystack.substr(i, needle.size()), needle)) {
            return true;
        }
    }
    return false;
}

/**
 * @brief 判断逗号分隔的 HTTP 头 token 中是否包含目标值
 * @param value HTTP 头值
 * @param needle 目标 token
 * @return 忽略 ASCII 大小写命中完整 token 时返回 true
 */
inline bool contains_ascii_token_ignore_case(std::string_view value, std::string_view needle)
{
    while (!value.empty()) {
        const size_t comma = value.find(',');
        const std::string_view token = trim_ascii(value.substr(0, comma));
        if (equals_ascii_ignore_case(token, needle)) {
            return true;
        }
        if (comma == std::string_view::npos) {
            return false;
        }
        value.remove_prefix(comma + 1);
    }
    return false;
}

inline bool has_invalid_header_chars(std::string_view value) noexcept
{
    for (unsigned char ch : value) {
        if (ch == '\r' || ch == '\n' || ch == '\0') {
            return true;
        }
    }
    return false;
}

inline std::string_view trim_leading_slash_view(std::string_view path) noexcept
{
    while (!path.empty() && path.front() == '/') {
        path.remove_prefix(1);
    }
    return path;
}

inline std::optional<int64_t> parse_signed_int(std::string_view value)
{
    if (value.empty()) {
        return std::nullopt;
    }
    int64_t parsed = 0;
    const char* begin = value.data();
    const char* end = value.data() + value.size();
    auto [ptr, ec] = std::from_chars(begin, end, parsed);
    if (ec != std::errc() || ptr != end) {
        return std::nullopt;
    }
    return parsed;
}

inline std::optional<int64_t> as_int64(const json::Json& element)
{
    auto int64_result = element.as_int64();
    if (int64_result.has_value()) {
        return int64_result.value();
    }

    auto uint64_result = element.as_uint64();
    if (uint64_result.has_value()) {
        const uint64_t value = uint64_result.value();
        if (value <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            return static_cast<int64_t>(value);
        }
    }

    auto string_result = element.as_string();
    if (string_result.has_value()) {
        return parse_signed_int(string_result.value());
    }
    return std::nullopt;
}

inline std::optional<int64_t> find_int_field(const json::Json& object, std::string_view field)
{
    const json::Json field_value = object.at(field);
    if (!field_value.valid()) {
        return std::nullopt;
    }
    return as_int64(field_value);
}

inline std::optional<std::string_view> find_string_view_field(const json::Json& object,
                                                              std::string_view field)
{
    const json::Json field_value = object.at(field);
    if (!field_value.valid()) {
        return std::nullopt;
    }
    auto string_result = field_value.as_string();
    if (!string_result.has_value()) {
        return std::nullopt;
    }
    return string_result.value();
}

inline std::optional<std::string> find_string_field(const json::Json& object, std::string_view field)
{
    auto view = find_string_view_field(object, field);
    if (!view.has_value()) {
        return std::nullopt;
    }
    return std::string(*view);
}

inline EtcdError make_json_parse_error(std::string_view context, std::string_view message)
{
    std::string full;
    full.reserve(context.size() + 2 + message.size());
    full.append(context);
    full.append(": ");
    full.append(message);
    return EtcdError(EtcdErrorType::kParse, std::move(full));
}

inline EtcdError make_json_parse_error(std::string_view context,
                                       std::string_view subcontext,
                                       std::string_view message)
{
    std::string full;
    full.reserve(context.size() + subcontext.size() + 2 + message.size());
    full.append(context);
    full.append(subcontext);
    full.append(": ");
    full.append(message);
    return EtcdError(EtcdErrorType::kParse, std::move(full));
}

inline std::optional<json::Json> parse_json_object(
    std::string_view body,
    json::Parser& parser,
    EtcdError* parse_error,
    std::string_view context)
{
    auto doc_result = parser.parse(body);
    if (!doc_result.has_value()) {
        if (parse_error != nullptr) {
            *parse_error = make_json_parse_error(context, doc_result.error());
        }
        return std::nullopt;
    }

    const json::Json& doc = doc_result.value();
    if (!doc.is_object()) {
        if (parse_error != nullptr) {
            *parse_error = make_json_parse_error(context, "JSON value is not an object");
        }
        return std::nullopt;
    }

    return doc;
}

inline std::string normalize_api_prefix(std::string prefix)
{
    if (prefix.empty()) {
        return "/v3";
    }
    if (prefix.front() != '/') {
        prefix.insert(prefix.begin(), '/');
    }
    while (prefix.size() > 1 && prefix.back() == '/') {
        prefix.pop_back();
    }
    return prefix;
}

[[nodiscard]] constexpr size_t base64_encoded_size(size_t raw_len) noexcept
{
    constexpr size_t kMaxRaw = (std::numeric_limits<size_t>::max() / 4) * 3 - 2;
    if (raw_len > kMaxRaw) {
        return 0;
    }
    return ((raw_len + 2) / 3) * 4;
}

inline void append_base64_bytes(std::string& out, const uint8_t* bytes, size_t len)
{
    galay::utils::Base64Util::base64_encode_append(out, bytes, len, false);
}

inline void append_base64_raw(std::string& out, std::string_view data)
{
    append_base64_bytes(out, reinterpret_cast<const uint8_t*>(data.data()), data.size());
}

[[nodiscard]] inline std::optional<size_t> find_prefix_increment_index(std::string_view key) noexcept
{
    for (size_t idx = key.size(); idx > 0; --idx) {
        if (static_cast<unsigned char>(key[idx - 1]) < 0xFFu) {
            return idx - 1;
        }
    }
    return std::nullopt;
}

[[nodiscard]] inline size_t prefix_range_end_base64_size(std::string_view key) noexcept
{
    const auto inc_idx = find_prefix_increment_index(key);
    if (!inc_idx.has_value()) {
        return 4; // "\0" -> "AA=="
    }
    return base64_encoded_size(*inc_idx + 1);
}

inline void append_prefix_range_end_base64(std::string& out, std::string_view key)
{
    const auto inc_idx = find_prefix_increment_index(key);
    if (!inc_idx.has_value()) {
        out.append("AA==", 4);
        return;
    }

    const size_t total_len = *inc_idx + 1;
    const size_t full_prefix_triples = (*inc_idx / 3) * 3;
    if (full_prefix_triples > 0) {
        append_base64_bytes(
            out,
            reinterpret_cast<const uint8_t*>(key.data()),
            full_prefix_triples);
    }

    std::array<uint8_t, 3> tail{};
    const size_t tail_len = total_len - full_prefix_triples;
    for (size_t i = 0; i + 1 < tail_len; ++i) {
        tail[i] = static_cast<uint8_t>(key[full_prefix_triples + i]);
    }
    tail[tail_len - 1] = static_cast<uint8_t>(static_cast<unsigned char>(key[*inc_idx]) + 1u);
    append_base64_bytes(out, tail.data(), tail_len);
}

inline std::string encode_base64(std::string_view data)
{
    std::string out;
    out.reserve(base64_encoded_size(data.size()));
    append_base64_raw(out, data);
    return out;
}

inline std::optional<std::string> decode_base64(std::string_view data)
{
    auto decoded = galay::utils::Base64Util::base64_decode_expected(data);
    if (!decoded) {
        return std::nullopt;
    }
    return std::move(*decoded);
}

[[nodiscard]] inline std::string_view format_int64_stack(int64_t value,
                                                         char (&buffer)[24]) noexcept
{
    auto [ptr, ec] = std::to_chars(buffer, buffer + sizeof(buffer), value);
    if (ec != std::errc{}) {
        buffer[0] = '0';
        return std::string_view(buffer, 1);
    }
    return std::string_view(buffer, static_cast<size_t>(ptr - buffer));
}

[[nodiscard]] inline std::string_view format_size_stack(size_t value,
                                                        char (&buffer)[24]) noexcept
{
    auto [ptr, ec] = std::to_chars(buffer, buffer + sizeof(buffer), value);
    if (ec != std::errc{}) {
        buffer[0] = '0';
        return std::string_view(buffer, 1);
    }
    return std::string_view(buffer, static_cast<size_t>(ptr - buffer));
}

struct ParsedEndpoint
{
    std::string host;      ///< 主机名或 IP 地址
    uint16_t port = 0;     ///< 端口号
    bool secure = false;   ///< 是否为 HTTPS 连接
    bool ipv6 = false;     ///< 是否为 IPv6 地址
};

inline std::expected<ParsedEndpoint, std::string> parse_endpoint(const std::string& endpoint)
{
    constexpr std::string_view kHttpPrefix = "http://";
    constexpr std::string_view kHttpsPrefix = "https://";

    ParsedEndpoint parsed;
    std::string_view rest;
    if (endpoint.size() >= kHttpPrefix.size() &&
        std::equal(kHttpPrefix.begin(), kHttpPrefix.end(), endpoint.begin(), [](char lhs, char rhs) {
            return std::tolower(static_cast<unsigned char>(lhs)) ==
                std::tolower(static_cast<unsigned char>(rhs));
        })) {
        rest = std::string_view(endpoint).substr(kHttpPrefix.size());
        parsed.secure = false;
    } else if (endpoint.size() >= kHttpsPrefix.size() &&
               std::equal(kHttpsPrefix.begin(), kHttpsPrefix.end(), endpoint.begin(), [](char lhs, char rhs) {
                   return std::tolower(static_cast<unsigned char>(lhs)) ==
                       std::tolower(static_cast<unsigned char>(rhs));
               })) {
        rest = std::string_view(endpoint).substr(kHttpsPrefix.size());
        parsed.secure = true;
    } else {
        return std::unexpected("invalid endpoint: " + endpoint);
    }

    std::string_view host;
    std::string_view port_text;
    if (rest.starts_with('[')) {
        const size_t closing = rest.find(']');
        if (closing == std::string_view::npos || closing == 1) {
            return std::unexpected("invalid endpoint: " + endpoint);
        }
        host = rest.substr(1, closing - 1);
        parsed.ipv6 = true;
        rest.remove_prefix(closing + 1);
    } else {
        const size_t host_end = rest.find_first_of(":/");
        host = rest.substr(0, host_end);
        if (host.empty()) {
            return std::unexpected("invalid endpoint: " + endpoint);
        }
        rest.remove_prefix(host_end == std::string_view::npos ? rest.size() : host_end);
    }

    if (std::any_of(host.begin(), host.end(), [](const char ch) {
            const auto byte = static_cast<unsigned char>(ch);
            return byte <= 0x20 || byte == 0x7F;
        })) {
        return std::unexpected("invalid endpoint: " + endpoint);
    }

    if (rest.starts_with(':')) {
        rest.remove_prefix(1);
        const size_t port_end = rest.find('/');
        port_text = rest.substr(0, port_end);
        if (port_text.empty() ||
            !std::all_of(port_text.begin(), port_text.end(), [](const unsigned char ch) {
                return std::isdigit(ch) != 0;
            })) {
            return std::unexpected("invalid endpoint: " + endpoint);
        }
        rest.remove_prefix(port_end == std::string_view::npos ? rest.size() : port_end);
    }

    if (!rest.empty() && !rest.starts_with('/')) {
        return std::unexpected("invalid endpoint: " + endpoint);
    }
    parsed.host = std::string(host);

    int port = parsed.secure ? 443 : 80;
    if (!port_text.empty()) {
        const char* begin = port_text.data();
        const char* end = begin + port_text.size();
        const auto converted = std::from_chars(begin, end, port);
        if (converted.ec != std::errc{} || converted.ptr != end) {
            return std::unexpected("invalid endpoint port: " + endpoint);
        }
        if (port <= 0 || port > 65535) {
            return std::unexpected("endpoint port out of range: " + endpoint);
        }
    }
    parsed.port = static_cast<uint16_t>(port);
    return parsed;
}

inline std::string build_host_header(const std::string& host, uint16_t port, bool ipv6)
{
    if (ipv6) {
        return "[" + host + "]:" + std::to_string(port);
    }
    return host + ":" + std::to_string(port);
}

inline json::Parser& thread_local_json_parser()
{
    thread_local json::Parser parser;
    return parser;
}

inline std::optional<EtcdError> extract_etcd_error_envelope(const json::Json& root)
{
    if (const json::Json error_field = root.at("error"); error_field.valid()) {
        if (error_field.is_object()) {
            const auto code = find_int_field(error_field, "grpc_code")
                .or_else([&] { return find_int_field(error_field, "code"); });
            const std::string message =
                find_string_field(error_field, "message")
                    .or_else([&] { return find_string_field(error_field, "error"); })
                    .value_or("etcd server stream error");
            if (code.has_value()) {
                return EtcdError(
                    EtcdErrorType::kServer,
                    "code=" + std::to_string(*code) + ", message=" + message);
            }
            return EtcdError(EtcdErrorType::kServer, message);
        }
        if (auto err_str = error_field.as_string(); err_str.has_value() && !err_str->empty()) {
            const auto code = find_int_field(root, "code");
            if (code.has_value()) {
                return EtcdError(
                    EtcdErrorType::kServer,
                    "code=" + std::to_string(*code) + ", message=" + std::string(*err_str));
            }
            return EtcdError(EtcdErrorType::kServer, std::string(*err_str));
        }
    }

    if (auto error_code = find_int_field(root, "code");
        error_code.has_value() && error_code.value() != 0) {
        const std::string message =
            find_string_field(root, "message")
                .or_else([&] { return find_string_field(root, "error"); })
                .value_or("etcd server returned error");
        return EtcdError(
            EtcdErrorType::kServer,
            "code=" + std::to_string(error_code.value()) + ", message=" + message);
    }

    return std::nullopt;
}

inline std::expected<json::Json, EtcdError> parse_etcd_success_object(
    std::string_view body,
    std::string_view context)
{
    EtcdError parse_error(EtcdErrorType::kSuccess);
    auto root = parse_json_object(body, thread_local_json_parser(), &parse_error, context);
    if (!root.has_value()) {
        return std::unexpected(std::move(parse_error));
    }

    if (auto server_err = extract_etcd_error_envelope(root.value()); server_err.has_value()) {
        return std::unexpected(std::move(*server_err));
    }

    return root.value();
}

inline std::expected<EtcdKeyValue, EtcdError> parse_kv_object(
    const json::Json& kv_object,
    std::string_view context)
{
    const auto encoded_key = find_string_view_field(kv_object, "key");
    if (!encoded_key.has_value()) {
        return std::unexpected(make_json_parse_error(context, "missing key in kv item"));
    }

    auto decoded_key = decode_base64(*encoded_key);
    if (!decoded_key.has_value()) {
        return std::unexpected(make_json_parse_error(context, "failed to decode base64 key"));
    }

    const auto encoded_value = find_string_view_field(kv_object, "value").value_or(std::string_view{});
    auto decoded_value = decode_base64(encoded_value);
    if (!decoded_value.has_value()) {
        return std::unexpected(make_json_parse_error(context, "failed to decode base64 value"));
    }

    EtcdKeyValue item;
    item.key = std::move(*decoded_key);
    item.value = std::move(*decoded_value);
    item.create_revision = find_int_field(kv_object, "create_revision").value_or(0);
    item.mod_revision = find_int_field(kv_object, "mod_revision").value_or(0);
    item.version = find_int_field(kv_object, "version").value_or(0);
    item.lease = find_int_field(kv_object, "lease").value_or(0);
    return item;
}

inline std::expected<std::vector<EtcdKeyValue>, EtcdError> parse_kvs_from_object(
    const json::Json& object,
    std::string_view context)
{
    const json::Json kvs_field = object.at("kvs");
    if (!kvs_field.valid()) {
        return std::vector<EtcdKeyValue>{};
    }

    if (!kvs_field.is_array()) {
        return std::unexpected(
            make_json_parse_error(context, ".kvs as array", "JSON value is not an array"));
    }

    std::vector<EtcdKeyValue> kvs;
    kvs.reserve(kvs_field.size());

    for (size_t index = 0; index < kvs_field.size(); ++index) {
        const json::Json kv_element = kvs_field.at(index);
        if (!kv_element.is_object()) {
            return std::unexpected(
                make_json_parse_error(context, ".kv item as object", "JSON value is not an object"));
        }

        auto parsed_kv = parse_kv_object(kv_element, context);
        if (!parsed_kv.has_value()) {
            return std::unexpected(parsed_kv.error());
        }
        kvs.push_back(std::move(parsed_kv.value()));
    }

    return kvs;
}

inline json::stream::StreamWriter make_json_writer(std::string& out)
{
    return json::stream::StreamWriter{[&out](std::string_view text) -> json::result<void> {
        out.append(text);
        return {};
    }};
}

// ---- Single-buffer direct JSON + Base64 + HTTP encoders (E-PERF-1) ----

template <typename BodyWriterFn>
inline void serialize_post_with_body_writer(
    std::string& out,
    std::string_view api_prefix,
    std::string_view api_path,
    std::string_view host_header,
    bool keepalive,
    std::string_view auth_token,
    size_t exact_body_size,
    BodyWriterFn&& write_body)
{
    const std::string_view rel_path = trim_leading_slash_view(api_path);
    const std::string_view conn_val = keepalive ? "keep-alive" : "close";
    const bool include_auth = !auth_token.empty() && !has_invalid_header_chars(auth_token);

    char len_buf[24];
    const std::string_view len_str = format_size_stack(exact_body_size, len_buf);

    // "POST " (5) + api_prefix + "/" (1) + rel_path + " HTTP/1.1\r\n" (11)
    // + "Host: " (6) + host_header + "\r\n" (2)
    // + "Accept: application/json\r\n" (26)
    // + "Connection: " (12) + conn_val + "\r\n" (2)
    // + ["Authorization: " (15) + auth_token + "\r\n" (2)]
    // + "Content-Type: application/json\r\n" (32)
    // + "Content-Length: " (16) + len_str + "\r\n\r\n" (4)
    const size_t header_size =
        5 + api_prefix.size() + 1 + rel_path.size() + 11 +
        6 + host_header.size() + 2 +
        26 +
        12 + conn_val.size() + 2 +
        (include_auth ? (15 + auth_token.size() + 2) : 0) +
        32 +
        16 + len_str.size() + 4;

    out.clear();
    out.reserve(header_size + exact_body_size);

    out.append("POST ", 5);
    out.append(api_prefix);
    out.push_back('/');
    out.append(rel_path);
    out.append(" HTTP/1.1\r\nHost: ", 17);
    out.append(host_header);
    out.append("\r\nAccept: application/json\r\nConnection: ", 40);
    out.append(conn_val);
    if (include_auth) {
        out.append("\r\nAuthorization: ", 17);
        out.append(auth_token);
    }
    out.append("\r\nContent-Type: application/json\r\nContent-Length: ", 50);
    out.append(len_str);
    out.append("\r\n\r\n", 4);

    write_body(out);
}

inline void serialize_post_raw_body(
    std::string& out,
    std::string_view api_prefix,
    std::string_view api_path,
    std::string_view host_header,
    bool keepalive,
    std::string_view auth_token,
    std::string_view body)
{
    serialize_post_with_body_writer(
        out,
        api_prefix,
        api_path,
        host_header,
        keepalive,
        auth_token,
        body.size(),
        [body](std::string& dst) { dst.append(body); });
}

inline std::expected<size_t, EtcdError> compute_put_body_size(
    std::string_view key,
    std::string_view value,
    std::optional<int64_t> lease_id,
    std::string_view lease_digits)
{
    if (key.empty()) {
        return std::unexpected(EtcdError(EtcdErrorType::kInvalidParam, "key must not be empty"));
    }
    if (lease_id.has_value() && lease_id.value() <= 0) {
        return std::unexpected(EtcdError(EtcdErrorType::kInvalidParam, "lease id must be positive"));
    }
    // {"key":"...","value":"..."} -> 8 + k + 11 + v + 2 = 21 + k + v
    size_t size = 21 + base64_encoded_size(key.size()) + base64_encoded_size(value.size());
    if (lease_id.has_value()) {
        // ","lease":"... -> 11 + digits
        size += 11 + lease_digits.size();
    }
    return size;
}

inline void append_put_body_unchecked(
    std::string& out,
    std::string_view key,
    std::string_view value,
    bool has_lease,
    std::string_view lease_digits)
{
    out.append("{\"key\":\"", 8);
    append_base64_raw(out, key);
    out.append("\",\"value\":\"", 11);
    append_base64_raw(out, value);
    if (has_lease) {
        out.append("\",\"lease\":\"", 11);
        out.append(lease_digits);
    }
    out.append("\"}", 2);
}

inline std::expected<std::string, EtcdError> build_put_request_body(
    std::string_view key,
    std::string_view value,
    std::optional<int64_t> lease_id = std::nullopt)
{
    char lease_buf[24];
    const std::string_view lease_digits = lease_id.has_value()
        ? format_int64_stack(*lease_id, lease_buf)
        : std::string_view{};
    auto exact_size = compute_put_body_size(key, value, lease_id, lease_digits);
    if (!exact_size.has_value()) {
        return std::unexpected(exact_size.error());
    }
    std::string body;
    body.reserve(*exact_size);
    append_put_body_unchecked(body, key, value, lease_id.has_value(), lease_digits);
    return body;
}

inline std::expected<void, EtcdError> serialize_put_http_request(
    std::string& out,
    std::string_view api_prefix,
    std::string_view host_header,
    bool keepalive,
    std::string_view auth_token,
    std::string_view key,
    std::string_view value,
    std::optional<int64_t> lease_id = std::nullopt)
{
    char lease_buf[24];
    const std::string_view lease_digits = lease_id.has_value()
        ? format_int64_stack(*lease_id, lease_buf)
        : std::string_view{};
    auto exact_size = compute_put_body_size(key, value, lease_id, lease_digits);
    if (!exact_size.has_value()) {
        return std::unexpected(exact_size.error());
    }
    serialize_post_with_body_writer(
        out,
        api_prefix,
        "kv/put",
        host_header,
        keepalive,
        auth_token,
        *exact_size,
        [key, value, has_lease = lease_id.has_value(), lease_digits](std::string& dst) {
            append_put_body_unchecked(dst, key, value, has_lease, lease_digits);
        });
    return {};
}

inline std::expected<size_t, EtcdError> compute_get_body_size(
    std::string_view key,
    bool prefix,
    std::optional<int64_t> limit,
    std::string_view limit_digits)
{
    if (key.empty()) {
        return std::unexpected(EtcdError(EtcdErrorType::kInvalidParam, "key must not be empty"));
    }
    if (limit.has_value() && limit.value() <= 0) {
        return std::unexpected(EtcdError(EtcdErrorType::kInvalidParam, "limit must be positive"));
    }
    // {"key":"..."} -> 8 + k + 2 = 10 + k
    size_t size = 10 + base64_encoded_size(key.size());
    if (prefix) {
        // ,"range_end":"..." -> 14 + r + 1 = 15 + r
        size += 15 + prefix_range_end_base64_size(key);
    }
    if (limit.has_value()) {
        // ,"limit":<digits> -> 9 + digits
        size += 9 + limit_digits.size();
    }
    return size;
}

inline void append_get_body_unchecked(
    std::string& out,
    std::string_view key,
    bool prefix,
    bool has_limit,
    std::string_view limit_digits)
{
    out.append("{\"key\":\"", 8);
    append_base64_raw(out, key);
    out.push_back('"');
    if (prefix) {
        out.append(",\"range_end\":\"", 14);
        append_prefix_range_end_base64(out, key);
        out.push_back('"');
    }
    if (has_limit) {
        out.append(",\"limit\":", 9);
        out.append(limit_digits);
    }
    out.push_back('}');
}

inline std::expected<std::string, EtcdError> build_get_request_body(
    std::string_view key,
    bool prefix = false,
    std::optional<int64_t> limit = std::nullopt)
{
    char limit_buf[24];
    const std::string_view limit_digits = limit.has_value()
        ? format_int64_stack(*limit, limit_buf)
        : std::string_view{};
    auto exact_size = compute_get_body_size(key, prefix, limit, limit_digits);
    if (!exact_size.has_value()) {
        return std::unexpected(exact_size.error());
    }
    std::string body;
    body.reserve(*exact_size);
    append_get_body_unchecked(body, key, prefix, limit.has_value(), limit_digits);
    return body;
}

inline std::expected<void, EtcdError> serialize_get_http_request(
    std::string& out,
    std::string_view api_prefix,
    std::string_view host_header,
    bool keepalive,
    std::string_view auth_token,
    std::string_view key,
    bool prefix = false,
    std::optional<int64_t> limit = std::nullopt)
{
    char limit_buf[24];
    const std::string_view limit_digits = limit.has_value()
        ? format_int64_stack(*limit, limit_buf)
        : std::string_view{};
    auto exact_size = compute_get_body_size(key, prefix, limit, limit_digits);
    if (!exact_size.has_value()) {
        return std::unexpected(exact_size.error());
    }
    serialize_post_with_body_writer(
        out,
        api_prefix,
        "kv/range",
        host_header,
        keepalive,
        auth_token,
        *exact_size,
        [key, prefix, has_limit = limit.has_value(), limit_digits](std::string& dst) {
            append_get_body_unchecked(dst, key, prefix, has_limit, limit_digits);
        });
    return {};
}

inline std::expected<size_t, EtcdError> compute_delete_body_size(
    std::string_view key,
    bool prefix)
{
    if (key.empty()) {
        return std::unexpected(EtcdError(EtcdErrorType::kInvalidParam, "key must not be empty"));
    }
    size_t size = 10 + base64_encoded_size(key.size());
    if (prefix) {
        size += 15 + prefix_range_end_base64_size(key);
    }
    return size;
}

inline void append_delete_body_unchecked(std::string& out, std::string_view key, bool prefix)
{
    out.append("{\"key\":\"", 8);
    append_base64_raw(out, key);
    out.push_back('"');
    if (prefix) {
        out.append(",\"range_end\":\"", 14);
        append_prefix_range_end_base64(out, key);
        out.push_back('"');
    }
    out.push_back('}');
}

inline std::expected<std::string, EtcdError> build_delete_request_body(
    std::string_view key,
    bool prefix = false)
{
    auto exact_size = compute_delete_body_size(key, prefix);
    if (!exact_size.has_value()) {
        return std::unexpected(exact_size.error());
    }
    std::string body;
    body.reserve(*exact_size);
    append_delete_body_unchecked(body, key, prefix);
    return body;
}

inline std::expected<void, EtcdError> serialize_delete_http_request(
    std::string& out,
    std::string_view api_prefix,
    std::string_view host_header,
    bool keepalive,
    std::string_view auth_token,
    std::string_view key,
    bool prefix = false)
{
    auto exact_size = compute_delete_body_size(key, prefix);
    if (!exact_size.has_value()) {
        return std::unexpected(exact_size.error());
    }
    serialize_post_with_body_writer(
        out,
        api_prefix,
        "kv/deleterange",
        host_header,
        keepalive,
        auth_token,
        *exact_size,
        [key, prefix](std::string& dst) { append_delete_body_unchecked(dst, key, prefix); });
    return {};
}

inline std::expected<std::string, EtcdError> build_lease_grant_request_body(int64_t ttl_seconds)
{
    if (ttl_seconds <= 0) {
        return std::unexpected(EtcdError(EtcdErrorType::kInvalidParam, "ttl must be positive"));
    }
    char ttl_buf[24];
    const std::string_view ttl_digits = format_int64_stack(ttl_seconds, ttl_buf);
    std::string body;
    body.reserve(8 + ttl_digits.size());
    body.append("{\"TTL\":", 7);
    body.append(ttl_digits);
    body.push_back('}');
    return body;
}

inline std::expected<void, EtcdError> serialize_lease_grant_http_request(
    std::string& out,
    std::string_view api_prefix,
    std::string_view host_header,
    bool keepalive,
    std::string_view auth_token,
    int64_t ttl_seconds)
{
    if (ttl_seconds <= 0) {
        return std::unexpected(EtcdError(EtcdErrorType::kInvalidParam, "ttl must be positive"));
    }
    char ttl_buf[24];
    const std::string_view ttl_digits = format_int64_stack(ttl_seconds, ttl_buf);
    serialize_post_with_body_writer(
        out,
        api_prefix,
        "lease/grant",
        host_header,
        keepalive,
        auth_token,
        8 + ttl_digits.size(),
        [ttl_digits](std::string& dst) {
            dst.append("{\"TTL\":", 7);
            dst.append(ttl_digits);
            dst.push_back('}');
        });
    return {};
}

inline std::expected<std::string, EtcdError> build_lease_keep_alive_request_body(int64_t lease_id)
{
    if (lease_id <= 0) {
        return std::unexpected(EtcdError(EtcdErrorType::kInvalidParam, "lease id must be positive"));
    }
    char id_buf[24];
    const std::string_view id_digits = format_int64_stack(lease_id, id_buf);
    std::string body;
    body.reserve(9 + id_digits.size());
    body.append("{\"ID\":\"", 7);
    body.append(id_digits);
    body.append("\"}", 2);
    return body;
}

inline std::expected<std::string, EtcdError> build_lease_revoke_request_body(int64_t lease_id)
{
    return build_lease_keep_alive_request_body(lease_id);
}

inline std::expected<void, EtcdError> serialize_lease_id_http_request(
    std::string& out,
    std::string_view api_prefix,
    std::string_view api_path,
    std::string_view host_header,
    bool keepalive,
    std::string_view auth_token,
    int64_t lease_id)
{
    if (lease_id <= 0) {
        return std::unexpected(EtcdError(EtcdErrorType::kInvalidParam, "lease id must be positive"));
    }
    char id_buf[24];
    const std::string_view id_digits = format_int64_stack(lease_id, id_buf);
    serialize_post_with_body_writer(
        out,
        api_prefix,
        api_path,
        host_header,
        keepalive,
        auth_token,
        9 + id_digits.size(),
        [id_digits](std::string& dst) {
            dst.append("{\"ID\":\"", 7);
            dst.append(id_digits);
            dst.append("\"}", 2);
        });
    return {};
}

inline std::expected<size_t, EtcdError> compute_watch_body_size(
    std::string_view key,
    const EtcdWatchOptions& options,
    std::string_view rev_digits)
{
    if (key.empty()) {
        return std::unexpected(EtcdError(EtcdErrorType::kInvalidParam, "key must not be empty"));
    }
    if (options.start_revision.has_value() && options.start_revision.value() <= 0) {
        return std::unexpected(
            EtcdError(EtcdErrorType::kInvalidParam, "watch start_revision must be positive"));
    }
    // {"create_request":{"key":"..."}} -> 26 + k + 3 = 29 + k
    size_t size = 29 + base64_encoded_size(key.size());
    if (options.prefix) {
        size += 15 + prefix_range_end_base64_size(key);
    }
    if (options.start_revision.has_value()) {
        // ,"start_revision":"..." -> 20 + digits
        size += 20 + rev_digits.size();
    }
    if (options.prev_kv) {
        // ,"prev_kv":true -> 15
        size += 15;
    }
    if (options.progress_notify) {
        // ,"progress_notify":true -> 23
        size += 23;
    }
    return size;
}

inline void append_watch_body_unchecked(
    std::string& out,
    std::string_view key,
    const EtcdWatchOptions& options,
    std::string_view rev_digits)
{
    out.append("{\"create_request\":{\"key\":\"", 26);
    append_base64_raw(out, key);
    out.push_back('"');
    if (options.prefix) {
        out.append(",\"range_end\":\"", 14);
        append_prefix_range_end_base64(out, key);
        out.push_back('"');
    }
    if (options.start_revision.has_value()) {
        out.append(",\"start_revision\":\"", 19);
        out.append(rev_digits);
        out.push_back('"');
    }
    if (options.prev_kv) {
        out.append(",\"prev_kv\":true", 15);
    }
    if (options.progress_notify) {
        out.append(",\"progress_notify\":true", 23);
    }
    out.append("}}", 2);
}

inline std::expected<std::string, EtcdError> build_watch_request_body(
    std::string_view key,
    const EtcdWatchOptions& options = {})
{
    char rev_buf[24];
    const std::string_view rev_digits = options.start_revision.has_value()
        ? format_int64_stack(*options.start_revision, rev_buf)
        : std::string_view{};
    auto exact_size = compute_watch_body_size(key, options, rev_digits);
    if (!exact_size.has_value()) {
        return std::unexpected(exact_size.error());
    }
    std::string body;
    body.reserve(*exact_size);
    append_watch_body_unchecked(body, key, options, rev_digits);
    return body;
}

inline std::expected<void, EtcdError> serialize_watch_http_request(
    std::string& out,
    std::string_view api_prefix,
    std::string_view host_header,
    bool keepalive,
    std::string_view auth_token,
    std::string_view key,
    const EtcdWatchOptions& options = {})
{
    char rev_buf[24];
    const std::string_view rev_digits = options.start_revision.has_value()
        ? format_int64_stack(*options.start_revision, rev_buf)
        : std::string_view{};
    auto exact_size = compute_watch_body_size(key, options, rev_digits);
    if (!exact_size.has_value()) {
        return std::unexpected(exact_size.error());
    }
    serialize_post_with_body_writer(
        out,
        api_prefix,
        "watch",
        host_header,
        keepalive,
        auth_token,
        *exact_size,
        [key, &options, rev_digits](std::string& dst) {
            append_watch_body_unchecked(dst, key, options, rev_digits);
        });
    return {};
}

inline std::expected<size_t, EtcdError> compute_txn_body_size(
    std::span<const PipelineOp> operations)
{
    if (operations.empty()) {
        return std::unexpected(
            EtcdError(EtcdErrorType::kInvalidParam, "pipeline operations must not be empty"));
    }

    // {"compare":[],"success":[...],"failure":[]} -> 25 + items + 15 = 40 + items
    size_t size = 40;
    for (size_t idx = 0; idx < operations.size(); ++idx) {
        const auto& op = operations[idx];
        if (op.key.empty()) {
            return std::unexpected(
                EtcdError(EtcdErrorType::kInvalidParam, "pipeline op key must not be empty"));
        }
        if (op.limit.has_value() && op.limit.value() <= 0) {
            return std::unexpected(
                EtcdError(EtcdErrorType::kInvalidParam, "pipeline op limit must be positive"));
        }
        if (op.lease_id.has_value() && op.lease_id.value() <= 0) {
            return std::unexpected(
                EtcdError(EtcdErrorType::kInvalidParam, "pipeline op lease id must be positive"));
        }
        if (idx > 0) {
            size += 1; // comma
        }
        char num_buf[24];
        switch (op.type) {
        case PipelineOpType::Put: {
            const std::string_view lease_digits = op.lease_id.has_value()
                ? format_int64_stack(*op.lease_id, num_buf)
                : std::string_view{};
            // {"request_put":<put>} -> 15 + put + 1 = 16 + put
            auto inner = compute_put_body_size(op.key, op.value, op.lease_id, lease_digits);
            if (!inner.has_value()) {
                return std::unexpected(inner.error());
            }
            size += 16 + *inner;
            break;
        }
        case PipelineOpType::Get: {
            const std::string_view limit_digits = op.limit.has_value()
                ? format_int64_stack(*op.limit, num_buf)
                : std::string_view{};
            // {"request_range":<get>} -> 17 + get + 1 = 18 + get
            auto inner = compute_get_body_size(op.key, op.prefix, op.limit, limit_digits);
            if (!inner.has_value()) {
                return std::unexpected(inner.error());
            }
            size += 18 + *inner;
            break;
        }
        case PipelineOpType::Delete: {
            // {"request_delete_range":<del>} -> 24 + del + 1 = 25 + del
            auto inner = compute_delete_body_size(op.key, op.prefix);
            if (!inner.has_value()) {
                return std::unexpected(inner.error());
            }
            size += 25 + *inner;
            break;
        }
        }
    }
    return size;
}

inline void append_txn_body_unchecked(std::string& out, std::span<const PipelineOp> operations)
{
    out.append("{\"compare\":[],\"success\":[", 25);
    for (size_t idx = 0; idx < operations.size(); ++idx) {
        if (idx > 0) {
            out.push_back(',');
        }
        const auto& op = operations[idx];
        char num_buf[24];
        switch (op.type) {
        case PipelineOpType::Put: {
            const std::string_view lease_digits = op.lease_id.has_value()
                ? format_int64_stack(*op.lease_id, num_buf)
                : std::string_view{};
            out.append("{\"request_put\":", 15);
            append_put_body_unchecked(out, op.key, op.value, op.lease_id.has_value(), lease_digits);
            out.push_back('}');
            break;
        }
        case PipelineOpType::Get: {
            const std::string_view limit_digits = op.limit.has_value()
                ? format_int64_stack(*op.limit, num_buf)
                : std::string_view{};
            out.append("{\"request_range\":", 17);
            append_get_body_unchecked(out, op.key, op.prefix, op.limit.has_value(), limit_digits);
            out.push_back('}');
            break;
        }
        case PipelineOpType::Delete: {
            out.append("{\"request_delete_range\":", 24);
            append_delete_body_unchecked(out, op.key, op.prefix);
            out.push_back('}');
            break;
        }
        }
    }
    out.append("],\"failure\":[]}", 15);
}

inline std::expected<std::string, EtcdError> build_txn_body(std::span<const PipelineOp> operations)
{
    auto exact_size = compute_txn_body_size(operations);
    if (!exact_size.has_value()) {
        return std::unexpected(exact_size.error());
    }
    std::string body;
    body.reserve(*exact_size);
    append_txn_body_unchecked(body, operations);
    return body;
}

inline std::expected<std::string, EtcdError> build_txn_body(const std::vector<PipelineOp>& operations)
{
    return build_txn_body(std::span<const PipelineOp>(operations.data(), operations.size()));
}

inline std::expected<void, EtcdError> serialize_txn_http_request(
    std::string& out,
    std::string_view api_prefix,
    std::string_view host_header,
    bool keepalive,
    std::string_view auth_token,
    std::span<const PipelineOp> operations)
{
    auto exact_size = compute_txn_body_size(operations);
    if (!exact_size.has_value()) {
        return std::unexpected(exact_size.error());
    }
    serialize_post_with_body_writer(
        out,
        api_prefix,
        "kv/txn",
        host_header,
        keepalive,
        auth_token,
        *exact_size,
        [operations](std::string& dst) { append_txn_body_unchecked(dst, operations); });
    return {};
}

// ---- Auth (/v3/auth/authenticate) helpers (E-BUG-3) ----

inline std::expected<std::string, EtcdError> build_authenticate_request_body(
    std::string_view username,
    std::string_view password)
{
    if (username.empty()) {
        return std::unexpected(
            EtcdError(EtcdErrorType::kInvalidParam, "auth username must not be empty"));
    }

    std::string body;
    body.reserve(28 + username.size() + password.size());
    auto writer = make_json_writer(body);
    // StreamWriter 失败粘滞：由 finish() 统一检查。
    (void)writer.start_object();
    (void)writer.key("name");
    (void)writer.string(username);
    (void)writer.key("password");
    (void)writer.string(password);
    (void)writer.end_object();
    if (auto done = writer.finish(); !done.has_value()) {
        return std::unexpected(
            EtcdError(EtcdErrorType::kInternal, "encode authenticate request body: " + done.error()));
    }
    return body;
}

inline std::expected<std::string, EtcdError> parse_authenticate_response_token(
    std::string_view body)
{
    auto root = parse_etcd_success_object(body, "parse authenticate response");
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }

    std::optional<std::string> token = find_string_field(root.value(), "token");
    if (!token.has_value()) {
        const json::Json result_field = root.value().at("result");
        if (result_field.valid() && result_field.is_object()) {
            token = find_string_field(result_field, "token");
        }
    }
    if (!token.has_value() || token->empty()) {
        return std::unexpected(
            EtcdError(EtcdErrorType::kParse, "authenticate response missing token"));
    }
    if (has_invalid_header_chars(*token)) {
        return std::unexpected(
            EtcdError(EtcdErrorType::kParse, "authenticate response token contains invalid characters"));
    }
    return std::move(*token);
}

[[nodiscard]] inline EtcdError make_internal_exception_error(
    std::string_view context,
    const std::exception& ex) noexcept
{
    try {
        std::string message;
        const char* what = ex.what();
        const size_t what_len = what != nullptr ? std::char_traits<char>::length(what) : 0;
        message.reserve(context.size() + 2 + what_len);
        message.append(context);
        if (what_len > 0) {
            message.append(": ");
            message.append(what, what_len);
        }
        return EtcdError(EtcdErrorType::kInternal, std::move(message));
    } catch (...) {
        return EtcdError(EtcdErrorType::kInternal);
    }
}

[[nodiscard]] inline bool is_unauthenticated_error_text(std::string_view text) noexcept
{
    return contains_ascii_substring_ignore_case(text, "invalid auth token") ||
           contains_ascii_substring_ignore_case(text, "auth token is not provided") ||
           contains_ascii_substring_ignore_case(text, "auth token is old") ||
           contains_ascii_substring_ignore_case(text, "unauthenticated");
}

[[nodiscard]] inline bool is_unauthenticated_error_object(const json::Json& obj)
{
    if (!obj.valid() || !obj.is_object()) {
        return false;
    }
    if (auto code = find_int_field(obj, "code"); code.has_value() && *code == 16) {
        return true;
    }
    if (auto grpc_code = find_int_field(obj, "grpc_code");
        grpc_code.has_value() && *grpc_code == 16) {
        return true;
    }
    if (auto http_code = find_int_field(obj, "http_code");
        http_code.has_value() && *http_code == 401) {
        return true;
    }
    if (auto msg = find_string_view_field(obj, "message");
        msg.has_value() && is_unauthenticated_error_text(*msg)) {
        return true;
    }
    if (auto err = find_string_view_field(obj, "error");
        err.has_value() && is_unauthenticated_error_text(*err)) {
        return true;
    }
    return false;
}

[[nodiscard]] inline bool is_unauthenticated_response(int status_code,
                                                      std::string_view body) noexcept
{
    if (status_code == 401) {
        return true;
    }
    if (body.empty()) {
        return false;
    }
    try {
        EtcdError parse_error(EtcdErrorType::kSuccess);
        auto root = parse_json_object(
            body, thread_local_json_parser(), &parse_error, "parse auth error response");
        if (!root.has_value()) {
            return false;
        }
        if (is_unauthenticated_error_object(*root)) {
            return true;
        }
        if (const json::Json error_field = root->at("error");
            error_field.valid() && error_field.is_object()) {
            if (is_unauthenticated_error_object(error_field)) {
                return true;
            }
        }
        if (const json::Json result_field = root->at("result");
            result_field.valid() && result_field.is_object()) {
            if (const json::Json nested_error = result_field.at("error");
                nested_error.valid()) {
                if (nested_error.is_object() && is_unauthenticated_error_object(nested_error)) {
                    return true;
                }
                if (auto nested_str = nested_error.as_string();
                    nested_str.has_value() && is_unauthenticated_error_text(*nested_str)) {
                    return true;
                }
            }
        }
    } catch (...) {
        return false;
    }
    return false;
}

// ---- Response parsers ----

inline std::expected<std::vector<PipelineItemResult>, EtcdError> parse_pipeline_responses(
    const json::Json& root,
    std::span<const PipelineOpType> operation_types)
{
    const json::Json succeeded_field = root.at("succeeded");
    if (succeeded_field.valid()) {
        auto succeeded_result = succeeded_field.as_bool();
        if (succeeded_result.has_value() && !succeeded_result.value()) {
            return std::unexpected(
                EtcdError(EtcdErrorType::kServer, "pipeline txn returned succeeded=false"));
        }
    }

    const json::Json responses_field = root.at("responses");
    if (!responses_field.valid()) {
        return std::unexpected(
            EtcdError(EtcdErrorType::kParse, "pipeline txn response missing responses field"));
    }

    if (!responses_field.is_array()) {
        return std::unexpected(
            make_json_parse_error("parse pipeline responses as array", "JSON value is not an array"));
    }

    if (responses_field.size() != operation_types.size()) {
        return std::unexpected(EtcdError(
            EtcdErrorType::kParse,
            "pipeline responses size mismatch, expected=" + std::to_string(operation_types.size()) +
                ", actual=" + std::to_string(responses_field.size())));
    }

    std::vector<PipelineItemResult> pipeline_results;
    pipeline_results.reserve(operation_types.size());

    for (size_t i = 0; i < operation_types.size(); ++i) {
        const json::Json item_object = responses_field.at(i);
        if (!item_object.is_object()) {
            return std::unexpected(make_json_parse_error(
                "parse pipeline response item as object",
                "JSON value is not an object"));
        }

        PipelineItemResult item;
        item.type = operation_types[i];

        switch (operation_types[i]) {
        case PipelineOpType::Put: {
            const json::Json put_field = item_object.at("response_put");
            if (!put_field.valid()) {
                return std::unexpected(EtcdError(
                    EtcdErrorType::kParse,
                    "pipeline put response missing response_put"));
            }
            if (!put_field.is_object()) {
                return std::unexpected(make_json_parse_error(
                    "parse pipeline response_put as object",
                    "JSON value is not an object"));
            }
            item.ok = true;
            break;
        }
        case PipelineOpType::Get: {
            const json::Json range_field = item_object.at("response_range");
            if (!range_field.valid()) {
                return std::unexpected(EtcdError(
                    EtcdErrorType::kParse,
                    "pipeline get response missing response_range"));
            }
            if (!range_field.is_object()) {
                return std::unexpected(make_json_parse_error(
                    "parse pipeline response_range as object",
                    "JSON value is not an object"));
            }

            auto kvs_result = parse_kvs_from_object(
                range_field,
                "parse pipeline response_range");
            if (!kvs_result.has_value()) {
                return std::unexpected(kvs_result.error());
            }
            item.kvs = std::move(kvs_result.value());
            item.ok = true;
            break;
        }
        case PipelineOpType::Delete: {
            const json::Json del_field = item_object.at("response_delete_range");
            if (!del_field.valid()) {
                return std::unexpected(EtcdError(
                    EtcdErrorType::kParse,
                    "pipeline delete response missing response_delete_range"));
            }
            if (!del_field.is_object()) {
                return std::unexpected(make_json_parse_error(
                    "parse pipeline response_delete_range as object",
                    "JSON value is not an object"));
            }
            item.deleted_count = find_int_field(del_field, "deleted").value_or(0);
            item.ok = true;
            break;
        }
        }

        pipeline_results.push_back(std::move(item));
    }

    return pipeline_results;
}

inline std::expected<std::vector<PipelineItemResult>, EtcdError> parse_pipeline_responses(
    const json::Json& root,
    std::span<const PipelineOp> operations)
{
    std::vector<PipelineOpType> operation_types;
    operation_types.reserve(operations.size());
    for (const auto& op : operations) {
        operation_types.push_back(op.type);
    }
    return parse_pipeline_responses(
        root,
        std::span<const PipelineOpType>(operation_types.data(), operation_types.size()));
}

inline std::expected<void, EtcdError> parse_put_response(std::string_view body)
{
    auto root = parse_etcd_success_object(body, "parse put response");
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    return {};
}

inline std::expected<std::vector<EtcdKeyValue>, EtcdError> parse_get_response_kvs(
    std::string_view body)
{
    auto root = parse_etcd_success_object(body, "parse get response");
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    return parse_kvs_from_object(root.value(), "parse get response");
}

inline std::expected<int64_t, EtcdError> parse_delete_response_deleted_count(std::string_view body)
{
    auto root = parse_etcd_success_object(body, "parse delete response");
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    return find_int_field(root.value(), "deleted").value_or(0);
}

inline std::expected<int64_t, EtcdError> parse_lease_grant_response_id(std::string_view body)
{
    auto root = parse_etcd_success_object(body, "parse lease grant response");
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }

    const auto lease_id = find_int_field(root.value(), "ID");
    if (!lease_id.has_value()) {
        return std::unexpected(EtcdError(EtcdErrorType::kParse, "lease grant response missing ID"));
    }
    return lease_id.value();
}

/**
 * @brief 解析 LeaseKeepAlive 操作响应
 * @details 解包流式响应中的 "result" 对象（若存在），校验 "ID" == expected_lease_id，
 *          并要求 "TTL" > 0；当 "TTL" 缺失或 <= 0 时返回 kServer 表示租约已过期或不存在。
 */
inline std::expected<int64_t, EtcdError> parse_lease_keep_alive_response_id(
    std::string_view body,
    int64_t expected_lease_id)
{
    const std::string_view trimmed = trim_ascii(body);
    const size_t newline = trimmed.find('\n');
    const std::string_view first_chunk = newline == std::string_view::npos
        ? trimmed
        : trim_ascii(trimmed.substr(0, newline));

    auto root = parse_etcd_success_object(first_chunk, "parse lease keepalive response");
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }

    json::Json payload = root.value();
    const json::Json result_field = root.value().at("result");
    if (result_field.valid()) {
        if (!result_field.is_object()) {
            return std::unexpected(make_json_parse_error(
                "parse lease keepalive result as object",
                "JSON value is not an object"));
        }
        if (auto nested_err = extract_etcd_error_envelope(result_field); nested_err.has_value()) {
            return std::unexpected(std::move(*nested_err));
        }
        payload = result_field;
    }

    const auto response_id = find_int_field(payload, "ID");
    if (expected_lease_id > 0) {
        if (!response_id.has_value() || response_id.value() != expected_lease_id) {
            return std::unexpected(
                EtcdError(EtcdErrorType::kParse, "lease keepalive response id mismatch"));
        }
    } else if (response_id.has_value() && response_id.value() <= 0) {
        return std::unexpected(
            EtcdError(EtcdErrorType::kParse, "lease keepalive response invalid ID"));
    }

    const auto ttl = find_int_field(payload, "TTL");
    if (!ttl.has_value() || ttl.value() <= 0) {
        return std::unexpected(
            EtcdError(EtcdErrorCode::kServer, "lease expired or not found"));
    }

    return response_id.value_or(expected_lease_id);
}

inline std::expected<void, EtcdError> parse_lease_revoke_response(std::string_view body)
{
    auto root = parse_etcd_success_object(body, "parse lease revoke response");
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    return {};
}

inline std::expected<std::vector<PipelineItemResult>, EtcdError> parse_pipeline_txn_response(
    std::string_view body,
    std::span<const PipelineOpType> operation_types)
{
    auto root = parse_etcd_success_object(body, "parse pipeline txn response");
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    return parse_pipeline_responses(root.value(), operation_types);
}

inline std::expected<std::vector<PipelineItemResult>, EtcdError> parse_pipeline_txn_response(
    std::string_view body,
    std::span<const PipelineOp> operations)
{
    auto root = parse_etcd_success_object(body, "parse pipeline txn response");
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    return parse_pipeline_responses(root.value(), operations);
}

/**
 * @brief 解析 Watch 响应（直接接受 string_view，支持中段 {"error": ...} 流式错误包识别）
 */
inline std::expected<EtcdWatchResponse, EtcdError> parse_watch_response(std::string_view body)
{
    EtcdError parse_error(EtcdErrorType::kSuccess);
    auto root = parse_json_object(
        body, thread_local_json_parser(), &parse_error, "parse watch response");
    if (!root.has_value()) {
        return std::unexpected(std::move(parse_error));
    }

    if (auto stream_err = extract_etcd_error_envelope(root.value()); stream_err.has_value()) {
        return std::unexpected(std::move(*stream_err));
    }

    const json::Json result_field = root.value().at("result");
    if (!result_field.valid()) {
        return std::unexpected(EtcdError(EtcdErrorType::kParse, "watch response missing result"));
    }

    if (!result_field.is_object()) {
        return std::unexpected(
            make_json_parse_error("parse watch result as object", "JSON value is not an object"));
    }

    const json::Json& result_object = result_field;
    if (auto nested_err = extract_etcd_error_envelope(result_object); nested_err.has_value()) {
        return std::unexpected(std::move(*nested_err));
    }

    EtcdWatchResponse response;
    if (const json::Json header_field = result_object.at("header");
        header_field.valid() && header_field.is_object()) {
        response.header_revision = find_int_field(header_field, "revision").value_or(0);
    }
    response.watch_id = find_int_field(result_object, "watch_id").value_or(0);
    response.compact_revision = find_int_field(result_object, "compact_revision").value_or(0);
    if (auto cancel_reason = find_string_field(result_object, "cancel_reason");
        cancel_reason.has_value()) {
        response.cancel_reason = std::move(*cancel_reason);
    }

    if (const json::Json created_field = result_object.at("created"); created_field.valid()) {
        auto created_result = created_field.as_bool();
        if (created_result.has_value()) {
            response.created = created_result.value();
        }
    }

    if (const json::Json canceled_field = result_object.at("canceled"); canceled_field.valid()) {
        auto canceled_result = canceled_field.as_bool();
        if (canceled_result.has_value()) {
            response.canceled = canceled_result.value();
        }
    }

    const json::Json events_field = result_object.at("events");
    if (!events_field.valid()) {
        return response;
    }

    if (!events_field.is_array()) {
        return std::unexpected(
            make_json_parse_error("parse watch events as array", "JSON value is not an array"));
    }

    response.events.reserve(events_field.size());
    for (size_t event_index = 0; event_index < events_field.size(); ++event_index) {
        const json::Json event_object = events_field.at(event_index);
        if (!event_object.is_object()) {
            return std::unexpected(
                make_json_parse_error("parse watch event as object", "JSON value is not an object"));
        }

        EtcdWatchEvent event;
        // proto3 JSON 序列化会省略默认枚举值 PUT(0)，因此缺失 "type" 时按协议默认值为 Put。
        event.type = EtcdWatchEventType::Put;

        const json::Json type_field = event_object.at("type");
        if (type_field.valid()) {
            if (auto type_string = type_field.as_string(); type_string.has_value()) {
                if (*type_string == "PUT" || *type_string == "0") {
                    event.type = EtcdWatchEventType::Put;
                } else if (*type_string == "DELETE" || *type_string == "1") {
                    event.type = EtcdWatchEventType::Delete;
                } else {
                    event.type = EtcdWatchEventType::Unknown;
                }
            } else if (auto type_int = as_int64(type_field); type_int.has_value()) {
                if (*type_int == 0) {
                    event.type = EtcdWatchEventType::Put;
                } else if (*type_int == 1) {
                    event.type = EtcdWatchEventType::Delete;
                } else {
                    event.type = EtcdWatchEventType::Unknown;
                }
            } else {
                event.type = EtcdWatchEventType::Unknown;
            }
        }

        const json::Json kv_field = event_object.at("kv");
        if (kv_field.valid()) {
            if (!kv_field.is_object()) {
                return std::unexpected(
                    make_json_parse_error("parse watch kv as object", "JSON value is not an object"));
            }
            auto kv_result = parse_kv_object(kv_field, "parse watch kv");
            if (!kv_result.has_value()) {
                return std::unexpected(kv_result.error());
            }
            event.kv = std::move(kv_result.value());
        }

        const json::Json prev_kv_field = event_object.at("prev_kv");
        if (prev_kv_field.valid()) {
            if (!prev_kv_field.is_object()) {
                return std::unexpected(make_json_parse_error(
                    "parse watch prev_kv as object",
                    "JSON value is not an object"));
            }
            auto prev_kv_result = parse_kv_object(prev_kv_field, "parse watch prev_kv");
            if (!prev_kv_result.has_value()) {
                return std::unexpected(prev_kv_result.error());
            }
            event.prev_kv = std::move(prev_kv_result.value());
        }

        response.events.push_back(std::move(event));
    }

    return response;
}

inline constexpr size_t kMaxWatchHeaderBytes = 64 * 1024;
inline constexpr size_t kMaxChunkedBodyBytes = 64 * 1024 * 1024;

struct ParsedHttpHeaders
{
    std::optional<size_t> content_length = std::nullopt;
    int status_code = 0;
    bool chunked = false;
    bool connection_close = false;
};

inline std::expected<ParsedHttpHeaders, EtcdError> parse_http_headers(std::string_view header_block)
{
    ParsedHttpHeaders headers;

    const size_t status_line_end = header_block.find("\r\n");
    const std::string_view status_line = status_line_end == std::string_view::npos
        ? header_block
        : header_block.substr(0, status_line_end);
    if (status_line.empty()) {
        return std::unexpected(EtcdError(EtcdErrorType::kParse, "invalid http response status line"));
    }
    const size_t first_space = status_line.find(' ');
    if (first_space == std::string_view::npos) {
        return std::unexpected(EtcdError(EtcdErrorType::kParse, "invalid http status line format"));
    }
    size_t second_space = status_line.find(' ', first_space + 1);
    if (second_space == std::string_view::npos) {
        second_space = status_line.size();
    }

    int status_code = 0;
    const std::string_view status_code_view =
        trim_ascii(status_line.substr(first_space + 1, second_space - first_space - 1));
    auto [status_ptr, status_ec] = std::from_chars(
        status_code_view.data(),
        status_code_view.data() + status_code_view.size(),
        status_code);
    if (status_ec != std::errc() ||
        status_ptr != status_code_view.data() + status_code_view.size() ||
        status_code < 100 || status_code > 599) {
        return std::unexpected(EtcdError(EtcdErrorType::kParse, "invalid http status code"));
    }
    headers.status_code = status_code;

    size_t line_pos = status_line_end == std::string_view::npos
        ? header_block.size()
        : status_line_end + 2;
    while (line_pos < header_block.size()) {
        size_t line_end = header_block.find("\r\n", line_pos);
        if (line_end == std::string_view::npos) {
            line_end = header_block.size();
        }
        if (line_end == line_pos) {
            line_pos = line_end + 2;
            continue;
        }

        const std::string_view line = header_block.substr(line_pos, line_end - line_pos);
        const size_t colon = line.find(':');
        if (colon != std::string_view::npos) {
            const std::string_view key = trim_ascii(line.substr(0, colon));
            const std::string_view value = trim_ascii(line.substr(colon + 1));

            if (equals_ascii_ignore_case(key, "content-length")) {
                uint64_t parsed = 0;
                auto [len_ptr, len_ec] = std::from_chars(
                    value.data(),
                    value.data() + value.size(),
                    parsed);
                if (len_ec != std::errc() || len_ptr != value.data() + value.size()) {
                    return std::unexpected(EtcdError(EtcdErrorType::kParse, "invalid content-length value"));
                }
                if (parsed > static_cast<uint64_t>(std::numeric_limits<size_t>::max()) ||
                    parsed > kMaxChunkedBodyBytes) {
                    return std::unexpected(EtcdError(EtcdErrorType::kParse, "content-length value too large"));
                }
                const size_t parsed_len = static_cast<size_t>(parsed);
                if (headers.content_length.has_value() && *headers.content_length != parsed_len) {
                    return std::unexpected(EtcdError(
                        EtcdErrorType::kParse,
                        "conflicting duplicate content-length header"));
                }
                headers.content_length = parsed_len;
            } else if (equals_ascii_ignore_case(key, "transfer-encoding")) {
                if (contains_ascii_token_ignore_case(value, "chunked")) {
                    headers.chunked = true;
                }
            } else if (equals_ascii_ignore_case(key, "connection")) {
                if (contains_ascii_token_ignore_case(value, "close")) {
                    headers.connection_close = true;
                }
            }
        }

        if (line_end == header_block.size()) {
            break;
        }
        line_pos = line_end + 2;
    }

    return headers;
}

class ChunkStreamDecoder
{
public:
    // Only a successfully delivered Watch record starts a fresh budget.
    // A finite HTTP response keeps its cumulative limit until completion.
    void on_watch_record_dispatched() noexcept
    {
        m_framing_bytes = 0;
    }

    bool append(std::string_view encoded, std::string& decoded, std::string& error)
    {
        if (m_complete) {
            return true;
        }
        if (m_read_pos == m_buffer.size()) {
            m_buffer.clear();
            m_read_pos = 0;
        }

        const size_t unread = m_buffer.size() - m_read_pos;
        if (encoded.size() > kMaxChunkBufferBytes ||
            unread > kMaxChunkBufferBytes - encoded.size()) {
            error = "chunk buffer exceeds maximum limit";
            return false;
        }
        if (m_read_pos > 0 && m_buffer.size() > kMaxChunkBufferBytes - encoded.size()) {
            m_buffer.erase(0, m_read_pos);
            m_read_pos = 0;
        }
        m_buffer.append(encoded.data(), encoded.size());

        while (!m_complete) {
            const size_t avail = m_buffer.size() - m_read_pos;
            if (m_state == State::kReadSize) {
                const size_t line_end = m_buffer.find("\r\n", m_read_pos);
                if (line_end == std::string::npos) {
                    if (avail > kMaxWatchHeaderBytes) {
                        error = "chunk size line exceeds maximum size";
                        return false;
                    }
                    break;
                }
                if (line_end - m_read_pos > kMaxWatchHeaderBytes) {
                    error = "chunk size line exceeds maximum size";
                    return false;
                }

                std::string_view size_line = trim_ascii(
                    std::string_view(m_buffer.data() + m_read_pos, line_end - m_read_pos));
                const size_t ext_sep = size_line.find(';');
                if (ext_sep != std::string_view::npos) {
                    size_line = trim_ascii(size_line.substr(0, ext_sep));
                }
                if (size_line.empty()) {
                    error = "invalid chunk size line";
                    return false;
                }

                uint64_t chunk_size = 0;
                auto [size_ptr, size_ec] = std::from_chars(
                    size_line.data(),
                    size_line.data() + size_line.size(),
                    chunk_size,
                    16);
                if (size_ec != std::errc() || size_ptr != size_line.data() + size_line.size()) {
                    error = "invalid chunk size value";
                    return false;
                }
                if (chunk_size > static_cast<uint64_t>(std::numeric_limits<size_t>::max() - 2)) {
                    error = "chunk size overflows buffer bounds";
                    return false;
                }
                if (chunk_size > kMaxChunkedBodyBytes) {
                    error = "chunk size exceeds maximum limit";
                    return false;
                }

                const size_t size_line_framing = (line_end - m_read_pos) + 2;
                if (m_framing_bytes > kMaxChunkFramingBytes - size_line_framing) {
                    error = "chunk framing overhead exceeds maximum limit";
                    return false;
                }
                m_framing_bytes += size_line_framing;

                m_read_pos = line_end + 2;
                m_expected_size = static_cast<size_t>(chunk_size);
                m_state = m_expected_size == 0 ? State::kReadTrailer : State::kReadData;
                continue;
            }

            if (m_state == State::kReadData) {
                if (avail < m_expected_size + 2) {
                    break;
                }
                if (decoded.size() > kMaxChunkedBodyBytes - m_expected_size) {
                    error = "decoded chunk exceeds maximum limit";
                    return false;
                }
                if (m_buffer.compare(m_read_pos + m_expected_size, 2, "\r\n") != 0) {
                    error = "missing CRLF after chunk data";
                    return false;
                }
                if (m_framing_bytes > kMaxChunkFramingBytes - 2) {
                    error = "chunk framing overhead exceeds maximum limit";
                    return false;
                }
                m_framing_bytes += 2;
                decoded.append(m_buffer.data() + m_read_pos, m_expected_size);
                m_read_pos += m_expected_size + 2;
                m_expected_size = 0;
                m_state = State::kReadSize;
                continue;
            }

            if (avail < 2) {
                break;
            }
            if (m_buffer.compare(m_read_pos, 2, "\r\n") == 0) {
                if (m_framing_bytes > kMaxChunkFramingBytes - 2) {
                    error = "chunk framing overhead exceeds maximum limit";
                    return false;
                }
                m_framing_bytes += 2;
                m_complete = true;
                m_read_pos += 2;
                break;
            }
            const size_t trailer_end = m_buffer.find("\r\n\r\n", m_read_pos);
            if (trailer_end == std::string::npos) {
                if (avail > kMaxWatchHeaderBytes) {
                    error = "chunk trailer exceeds maximum size";
                    return false;
                }
                break;
            }
            if (trailer_end - m_read_pos > kMaxWatchHeaderBytes) {
                error = "chunk trailer exceeds maximum size";
                return false;
            }
            const size_t trailer_framing = (trailer_end - m_read_pos) + 4;
            if (m_framing_bytes > kMaxChunkFramingBytes - trailer_framing) {
                error = "chunk framing overhead exceeds maximum limit";
                return false;
            }
            m_framing_bytes += trailer_framing;
            m_complete = true;
            m_read_pos = trailer_end + 4;
            break;
        }

        if (m_read_pos == m_buffer.size()) {
            m_buffer.clear();
            m_read_pos = 0;
        } else if (m_read_pos >= 4096 && m_read_pos * 2 >= m_buffer.size()) {
            m_buffer.erase(0, m_read_pos);
            m_read_pos = 0;
        }
        return true;
    }

    [[nodiscard]] bool complete() const noexcept
    {
        return m_complete;
    }

private:
    static constexpr size_t kMaxChunkBufferBytes =
        kMaxChunkedBodyBytes + (kMaxWatchHeaderBytes * 2) + 16;
    static constexpr size_t kMaxChunkFramingBytes = 8ULL * 1024ULL * 1024ULL;

    enum class State
    {
        kReadSize,
        kReadData,
        kReadTrailer,
    };

    std::string m_buffer;
    size_t m_read_pos = 0;
    size_t m_expected_size = 0;
    size_t m_framing_bytes = 0;
    State m_state = State::kReadSize;
    bool m_complete = false;
};

} // namespace galay::etcd::internal

#endif // GALAY_ETCD_INTERNAL_H
