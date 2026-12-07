#ifndef GALAY_MCP_COMMON_MCPPROTOCOLUTILS_H
#define GALAY_MCP_COMMON_MCPPROTOCOLUTILS_H

#include "mcp_base.h"
#include <expected>
#include <map>

namespace galay::mcp::protocol {

[[nodiscard]] inline std::expected<std::string, McpError> build_initialize_result(
    const std::string& server_name,
    const std::string& server_version,
    bool has_tools,
    bool has_resources,
    bool has_prompts)
{
    InitializeResult result;
    result.protocolVersion = MCP_VERSION;
    result.serverInfo = ServerInfo{server_name, server_version, "{}"};
    result.capabilities = ServerCapabilities{has_tools, has_resources, has_prompts, false};
    return result.encode();
}

[[nodiscard]] inline JsonRpcResponse make_result_response(
    RequestId id,
    const std::string& result)
{
    JsonRpcResponse response;
    response.id = std::move(id);
    response.result = result;
    return response;
}

[[nodiscard]] inline std::expected<std::string, McpError> make_json_rpc_request_body(
    RequestId id,
    std::string_view method,
    std::optional<std::string_view> params = std::nullopt)
{
    JsonRpcRequest request;
    request.id = std::move(id);
    request.method = std::string(method);
    if (params) {
        request.params = params->empty() ? std::string("{}") : std::string(*params);
    }
    return request.encode();
}

[[nodiscard]] inline std::expected<JsonRpcResponse, McpError> make_error_response(
    std::optional<RequestId> id,
    int code,
    const std::string& message,
    const std::string& details = "")
{
    JsonRpcError error;
    error.code = code;
    error.message = message;
    if (!details.empty()) {
        auto data = json::serialize(details);
        if (!data) {
            return std::unexpected(McpError::invalid_message(data.error()));
        }
        error.data = std::move(*data);
    }
    auto encoded_error = error.encode();
    if (!encoded_error) {
        return std::unexpected(encoded_error.error());
    }
    JsonRpcResponse response;
    response.id = std::move(id);
    response.error = std::move(*encoded_error);
    return response;
}

template <typename MapType, typename Extractor>
[[nodiscard]] std::expected<std::string, McpError> build_list_result_from_map(
    const MapType& map,
    const char* key,
    Extractor extractor)
{
    using Item = std::remove_cvref_t<decltype(extractor(map.begin()->second))>;
    std::map<std::string, std::vector<Item>> result;
    auto& items = result[key];
    items.reserve(map.size());
    for (const auto& [name, info] : map) {
        items.push_back(extractor(info));
    }
    auto body = json::serialize(result);
    if (!body) {
        return std::unexpected(McpError::invalid_message(body.error()));
    }
    return std::move(*body);
}

} // namespace galay::mcp::protocol
#endif
