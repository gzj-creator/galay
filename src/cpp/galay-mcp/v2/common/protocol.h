/**
 * @file protocol.h
 * @brief MCP 2026-07-28 核心协议类型与编解码接口。
 */

#ifndef GALAY_MCP_V2_PROTOCOL_H
#define GALAY_MCP_V2_PROTOCOL_H

#include "../../common/mcp_error.h"
#include <serde/json/json.hpp>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <istream>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace galay::mcp::v2 {

inline constexpr const char* MCP_VERSION = "2026-07-28";
inline constexpr const char* JSONRPC_VERSION = "2.0";

namespace Methods {
inline constexpr const char* SERVER_DISCOVER = "server/discover";
inline constexpr const char* TOOLS_LIST = "tools/list";
inline constexpr const char* TOOLS_CALL = "tools/call";
inline constexpr const char* RESOURCES_LIST = "resources/list";
inline constexpr const char* RESOURCES_TEMPLATES_LIST = "resources/templates/list";
inline constexpr const char* RESOURCES_READ = "resources/read";
inline constexpr const char* PROMPTS_LIST = "prompts/list";
inline constexpr const char* PROMPTS_GET = "prompts/get";
inline constexpr const char* SUBSCRIPTIONS_LISTEN = "subscriptions/listen";
inline constexpr const char* CANCELLED = "notifications/cancelled";
}

namespace NotificationMethods {
inline constexpr const char* SUBSCRIPTIONS_ACKNOWLEDGED =
    "notifications/subscriptions/acknowledged";
inline constexpr const char* TOOLS_LIST_CHANGED = "notifications/tools/list_changed";
inline constexpr const char* RESOURCES_LIST_CHANGED =
    "notifications/resources/list_changed";
inline constexpr const char* RESOURCES_UPDATED = "notifications/resources/updated";
inline constexpr const char* PROMPTS_LIST_CHANGED = "notifications/prompts/list_changed";
}

namespace ErrorCodes {
inline constexpr int PARSE_ERROR = -32700;
inline constexpr int INVALID_REQUEST = -32600;
inline constexpr int METHOD_NOT_FOUND = -32601;
inline constexpr int INVALID_PARAMS = -32602;
inline constexpr int INTERNAL_ERROR = -32603;
inline constexpr int HEADER_MISMATCH = -32020;
inline constexpr int MISSING_REQUIRED_CLIENT_CAPABILITY = -32021;
inline constexpr int UNSUPPORTED_PROTOCOL_VERSION = -32022;
}

using RequestId = std::variant<int64_t, std::string>;

/** @brief 实现身份；name/version 必填，其余字段按规范可选。 */
struct Implementation {
    std::string name;
    std::string version;
    std::optional<std::string> title;
    std::optional<std::string> description;
    std::optional<std::string> websiteUrl;
    std::string icons;

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
    static std::expected<Implementation, McpError> decode(const json::Json& element);
};

/** @brief 每个 2026-07-28 请求必须携带的元数据。 */
struct RequestMeta {
    std::string protocolVersion{MCP_VERSION};
    std::string clientCapabilities{"{}"};
    std::optional<Implementation> clientInfo;
    std::optional<std::string> logLevel;
    std::optional<RequestId> progressToken;

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
    static std::expected<RequestMeta, McpError> decode(const json::Json& element);
};

/** @brief 服务器发现所返回的能力集合。 */
struct ServerCapabilities {
    std::string extensions;
    bool tools = false;
    bool resources = false;
    bool prompts = false;
    bool completions = false;
    bool logging = false;
    bool toolsListChanged = false;
    bool resourcesListChanged = false;
    bool resourceSubscriptions = false;
    bool promptsListChanged = false;

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
    static std::expected<ServerCapabilities, McpError> decode(const json::Json& element);
};

/** @brief 2026-07-28 工具描述；JSON Schema 以已校验的原始 JSON 保存。 */
struct Tool {
    std::string name;
    std::string inputSchema{"{\"type\":\"object\"}"};
    std::optional<std::string> title;
    std::optional<std::string> description;
    std::optional<std::string> outputSchema;
    std::optional<std::string> annotations;
    std::optional<std::string> icons;
    std::optional<std::string> meta;

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
    static std::expected<Tool, McpError> decode(const json::Json& element);
};

