/**
 * @file mcp_error.h
 * @brief MCP协议错误类型与错误处理
 * @author galay-mcp
 * @version 1.0.0
 *
 * @details 定义MCP协议中的错误码枚举、错误类以及各类静态工厂方法，
 *          覆盖连接、协议、JSON-RPC、工具、资源、提示等错误场景。
 */

#ifndef GALAY_MCP_COMMON_MCPERROR_H
#define GALAY_MCP_COMMON_MCPERROR_H

#include <string>
#include <system_error>

namespace galay::mcp {

/**
 * @brief MCP错误码枚举
 * @details 按错误类别分段定义：连接(1xxx)、协议(2xxx)、JSON-RPC(3xxx)、
 *          工具(4xxx)、资源(5xxx)、提示(6xxx)、初始化(7xxx)、IO(8xxx)
 */
enum class McpErrorCode {
    kSuccess = 0, ///< 成功，无错误

    kConnectionFailed = 1000, ///< 连接失败
    kConnectionClosed = 1001, ///< 连接已关闭
    kConnectionTimeout = 1002, ///< 连接超时

    kProtocolError = 2000, ///< 协议错误
    kInvalidMessage = 2001, ///< 无效消息
    kInvalidMethod = 2002, ///< 无效方法
    kInvalidParams = 2003, ///< 无效参数
    kInvalidTransportMode = 2004, ///< 当前客户端模式不支持所调用的接口
    kTimeout = 2005, ///< 请求超时
    kCancelled = 2006, ///< 请求已取消
    kOverload = 2007, ///< 请求过载或超过并发限制
    kUnauthorized = 2008, ///< 未授权
    kPayloadTooLarge = 2009, ///< 请求或响应负载过大

    kParseError = 3000, ///< JSON解析错误
    kInvalidRequest = 3001, ///< 无效请求
    kMethodNotFound = 3002, ///< 方法未找到
    kInternalError = 3003, ///< 内部错误

    kToolNotFound = 4000, ///< 工具未找到
    kToolExecutionFailed = 4001, ///< 工具执行失败

    kResourceNotFound = 5000, ///< 资源未找到
    kResourceAccessDenied = 5001, ///< 资源访问被拒绝

    kPromptNotFound = 6000, ///< 提示未找到

    kInitializationFailed = 7000, ///< 初始化失败
    kAlreadyInitialized = 7001, ///< 已经初始化
    kNotInitialized = 7002, ///< 尚未初始化

    kReadError = 8000, ///< 读取错误
    kWriteError = 8001, ///< 写入错误

    kUnknown = 9999 ///< 未知错误
};

/**
 * @brief MCP错误类
 * @details 封装错误码、错误消息和错误详情，提供丰富的静态工厂方法
 */
class McpError {
public:
    McpError() : m_message(""), m_code(McpErrorCode::kSuccess) {} ///< 默认构造，表示成功

    /**
     * @brief 带错误码和消息的构造函数
     * @param code 错误码
     * @param message 错误消息
     */
    McpError(McpErrorCode code, const std::string& message)
        : m_message(message), m_code(code) {}

    /**
     * @brief 带错误码、消息和详情的构造函数
     * @param code 错误码
     * @param message 错误消息
     * @param details 错误详情
     */
    McpError(McpErrorCode code, const std::string& message, const std::string& details)
        : m_message(message), m_details(details), m_code(code) {}

    /**
     * @brief 获取错误码
     * @return 当前对象的类型、状态或错误码
     */
    McpErrorCode code() const { return m_code; }
    /**
     * @brief 获取错误消息
     * @return 当前错误的描述消息
     */
    const std::string& message() const { return m_message; }
    /**
     * @brief 获取错误详情
     * @return const std::string& 引用
     */
    const std::string& details() const { return m_details; }
    /**
     * @brief 判断是否成功
     * @return 满足所检查条件时返回 true，否则返回 false
     */
    bool is_success() const { return m_code == McpErrorCode::kSuccess; }

    /**
     * @brief 转换为可读字符串
     * @return 包含错误码和消息的字符串
     */
    std::string to_string() const;

    /**
     * @brief 转换为JSON-RPC标准错误码
     * @return JSON-RPC错误码整数
     */
    int to_json_rpc_error_code() const;

    /**
     * @brief 创建成功错误对象
     * @return 表示成功的McpError
     */
    static McpError success() {
        return McpError(McpErrorCode::kSuccess, "");
    }

