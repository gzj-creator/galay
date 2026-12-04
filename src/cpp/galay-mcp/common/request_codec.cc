#include "request_codec.h"

namespace galay::mcp {
namespace {
struct RequestFields {
    std::string version;
    std::optional<std::variant<int64_t, std::nullptr_t>> id;
    std::string method;
};
constexpr auto reflect_fields(std::type_identity<RequestFields>) {
    return std::make_tuple(json::make_field("jsonrpc", &RequestFields::version),
        json::make_field("id", &RequestFields::id, json::FieldPolicy{.reject_null = true}),
        json::make_field("method", &RequestFields::method));
}
struct ResponseFields {
    std::string version;
    int64_t id;
};
constexpr auto reflect_fields(std::type_identity<ResponseFields>) {
    return std::make_tuple(json::make_field("jsonrpc", &ResponseFields::version),
        json::make_field("id", &ResponseFields::id));
}
}

std::expected<ParsedJsonRpcRequest, McpError> parse_json_rpc_request(std::string_view body) {
    auto document = json::parse(body);
    if (!document) return std::unexpected(McpError::parse_error(document.error()));
    auto fields = json::decode<RequestFields>(*document);
    if (!fields || fields->version != JSONRPC_VERSION)
        return std::unexpected(McpError::invalid_request(fields ? "Invalid jsonrpc" : fields.error()));
    ParsedJsonRpcRequest parsed;
    if (fields->id) {
        const auto* id = std::get_if<int64_t>(&*fields->id);
        if (!id) return std::unexpected(McpError::invalid_request("Invalid id type"));
        parsed.request.id = *id;
    }
    parsed.request.method = std::move(fields->method);
    parsed.request.params = document->slice("params");
    parsed.request.hasParams = parsed.request.params.valid() && !parsed.request.params.is_null();
    return parsed;
}

std::expected<ParsedJsonRpcResponse, McpError> parse_json_rpc_response(std::string_view body) {
    auto document = json::parse(body);
    if (!document) return std::unexpected(McpError::parse_error(document.error()));
    auto fields = json::decode<ResponseFields>(*document);
    if (!fields || fields->version != JSONRPC_VERSION)
        return std::unexpected(McpError::invalid_response(fields ? "Invalid jsonrpc" : fields.error()));
    auto result_slice = document->slice("result");
    auto error_slice = document->slice("error");
    if (error_slice.valid() && error_slice.is_null())
        return std::unexpected(McpError::invalid_response("value.error: value must not be null"));
    if (result_slice.valid() == error_slice.valid())
        return std::unexpected(McpError::invalid_response("Response must contain exactly one of result or error"));
    ParsedJsonRpcResponse parsed;
    parsed.response.id = fields->id;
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
