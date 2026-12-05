/**
 * @file etcd_internal.h
 * @brief etcd 客户端内部工具函数集
 * @author galay-etcd
 * @version 1.0.0
 *
 * @details 提供 etcd 客户端内部使用的辅助函数，包括：
 *          - JSON 解析与字段提取（基于 serde 模块）
 *          - Base64 编解码
 *          - 端点地址解析
 *          - etcd v3 REST API 请求体构建
 *          - etcd v3 REST API 响应体解析
 *          - Watch 事件解析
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
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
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

/**
 * @brief 去除 ASCII 空白字符
 * @param value 输入字符串视图
 * @return 去除首尾 ASCII 空白后的视图
 */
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

/**
 * @brief ASCII 字符转小写
 * @param ch 输入字符
 * @return 小写字符
 */
inline char to_lower_ascii(char ch)
{
    return static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
}

/**
 * @brief 忽略 ASCII 大小写比较两个字符串
 * @param lhs 左值
 * @param rhs 右值
 * @return 完全相等返回 true
 */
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

/**
 * @brief 将字符串视图解析为有符号 64 位整数
 * @param value 待解析的字符串视图
 * @return 解析成功返回整数值，失败返回 std::nullopt
 */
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

/**
 * @brief 从 JSON 元素中提取 64 位整数
 * @details 依次尝试 int64、uint64 和字符串三种类型，
 *          若为 uint64 则检查是否在 int64 范围内。
 * @param element serde JSON 元素
 * @return 成功提取返回整数值，失败返回 std::nullopt
 */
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

/**
 * @brief 从 JSON 对象中查找并提取整数字段
 * @param object JSON 对象
 * @param field 字段名
 * @return 成功提取返回整数值，字段不存在或类型不匹配返回 std::nullopt
 */
inline std::optional<int64_t> find_int_field(const json::Json& object, std::string_view field)
{
    const json::Json field_value = object.at(field);
    if (!field_value.valid()) {
        return std::nullopt;
    }
    return as_int64(field_value);
}

/**
 * @brief 从 JSON 对象中查找并提取字符串字段
 * @param object JSON 对象
 * @param field 字段名
 * @return 成功提取返回字符串值，字段不存在或类型不匹配返回 std::nullopt
 */
inline std::optional<std::string> find_string_field(const json::Json& object, std::string_view field)
{
    const json::Json field_value = object.at(field);
    if (!field_value.valid()) {
        return std::nullopt;
    }

    auto string_result = field_value.as_string();
    if (!string_result.has_value()) {
        return std::nullopt;
    }
    return std::string(string_result.value());
}

/**
 * @brief 创建 JSON 解析错误
 * @param context 错误上下文描述
 * @param message serde JSON 错误消息
 * @return 包含上下文和错误描述的 EtcdError
 */
inline EtcdError make_json_parse_error(const std::string& context, const std::string& message)
{
    return EtcdError(EtcdErrorType::kParse, context + ": " + message);
}

/**
 * @brief 将字符串解析为 JSON 对象
 * @param body JSON 字符串
 * @param parser JSON 解析器
 * @param parse_error 输出参数，解析失败时写入错误信息（可为 nullptr）
 * @param context 错误上下文描述
 * @return 成功返回 JSON 对象，失败返回 std::nullopt
 * @note 返回值及其派生子值仅在同一线程下一次 parse 之前有效。
 */
inline std::optional<json::Json> parse_json_object(
    const std::string& body,
    json::Parser& parser,
    EtcdError* parse_error,
    const std::string& context)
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

/**
 * @brief 规范化 API 路径前缀
 * @details 确保前缀以 '/' 开头且不以 '/' 结尾，空字符串默认为 "/v3"。
 * @param prefix 原始前缀字符串
 * @return 规范化后的前缀字符串
 */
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

/**
 * @brief 计算 etcd 前缀查询的范围结束键
 * @details 根据 etcd 的范围查询语义，计算给定键之后的前缀范围结束键。
 *          从右向左找到第一个小于 0xFF 的字节并加 1，截断该字节之后的内容。
 * @param key 前缀键
 * @return 范围结束键；若所有字节均为 0xFF 则返回单个 '\0'
 */
inline std::string make_prefix_range_end(std::string key)
{
    for (std::ptrdiff_t i = static_cast<std::ptrdiff_t>(key.size()) - 1; i >= 0; --i) {
        const unsigned char ch = static_cast<unsigned char>(key[static_cast<size_t>(i)]);
        if (ch < 0xFF) {
            key[static_cast<size_t>(i)] = static_cast<char>(ch + 1);
            key.resize(static_cast<size_t>(i) + 1);
            return key;
        }
    }
    return std::string(1, '\0');
}