    /**
     * @brief 创建连接失败错误
     * @param details 错误详情
     * @return 连接失败的McpError
     */
    static McpError connection_failed(const std::string& details = "") {
        return McpError(McpErrorCode::kConnectionFailed, "Connection failed", details);
    }

    /**
     * @brief 创建连接关闭错误
     * @param details 错误详情
     * @return 连接关闭的McpError
     */
    static McpError connection_closed(const std::string& details = "") {
        return McpError(McpErrorCode::kConnectionClosed, "Connection closed", details);
    }

    /**
     * @brief 创建连接错误
     * @param details 错误详情
     * @return 连接错误的McpError
     */
    static McpError connection_error(const std::string& details = "") {
        return McpError(McpErrorCode::kConnectionFailed, "Connection error", details);
    }

    /**
     * @brief 创建协议错误
     * @param details 错误详情
     * @return 协议错误的McpError
     */
    static McpError protocol_error(const std::string& details = "") {
        return McpError(McpErrorCode::kProtocolError, "Protocol error", details);
    }

    /**
     * @brief 创建无效消息错误
     * @param details 错误详情
     * @return 无效消息的McpError
     */
    static McpError invalid_message(const std::string& details = "") {
        return McpError(McpErrorCode::kInvalidMessage, "Invalid message", details);
    }

    /**
     * @brief 创建无效方法错误
     * @param method 无效的方法名
     * @return 无效方法的McpError
     */
    static McpError invalid_method(const std::string& method) {
        return McpError(McpErrorCode::kInvalidMethod, "Invalid method", method);
    }

    /**
     * @brief 创建无效参数错误
     * @param details 错误详情
     * @return 无效参数的McpError
     */
    static McpError invalid_params(const std::string& details = "") {
        return McpError(McpErrorCode::kInvalidParams, "Invalid parameters", details);
    }

    /**
     * @brief 创建无效传输模式错误
     * @param details 错误详情
     * @return 无效传输模式的McpError
     */
    static McpError invalid_transport_mode(const std::string& details = "") {
        return McpError(McpErrorCode::kInvalidTransportMode, "Invalid transport mode", details);
    }

    /**
     * @brief 创建请求超时错误
     * @param details 错误详情
     * @return 请求超时的McpError
     */
    static McpError timeout(const std::string& details = "") {
        return McpError(McpErrorCode::kTimeout, "Request timeout", details);
    }

    /**
     * @brief 创建请求取消错误
     * @param details 错误详情
     * @return 请求取消的McpError
     */
    static McpError cancelled(const std::string& details = "") {
        return McpError(McpErrorCode::kCancelled, "Request cancelled", details);
    }

    /**
     * @brief 创建过载错误
     * @param details 错误详情
     * @return 过载的McpError
     */
    static McpError overload(const std::string& details = "") {
        return McpError(McpErrorCode::kOverload, "Overload", details);
    }

    /**
     * @brief 创建未授权错误
     * @param details 错误详情
     * @return 未授权的McpError
     */
    static McpError unauthorized(const std::string& details = "") {
        return McpError(McpErrorCode::kUnauthorized, "Unauthorized", details);
    }

    /**
     * @brief 创建负载过大错误
     * @param details 错误详情
     * @return 负载过大的McpError
     */
    static McpError payload_too_large(const std::string& details = "") {
        return McpError(McpErrorCode::kPayloadTooLarge, "Payload too large", details);
    }

    /**
     * @brief 创建解析错误
     * @param details 错误详情
     * @return 解析错误的McpError
     */
    static McpError parse_error(const std::string& details = "") {
        return McpError(McpErrorCode::kParseError, "Parse error", details);
    }

    /**
     * @brief 创建无效请求错误
     * @param details 错误详情
     * @return 无效请求的McpError
     */
    static McpError invalid_request(const std::string& details = "") {
        return McpError(McpErrorCode::kInvalidRequest, "Invalid request", details);
    }

    /**
     * @brief 创建方法未找到错误
     * @param method 未找到的方法名
     * @return 方法未找到的McpError
     */
    static McpError method_not_found(const std::string& method) {
        return McpError(McpErrorCode::kMethodNotFound, "Method not found", method);
    }

    /**
     * @brief 创建内部错误
     * @param details 错误详情
     * @return 内部错误的McpError
     */
    static McpError internal_error(const std::string& details = "") {
        return McpError(McpErrorCode::kInternalError, "Internal error", details);
    }

