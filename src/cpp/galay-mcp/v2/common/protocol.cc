#include "protocol.h"

#include <streambuf>

namespace galay::mcp::v2 {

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

std::expected<std::string, McpError> Implementation::encode() const {
    return serialize_checked(*this);
}

std::expected<Implementation, McpError> Implementation::decode(const json::Json& element) {
    auto value = json::decode<Implementation>(element);
    if (!value) return std::unexpected(McpError::invalid_params(value.error()));
    return std::move(*value);
}

std::expected<std::string, McpError> RequestMeta::encode() const {
    return serialize_checked(*this);
}

std::expected<RequestMeta, McpError> RequestMeta::decode(const json::Json& element) {
    auto value = json::decode<RequestMeta>(element);
    if (!value) return std::unexpected(McpError::invalid_params(value.error()));
    return std::move(*value);
}

std::expected<std::string, McpError> ServerCapabilities::encode() const {
    return serialize_checked(*this);
}

std::expected<ServerCapabilities, McpError> ServerCapabilities::decode(const json::Json& element) {
    auto value = json::decode<ServerCapabilities>(element);
    if (!value) return std::unexpected(McpError::invalid_params(value.error()));
    return std::move(*value);
}

std::expected<std::string, McpError> Tool::encode() const {
    return serialize_checked(*this);
}

std::expected<Tool, McpError> Tool::decode(const json::Json& element) {
    auto value = json::decode<Tool>(element);
    if (!value) return std::unexpected(McpError::invalid_params(value.error()));
    auto type = json::deserialize_member<std::string>(value->inputSchema, "type");
    if (!type || *type != "object") {
        return std::unexpected(McpError::invalid_params("tool inputSchema root type must be object"));
    }
    return std::move(*value);
}

std::expected<std::string, McpError> Resource::encode() const {
    return serialize_checked(*this);
}

std::expected<Resource, McpError> Resource::decode(const json::Json& element) {
    auto value = json::decode<Resource>(element);
    if (!value) return std::unexpected(McpError::invalid_params(value.error()));
    return std::move(*value);
}

std::expected<std::string, McpError> PromptArgument::encode() const {
    return serialize_checked(*this);
}

std::expected<PromptArgument, McpError> PromptArgument::decode(const json::Json& element) {
    auto value = json::decode<PromptArgument>(element);
    if (!value) return std::unexpected(McpError::invalid_params(value.error()));
    return std::move(*value);
}

std::expected<std::string, McpError> Prompt::encode() const {
    return serialize_checked(*this);
}

std::expected<Prompt, McpError> Prompt::decode(const json::Json& element) {
    auto value = json::decode<Prompt>(element);
    if (!value) return std::unexpected(McpError::invalid_params(value.error()));
    return std::move(*value);
}

std::expected<std::string, McpError> DiscoverResult::encode() const {
    return serialize_checked(*this);
}

std::expected<DiscoverResult, McpError> DiscoverResult::decode(const json::Json& element) {
    auto value = json::decode<DiscoverResult>(element);
    if (!value) return std::unexpected(McpError::invalid_params(value.error()));
    return std::move(*value);
}

std::expected<std::string, McpError> ListResult::encode() const {
    std::vector<json::RawValue> raw_items;
    raw_items.reserve(items.size());
    for (const auto& item : items) raw_items.push_back(json::RawValue{item});
    auto list = json::serialize(raw_items);
    auto ttl = json::serialize(ttlMs);
    auto scope = json::serialize(cacheScope == CacheScope::Public ? "public" : "private");
    if (!list) return std::unexpected(McpError::invalid_message(list.error()));
    if (!ttl) return std::unexpected(McpError::invalid_message(ttl.error()));
    if (!scope) return std::unexpected(McpError::invalid_message(scope.error()));
    json::Object fields{
        {"resultType", json::RawValue{"\"complete\""}},
        {field, json::RawValue{std::move(*list)}},
        {"ttlMs", json::RawValue{std::move(*ttl)}},
        {"cacheScope", json::RawValue{std::move(*scope)}}};
    if (nextCursor) {
        auto cursor = json::serialize(*nextCursor);
        if (!cursor) return std::unexpected(McpError::invalid_message(cursor.error()));
        fields.emplace("nextCursor", json::RawValue{std::move(*cursor)});
    }
    if (serverInfo) {
        auto meta = json::serialize(ServerMeta{serverInfo});
        if (!meta) return std::unexpected(McpError::invalid_message(meta.error()));
        fields.emplace("_meta", json::RawValue{std::move(*meta)});
    }
    return serialize_checked(fields);
}

std::expected<std::string, McpError> JsonRpcRequest::encode() const {
    return serialize_checked(*this);
}

std::expected<std::string, McpError> JsonRpcError::encode() const {
    return serialize_checked(*this);
}

std::expected<JsonRpcError, McpError> JsonRpcError::decode(const json::Json& element) {
    auto value = json::decode<JsonRpcError>(element);
    if (!value) return std::unexpected(McpError::invalid_message(value.error()));
    return std::move(*value);
}

std::expected<std::string, McpError> make_request_params(const RequestMeta& meta) {
    auto encoded_meta = json::serialize(meta);
    if (!encoded_meta) return std::unexpected(McpError::invalid_params(encoded_meta.error()));
    json::Object values{{"_meta", json::RawValue{std::move(*encoded_meta)}}};
    auto result = json::serialize(values);
    if (!result) return std::unexpected(McpError::invalid_params(result.error()));
    return std::move(*result);
}

std::expected<std::string, McpError> make_request_params(const RequestMeta& meta, std::string_view fields) {
    if (fields == "{}") {
        return make_request_params(meta);
    }
    auto values = json::deserialize<json::Object>(fields);
    if (!values) return std::unexpected(McpError::invalid_params(values.error()));
    if (values->contains("_meta")) {
        return std::unexpected(McpError::invalid_params("request fields must not contain _meta"));
    }
    auto encoded_meta = json::serialize(meta);
    if (!encoded_meta) return std::unexpected(McpError::invalid_params(encoded_meta.error()));
    if (!values->emplace("_meta", json::RawValue{std::move(*encoded_meta)}).second) {
        return std::unexpected(McpError::invalid_params("duplicate request metadata"));
    }
    auto result = json::serialize(*values);
    if (!result) return std::unexpected(McpError::invalid_params(result.error()));
    return std::move(*result);
}

std::expected<InboundMessage, InboundError> parse_inbound_message(std::string_view body) {
    auto document = json::parse(body);
    if (!document) {
        return std::unexpected(InboundError{std::nullopt, McpError::parse_error(document.error())});
    }
    if (!document->is_object()) {
        return std::unexpected(InboundError{std::nullopt, McpError::invalid_request("message must be an object")});
    }

    std::optional<RequestId> request_id;
    auto id_node = document->at("id");
    const bool has_id_member = id_node.valid();
    if (has_id_member) {
        if (id_node.is_null()) {
            return std::unexpected(InboundError{std::nullopt, McpError::invalid_request("request id must not be null")});
        }
        auto decoded_id = json::decode<RequestId>(id_node);
        if (!decoded_id) {
            return std::unexpected(InboundError{std::nullopt, McpError::invalid_request(decoded_id.error())});
        }
        request_id = std::move(*decoded_id);
    }

    auto version = document->at("jsonrpc").as_string();
    auto method = document->at("method").as_string();
    if (!version || *version != JSONRPC_VERSION || !method || method->empty()) {
        return std::unexpected(InboundError{
            std::move(request_id),
            McpError::invalid_request("missing or invalid jsonrpc envelope")});
    }

    if (!has_id_member) {
        auto params = document->slice("params");
        if (params.valid() && !params.is_object() && !params.is_array()) {
            return std::unexpected(InboundError{
                std::nullopt,
                McpError::invalid_request("notification params must be structured")});
        }
        InboundMessage message;
        message.kind = InboundKind::Notification;
        message.notification.method = std::string(*method);
        message.notification.hasParams = params.valid();
        message.notification.params = std::move(params);
        return message;
    }

    auto params = document->slice("params");
    if (!params.valid() || !params.is_object()) {
        return std::unexpected(InboundError{
            std::move(request_id),
            McpError::invalid_params("missing or non-object params")});
    }
    auto meta = json::decode_member<RequestMeta>(params, "_meta");
    if (!meta) {
        return std::unexpected(InboundError{
            std::move(request_id),
            McpError::invalid_params(meta.error())});
    }

    InboundMessage message;
    message.kind = InboundKind::Request;
    message.request.request = RequestView{
        std::move(*request_id),
        std::string(*method),
        std::move(params),
        std::move(*meta)};
    return message;
}

std::expected<ParsedRequest, McpError> parse_request(std::string_view body) {
    auto inbound = parse_inbound_message(body);
    if (!inbound) {
        return std::unexpected(inbound.error().error);
    }
    if (inbound->kind != InboundKind::Request) {
        return std::unexpected(McpError::invalid_request("missing request id"));
    }
    return std::move(inbound->request);
}

std::expected<ParsedResult, McpError> parse_result(std::string_view body) {
    auto result = json::parse(body);
    if (!result) return std::unexpected(McpError::parse_error(result.error()));
    auto type = json::decode_member<std::string>(*result, "resultType");
    if (!type) return std::unexpected(McpError::invalid_response(type.error()));
    ParsedResult parsed;
    parsed.result.typeName = std::move(*type);
    parsed.result.type = parsed.result.typeName == "complete"
        ? ResultType::Complete
        : parsed.result.typeName == "input_required"
            ? ResultType::InputRequired
            : ResultType::Extension;
    parsed.result.result = std::move(*result);
    return parsed;
}

std::expected<ToolCallResult, McpError> ToolCallResult::text(std::string value) {
    auto content = json::serialize(TextContent{"text", std::move(value)});
    if (!content) return std::unexpected(McpError::invalid_message(content.error()));
    ToolCallResult result;
    result.content.push_back(std::move(*content));
    return result;
}

std::expected<std::string, McpError> ToolCallResult::encode() const {
    ToolResultFields fields;
    fields.content = content;
    fields.structured_content = structuredContent;
    fields.is_error = isError;
    if (serverInfo) fields.meta = ServerMeta{serverInfo};
    return serialize_checked(fields);
}

std::expected<ReadResourceResult, McpError> ReadResourceResult::text(
    std::string uri,
    std::string value,
    std::optional<std::string> mime_type)
{
    auto content = json::serialize(TextResource{std::move(uri), std::move(value), std::move(mime_type)});
    if (!content) return std::unexpected(McpError::invalid_message(content.error()));
    ReadResourceResult result;
    result.contents.push_back(std::move(*content));
    return result;
}

std::expected<std::string, McpError> ReadResourceResult::encode() const {
    ResourceResultFields fields;
    fields.contents = contents;
    fields.ttl_ms = ttlMs;
    fields.cache_scope = cacheScope == CacheScope::Public ? "public" : "private";
    if (serverInfo) fields.meta = ServerMeta{serverInfo};
    return serialize_checked(fields);
}

std::expected<std::string, McpError> GetPromptResult::encode() const {
    PromptResultFields fields;
    fields.messages = messages;
    fields.description = description;
    if (serverInfo) fields.meta = ServerMeta{serverInfo};
    return serialize_checked(fields);
}

std::expected<ParsedResponse, McpError> parse_response_doc(const json::Json& document) {
    if (!document.is_object()) {
        return std::unexpected(McpError::invalid_response("response must be an object"));
    }
    auto version = document.at("jsonrpc").as_string();
    if (!version || *version != JSONRPC_VERSION) {
        return std::unexpected(McpError::invalid_response("missing or invalid jsonrpc"));
    }
    auto id_node = document.at("id");
    if (!id_node.valid()) {
        return std::unexpected(McpError::invalid_response("response missing id"));
    }
    auto result_slice = document.slice("result");
    auto error_slice = document.slice("error");
    if (error_slice.valid() && error_slice.is_null()) {
        return std::unexpected(McpError::invalid_response("error field must not be null"));
    }
    if (result_slice.valid() == error_slice.valid()) {
        return std::unexpected(McpError::invalid_response("response must contain exactly one of result or error"));
    }
    ParsedResponse parsed;
    if (id_node.is_null()) {
        if (result_slice.valid()) {
            return std::unexpected(McpError::invalid_response("result response missing id"));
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
        auto type = json::decode_member<std::string>(result_slice, "resultType");
        if (!type) return std::unexpected(McpError::invalid_response(type.error()));
        parsed.response.result = std::move(result_slice);
    } else {
        auto error = json::decode<JsonRpcError>(error_slice);
        if (!error) return std::unexpected(McpError::invalid_response(error.error()));
        parsed.response.error = std::move(error_slice);
    }
    return parsed;
}

std::expected<ParsedResponse, McpError> parse_response(std::string_view body) {
    auto document = json::parse(body);
    if (!document) return std::unexpected(McpError::parse_error(document.error()));
    return parse_response_doc(*document);
}

std::expected<std::string, McpError> SubscriptionFilter::encode() const {
    return serialize_checked(*this);
}

std::expected<SubscriptionFilter, McpError> SubscriptionFilter::decode(const json::Json& element) {
    auto value = json::decode<SubscriptionFilter>(element);
    if (!value) return std::unexpected(McpError::invalid_params(value.error()));
    return std::move(*value);
}

std::expected<std::string, McpError> make_result_response(const RequestId& id, std::string_view result) {
    return serialize_checked(EnvelopeFields{JSONRPC_VERSION, id, {}, {}, std::string(result), {}});
}

std::expected<std::string, McpError> make_error_response(
    const std::optional<RequestId>& id,
    int code,
    std::string_view message,
    std::optional<std::string_view> details)
{
    JsonRpcError error;
    error.code = code;
    error.message = std::string(message);
    if (details) {
        auto data = json::serialize(*details);
        if (!data) return std::unexpected(McpError::invalid_message(data.error()));
        error.data = std::move(*data);
    }
    auto encoded_error = error.encode();
    if (!encoded_error) return std::unexpected(encoded_error.error());
    return serialize_checked(ErrorEnvelopeFields{JSONRPC_VERSION, id, std::move(*encoded_error)});
}

std::expected<std::string, McpError> make_unsupported_protocol_version_response(
    const RequestId& id,
    std::string_view requested,
    const std::vector<std::string>& supported)
{
    auto requested_value = json::serialize(requested);
    auto supported_value = json::serialize(supported);
    if (!requested_value) return std::unexpected(McpError::invalid_message(requested_value.error()));
    if (!supported_value) return std::unexpected(McpError::invalid_message(supported_value.error()));
    auto data = json::serialize(json::Object{
        {"requested", json::RawValue{std::move(*requested_value)}},
        {"supported", json::RawValue{std::move(*supported_value)}}});
    if (!data) return std::unexpected(McpError::invalid_message(data.error()));
    JsonRpcError error;
    error.code = ErrorCodes::UNSUPPORTED_PROTOCOL_VERSION;
    error.message = "Unsupported protocol version";
    error.data = std::move(*data);
    auto encoded_error = error.encode();
    if (!encoded_error) return std::unexpected(encoded_error.error());
    return serialize_checked(ErrorEnvelopeFields{JSONRPC_VERSION, id, std::move(*encoded_error)});
}

std::expected<std::string, McpError> make_subscription_acknowledged_notification(
    const RequestId& id,
    const SubscriptionFilter& accepted)
{
    auto params = json::serialize(SubscriptionParams{SubscriptionMeta{id}, accepted, {}});
    if (!params) return std::unexpected(McpError::invalid_message(params.error()));
    return serialize_checked(EnvelopeFields{
        JSONRPC_VERSION,
        {},
        NotificationMethods::SUBSCRIPTIONS_ACKNOWLEDGED,
        std::move(*params),
        {},
        {}});
}

std::expected<std::string, McpError> make_subscription_notification(
    std::string_view method,
    const RequestId& id,
    std::optional<std::string_view> uri)
{
    SubscriptionParams fields{SubscriptionMeta{id}, {}, {}};
    if (uri) fields.uri = std::string(*uri);
    auto params = json::serialize(fields);
    if (!params) return std::unexpected(McpError::invalid_message(params.error()));
    return serialize_checked(EnvelopeFields{
        JSONRPC_VERSION,
        {},
        std::string(method),
        std::move(*params),
        {},
        {}});
}

std::expected<std::string, McpError> make_subscription_complete_response(const RequestId& id) {
    auto meta = json::serialize(SubscriptionMeta{id});
    if (!meta) return std::unexpected(McpError::invalid_message(meta.error()));
    auto result = json::serialize(json::Object{
        {"resultType", json::RawValue{"\"complete\""}},
        {"_meta", json::RawValue{std::move(*meta)}}});
    if (!result) return std::unexpected(McpError::invalid_message(result.error()));
    return make_result_response(id, *result);
}

std::string encode_sse_event(std::string_view message) {
    std::string event;
    event.reserve(message.size() + 8);
    std::size_t offset = 0;
    while (offset <= message.size()) {
        const std::size_t newline = message.find('\n', offset);
        event += "data: ";
        if (newline == std::string_view::npos) {
            event.append(message.substr(offset));
            event += "\n\n";
            break;
        }
        event.append(message.substr(offset, newline - offset));
        event.push_back('\n');
        offset = newline + 1;
    }
    return event;
}

std::optional<std::string> extract_sse_event_data(std::string_view event) {
    std::string data;
    bool has_data = false;
    std::size_t offset = 0;
    while (offset < event.size()) {
        std::size_t newline = event.find('\n', offset);
        if (newline == std::string_view::npos) newline = event.size();
        std::string_view line = event.substr(offset, newline - offset);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        offset = newline == event.size() ? event.size() : newline + 1;
        if (line.empty() || line.front() == ':') continue;
        const std::size_t colon = line.find(':');
        const std::string_view field = line.substr(0, colon);
        std::string_view value = colon == std::string_view::npos ? std::string_view{} : line.substr(colon + 1);
        if (!value.empty() && value.front() == ' ') value.remove_prefix(1);
        if (field != "data") continue;
        if (has_data) data.push_back('\n');
        data.append(value);
        has_data = true;
    }
    if (!has_data) return std::nullopt;
    return data;
}

std::expected<std::optional<std::string>, McpError> parse_sse_event(std::string_view event) {
    auto data = extract_sse_event_data(event);
    if (!data) return std::optional<std::string>{};
    auto message = json::parse_borrowed(*data);
    if (!message) return std::unexpected(McpError::invalid_response(message.error()));
    return data;
}

std::expected<std::string, McpError> read_bounded_stdio_line(
    std::istream& input,
    std::size_t max_bytes)
{
    std::streambuf* sb = input.rdbuf();
    if (sb == nullptr) {
        return std::unexpected(McpError::read_error("stdio streambuf is null"));
    }
    if (input.bad()) {
        return std::unexpected(McpError::read_error("stdio input stream is in bad state"));
    }

    std::string line;
    bool overflowed = false;
    bool saw_any_char = false;

    while (true) {
        const int ch = sb->sbumpc();
        if (ch == std::char_traits<char>::eof()) {
            if (!saw_any_char) {
                input.setstate(std::ios::eofbit | std::ios::failbit);
                if (input.bad()) {
                    return std::unexpected(McpError::read_error("failed to read stdio message"));
                }
                return std::unexpected(McpError::connection_closed("stdio input reached EOF"));
            }
            input.setstate(std::ios::eofbit);
            break;
        }
        saw_any_char = true;
        if (ch == '\n') {
            break;
        }
        if (!overflowed) {
            if (max_bytes > 0 && line.size() >= max_bytes) {
                overflowed = true;
                line.clear();
                line.shrink_to_fit();
            } else {
                line.push_back(static_cast<char>(ch));
            }
        }
    }

    if (input.bad()) {
        return std::unexpected(McpError::read_error("failed to read stdio message"));
    }
    if (overflowed) {
        return std::unexpected(McpError::payload_too_large("stdio message exceeds configured limit"));
    }
    return line;
}

} // namespace galay::mcp::v2