/**
 * @brief 将数据编码为 Base64 字符串
 * @param data 待编码的数据视图
 * @return Base64 编码后的字符串
 */
inline std::string encode_base64(std::string_view data)
{
    return galay::utils::Base64Util::base64_encode_view(data);
}

/**
 * @brief 将 Base64 字符串解码为原始数据
 * @param data Base64 编码的字符串视图
 * @return 解码成功返回解码后的字符串，解码失败返回 std::nullopt
 */
inline std::optional<std::string> decode_base64(std::string_view data)
{
    auto decoded = galay::utils::Base64Util::base64_decode_expected(data);
    if (!decoded) {
        return std::nullopt;
    }
    return std::move(*decoded);
}

/**
 * @brief 端点地址解析结果
 * @details 存储 http/https 端点地址的解析结果，
 *          包含主机名、端口、是否为安全连接以及是否为 IPv6 地址。
 */
struct ParsedEndpoint
{
    std::string host;      ///< 主机名或 IP 地址
    uint16_t port = 0;     ///< 端口号
    bool secure = false;   ///< 是否为 HTTPS 连接
    bool ipv6 = false;     ///< 是否为 IPv6 地址
};

/**
 * @brief 解析 etcd 端点地址
 * @details 支持格式：http(s)://host:port、http(s)://[ipv6]:port，
 *          未指定端口时 http 默认 80，https 默认 443。
 * @param endpoint 端点地址字符串
 * @return 解析成功返回 ParsedEndpoint，格式错误返回错误消息
 */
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

/**
 * @brief 构建 HTTP Host 头
 * @details 根据 IPv4/IPv6 格式化主机名和端口为 Host 头字符串，
 *          IPv6 地址会被方括号包裹。
 * @param host 主机名
 * @param port 端口号
 * @param ipv6 是否为 IPv6 地址
 * @return 格式化的 Host 头字符串
 */
inline std::string build_host_header(const std::string& host, uint16_t port, bool ipv6)
{
    if (ipv6) {
        return "[" + host + "]:" + std::to_string(port);
    }
    return host + ":" + std::to_string(port);
}

/**
 * @brief 获取线程本地的 JSON 解析器实例
 * @details 返回 thread_local 的 serde 解析器，避免频繁创建和销毁解析器。
 * @return 线程本地的 serde 解析器引用
 */
inline json::Parser& thread_local_json_parser()
{
    thread_local json::Parser parser;
    return parser;
}

/**
 * @brief 解析 etcd 成功响应的 JSON 对象
 * @details 解析 JSON 响应体并检查是否包含 etcd 服务端错误（code != 0），
 *          若存在服务端错误则返回 Server 类型的 EtcdError。
 * @param body JSON 响应体字符串
 * @param context 错误上下文描述
 * @return 成功返回 JSON 对象，失败返回 EtcdError
 */
inline std::expected<json::Json, EtcdError> parse_etcd_success_object(
    const std::string& body,
    const std::string& context)
{
    EtcdError parse_error(EtcdErrorType::kSuccess);
    auto root = parse_json_object(body, thread_local_json_parser(), &parse_error, context);
    if (!root.has_value()) {
        return std::unexpected(std::move(parse_error));
    }

    if (auto error_code = find_int_field(root.value(), "code");
        error_code.has_value() && error_code.value() != 0) {
        const std::string message =
            find_string_field(root.value(), "message")
                .value_or("etcd server returned error");
        return std::unexpected(EtcdError(
            EtcdErrorType::kServer,
            "code=" + std::to_string(error_code.value()) + ", message=" + message));
    }

    return root.value();
}

/**
 * @brief 从 JSON 对象中解析键值对(kvs)数组
 * @param object JSON 对象
 * @param context 错误上下文描述
 * @return 成功返回键值对列表，字段不存在返回空列表，解析失败返回 EtcdError
 */
