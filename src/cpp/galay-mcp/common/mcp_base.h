/**
 * @file mcp_base.h
 * @brief MCP协议基础类型定义
 * @author galay-mcp
 * @version 2.0.0
 */

#ifndef GALAY_MCP_COMMON_MCPBASE_H
#define GALAY_MCP_COMMON_MCPBASE_H

#include "mcp_error.h"
#include <serde/json/json.hpp>
#include "../../galay-kernel/core/task.h"
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace galay::mcp {

inline constexpr const char* MCP_VERSION = "2026-07-28"; ///< MCP协议版本号
inline constexpr const char* JSONRPC_VERSION = "2.0"; ///< JSON-RPC协议版本号

using RequestId = std::variant<std::int64_t, std::string>;

/**
 * @brief MCP消息类型枚举
 */
enum class MessageType {
    Request, ///< 请求消息
    Response, ///< 响应消息
    Notification, ///< 通知消息
    Error ///< 错误消息
};

/**
 * @brief MCP协议方法名称常量
 */
namespace Methods {
    inline constexpr const char* INITIALIZE = "initialize";
    inline constexpr const char* INITIALIZED = "notifications/initialized";
    inline constexpr const char* PING = "ping";
    inline constexpr const char* SERVER_DISCOVER = "server/discover";
    inline constexpr const char* SUBSCRIPTIONS_LISTEN = "subscriptions/listen";
    inline constexpr const char* CANCELLED = "notifications/cancelled";
    inline constexpr const char* TOOLS_LIST = "tools/list";
    inline constexpr const char* TOOLS_CALL = "tools/call";
    inline constexpr const char* RESOURCES_LIST = "resources/list";
    inline constexpr const char* RESOURCES_READ = "resources/read";
    inline constexpr const char* PROMPTS_LIST = "prompts/list";
    inline constexpr const char* PROMPTS_GET = "prompts/get";
}

/**
 * @brief 内容类型枚举
 */
enum class ContentType {
    Text,
    Image,
    Resource
};

/**
 * @brief 内容项结构
 */
struct Content {
    std::string text;
    std::string data;
    std::string mimeType;
    std::string uri;
    ContentType type{ContentType::Text};

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
    static std::expected<Content, McpError> decode(const json::Json& element);
};

/**
 * @brief 工具定义结构
 */
struct Tool {
    std::string name;
    std::string description;
    std::string inputSchema;

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
    static std::expected<Tool, McpError> decode(const json::Json& element);
};

/**
 * @brief 资源定义结构
 */
struct Resource {
    std::string uri;
    std::string name;
    std::string description;
    std::string mimeType;

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
    static std::expected<Resource, McpError> decode(const json::Json& element);
};

/**
 * @brief 提示参数定义结构
 */
struct PromptArgument {
    std::string name;
    std::string description;
    bool required{false};

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
    static std::expected<PromptArgument, McpError> decode(const json::Json& element);
};

/**
 * @brief 提示定义结构
 */
struct Prompt {
    std::string name;
    std::string description;
    std::vector<PromptArgument> arguments;

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
    static std::expected<Prompt, McpError> decode(const json::Json& element);
};

/**
 * @brief 客户端信息结构
 */
struct ClientInfo {
    std::string name;
    std::string version;

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
    static std::expected<ClientInfo, McpError> decode(const json::Json& element);
};

/**
 * @brief 服务器信息结构
 */
struct ServerInfo {
    std::string name;
    std::string version;
    std::string capabilities;

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
    static std::expected<ServerInfo, McpError> decode(const json::Json& element);
};

/**
 * @brief 服务器能力结构
 */
struct ServerCapabilities {
    bool tools = false;
    bool resources = false;
    bool prompts = false;
    bool logging = false;

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
    static std::expected<ServerCapabilities, McpError> decode(const json::Json& element);
};

/**
 * @brief 初始化请求参数结构
 */
struct InitializeParams {
    std::string protocolVersion;
    ClientInfo clientInfo;
    std::string capabilities;

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
    static std::expected<InitializeParams, McpError> decode(const json::Json& element);
};

/**
 * @brief 初始化响应结果结构
 */
struct InitializeResult {
    std::string protocolVersion;
    ServerInfo serverInfo;
    ServerCapabilities capabilities;

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
    static std::expected<InitializeResult, McpError> decode(const json::Json& element);
};

/**
 * @brief 工具调用参数结构
 */
struct ToolCallParams {
    std::string name;
    std::string arguments;

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
    static std::expected<ToolCallParams, McpError> decode(const json::Json& element);
};

/**
 * @brief 工具调用结果结构
 */
struct ToolCallResult {
    std::vector<Content> content;
    bool isError = false;

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
    static std::expected<ToolCallResult, McpError> decode(const json::Json& element);
};

/**
 * @brief JSON-RPC请求结构
 */
struct JsonRpcRequest {
    std::string jsonrpc = JSONRPC_VERSION;
    std::optional<RequestId> id;
    std::string method;
    std::optional<std::string> params;

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
};

/**
 * @brief JSON-RPC响应结构
 */
struct JsonRpcResponse {
    std::string jsonrpc = JSONRPC_VERSION;
    std::optional<RequestId> id;
    std::optional<std::string> result;
    std::optional<std::string> error;

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
    static std::expected<JsonRpcResponse, McpError> decode(const json::Json& element);
};

/**
 * @brief JSON-RPC通知结构
 */
struct JsonRpcNotification {
    std::string jsonrpc = JSONRPC_VERSION;
    std::string method;
    std::optional<std::string> params;

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
};

/**
 * @brief JSON-RPC错误结构
 */
struct JsonRpcError {
    std::string message;
    std::optional<std::string> data;
    int code = 0;

    [[nodiscard]] std::expected<std::string, McpError> encode() const;
    static std::expected<JsonRpcError, McpError> decode(const json::Json& element);
};

/**
 * @brief JSON-RPC标准错误码常量
 */
namespace ErrorCodes {
    inline constexpr int PARSE_ERROR = -32700;
    inline constexpr int INVALID_REQUEST = -32600;
    inline constexpr int METHOD_NOT_FOUND = -32601;
    inline constexpr int INVALID_PARAMS = -32602;
    inline constexpr int INTERNAL_ERROR = -32603;
    inline constexpr int SERVER_ERROR_START = -32099;
    inline constexpr int SERVER_ERROR_END = -32000;
}

} // namespace galay::mcp

#include "protocol_fields.h"

#endif // GALAY_MCP_COMMON_MCPBASE_H
