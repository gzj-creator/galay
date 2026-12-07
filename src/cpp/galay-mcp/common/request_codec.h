/**
 * @file request_codec.h
 * @brief JSON-RPC协议解码与校验
 * @author galay-mcp
 * @version 2.0.0
 */

#ifndef GALAY_MCP_COMMON_REQUEST_CODEC_H
#define GALAY_MCP_COMMON_REQUEST_CODEC_H

#include "mcp_base.h"
#include "mcp_error.h"
#include <expected>
#include <optional>
#include <string>
#include <string_view>

namespace galay::mcp {

/**
 * @brief JSON-RPC请求视图
 */
struct JsonRpcRequestView {
    std::optional<RequestId> id; ///< 请求标识符（通知消息无此字段）
    std::string method; ///< JSON-RPC方法名
    json::Json params; ///< 请求参数元素
    bool hasParams = false; ///< 是否包含参数
};

/**
 * @brief 已解析的JSON-RPC请求
 */
struct ParsedJsonRpcRequest {
    ParsedJsonRpcRequest() = default;
    ParsedJsonRpcRequest(ParsedJsonRpcRequest&&) noexcept = default;
    ParsedJsonRpcRequest& operator=(ParsedJsonRpcRequest&&) noexcept = default;

    JsonRpcRequestView request;

private:
    ParsedJsonRpcRequest(const ParsedJsonRpcRequest&) = delete;
    ParsedJsonRpcRequest& operator=(const ParsedJsonRpcRequest&) = delete;
};

/**
 * @brief JSON-RPC响应视图
 */
struct JsonRpcResponseView {
    std::optional<RequestId> id; ///< 响应对应的请求标识符（error 响应 id 为 null 时为 nullopt）
    json::Json result; ///< 响应结果元素
    json::Json error; ///< 响应错误元素
    bool hasResult = false; ///< 是否包含结果
    bool hasError = false; ///< 是否包含错误
    bool hasNullId = false; ///< id 字段是否显式为 null
};

/**
 * @brief 已解析的JSON-RPC响应
 */
struct ParsedJsonRpcResponse {
    ParsedJsonRpcResponse() = default;
    ParsedJsonRpcResponse(ParsedJsonRpcResponse&&) noexcept = default;
    ParsedJsonRpcResponse& operator=(ParsedJsonRpcResponse&&) noexcept = default;

    JsonRpcResponseView response;

private:
    ParsedJsonRpcResponse(const ParsedJsonRpcResponse&) = delete;
    ParsedJsonRpcResponse& operator=(const ParsedJsonRpcResponse&) = delete;
};

std::expected<ParsedJsonRpcRequest, McpError> parse_json_rpc_request(std::string_view body);
std::expected<ParsedJsonRpcResponse, McpError> parse_json_rpc_response(std::string_view body);

} // namespace galay::mcp

#endif // GALAY_MCP_COMMON_REQUEST_CODEC_H