inline std::expected<std::vector<EtcdKeyValue>, EtcdError> parse_kvs_from_object(
    const json::Json& object,
    const std::string& context)
{
    const json::Json kvs_field = object.at("kvs");
    if (!kvs_field.valid()) {
        return std::vector<EtcdKeyValue>{};
    }

    if (!kvs_field.is_array()) {
        return std::unexpected(make_json_parse_error(context + ".kvs as array", "JSON value is not an array"));
    }

    std::vector<EtcdKeyValue> kvs;
    kvs.reserve(kvs_field.size());

    auto parse_kv_object = [](const json::Json& kv_object,
                            const std::string& kv_context) -> std::expected<EtcdKeyValue, EtcdError> {
        const auto encoded_key = find_string_field(kv_object, "key");
        if (!encoded_key.has_value()) {
            return std::unexpected(EtcdError(EtcdErrorType::kParse, kv_context + ": missing key in kv item"));
        }

        const auto decoded_key = decode_base64(encoded_key.value());
        if (!decoded_key.has_value()) {
            return std::unexpected(EtcdError(EtcdErrorType::kParse, kv_context + ": failed to decode base64 key"));
        }

        const auto encoded_value = find_string_field(kv_object, "value").value_or("");
        const auto decoded_value = decode_base64(encoded_value);
        if (!decoded_value.has_value()) {
            return std::unexpected(EtcdError(EtcdErrorType::kParse, kv_context + ": failed to decode base64 value"));
        }

        EtcdKeyValue item;
        item.key = decoded_key.value();
        item.value = decoded_value.value();
        item.create_revision = find_int_field(kv_object, "create_revision").value_or(0);
        item.mod_revision = find_int_field(kv_object, "mod_revision").value_or(0);
        item.version = find_int_field(kv_object, "version").value_or(0);
        item.lease = find_int_field(kv_object, "lease").value_or(0);
        return item;
    };

    for (size_t index = 0; index < kvs_field.size(); ++index) {
        const json::Json kv_element = kvs_field.at(index);
        if (!kv_element.is_object()) {
            return std::unexpected(make_json_parse_error(context + ".kv item as object", "JSON value is not an object"));
        }

        auto parsed_kv = parse_kv_object(kv_element, context);
        if (!parsed_kv.has_value()) {
            return std::unexpected(parsed_kv.error());
        }
        kvs.push_back(std::move(parsed_kv.value()));
    }

    return kvs;
}

/**
 * @brief 解析单个键值对 JSON 对象
 * @details 从 JSON 对象中提取 key、value（Base64 解码）以及
 *          create_revision、mod_revision、version、lease 等元数据。
 * @param kv_object 键值对 JSON 对象
 * @param context 错误上下文描述
 * @return 成功返回 EtcdKeyValue，解析失败返回 EtcdError
 */
inline std::expected<EtcdKeyValue, EtcdError> parse_kv_object(
    const json::Json& kv_object,
    const std::string& context)
{
    const auto encoded_key = find_string_field(kv_object, "key");
    if (!encoded_key.has_value()) {
        return std::unexpected(EtcdError(EtcdErrorType::kParse, context + ": missing key in kv item"));
    }

    const auto decoded_key = decode_base64(encoded_key.value());
    if (!decoded_key.has_value()) {
        return std::unexpected(EtcdError(EtcdErrorType::kParse, context + ": failed to decode base64 key"));
    }

    const auto encoded_value = find_string_field(kv_object, "value").value_or("");
    const auto decoded_value = decode_base64(encoded_value);
    if (!decoded_value.has_value()) {
        return std::unexpected(EtcdError(EtcdErrorType::kParse, context + ": failed to decode base64 value"));
    }

    EtcdKeyValue item;
    item.key = decoded_key.value();
    item.value = decoded_value.value();
    item.create_revision = find_int_field(kv_object, "create_revision").value_or(0);
    item.mod_revision = find_int_field(kv_object, "mod_revision").value_or(0);
    item.version = find_int_field(kv_object, "version").value_or(0);
    item.lease = find_int_field(kv_object, "lease").value_or(0);
    return item;
}

/**
 * @brief 构造以字符串为输出sink的serde流式JSON写入器
 * @param out 接收JSON文本的字符串
 * @return 绑定sink的 json::stream::StreamWriter
 * @note StreamWriter失败粘滞：中间写入调用的返回值可安全丢弃，
 *       最终必须检查 finish() 的结果。
 */
inline json::stream::StreamWriter make_json_writer(std::string& out)
{
    return json::stream::StreamWriter{[&out](std::string_view text) -> json::result<void> {
        out.append(text);
        return {};
    }};
}

/**
 * @brief 构建 Put 请求的 JSON 请求体
 * @details 将键和值进行 Base64 编码，可选地附加租约 ID，
 *          生成符合 etcd v3 REST API 格式的请求体。
 * @param key 键名
 * @param value 值
 * @param lease_id 可选的租约 ID
 * @return 成功返回 JSON 请求体字符串，参数无效返回 EtcdError
 */
