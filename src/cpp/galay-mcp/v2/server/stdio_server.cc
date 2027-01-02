#include "stdio_server.h"
#include "server_rpc_support.h"

#include <exception>
#include <ios>
#include <new>
#include <string>

namespace galay::mcp::v2 {

McpStdioServer::McpStdioServer()
{
    rebuild_cached_payloads();
}

McpStdioServer::~McpStdioServer() { stop(); }

void McpStdioServer::rebuild_cached_payloads()
{
    try {
        DiscoverResult discover{};
        discover.serverInfo = Implementation{.name = m_serverName, .version = m_serverVersion};
        discover.capabilities.tools = !m_tools.empty();
        discover.capabilities.resources = !m_resources.empty();
        discover.capabilities.prompts = !m_prompts.empty();
        m_cachedDiscoverJson = discover.encode();

        m_cachedToolsListJson = rpc_detail::build_list_cache("tools", m_tools);
        m_cachedResourcesListJson = rpc_detail::build_list_cache("resources", m_resources);
        m_cachedPromptsListJson = rpc_detail::build_list_cache("prompts", m_prompts);
    } catch (...) {
        auto err = McpError::internal_error("failed to rebuild cached payloads");
        m_cachedDiscoverJson = std::unexpected(err);
        m_cachedToolsListJson = std::unexpected(err);
        m_cachedResourcesListJson = std::unexpected(err);
        m_cachedPromptsListJson = std::unexpected(err);
    }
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
    if (m_policy.transport.max_response_bytes > 0 &&
        message.size() > m_policy.transport.max_response_bytes) {
        return std::unexpected(McpError::payload_too_large("response exceeds configured limit"));
    }
    try {
        (*m_output) << message << '\n' << std::flush;
        if (!*m_output) {
            return std::unexpected(McpError::write_error("failed to write stdio response"));
        }
        return {};
    } catch (const std::ios_base::failure& ex) {
        return std::unexpected(McpError::write_error(ex.what()));
    } catch (const std::bad_alloc&) {
        return std::unexpected(McpError::internal_error("out of memory"));
    } catch (const std::exception& ex) {
        return std::unexpected(McpError::write_error(ex.what()));
    } catch (...) {
        return std::unexpected(McpError::write_error("failed to write stdio response"));
    }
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
        return rpc_detail::infallible_error_envelope(id);
    }
    return std::move(*encoded);
}

