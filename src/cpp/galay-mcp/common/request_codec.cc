#include "request_codec.h"

namespace galay::mcp {
namespace {
struct RequestFields {
    std::string version;
    std::optional<RequestId> id;
    std::string method;
};
constexpr auto reflect_fields(std::type_identity<RequestFields>) {
    return std::make_tuple(
        json::make_field("jsonrpc", &RequestFields::version),
        json::make_field("id", &RequestFields::id, json::FieldPolicy{.omit_empty = true, .reject_null = true}),
        json::make_field("method", &RequestFields::method));
}
} // namespace

std::expected<ParsedJsonRpcRequest, McpError> parse_json_rpc_request(std::string_view body) {
    auto document = json::parse(body);
    if (!document) return std::unexpected(McpError::parse_error(document.error()));
    if (!document->is_object()) {
        return std::unexpected(McpError::invalid_request("request must be an object"));
    }
    auto fields = json::decode<RequestFields>(*document);
    if (!fields || fields->version != JSONRPC_VERSION) {
        return std::unexpected(McpError::invalid_request(fields ? "Invalid jsonrpc" : fields.error()));
    }
    ParsedJsonRpcRequest parsed;
    parsed.request.id = std::move(fields->id);
    parsed.request.method = std::move(fields->method);
    parsed.request.params = document->slice("params");
    parsed.request.hasParams = parsed.request.params.valid() && !parsed.request.params.is_null();
    return parsed;
}

std::expected<ParsedJsonRpcResponse, McpError> parse_json_rpc_response(std::string_view body) {
    auto document = json::parse(body);
    if (!document) return std::unexpected(McpError::parse_error(document.error()));
    if (!document->is_object()) {
        return std::unexpected(McpError::invalid_response("response must be an object"));
    }
    auto version = document->at("jsonrpc").as_string();
    if (!version || *version != JSONRPC_VERSION) {
        return std::unexpected(McpError::invalid_response("Invalid jsonrpc"));
    }
    auto id_node = document->at("id");
    if (!id_node.valid()) {
        return std::unexpected(McpError::invalid_response("Response missing id"));
    }
    auto result_slice = document->slice("result");
    auto error_slice = document->slice("error");
    if (error_slice.valid() && error_slice.is_null()) {
        return std::unexpected(McpError::invalid_response("value.error: value must not be null"));
    }
    if (result_slice.valid() == error_slice.valid()) {
        return std::unexpected(McpError::invalid_response("Response must contain exactly one of result or error"));
    }
    ParsedJsonRpcResponse parsed;
    if (id_node.is_null()) {
        if (result_slice.valid()) {
            return std::unexpected(McpError::invalid_response("Result response id must not be null"));
        }
        parsed.response.hasNullId = true;
    } else {
        auto decoded_id = json::decode<RequestId>(id_node);
        if (!decoded_id) {
            return std::unexpected(McpError::invalid_response(decoded_id.error()));
        }
        parsed.response.id = std::move(*decoded_id);
    }
    parsed.response.hasResult = result_slice.valid();
    parsed.response.hasError = error_slice.valid();
    if (result_slice.valid()) {
        parsed.response.result = std::move(result_slice);
    } else {
        auto checked = json::decode<JsonRpcError>(error_slice);
        if (!checked) return std::unexpected(McpError::invalid_response(checked.error()));
        parsed.response.error = std::move(error_slice);
    }
    return parsed;
}
} // namespace galay::mcp