inline std::expected<std::string, EtcdError> build_put_request_body(
    std::string_view key,
    std::string_view value,
    std::optional<int64_t> lease_id = std::nullopt)
{
    if (key.empty()) {
        return std::unexpected(EtcdError(EtcdErrorType::kInvalidParam, "key must not be empty"));
    }
    if (lease_id.has_value() && lease_id.value() <= 0) {
        return std::unexpected(EtcdError(EtcdErrorType::kInvalidParam, "lease id must be positive"));
    }

    std::string body;
    auto writer = make_json_writer(body);
    // StreamWriter 失败粘滞：中间结果统一丢弃，由 finish() 统一检查
    (void)writer.start_object();
    (void)writer.key("key");
    (void)writer.string(encode_base64(key));
    (void)writer.key("value");
    (void)writer.string(encode_base64(value));
    if (lease_id.has_value()) {
        (void)writer.key("lease");
        (void)writer.string(std::to_string(lease_id.value()));
    }
    (void)writer.end_object();
    if (auto done = writer.finish(); !done.has_value()) {
        return std::unexpected(EtcdError(EtcdErrorType::kInternal, "encode put request body: " + done.error()));
    }
    return body;
}

/**
 * @brief 构建 Range(Get) 请求的 JSON 请求体
 * @details 支持精确匹配和前缀查询，可选返回数量限制。
 * @param key 键名
 * @param prefix 是否为前缀查询
 * @param limit 返回数量限制
 * @return 成功返回 JSON 请求体字符串，参数无效返回 EtcdError
 */
inline std::expected<std::string, EtcdError> build_get_request_body(
    std::string_view key,
    bool prefix = false,
    std::optional<int64_t> limit = std::nullopt)
{
    if (key.empty()) {
        return std::unexpected(EtcdError(EtcdErrorType::kInvalidParam, "key must not be empty"));
    }
    if (limit.has_value() && limit.value() <= 0) {
        return std::unexpected(EtcdError(EtcdErrorType::kInvalidParam, "limit must be positive"));
    }

    std::string body;
    auto writer = make_json_writer(body);
    // StreamWriter 失败粘滞：中间结果统一丢弃，由 finish() 统一检查
    (void)writer.start_object();
    (void)writer.key("key");
    (void)writer.string(encode_base64(key));
    if (prefix) {
        (void)writer.key("range_end");
        (void)writer.string(encode_base64(make_prefix_range_end(std::string(key))));
    }
    if (limit.has_value()) {
        (void)writer.key("limit");
        (void)writer.number(limit.value());
    }
    (void)writer.end_object();
    if (auto done = writer.finish(); !done.has_value()) {
        return std::unexpected(EtcdError(EtcdErrorType::kInternal, "encode get request body: " + done.error()));
    }
    return body;
}

/**
 * @brief 构建 DeleteRange 请求的 JSON 请求体
 * @details 支持精确删除和前缀删除。
 * @param key 键名
 * @param prefix 是否为前缀删除
 * @return 成功返回 JSON 请求体字符串，参数无效返回 EtcdError
 */
inline std::expected<std::string, EtcdError> build_delete_request_body(
    std::string_view key,
    bool prefix = false)
{
    if (key.empty()) {
        return std::unexpected(EtcdError(EtcdErrorType::kInvalidParam, "key must not be empty"));
    }

    std::string body;
    auto writer = make_json_writer(body);
    // StreamWriter 失败粘滞：中间结果统一丢弃，由 finish() 统一检查
    (void)writer.start_object();
    (void)writer.key("key");
    (void)writer.string(encode_base64(key));
    if (prefix) {
        (void)writer.key("range_end");
        (void)writer.string(encode_base64(make_prefix_range_end(std::string(key))));
    }
    (void)writer.end_object();
    if (auto done = writer.finish(); !done.has_value()) {
        return std::unexpected(EtcdError(EtcdErrorType::kInternal, "encode delete request body: " + done.error()));
    }
    return body;
}

/**
 * @brief 构建 LeaseGrant 请求的 JSON 请求体
 * @param ttl_seconds 租约的存活时间（秒）
 * @return 成功返回 JSON 请求体字符串，参数无效返回 EtcdError
 */
inline std::expected<std::string, EtcdError> build_lease_grant_request_body(int64_t ttl_seconds)
{
    if (ttl_seconds <= 0) {
        return std::unexpected(EtcdError(EtcdErrorType::kInvalidParam, "ttl must be positive"));
    }
    std::string body;
    auto writer = make_json_writer(body);
    // StreamWriter 失败粘滞：中间结果统一丢弃，由 finish() 统一检查
    (void)writer.start_object();
    (void)writer.key("TTL");
    (void)writer.number(ttl_seconds);
    (void)writer.end_object();
    if (auto done = writer.finish(); !done.has_value()) {
        return std::unexpected(EtcdError(EtcdErrorType::kInternal, "encode lease grant request body: " + done.error()));
    }
    return body;
}