    /**
     * @brief 创建工具未找到错误
     * @param toolName 未找到的工具名称
     * @return 工具未找到的McpError
     */
    static McpError tool_not_found(const std::string& toolName) {
        return McpError(McpErrorCode::kToolNotFound, "Tool not found", toolName);
    }

    /**
     * @brief 创建工具执行失败错误
     * @param details 错误详情
     * @return 工具执行失败的McpError
     */
    static McpError tool_execution_failed(const std::string& details = "") {
        return McpError(McpErrorCode::kToolExecutionFailed, "Tool execution failed", details);
    }

    /**
     * @brief 创建工具错误
     * @param details 错误详情
     * @return 工具错误的McpError
     */
    static McpError tool_error(const std::string& details = "") {
        return McpError(McpErrorCode::kToolExecutionFailed, "Tool error", details);
    }

    /**
     * @brief 创建资源未找到错误
     * @param uri 未找到的资源URI
     * @return 资源未找到的McpError
     */
    static McpError resource_not_found(const std::string& uri) {
        return McpError(McpErrorCode::kResourceNotFound, "Resource not found", uri);
    }

    /**
     * @brief 创建提示未找到错误
     * @param name 未找到的提示名称
     * @return 提示未找到的McpError
     */
    static McpError prompt_not_found(const std::string& name) {
        return McpError(McpErrorCode::kPromptNotFound, "Prompt not found", name);
    }

    /**
     * @brief 创建初始化失败错误
     * @param details 错误详情
     * @return 初始化失败的McpError
     */
    static McpError initialization_failed(const std::string& details = "") {
        return McpError(McpErrorCode::kInitializationFailed, "Initialization failed", details);
    }

    /**
     * @brief 创建已初始化错误
     * @return 已初始化的McpError
     */
    static McpError already_initialized() {
        return McpError(McpErrorCode::kAlreadyInitialized, "Already initialized", "");
    }

    /**
     * @brief 创建未初始化错误
     * @return 未初始化的McpError
     */
    static McpError not_initialized() {
        return McpError(McpErrorCode::kNotInitialized, "Not initialized", "");
    }

    /**
     * @brief 创建读取错误
     * @param details 错误详情
     * @return 读取错误的McpError
     */
    static McpError read_error(const std::string& details = "") {
        return McpError(McpErrorCode::kReadError, "Read error", details);
    }

    /**
     * @brief 创建写入错误
     * @param details 错误详情
     * @return 写入错误的McpError
     */
    static McpError write_error(const std::string& details = "") {
        return McpError(McpErrorCode::kWriteError, "Write error", details);
    }

    /**
     * @brief 创建未知错误
     * @param details 错误详情
     * @return 未知错误的McpError
     */
    static McpError unknown(const std::string& details = "") {
        return McpError(McpErrorCode::kUnknown, "Unknown error", details);
    }

    /**
     * @brief 创建无效响应错误
     * @param details 错误详情
     * @return 无效响应的McpError
     */
    static McpError invalid_response(const std::string& details = "") {
        return McpError(McpErrorCode::kInvalidMessage, "Invalid response", details);
    }

    /**
     * @brief 从JSON-RPC错误码创建McpError
     * @param code JSON-RPC标准错误码
     * @param message 错误消息
     * @param details 错误详情
     * @return 映射后的McpError
     */
    static McpError from_json_rpc_error(int code, const std::string& message, const std::string& details = "") {
        McpErrorCode mcpCode;
        if (code == -32700) {
            mcpCode = McpErrorCode::kParseError;
        } else if (code == -32600) {
            mcpCode = McpErrorCode::kInvalidRequest;
        } else if (code == -32601) {
            mcpCode = McpErrorCode::kMethodNotFound;
        } else if (code == -32602) {
            mcpCode = McpErrorCode::kInvalidParams;
        } else if (code == -32603) {
            mcpCode = McpErrorCode::kInternalError;
        } else if (code <= -32000 && code >= -32099) {
            mcpCode = McpErrorCode::kProtocolError;
        } else {
            mcpCode = McpErrorCode::kUnknown;
        }
        return McpError(mcpCode, message, details);
    }

private:
    std::string m_message; ///< 错误消息
    std::string m_details; ///< 错误详情
    McpErrorCode m_code; ///< 错误码
};

} // namespace galay::mcp

#endif // GALAY_MCP_COMMON_MCPERROR_H