std::string McpStdioServer::dispatch(const ParsedRequest& request)
{
    try {
        const RequestId& id = request.request.id;
        if (request.request.meta.protocolVersion != MCP_VERSION) {
            auto unsupported = make_unsupported_protocol_version_response(
                id, request.request.meta.protocolVersion, {MCP_VERSION});
            if (!unsupported) {
                return error(id, ErrorCodes::INTERNAL_ERROR, "Internal error");
            }
            return std::move(*unsupported);
        }

        auto object = rpc_detail::params_object(request.request.params);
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
            auto name = rpc_detail::required_string(params, "name");
            if (!name) { return error(id, name.error()); }
            auto argumentsResult = rpc_detail::request_arguments(params);
            if (!argumentsResult) { return error(id, argumentsResult.error()); }
            const auto it = m_tools.find(name.value());
            if (it == m_tools.end()) {
                return error(id, ErrorCodes::METHOD_NOT_FOUND, "Method not found", name.value());
            }
            if (!it->second.handler) {
                return error(id, ErrorCodes::INTERNAL_ERROR, "Tool handler not configured", name.value());
            }
            std::expected<std::string, McpError> value;
            try {
                value = it->second.handler(*argumentsResult);
            } catch (const std::exception& ex) {
                return error(id, ErrorCodes::INTERNAL_ERROR, "Internal error", ex.what());
            } catch (...) {
                return error(id, ErrorCodes::INTERNAL_ERROR, "Internal error");
            }
            if (!value) { return error(id, value.error()); }
            auto call_result = ToolCallResult::text(std::move(*value));
            if (!call_result) { return error(id, ErrorCodes::INTERNAL_ERROR, "Internal error", call_result.error().details()); }
            return result_or_error(id, call_result->encode());
        }

        if (request.request.method == Methods::RESOURCES_READ) {
            auto uri = rpc_detail::required_string(params, "uri");
            if (!uri) { return error(id, uri.error()); }
            const auto it = m_resources.find(uri.value());
            if (it == m_resources.end()) {
                return error(id, ErrorCodes::INVALID_PARAMS, "Resource not found", uri.value());
            }
            if (!it->second.reader) {
                return error(id, ErrorCodes::INTERNAL_ERROR, "Resource reader not configured", uri.value());
            }
            std::expected<std::string, McpError> value;
            try {
                value = it->second.reader(uri.value());
            } catch (const std::exception& ex) {
                return error(id, ErrorCodes::INTERNAL_ERROR, "Internal error", ex.what());
            } catch (...) {
                return error(id, ErrorCodes::INTERNAL_ERROR, "Internal error");
            }
            if (!value) { return error(id, value.error()); }
            auto read_result = ReadResourceResult::text(uri.value(), std::move(*value), it->second.resource.mimeType);
            if (!read_result) { return error(id, ErrorCodes::INTERNAL_ERROR, "Internal error", read_result.error().details()); }
            return result_or_error(id, read_result->encode());
        }

        if (request.request.method == Methods::PROMPTS_GET) {
            auto name = rpc_detail::required_string(params, "name");
            if (!name) { return error(id, name.error()); }
            auto argumentsResult = rpc_detail::request_arguments(params);
            if (!argumentsResult) { return error(id, argumentsResult.error()); }
            const auto it = m_prompts.find(name.value());
            if (it == m_prompts.end()) {
                return error(id, ErrorCodes::METHOD_NOT_FOUND, "Method not found", name.value());
            }
            if (!it->second.getter) {
                return error(id, ErrorCodes::INTERNAL_ERROR, "Prompt getter not configured", name.value());
            }
            std::expected<std::string, McpError> value;
            try {
                value = it->second.getter(name.value(), *argumentsResult);
            } catch (const std::exception& ex) {
                return error(id, ErrorCodes::INTERNAL_ERROR, "Internal error", ex.what());
            } catch (...) {
                return error(id, ErrorCodes::INTERNAL_ERROR, "Internal error");
            }
            if (!value) { return error(id, value.error()); }
            return result_or_error(id, rpc_detail::normalize_prompt_result(*value));
        }

        return error(id, ErrorCodes::METHOD_NOT_FOUND, "Method not found", request.request.method);
    } catch (...) {
        return rpc_detail::infallible_error_envelope(request.request.id);
    }
}

void McpStdioServer::run()
{
    struct RunningReset {
        std::atomic<bool>& running;
        ~RunningReset() noexcept { running.store(false, std::memory_order_release); }
    } reset{m_running};

    m_running.store(true, std::memory_order_release);

    auto bound_response = [this](std::string response,
                                 const std::optional<RequestId>& id) -> std::string {
        const std::size_t max_bytes = m_policy.transport.max_response_bytes;
        if (max_bytes > 0 && response.size() > max_bytes) {
            response = error(id, ErrorCodes::INVALID_REQUEST, "Payload too large");
            if (response.size() > max_bytes) {
                response = error(std::nullopt, ErrorCodes::INVALID_REQUEST, "Payload too large");
            }
        }
        return response;
    };

    try {
        while (m_running.load(std::memory_order_acquire)) {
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
                const auto err_wire = bound_response(
                    error(std::nullopt, message.error()), std::nullopt);
                if (auto written = write_message(err_wire);
                    !written && written.error().code() != McpErrorCode::kPayloadTooLarge) {
                    break;
                }
                if (m_input->eof() || !*m_input) {
                    break;
                }
                continue;
            }
            auto inbound = parse_inbound_message(message.value());
            if (!inbound) {
                const auto err_wire = bound_response(
                    error(inbound.error().id, inbound.error().error), inbound.error().id);
                if (auto written = write_message(err_wire);
                    !written && written.error().code() != McpErrorCode::kPayloadTooLarge) {
                    break;
                }
                continue;
            }
            if (inbound->kind == InboundKind::Notification) {
                continue;
            }
            auto response = bound_response(
                dispatch(inbound->request), inbound->request.request.id);
            if (auto written = write_message(response);
                !written && written.error().code() != McpErrorCode::kPayloadTooLarge) {
                break;
            }
        }
    } catch (...) {
        // Ensure zero-exception runtime boundary; RunningReset clears m_running.
    }
}

void McpStdioServer::stop() noexcept { m_running = false; }
bool McpStdioServer::is_running() const noexcept { return m_running.load(); }

} // namespace galay::mcp::v2