/**
 * @brief 构建 LeaseKeepAlive 请求的 JSON 请求体
 * @param lease_id 需要续期的租约 ID
 * @return 成功返回 JSON 请求体字符串，参数无效返回 EtcdError
 */
inline std::expected<std::string, EtcdError> build_lease_keep_alive_request_body(int64_t lease_id)
{
    if (lease_id <= 0) {
        return std::unexpected(EtcdError(EtcdErrorType::kInvalidParam, "lease id must be positive"));
    }
    std::string body;
    auto writer = make_json_writer(body);
    // StreamWriter 失败粘滞：中间结果统一丢弃，由 finish() 统一检查
    (void)writer.start_object();
    (void)writer.key("ID");
    (void)writer.string(std::to_string(lease_id));
    (void)writer.end_object();
    if (auto done = writer.finish(); !done.has_value()) {
        return std::unexpected(EtcdError(EtcdErrorType::kInternal, "encode lease keepalive request body: " + done.error()));
    }
    return body;
}

/**
 * @brief 构建 LeaseRevoke 请求的 JSON 请求体
 * @param lease_id 需要吊销的租约 ID
 * @return 成功返回 JSON 请求体字符串，参数无效返回 EtcdError
 */
inline std::expected<std::string, EtcdError> build_lease_revoke_request_body(int64_t lease_id)
{
    return build_lease_keep_alive_request_body(lease_id);
}

/**
 * @brief 构建 Watch 创建请求的 JSON 请求体
 * @details 将键进行 Base64 编码，按需写入 prefix range_end、start_revision、prev_kv 与 progress_notify。
 * @param key 需要监听的键
 * @param options Watch 选项
 * @return 成功返回 JSON 请求体字符串，参数无效返回 EtcdError
 */
inline std::expected<std::string, EtcdError> build_watch_request_body(
    std::string_view key,
    const EtcdWatchOptions& options = {})
{
    if (key.empty()) {
        return std::unexpected(EtcdError(EtcdErrorType::kInvalidParam, "key must not be empty"));
    }
    if (options.start_revision.has_value() && options.start_revision.value() <= 0) {
        return std::unexpected(EtcdError(EtcdErrorType::kInvalidParam, "watch start_revision must be positive"));
    }

    std::string body;
    auto writer = make_json_writer(body);
    auto check_step = [](json::result<void> step) -> std::optional<EtcdError> {
        if (!step.has_value()) {
            return EtcdError(EtcdErrorType::kInternal, "encode watch request body: " + step.error());
        }
        return std::nullopt;
    };
    if (auto err = check_step(writer.start_object())) {
        return std::unexpected(std::move(*err));
    }
    if (auto err = check_step(writer.key("create_request"))) {
        return std::unexpected(std::move(*err));
    }
    if (auto err = check_step(writer.start_object())) {
        return std::unexpected(std::move(*err));
    }
    if (auto err = check_step(writer.key("key"))) {
        return std::unexpected(std::move(*err));
    }
    if (auto err = check_step(writer.string(encode_base64(key)))) {
        return std::unexpected(std::move(*err));
    }
    if (options.prefix) {
        if (auto err = check_step(writer.key("range_end"))) {
            return std::unexpected(std::move(*err));
        }
        if (auto err = check_step(writer.string(encode_base64(make_prefix_range_end(std::string(key)))))) {
            return std::unexpected(std::move(*err));
        }
    }
    if (options.start_revision.has_value()) {
        if (auto err = check_step(writer.key("start_revision"))) {
            return std::unexpected(std::move(*err));
        }
        if (auto err = check_step(writer.string(std::to_string(options.start_revision.value())))) {
            return std::unexpected(std::move(*err));
        }
    }
    if (options.prev_kv) {
        if (auto err = check_step(writer.key("prev_kv"))) {
            return std::unexpected(std::move(*err));
        }
        if (auto err = check_step(writer.boolean(true))) {
            return std::unexpected(std::move(*err));
        }
    }
    if (options.progress_notify) {
        if (auto err = check_step(writer.key("progress_notify"))) {
            return std::unexpected(std::move(*err));
        }
        if (auto err = check_step(writer.boolean(true))) {
            return std::unexpected(std::move(*err));
        }
    }
    if (auto err = check_step(writer.end_object())) {
        return std::unexpected(std::move(*err));
    }
    if (auto err = check_step(writer.end_object())) {
        return std::unexpected(std::move(*err));
    }
    if (auto done = writer.finish(); !done.has_value()) {
        return std::unexpected(EtcdError(EtcdErrorType::kInternal, "encode watch request body: " + done.error()));
    }
    return body;
}