struct Resource {
    std::string uri;
    std::string name;
    std::optional<std::string> title;
    std::optional<std::string> description;
    std::optional<std::string> mimeType;
    std::optional<uint64_t> size;
    std::optional<std::string> annotations;
    std::optional<std::string> icons;
    std::optional<std::string> meta;

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
    static std::expected<Resource, McpError> decode(const json::Json& element);
};

struct PromptArgument {
    std::string name;
    std::optional<std::string> title;
    std::optional<std::string> description;
    bool required = false;

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
    static std::expected<PromptArgument, McpError> decode(const json::Json& element);
};

struct Prompt {
    std::string name;
    std::optional<std::string> title;
    std::optional<std::string> description;
    std::vector<PromptArgument> arguments;
    std::optional<std::string> icons;
    std::optional<std::string> meta;

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
    static std::expected<Prompt, McpError> decode(const json::Json& element);
};

enum class CacheScope {
    Public,
    Private
};

enum class ResultType {
    Complete,
    InputRequired,
    Extension
};

struct ResultView {
    ResultType type{ResultType::Complete};
    std::string typeName;
    json::Json result;
};

struct ParsedResult {
    ResultView result;

    ParsedResult() = default;
    ParsedResult(ParsedResult&&) noexcept = default;
    ParsedResult& operator=(ParsedResult&&) noexcept = default;
    ParsedResult(const ParsedResult&) = delete;
    ParsedResult& operator=(const ParsedResult&) = delete;
};

/** @brief `server/discover` 的可缓存结果。 */
struct DiscoverResult {
    std::vector<std::string> supportedVersions{MCP_VERSION};
    ServerCapabilities capabilities;
    std::optional<std::string> instructions;
    std::optional<Implementation> serverInfo;
    uint64_t ttlMs = 0;
    CacheScope cacheScope{CacheScope::Private};

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
    static std::expected<DiscoverResult, McpError> decode(const json::Json& element);
};

/** @brief tools/resources/prompts 列表结果的公共编码器。 */
struct ListResult {
    std::string field;
    std::vector<std::string> items;
    std::optional<std::string> nextCursor;
    uint64_t ttlMs = 0;
    CacheScope cacheScope{CacheScope::Private};
    std::optional<Implementation> serverInfo;

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
};

struct JsonRpcRequest {
    RequestId id{int64_t{0}};
    std::string method;
    std::optional<std::string> params;

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
};

struct JsonRpcError {
    std::string message;
    std::optional<std::string> data;
    int code = 0;

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
    static std::expected<JsonRpcError, McpError> decode(const json::Json& element);
};

/** @brief 工具执行结果。content 中每项必须是一个完整内容块 JSON 对象。 */
struct ToolCallResult {
    std::vector<std::string> content;
    std::optional<std::string> structuredContent;
    bool isError = false;
    std::optional<Implementation> serverInfo;

    [[nodiscard]] static std::expected<ToolCallResult, McpError> text(std::string value);
    [[nodiscard]] std::expected<std::string, McpError> encode() const;
};

/** @brief 资源读取结果。contents 中每项必须是 Text/BlobResourceContents JSON。 */
struct ReadResourceResult {
    std::vector<std::string> contents;
    uint64_t ttlMs = 0;
    CacheScope cacheScope{CacheScope::Private};
    std::optional<Implementation> serverInfo;

    [[nodiscard]] static std::expected<ReadResourceResult, McpError> text(
        std::string uri,
        std::string value,
        std::optional<std::string> mimeType = std::nullopt);
    [[nodiscard]] std::expected<std::string, McpError> encode() const;
};

/** @brief 提示获取结果。messages 中每项必须是完整 PromptMessage JSON。 */
struct GetPromptResult {
    std::vector<std::string> messages;
    std::optional<std::string> description;
    std::optional<Implementation> serverInfo;

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
};

