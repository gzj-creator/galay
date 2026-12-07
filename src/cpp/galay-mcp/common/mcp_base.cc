#include "mcp_base.h"

namespace galay::mcp {

namespace {

template <typename T>
std::expected<std::string, McpError> serialize_checked(const T& object)
{
    auto value = json::serialize(object);
    if (!value) {
        return std::unexpected(McpError::invalid_message(value.error()));
    }
    return std::move(*value);
}

} // namespace

std::expected<std::string, McpError> Content::encode() const {
    return serialize_checked(*this);
}

std::expected<std::string, McpError> Tool::encode() const {
    return serialize_checked(*this);
}

std::expected<std::string, McpError> Resource::encode() const {
    return serialize_checked(*this);
}

std::expected<std::string, McpError> PromptArgument::encode() const {
    return serialize_checked(*this);
}

std::expected<std::string, McpError> Prompt::encode() const {
    return serialize_checked(*this);
}

std::expected<std::string, McpError> ClientInfo::encode() const {
    return serialize_checked(*this);
}

std::expected<std::string, McpError> ServerInfo::encode() const {
    return serialize_checked(*this);
}

std::expected<std::string, McpError> ServerCapabilities::encode() const {
    return serialize_checked(*this);
}

std::expected<std::string, McpError> InitializeParams::encode() const {
    return serialize_checked(*this);
}

std::expected<std::string, McpError> InitializeResult::encode() const {
    return serialize_checked(*this);
}

std::expected<std::string, McpError> ToolCallParams::encode() const {
    return serialize_checked(*this);
}

std::expected<std::string, McpError> ToolCallResult::encode() const {
    return serialize_checked(*this);
}

std::expected<std::string, McpError> JsonRpcRequest::encode() const {
    return serialize_checked(*this);
}

std::expected<std::string, McpError> JsonRpcResponse::encode() const {
    return serialize_checked(*this);
}

std::expected<std::string, McpError> JsonRpcNotification::encode() const {
    return serialize_checked(*this);
}

std::expected<std::string, McpError> JsonRpcError::encode() const {
    return serialize_checked(*this);
}

std::expected<Content, McpError> Content::decode(const json::Json& element) {
    auto value = json::decode<Content>(element);
    if (!value) return std::unexpected(McpError::invalid_message(value.error()));
    return std::move(*value);
}

std::expected<Tool, McpError> Tool::decode(const json::Json& element) {
    auto value = json::decode<Tool>(element);
    if (!value) return std::unexpected(McpError::invalid_message(value.error()));
    return std::move(*value);
}

std::expected<Resource, McpError> Resource::decode(const json::Json& element) {
    auto value = json::decode<Resource>(element);
    if (!value) return std::unexpected(McpError::invalid_message(value.error()));
    return std::move(*value);
}

std::expected<PromptArgument, McpError> PromptArgument::decode(const json::Json& element) {
    auto value = json::decode<PromptArgument>(element);
    if (!value) return std::unexpected(McpError::invalid_message(value.error()));
    return std::move(*value);
}

std::expected<Prompt, McpError> Prompt::decode(const json::Json& element) {
    auto value = json::decode<Prompt>(element);
    if (!value) return std::unexpected(McpError::invalid_message(value.error()));
    return std::move(*value);
}

std::expected<ClientInfo, McpError> ClientInfo::decode(const json::Json& element) {
    auto value = json::decode<ClientInfo>(element);
    if (!value) return std::unexpected(McpError::invalid_message(value.error()));
    return std::move(*value);
}

std::expected<ServerInfo, McpError> ServerInfo::decode(const json::Json& element) {
    auto value = json::decode<ServerInfo>(element);
    if (!value) return std::unexpected(McpError::invalid_message(value.error()));
    return std::move(*value);
}

std::expected<ServerCapabilities, McpError> ServerCapabilities::decode(const json::Json& element) {
    auto value = json::decode<ServerCapabilities>(element);
    if (!value) return std::unexpected(McpError::invalid_message(value.error()));
    return std::move(*value);
}

std::expected<InitializeParams, McpError> InitializeParams::decode(const json::Json& element) {
    auto value = json::decode<InitializeParams>(element);
    if (!value) return std::unexpected(McpError::invalid_message(value.error()));
    return std::move(*value);
}

std::expected<InitializeResult, McpError> InitializeResult::decode(const json::Json& element) {
    auto value = json::decode<InitializeResult>(element);
    if (!value) return std::unexpected(McpError::invalid_message(value.error()));
    return std::move(*value);
}

std::expected<ToolCallParams, McpError> ToolCallParams::decode(const json::Json& element) {
    auto value = json::decode<ToolCallParams>(element);
    if (!value) return std::unexpected(McpError::invalid_message(value.error()));
    return std::move(*value);
}

std::expected<ToolCallResult, McpError> ToolCallResult::decode(const json::Json& element) {
    auto value = json::decode<ToolCallResult>(element);
    if (!value) return std::unexpected(McpError::invalid_message(value.error()));
    return std::move(*value);
}

std::expected<JsonRpcResponse, McpError> JsonRpcResponse::decode(const json::Json& element) {
    if (!element.is_object() || !element.contains("id")) {
        return std::unexpected(McpError::invalid_message("response must be an object containing id"));
    }
    auto value = json::decode<JsonRpcResponse>(element);
    if (!value) return std::unexpected(McpError::invalid_message(value.error()));
    if (value->jsonrpc != JSONRPC_VERSION) {
        return std::unexpected(McpError::invalid_message("invalid jsonrpc version"));
    }
    if (value->result.has_value() == value->error.has_value()) {
        return std::unexpected(McpError::invalid_message("response must contain exactly one of result or error"));
    }
    if (value->result.has_value() && !value->id.has_value()) {
        return std::unexpected(McpError::invalid_message("result response must contain non-null id"));
    }
    return std::move(*value);
}

std::expected<JsonRpcError, McpError> JsonRpcError::decode(const json::Json& element) {
    auto value = json::decode<JsonRpcError>(element);
    if (!value) return std::unexpected(McpError::invalid_message(value.error()));
    return std::move(*value);
}

} // namespace galay::mcp