/**
 * @brief 构建 Pipeline 事务(Txn) 请求的 JSON 请求体
 * @details 将多个操作（Put/Get/Delete）编码为 etcd v3 事务格式，
 *          所有操作放入 success 分支，compare 为空（无条件执行）。
 * @param operations Pipeline 操作列表
 * @return 成功返回 JSON 请求体字符串，参数无效返回 EtcdError
 */
inline std::expected<std::string, EtcdError> build_txn_body(std::span<const PipelineOp> operations)
{
    if (operations.empty()) {
        return std::unexpected(EtcdError(EtcdErrorType::kInvalidParam, "pipeline operations must not be empty"));
    }

    std::string body;
    auto writer = make_json_writer(body);
    // StreamWriter 失败粘滞：中间结果统一丢弃，由 finish() 统一检查
    (void)writer.start_object();
    (void)writer.key("compare");
    (void)writer.start_array();
    (void)writer.end_array();
    (void)writer.key("success");
    (void)writer.start_array();
    for (const auto& op : operations) {
        if (op.key.empty()) {
            return std::unexpected(EtcdError(EtcdErrorType::kInvalidParam, "pipeline op key must not be empty"));
        }
        if (op.limit.has_value() && op.limit.value() <= 0) {
            return std::unexpected(EtcdError(EtcdErrorType::kInvalidParam, "pipeline op limit must be positive"));
        }
        if (op.lease_id.has_value() && op.lease_id.value() <= 0) {
            return std::unexpected(EtcdError(EtcdErrorType::kInvalidParam, "pipeline op lease id must be positive"));
        }

        (void)writer.start_object();
        switch (op.type) {
        case PipelineOpType::Put: {
            (void)writer.key("request_put");
            (void)writer.start_object();
            (void)writer.key("key");
            (void)writer.string(encode_base64(op.key));
            (void)writer.key("value");
            (void)writer.string(encode_base64(op.value));
            if (op.lease_id.has_value()) {
                (void)writer.key("lease");
                (void)writer.string(std::to_string(op.lease_id.value()));
            }
            (void)writer.end_object();
            break;
        }
        case PipelineOpType::Get: {
            (void)writer.key("request_range");
            (void)writer.start_object();
            (void)writer.key("key");
            (void)writer.string(encode_base64(op.key));
            if (op.prefix) {
                (void)writer.key("range_end");
                (void)writer.string(encode_base64(make_prefix_range_end(op.key)));
            }
            if (op.limit.has_value()) {
                (void)writer.key("limit");
                (void)writer.number(op.limit.value());
            }
            (void)writer.end_object();
            break;
        }
        case PipelineOpType::Delete: {
            (void)writer.key("request_delete_range");
            (void)writer.start_object();
            (void)writer.key("key");
            (void)writer.string(encode_base64(op.key));
            if (op.prefix) {
                (void)writer.key("range_end");
                (void)writer.string(encode_base64(make_prefix_range_end(op.key)));
            }
            (void)writer.end_object();
            break;
        }
        }
        (void)writer.end_object();
    }
    (void)writer.end_array();
    (void)writer.key("failure");
    (void)writer.start_array();
    (void)writer.end_array();
    (void)writer.end_object();
    if (auto done = writer.finish(); !done.has_value()) {
        return std::unexpected(EtcdError(EtcdErrorType::kInternal, "encode txn request body: " + done.error()));
    }
    return body;
}

/**
 * @brief 构建 Pipeline 事务(Txn) 请求的 JSON 请求体（vector 重载）
 * @param operations Pipeline 操作列表
 * @return 成功返回 JSON 请求体字符串，参数无效返回 EtcdError
 */
inline std::expected<std::string, EtcdError> build_txn_body(const std::vector<PipelineOp>& operations)
{
    return build_txn_body(std::span<const PipelineOp>(operations.data(), operations.size()));
}

/**
 * @brief 解析 Pipeline 事务响应
 * @details 根据 succeeded 字段判断事务是否成功，然后逐条解析
 *          responses 数组中的 Put/Get/Delete 操作结果。
 * @param root 响应 JSON 对象
 * @param operation_types 各操作对应的类型列表
 * @return 成功返回 Pipeline 结果列表，失败返回 EtcdError
 */
