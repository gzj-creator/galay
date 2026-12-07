#include "stdio_server.h"

#include <string>

namespace galay::mcp::v2 {

namespace {

std::expected<json::Json, McpError> params_object(const json::Json& params)
{
    if (!params.is_object()) {
        return std::unexpected(McpError::invalid_params("params must be an object"));
    }
    return params;
}

std::expected<std::string, McpError> required_string(const json::Json& object,
                                                    const char* key)
{
    auto value = json::decode_member<std::string>(object, key);
    if (!value) {
        return std::unexpected(McpError::invalid_params(
            std::string("missing or invalid ") + key));
    }
    return std::string(*value);
}

std::expected<json::Json, McpError> request_arguments(const json::Json& object)
{
    auto value = json::decode<ArgumentsFields>(object);
    if (!value) return std::unexpected(McpError::invalid_params(value.error()));
    return std::move(value->arguments);
}

std::expected<std::string, McpError> complete_result_from_fields(std::string_view fields) {
    auto value = json::merge_objects(fields, {{"resultType", json::RawValue{"\"complete\""}}});
    if (!value) return std::unexpected(McpError::internal_error(value.error()));
    return std::move(*value);
}

std::string infallible_stdio_error_envelope(const std::optional<RequestId>& id)
{
    if (id.has_value()) {
        if (const auto* num = std::get_if<std::int64_t>(&*id)) {
            return "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(*num) +
                   ",\"error\":{\"code\":-32603,\"message\":\"Internal error\"}}";
        }
        if (const auto* str = std::get_if<std::string>(&*id)) {
            auto serialized_id = json::serialize(*str);
            if (serialized_id) {
                return "{\"jsonrpc\":\"2.0\",\"id\":" + *serialized_id +
                       ",\"error\":{\"code\":-32603,\"message\":\"Internal error\"}}";
            }
        }
    }
    return R"({"jsonrpc":"2.0","id":null,"error":{"code":-32603,"message":"Internal error"}})";
}

} // namespace

McpStdioServer::McpStdioServer()
{
    rebuild_cached_payloads();
}

McpStdioServer::~McpStdioServer() { stop(); }

void McpStdioServer::rebuild_cached_payloads()
{
    DiscoverResult discover{};
    discover.serverInfo = Implementation{.name = m_serverName, .version = m_serverVersion};
    discover.capabilities.tools = !m_tools.empty();
    discover.capabilities.resources = !m_resources.empty();
    discover.capabilities.prompts = !m_prompts.empty();
    m_cachedDiscoverJson = discover.encode();

    auto build_list_cache = [](std::string_view field_name,
                               const auto& entries) -> std::expected<std::string, McpError> {
        ListResult list{};
        list.field = std::string(field_name);
        list.items.reserve(entries.size());
        list.ttlMs = 0;
        list.cacheScope = CacheScope::Private;
        for (const auto& [unused, entry] : entries) {
            if (!entry.encoded_json) {
                return std::unexpected(entry.encoded_json.error());
            }
            list.items.push_back(*entry.encoded_json);
        }
        return list.encode();
    };

    m_cachedToolsListJson = build_list_cache("tools", m_tools);
    m_cachedResourcesListJson = build_list_cache("resources", m_resources);
    m_cachedPromptsListJson = build_list_cache("prompts", m_prompts);
}

void McpStdioServer::set_server_info(std::string name, std::string version)
{
    m_serverName = std::move(name);
    m_serverVersion = std::move(version);
    rebuild_cached_payloads();
}

void McpStdioServer::set_production_policy(McpProductionPolicy policy)
{
    m_policy = std::move(policy);
}

void McpStdioServer::set_streams(std::istream& input, std::ostream& output) noexcept
{
    m_input = &input;
    m_output = &output;
}

void McpStdioServer::add_tool(std::string name,
                             std::string description,
                             std::string inputSchema,
                             ToolHandler handler)
{
    Tool tool_def{};
    tool_def.name = std::move(name);
    tool_def.description = std::move(description);
    tool_def.inputSchema = std::move(inputSchema);
    auto encoded = tool_def.encode();
    std::string key = tool_def.name;
    m_tools.insert_or_assign(
        std::move(key),
        ToolEntry{std::move(tool_def), std::move(encoded), std::move(handler)});
    rebuild_cached_payloads();
}

void McpStdioServer::add_resource(std::string uri,
                                 std::string name,
                                 std::string description,
                                 std::string mimeType,
                                 ResourceReader reader)
{
    Resource res_def{};
    res_def.uri = std::move(uri);
    res_def.name = std::move(name);
    res_def.description = std::move(description);
    res_def.mimeType = std::move(mimeType);
    auto encoded = res_def.encode();
    std::string key = res_def.uri;
    m_resources.insert_or_assign(
        std::move(key),
        ResourceEntry{std::move(res_def), std::move(encoded), std::move(reader)});
    rebuild_cached_payloads();
}

void McpStdioServer::add_prompt(std::string name,
                               std::string description,
                               std::vector<PromptArgument> arguments,
                               PromptGetter getter)
{
    Prompt prompt_def{};
    prompt_def.name = std::move(name);
    prompt_def.description = std::move(description);
    prompt_def.arguments = std::move(arguments);
    auto encoded = prompt_def.encode();
    std::string key = prompt_def.name;
    m_prompts.insert_or_assign(
        std::move(key),
        PromptEntry{std::move(prompt_def), std::move(encoded), std::move(getter)});
    rebuild_cached_payloads();
}

std::expected<std::string, McpError> McpStdioServer::read_message()
{
    if (m_input == nullptr) {
        return std::unexpected(McpError::invalid_params("stdio input stream is null"));
    }
    return read_bounded_stdio_line(*m_input, m_policy.transport.max_stdio_line_bytes);
}

std::expected<void, McpError> McpStdioServer::write_message(std::string_view message)
{
    if (m_output == nullptr) {
        return std::unexpected(McpError::invalid_params("stdio output stream is null"));
    }
    if (message.size() > m_policy.transport.max_response_bytes) {
        return std::unexpected(McpError::payload_too_large("response exceeds configured limit"));
    }
    (*m_output) << message << '\n' << std::flush;
    if (!*m_output) {
        return std::unexpected(McpError::write_error("failed to write stdio response"));
    }
    return {};
}

std::string McpStdioServer::result_or_error(
    const RequestId& id,
    const std::expected<std::string, McpError>& payload) const
{
    if (!payload) {
        return error(id, ErrorCodes::INTERNAL_ERROR, "Internal error", payload.error().details());
    }
    auto encoded = make_result_response(id, *payload);
    if (!encoded) {
        return error(id, ErrorCodes::INTERNAL_ERROR, "Internal error", encoded.error().details());
    }
    return std::move(*encoded);
}

std::expected<std::string, McpError> McpStdioServer::normalize_prompt_result(std::string_view resultJson) const
{
    auto parsed = parse_result(resultJson);
    if (parsed) {
        return std::string(resultJson);
    }
    return complete_result_from_fields(resultJson);
}

std::string McpStdioServer::error(const std::optional<RequestId>& id,
                                 const McpError& errorValue) const
{
    return error(id,
                 errorValue.to_json_rpc_error_code(),
                 errorValue.message(),
                 errorValue.details().empty()
                     ? std::nullopt
                     : std::optional<std::string_view>(errorValue.details()));
}

std::string McpStdioServer::error(const std::optional<RequestId>& id,
                                 int code,
                                 std::string_view message,
                                 std::optional<std::string_view> data) const
{
    auto encoded = make_error_response(id, code, message, data);
    if (!encoded) {
        return infallible_stdio_error_envelope(id);
    }
    return std::move(*encoded);
}

std::string McpStdioServer::dispatch(const ParsedRequest& request)
{
    const RequestId& id = request.request.id;
    if (request.request.meta.protocolVersion != MCP_VERSION) {
        auto unsupported = make_unsupported_protocol_version_response(
            id, request.request.meta.protocolVersion, {MCP_VERSION});
        if (!unsupported) {
            return error(id, ErrorCodes::INTERNAL_ERROR, "Internal error");
        }
        return std::move(*unsupported);
    }

    auto object = params_object(request.request.params);
    if (!object) {
        return error(id, object.error());
    }
    const json::Json params = object.value();

    if (request.request.method == Methods::SERVER_DISCOVER) {
        return result_or_error(id, m_cachedDiscoverJson);
    }

    if (request.request.method == Methods::TOOLS_LIST) {
        return result_or_error(id, m_cachedToolsListJson);
    }
    if (request.request.method == Methods::RESOURCES_LIST) {
        return result_or_error(id, m_cachedResourcesListJson);
    }
    if (request.request.method == Methods::PROMPTS_LIST) {
        return result_or_error(id, m_cachedPromptsListJson);
    }

    if (request.request.method == Methods::TOOLS_CALL) {
        auto name = required_string(params, "name");
        if (!name) { return error(id, name.error()); }
        auto argumentsResult = request_arguments(params);
        if (!argumentsResult) { return error(id, argumentsResult.error()); }
        const auto it = m_tools.find(name.value());
        if (it == m_tools.end()) {
            return error(id, ErrorCodes::METHOD_NOT_FOUND, "Method not found", name.value());
        }
        auto value = it->second.handler(*argumentsResult);
        if (!value) { return error(id, value.error()); }
        auto call_result = ToolCallResult::text(std::move(*value));
        if (!call_result) { return error(id, ErrorCodes::INTERNAL_ERROR, "Internal error", call_result.error().details()); }
        return result_or_error(id, call_result->encode());
    }

    if (request.request.method == Methods::RESOURCES_READ) {
        auto uri = required_string(params, "uri");
        if (!uri) { return error(id, uri.error()); }
        const auto it = m_resources.find(uri.value());
        if (it == m_resources.end()) {
            return error(id, ErrorCodes::INVALID_PARAMS, "Resource not found", uri.value());
        }
        auto value = it->second.reader(uri.value());
        if (!value) { return error(id, value.error()); }
        auto read_result = ReadResourceResult::text(uri.value(), std::move(*value), it->second.resource.mimeType);
        if (!read_result) { return error(id, ErrorCodes::INTERNAL_ERROR, "Internal error", read_result.error().details()); }
        return result_or_error(id, read_result->encode());
    }

    if (request.request.method == Methods::PROMPTS_GET) {
        auto name = required_string(params, "name");
        if (!name) { return error(id, name.error()); }
        auto argumentsResult = request_arguments(params);
        if (!argumentsResult) { return error(id, argumentsResult.error()); }
        const auto it = m_prompts.find(name.value());
        if (it == m_prompts.end()) {
            return error(id, ErrorCodes::METHOD_NOT_FOUND, "Method not found", name.value());
        }
        auto value = it->second.getter(name.value(), *argumentsResult);
        if (!value) { return error(id, value.error()); }
        return result_or_error(id, normalize_prompt_result(*value));
    }

    return error(id, ErrorCodes::METHOD_NOT_FOUND, "Method not found", request.request.method);
}

void McpStdioServer::run()
{
    m_running = true;
    while (m_running) {
        auto message = read_message();
        if (!message) {
            const auto code = message.error().code();
            if (code == McpErrorCode::kConnectionClosed ||
                code == McpErrorCode::kReadError ||
                code == McpErrorCode::kInvalidParams ||
                m_input == nullptr ||
                m_input->bad()) {
                break;
            }
            const auto err_wire = error(std::nullopt, message.error());
            if (!write_message(err_wire)) {
                break;
            }
            if (m_input->eof() || !*m_input) {
                break;
            }
            continue;
        }
        auto inbound = parse_inbound_message(message.value());
        if (!inbound) {
            const auto err_wire = error(inbound.error().id, inbound.error().error);
            if (!write_message(err_wire)) {
                break;
            }
            continue;
        }
        if (inbound->kind == InboundKind::Notification) {
            continue;
        }
        auto response = dispatch(inbound->request);
        if (response.size() > m_policy.transport.max_response_bytes) {
            response = error(
                inbound->request.request.id,
                ErrorCodes::INVALID_REQUEST,
                "Payload too large");
        }
        if (!write_message(response)) {
            break;
        }
    }
    m_running = false;
}

void McpStdioServer::stop() noexcept { m_running = false; }
bool McpStdioServer::is_running() const noexcept { return m_running.load(); }

} // namespace galay::mcp::v2