struct RequestView {
    RequestId id{int64_t{0}};
    std::string method;
    json::Json params;
    RequestMeta meta;
};

struct ParsedRequest {
    RequestView request;

    ParsedRequest() = default;
    ParsedRequest(ParsedRequest&&) noexcept = default;
    ParsedRequest& operator=(ParsedRequest&&) noexcept = default;
    ParsedRequest(const ParsedRequest&) = delete;
    ParsedRequest& operator=(const ParsedRequest&) = delete;
};

enum class InboundKind {
    Request,
    Notification,
};

struct NotificationView {
    std::string method;
    json::Json params;
    bool hasParams = false;
};

struct InboundMessage {
    InboundKind kind{InboundKind::Request};
    ParsedRequest request;
    NotificationView notification;

    InboundMessage() = default;
    InboundMessage(InboundMessage&&) noexcept = default;
    InboundMessage& operator=(InboundMessage&&) noexcept = default;
    InboundMessage(const InboundMessage&) = delete;
    InboundMessage& operator=(const InboundMessage&) = delete;
};

struct InboundError {
    std::optional<RequestId> id;
    McpError error;
};

struct ResponseView {
    RequestId id{int64_t{0}};
    json::Json result;
    json::Json error;
    bool hasResult = false;
    bool hasError = false;
    bool hasNullId = false;
};

struct ParsedResponse {
    ResponseView response;

    ParsedResponse() = default;
    ParsedResponse(ParsedResponse&&) noexcept = default;
    ParsedResponse& operator=(ParsedResponse&&) noexcept = default;
    ParsedResponse(const ParsedResponse&) = delete;
    ParsedResponse& operator=(const ParsedResponse&) = delete;
};

/** @brief `subscriptions/listen` 中显式选择的通知集合。 */
struct SubscriptionFilter {
    std::vector<std::string> resourceSubscriptions;
    bool toolsListChanged = false;
    bool resourcesListChanged = false;
    bool promptsListChanged = false;

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
    static std::expected<SubscriptionFilter, McpError> decode(
        const json::Json& element);
};

[[nodiscard]] std::expected<std::string, McpError> make_request_params(
    const RequestMeta& meta);

[[nodiscard]] std::expected<std::string, McpError> make_request_params(
    const RequestMeta& meta,
    std::string_view fieldsJson);

std::expected<InboundMessage, InboundError> parse_inbound_message(std::string_view body);
std::expected<ParsedRequest, McpError> parse_request(std::string_view body);
std::expected<ParsedResult, McpError> parse_result(std::string_view body);
std::expected<ParsedResponse, McpError> parse_response_doc(const json::Json& document);
std::expected<ParsedResponse, McpError> parse_response(std::string_view body);

[[nodiscard]] std::expected<std::string, McpError> make_result_response(
    const RequestId& id,
    std::string_view resultJson);
[[nodiscard]] std::expected<std::string, McpError> make_error_response(
    const std::optional<RequestId>& id,
    int code,
    std::string_view message,
    std::optional<std::string_view> details = std::nullopt);
[[nodiscard]] std::expected<std::string, McpError> make_unsupported_protocol_version_response(
    const RequestId& id,
    std::string_view requested,
    const std::vector<std::string>& supported);

[[nodiscard]] std::expected<std::string, McpError> make_subscription_acknowledged_notification(
    const RequestId& id,
    const SubscriptionFilter& accepted);

[[nodiscard]] std::expected<std::string, McpError> make_subscription_notification(
    std::string_view method,
    const RequestId& id,
    std::optional<std::string_view> uri = std::nullopt);

[[nodiscard]] std::expected<std::string, McpError> make_subscription_complete_response(
    const RequestId& id);

std::string encode_sse_event(std::string_view message);
std::optional<std::string> extract_sse_event_data(std::string_view event);
std::expected<std::optional<std::string>, McpError> parse_sse_event(
    std::string_view event);

std::expected<std::string, McpError> read_bounded_stdio_line(
    std::istream& input,
    std::size_t max_bytes);

} // namespace galay::mcp::v2

#include "protocol_fields.h"

#endif // GALAY_MCP_V2_PROTOCOL_H