inline std::expected<std::vector<PipelineItemResult>, EtcdError> parse_pipeline_responses(
    const json::Json& root,
    std::span<const PipelineOpType> operation_types)
{
    const json::Json succeeded_field = root.at("succeeded");
    if (succeeded_field.valid()) {
        auto succeeded_result = succeeded_field.as_bool();
        if (succeeded_result.has_value() && !succeeded_result.value()) {
            return std::unexpected(EtcdError(EtcdErrorType::kServer, "pipeline txn returned succeeded=false"));
        }
    }

    const json::Json responses_field = root.at("responses");
    if (!responses_field.valid()) {
        return std::unexpected(EtcdError(EtcdErrorType::kParse, "pipeline txn response missing responses field"));
    }

    if (!responses_field.is_array()) {
        return std::unexpected(make_json_parse_error("parse pipeline responses as array", "JSON value is not an array"));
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

/**
 * @brief 解析 Pipeline 事务响应（PipelineOp 重载）
 * @details 从操作列表中提取类型信息后委托给类型版本的重载。
 * @param root 响应 JSON 对象
 * @param operations Pipeline 操作列表
 * @return 成功返回 Pipeline 结果列表，失败返回 EtcdError
 */
inline std::expected<std::vector<PipelineItemResult>, EtcdError> parse_pipeline_responses(
    const json::Json& root,
    std::span<const PipelineOp> operations)
{
    std::vector<PipelineOpType> operation_types;
    operation_types.reserve(operations.size());
    for (const auto& op : operations) {
        operation_types.push_back(op.type);
    }
    return parse_pipeline_responses(root, std::span<const PipelineOpType>(operation_types.data(), operation_types.size()));
}

/**
 * @brief 解析 Put 操作响应
 * @details 解析响应体并检查是否包含 etcd 服务端错误字段。
 * @param body HTTP 响应体
 * @return 成功返回 void，失败返回 EtcdError
 */
inline std::expected<void, EtcdError> parse_put_response(const std::string& body)
{
    auto root = parse_etcd_success_object(body, "parse put response");
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    return {};
}

/**
 * @brief 解析 Range(Get) 操作响应
 * @details 解析响应体中的 kvs 数组，返回键值对列表。
 * @param body HTTP 响应体
 * @return 成功返回键值对列表，失败返回 EtcdError
 */
inline std::expected<std::vector<EtcdKeyValue>, EtcdError> parse_get_response_kvs(const std::string& body)
{
    auto root = parse_etcd_success_object(body, "parse get response");
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    return parse_kvs_from_object(root.value(), "parse get response");
}

/**
 * @brief 解析 DeleteRange 操作响应
 * @details 从响应体中提取 deleted 字段，返回删除的键数量。
 * @param body HTTP 响应体
 * @return 成功返回删除数量，失败返回 EtcdError
 */
inline std::expected<int64_t, EtcdError> parse_delete_response_deleted_count(const std::string& body)
{
    auto root = parse_etcd_success_object(body, "parse delete response");
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    return find_int_field(root.value(), "deleted").value_or(0);
}

/**
 * @brief 解析 LeaseGrant 操作响应
 * @details 从响应体中提取 ID 字段，返回分配的租约 ID。
 * @param body HTTP 响应体
 * @return 成功返回租约 ID，失败返回 EtcdError
 */
inline std::expected<int64_t, EtcdError> parse_lease_grant_response_id(const std::string& body)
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
 * @details 从响应体中提取 ID 字段并与期望的租约 ID 进行比对。
 * @param body HTTP 响应体
 * @param expected_lease_id 期望续期的租约 ID
 * @return 成功返回租约 ID，ID 不匹配或解析失败返回 EtcdError
 */
inline std::expected<int64_t, EtcdError> parse_lease_keep_alive_response_id(
    const std::string& body,
    int64_t expected_lease_id)
{
    auto root = parse_etcd_success_object(body, "parse lease keepalive response");
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }

    const auto response_id = find_int_field(root.value(), "ID");
    if (response_id.has_value() && response_id.value() != expected_lease_id) {
        return std::unexpected(EtcdError(EtcdErrorType::kParse, "lease keepalive response id mismatch"));
    }
    return expected_lease_id;
}

/**
 * @brief 解析 LeaseRevoke 操作响应
 * @param body HTTP 响应体
 * @return 成功返回 void，失败返回 EtcdError
 */
inline std::expected<void, EtcdError> parse_lease_revoke_response(const std::string& body)
{
    auto root = parse_etcd_success_object(body, "parse lease revoke response");
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    return {};
}

/**
 * @brief 解析 Pipeline 事务(Txn) 响应（操作类型版本）
 * @details 先解析顶层响应体，再委托给 parse_pipeline_responses 进行逐条解析。
 * @param body HTTP 响应体
 * @param operation_types 各操作对应的类型列表
 * @return 成功返回 Pipeline 结果列表，失败返回 EtcdError
 */
inline std::expected<std::vector<PipelineItemResult>, EtcdError> parse_pipeline_txn_response(
    const std::string& body,
    std::span<const PipelineOpType> operation_types)
{
    auto root = parse_etcd_success_object(body, "parse pipeline txn response");
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    return parse_pipeline_responses(root.value(), operation_types);
}

/**
 * @brief 解析 Pipeline 事务(Txn) 响应（PipelineOp 版本）
 * @details 先解析顶层响应体，再委托给 parse_pipeline_responses 进行逐条解析。
 * @param body HTTP 响应体
 * @param operations Pipeline 操作列表
 * @return 成功返回 Pipeline 结果列表，失败返回 EtcdError
 */
inline std::expected<std::vector<PipelineItemResult>, EtcdError> parse_pipeline_txn_response(
    const std::string& body,
    std::span<const PipelineOp> operations)
{
    auto root = parse_etcd_success_object(body, "parse pipeline txn response");
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    return parse_pipeline_responses(root.value(), operations);
}

/**
 * @brief 解析 Watch 响应
 * @details 解析 watch 事件流的单个 JSON 响应，提取 watch_id、created、canceled、
 *          compact_revision 等元信息，以及事件列表中每个事件的类型(PUT/DELETE)
 *          和键值对（包含可选的 prev_kv）。
 * @param body Watch 响应体字符串
 * @return 成功返回 EtcdWatchResponse，解析失败返回 EtcdError
 */
inline std::expected<EtcdWatchResponse, EtcdError> parse_watch_response(const std::string& body)
{
    EtcdError parse_error(EtcdErrorType::kSuccess);
    auto root = parse_json_object(body, thread_local_json_parser(), &parse_error, "parse watch response");
    if (!root.has_value()) {
        return std::unexpected(std::move(parse_error));
    }

    const json::Json result_field = root.value().at("result");
    if (!result_field.valid()) {
        return std::unexpected(EtcdError(EtcdErrorType::kParse, "watch response missing result"));
    }

    if (!result_field.is_object()) {
        return std::unexpected(make_json_parse_error("parse watch result as object", "JSON value is not an object"));
    }

    const json::Json& result_object = result_field;

    EtcdWatchResponse response;
    if (const json::Json header_field = result_object.at("header");
        header_field.valid() && header_field.is_object()) {
        response.header_revision = find_int_field(header_field, "revision").value_or(0);
    }
    response.watch_id = find_int_field(result_object, "watch_id").value_or(0);
    response.compact_revision = find_int_field(result_object, "compact_revision").value_or(0);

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
        return std::unexpected(make_json_parse_error("parse watch events as array", "JSON value is not an array"));
    }

    for (size_t event_index = 0; event_index < events_field.size(); ++event_index) {
        const json::Json event_object = events_field.at(event_index);
        if (!event_object.is_object()) {
            return std::unexpected(make_json_parse_error("parse watch event as object", "JSON value is not an object"));
        }

        EtcdWatchEvent event;

        if (auto type_string = find_string_field(event_object, "type"); type_string.has_value()) {
            if (type_string.value() == "PUT") {
                event.type = EtcdWatchEventType::Put;
            } else if (type_string.value() == "DELETE") {
                event.type = EtcdWatchEventType::Delete;
            } else {
                event.type = EtcdWatchEventType::Unknown;
            }
        }

        const json::Json kv_field = event_object.at("kv");
        if (kv_field.valid()) {
            if (!kv_field.is_object()) {
                return std::unexpected(make_json_parse_error("parse watch kv as object", "JSON value is not an object"));
            }
            auto kv_result = parse_kv_object(kv_field, "parse watch kv");
            if (!kv_result.has_value()) {
                return std::unexpected(kv_result.error());
            }
            event.kv = std::move(kv_result.value());
            if (event.type == EtcdWatchEventType::Unknown) {
                event.type = event.kv.value.empty()
                    ? EtcdWatchEventType::Delete
                    : EtcdWatchEventType::Put;
            }
        }

        const json::Json prev_kv_field = event_object.at("prev_kv");
        if (prev_kv_field.valid()) {
            if (!prev_kv_field.is_object()) {
                return std::unexpected(make_json_parse_error("parse watch prev_kv as object", "JSON value is not an object"));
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

} // namespace galay::etcd::internal

#endif // GALAY_ETCD_INTERNAL_H
