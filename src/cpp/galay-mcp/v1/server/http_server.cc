#include "http_server.h"
#include "../../common/protocol_utils.h"

#include <map>
#include <thread>
#include <utility>

namespace galay::mcp {

namespace {

std::string make_result_response(int64_t id, std::string_view resultJson)
{
    return protocol::make_result_response(
        id, resultJson.empty() ? "{}" : std::string(resultJson)).encode();
}

} // namespace

McpHttpServer::McpHttpServer(const std::string& host,
                             int port,
                             size_t ioSchedulers,
                             size_t parallelSchedulers,
                             bool tcpNoDelay)
    : m_host(host)
    , m_serverName("galay-mcp-http-server")
    , m_serverVersion("1.0.0")
    , m_ioSchedulers(ioSchedulers)
    , m_parallelSchedulers(parallelSchedulers)
    , m_port(port)
    , m_tcpNoDelay(tcpNoDelay)
    , m_running(false)
{
    m_toolsListCache = protocol::build_list_result_from_map(
        m_tools, "tools",
        [](const ToolInfo& info) -> const Tool& { return info.tool; });
    m_resourcesListCache = protocol::build_list_result_from_map(
        m_resources, "resources",
        [](const ResourceInfo& info) -> const Resource& { return info.resource; });
    m_promptsListCache = protocol::build_list_result_from_map(
        m_prompts, "prompts",
        [](const PromptInfo& info) -> const Prompt& { return info.prompt; });
}

McpHttpServer::~McpHttpServer()
{
    stop();
}

void McpHttpServer::set_server_info(const std::string& name, const std::string& version)
{
    m_serverName = name;
    m_serverVersion = version;
}

void McpHttpServer::set_production_policy(McpProductionPolicy policy)
{
    m_policy = std::move(policy);
}

void McpHttpServer::add_tool(std::string name,
                             std::string description,
                             std::string inputSchema,
                             McpHttpServer::ToolHandler handler)
{
    ToolInfo info;
    info.tool.name = std::move(name);
    info.tool.description = std::move(description);
    info.tool.inputSchema = std::move(inputSchema);
    info.handler = std::move(handler);

    std::string key = info.tool.name;
    m_tools.insert_or_assign(std::move(key), std::move(info));
    m_toolsListCache = protocol::build_list_result_from_map(
        m_tools, "tools",
        [](const ToolInfo& entry) -> const Tool& { return entry.tool; });
}

void McpHttpServer::add_resource(std::string uri,
                                 std::string name,
                                 std::string description,
                                 std::string mimeType,
                                 McpHttpServer::ResourceReader reader)
{
    ResourceInfo info;
    info.resource.uri = std::move(uri);
    info.resource.name = std::move(name);
    info.resource.description = std::move(description);
    info.resource.mimeType = std::move(mimeType);
    info.reader = std::move(reader);

    std::string key = info.resource.uri;
    m_resources.insert_or_assign(std::move(key), std::move(info));
    m_resourcesListCache = protocol::build_list_result_from_map(
        m_resources, "resources",
        [](const ResourceInfo& entry) -> const Resource& { return entry.resource; });
}

void McpHttpServer::add_prompt(std::string name,
                               std::string description,
                               std::vector<PromptArgument> arguments,
                               McpHttpServer::PromptGetter getter)
{
    PromptInfo info;
    info.prompt.name = std::move(name);
    info.prompt.description = std::move(description);
    info.prompt.arguments = std::move(arguments);
    info.getter = std::move(getter);

    std::string key = info.prompt.name;
    m_prompts.insert_or_assign(std::move(key), std::move(info));
    m_promptsListCache = protocol::build_list_result_from_map(
        m_prompts, "prompts",
        [](const PromptInfo& entry) -> const Prompt& { return entry.prompt; });
}

void McpHttpServer::start()
{
    if (m_running) {
        return;
    }

    MCP_LOG_INFO("[http_server]", "starting host={} port={} io_schedulers={} parallel_schedulers={}",
                 m_host, m_port, m_ioSchedulers, m_parallelSchedulers);
    m_router = std::make_unique<http::HttpRouter>();

    auto* serverPtr = this;
    m_router->add_handler<http::HttpMethod::POST>("/mcp",
        [serverPtr](http::HttpConn& conn, http::HttpRequest req) -> galay::kernel::Task<void> {
            auto status = co_await serverPtr->handle_http_request(conn, req);
            if (!status) {
                MCP_LOG_ERROR("[http_server]", "POST /mcp handler task failed error={}",
                              status.error().message());
            }
        });

    m_router->add_handler<http::HttpMethod::DELETE>("/mcp",
        [serverPtr](http::HttpConn& conn, http::HttpRequest req) -> galay::kernel::Task<void> {
            auto status = co_await serverPtr->handle_delete_session(conn, req);
            if (!status) {
                MCP_LOG_ERROR("[http_server]", "DELETE /mcp handler task failed error={}",
                              status.error().message());
            }
        });

    http::HttpServerConfig config;
    config.host = m_host;
    config.port = static_cast<uint16_t>(m_port);
    config.backlog = 128;
    config.io_scheduler_count = m_ioSchedulers;
    config.parallel_scheduler_count = m_parallelSchedulers;
    config.tcp_no_delay = m_tcpNoDelay;
    detail::apply_http_server_policy(config.policy, m_policy, false);

    m_httpServer = std::make_unique<http::HttpServer>(config);
    m_running = true;
    m_httpServer->start(std::move(*m_router));
    if (!m_httpServer->is_running()) {
        stop();
        return;
    }

    while (m_running) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}

void McpHttpServer::stop()
{
    if (m_running) {
        MCP_LOG_INFO("[http_server]", "stopping host={} port={}", m_host, m_port);
    }
    m_running = false;
    if (m_httpServer) {
        m_httpServer->stop();
        m_httpServer.reset();
    }
    m_sessions.clear();
    m_connections.clear();
    m_router.reset();
}

bool McpHttpServer::is_running() const
{
    return m_running;
}

galay::kernel::Task<void> McpHttpServer::handle_http_request(http::HttpConn& conn,
                                                             http::HttpRequest& req)
{
    auto conn_res = co_await m_connections.begin_request(conn);
    if (!conn_res || !*conn_res) {
        detail::log_task_status(
            co_await send_json_response(
                conn,
                create_error_response(0, ErrorCodes::INTERNAL_ERROR, "Connection lock failed", ""),
                500, {}, false),
            "send_json_response");
        co_return;
    }
    detail::HttpConnectionLease lease = **conn_res;

    const std::string& requestBody = req.body_str();
    std::string responseJson;
    std::string responseSessionId;
    int responseStatus = 200;

    if (auto auth = detail::validate_http_auth(m_policy.http_auth, req); !auth) {
        responseStatus = 401;
        responseJson = create_error_response(0, ErrorCodes::INVALID_REQUEST,
                                             auth.error().message(), "");
    }

    const bool keep_alive_exceeded =
        detail::is_keep_alive_exceeded(lease.keep_alive_requests, m_policy.transport);

    if (!responseJson.empty()) {
        // Authorization failed; return the 401 response directly.
    } else if (keep_alive_exceeded) {
        responseJson = create_error_response(0, ErrorCodes::INVALID_REQUEST,
                                             "Keep-alive request limit exceeded", "");
    } else if (requestBody.size() > m_policy.transport.max_http_body_bytes) {
        responseJson = create_error_response(0, ErrorCodes::INVALID_REQUEST,
                                             "Payload too large", "");
    } else {
        auto inFlight = detail::InFlightLease::try_acquire(
            m_inFlightRequests, m_policy.transport.max_in_flight_requests);
        if (!inFlight) {
            responseStatus = 503;
            const auto overload = McpError::overload("Too many in-flight requests");
            responseJson = create_error_response(0,
                                                 overload.to_json_rpc_error_code(),
                                                 overload.message(),
                                                 overload.details());
        } else {
            const std::string requestSessionId = m_policy.session.strict_http_sessions
                ? req.header().header_pairs().get_value("Mcp-Session-Id")
                : std::string{};
            auto proc_status = co_await process_request(
                requestBody, requestSessionId, responseJson,
                responseStatus, responseSessionId, lease.initialized);
            if (!proc_status) {
                responseStatus = 500;
                responseJson = create_error_response(0, ErrorCodes::INTERNAL_ERROR,
                                                     "Internal error", "");
            }
        }
    }

    if (responseJson.size() > m_policy.transport.max_response_bytes) {
        responseJson = create_error_response(0, ErrorCodes::INVALID_REQUEST,
                                             "Payload too large", "");
    }

    const bool close_connection = keep_alive_exceeded || !lease.peer.is_valid();
    const bool keep_alive =
        detail::should_keep_alive(req, keep_alive_exceeded, lease.peer.is_valid());
    detail::log_task_status(
        co_await m_connections.finish_request(lease, keep_alive, lease.initialized),
        "finish_request");
    detail::log_task_status(
        co_await send_json_response(
            conn, responseJson, responseStatus, responseSessionId,
            keep_alive, close_connection, &lease),
        "send_json_response");
}

galay::kernel::Task<void> McpHttpServer::handle_delete_session(http::HttpConn& conn,
                                                               http::HttpRequest& req)
{
    auto conn_res = co_await m_connections.begin_request(conn);
    if (!conn_res || !*conn_res) {
        detail::log_task_status(
            co_await send_json_response(
                conn,
                create_error_response(0, ErrorCodes::INTERNAL_ERROR, "Connection lock failed", ""),
                500, {}, false, true),
            "send_json_response");
        co_return;
    }
    const detail::HttpConnectionLease lease = **conn_res;
    const bool keep_alive_exceeded =
        detail::is_keep_alive_exceeded(lease.keep_alive_requests, m_policy.transport);
    const bool close_connection = keep_alive_exceeded || !lease.peer.is_valid();
    const bool keep_alive =
        detail::should_keep_alive(req, keep_alive_exceeded, lease.peer.is_valid());

    detail::log_task_status(
        co_await m_connections.finish_request(lease, keep_alive, std::nullopt),
        "finish_request");

    if (auto auth = detail::validate_http_auth(m_policy.http_auth, req); !auth) {
        detail::log_task_status(
            co_await send_json_response(
                conn,
                create_error_response(0, ErrorCodes::INVALID_REQUEST, auth.error().message(), ""),
                401, {}, keep_alive, close_connection, &lease),
            "send_json_response");
        co_return;
    }
    if (keep_alive_exceeded) {
        detail::log_task_status(
            co_await send_json_response(
                conn,
                create_error_response(0, ErrorCodes::INVALID_REQUEST,
                                      "Keep-alive request limit exceeded", ""),
                200, {}, false, true, &lease),
            "send_json_response");
        co_return;
    }
    if (!m_policy.session.strict_http_sessions) {
        detail::log_task_status(
            co_await send_json_response(
                conn,
                create_error_response(0, ErrorCodes::INVALID_REQUEST, "Sessions not enabled", ""),
                404, {}, keep_alive, close_connection, &lease),
            "send_json_response");
        co_return;
    }

    const std::string sessionId = req.header().header_pairs().get_value("Mcp-Session-Id");
    if (sessionId.empty()) {
        detail::log_task_status(
            co_await send_json_response(
                conn,
                create_error_response(0, ErrorCodes::INVALID_REQUEST,
                                      "Missing Mcp-Session-Id header", ""),
                400, {}, keep_alive, close_connection, &lease),
            "send_json_response");
        co_return;
    }

    auto removed = co_await m_sessions.remove(sessionId, m_policy.session);
    if (!removed || !*removed) {
        detail::log_task_status(
            co_await send_json_response(
                conn,
                create_error_response(0, ErrorCodes::INTERNAL_ERROR, "Session lock failed", ""),
                500, {}, keep_alive, close_connection, &lease),
            "send_json_response");
        co_return;
    }
    if (!**removed) {
        detail::log_task_status(
            co_await send_json_response(
                conn,
                create_error_response(0, ErrorCodes::INVALID_REQUEST,
                                      "Session not found or expired", ""),
                404, {}, keep_alive, close_connection, &lease),
            "send_json_response");
        co_return;
    }
    detail::log_task_status(
        co_await send_json_response(conn, "{}", 200, {}, keep_alive, close_connection, &lease),
        "send_json_response");
}

galay::kernel::Task<void> McpHttpServer::send_json_response(http::HttpConn& conn,
                                                            const std::string& responseJson,
                                                            int status_code,
                                                            std::string_view session_id,
                                                            bool keep_alive,
                                                            bool close_after_send,
                                                            const detail::HttpConnectionLease* lease)
{
    detail::log_task_status(
        co_await detail::send_http_json(
            conn, status_code, m_serverName, m_serverVersion,
            responseJson, keep_alive, session_id, close_after_send,
            &m_connections, lease),
        "send_http_json");
}

galay::kernel::Task<void> McpHttpServer::process_request(const std::string& requestBody,
                                                         std::string_view requestSessionId,
                                                         std::string& responseJson,
                                                         int& responseStatus,
                                                         std::string& responseSessionId,
                                                         bool& connectionInitialized)
{
    auto parsed = parse_json_rpc_request(requestBody);
    if (!parsed) {
        MCP_LOG_WARN("[http_server]", "json-rpc request parse failed error={}",
                     parsed.error().details());
        responseJson = create_error_response(0,
                                             parsed.error().to_json_rpc_error_code(),
                                             parsed.error().message(),
                                             parsed.error().details());
        co_return;
    }

    const JsonRpcRequestView& request = parsed.value().request;
    const std::string& method = request.method;
    const int64_t req_id = request.id.value_or(0);

    bool strictInitialized = false;
    bool& effectiveInitialized = m_policy.session.strict_http_sessions
        ? strictInitialized
        : connectionInitialized;

    if (m_policy.session.strict_http_sessions) {
        if (method == Methods::INITIALIZE) {
            responseJson = handle_initialize(request, strictInitialized);
            if (strictInitialized) {
                auto created = co_await m_sessions.create(m_policy.session);
                if (!created) {
                    responseStatus = 500;
                    responseJson = create_error_response(req_id, ErrorCodes::INTERNAL_ERROR,
                                                         "Session lock failed", "");
                    co_return;
                }
                if (!*created) {
                    strictInitialized = false;
                    const auto& err = created->error();
                    responseStatus = (err.code() == McpErrorCode::kOverload) ? 503 : 500;
                    responseJson = create_error_response(req_id,
                                                         err.to_json_rpc_error_code(),
                                                         err.message(),
                                                         err.details());
                    co_return;
                }
                responseSessionId = std::move(**created);
            }
            co_return;
        }

        if (requestSessionId.empty()) {
            responseStatus = 400;
            responseJson = create_error_response(req_id, ErrorCodes::INVALID_REQUEST,
                                                 "Missing Mcp-Session-Id header", "");
            co_return;
        }

        auto touched = co_await m_sessions.touch(requestSessionId, m_policy.session);
        if (!touched || !*touched) {
            responseStatus = 500;
            responseJson = create_error_response(req_id, ErrorCodes::INTERNAL_ERROR,
                                                 "Session lock failed", "");
            co_return;
        }
        if (!**touched) {
            responseStatus = 404;
            responseJson = create_error_response(req_id, ErrorCodes::INVALID_REQUEST,
                                                 "Session not found or expired", "");
            co_return;
        }
        strictInitialized = true;
    }

    if (method == Methods::INITIALIZE) {
        responseJson = handle_initialize(request, effectiveInitialized);
    } else if (method == Methods::TOOLS_LIST) {
        responseJson = handle_cached_list(request, effectiveInitialized, m_toolsListCache, method);
    } else if (method == Methods::TOOLS_CALL) {
        if (!(co_await handle_tools_call(request, responseJson, effectiveInitialized))) {
            responseJson = create_error_response(req_id, ErrorCodes::INTERNAL_ERROR, "Internal error", "");
        }
    } else if (method == Methods::RESOURCES_LIST) {
        responseJson = handle_cached_list(request, effectiveInitialized, m_resourcesListCache, method);
    } else if (method == Methods::RESOURCES_READ) {
        if (!(co_await handle_resources_read(request, responseJson, effectiveInitialized))) {
            responseJson = create_error_response(req_id, ErrorCodes::INTERNAL_ERROR, "Internal error", "");
        }
    } else if (method == Methods::PROMPTS_LIST) {
        responseJson = handle_cached_list(request, effectiveInitialized, m_promptsListCache, method);
    } else if (method == Methods::PROMPTS_GET) {
        if (!(co_await handle_prompts_get(request, responseJson, effectiveInitialized))) {
            responseJson = create_error_response(req_id, ErrorCodes::INTERNAL_ERROR, "Internal error", "");
        }
    } else if (method == Methods::PING) {
        responseJson = handle_ping(request);
    } else if (request.id.has_value()) {
        MCP_LOG_WARN("[http_server]", "method not found method={} id={}", method, request.id.value());
        responseJson = create_error_response(request.id.value(),
                                             ErrorCodes::METHOD_NOT_FOUND,
                                             "Method not found", method);
    } else {
        responseJson = "{}";
    }
}

std::string McpHttpServer::handle_initialize(const JsonRpcRequestView& request,
                                             bool& connectionInitialized)
{
    if (!request.id.has_value()) {
        return "{}";
    }
    const int64_t id = request.id.value();
    if (connectionInitialized) {
        return create_error_response(id, ErrorCodes::INVALID_REQUEST, "Already initialized", "");
    }
    if (!request.hasParams) {
        MCP_LOG_WARN("[http_server]", "initialize missing params id={}", id);
        return create_error_response(id, ErrorCodes::INVALID_PARAMS,
                                     "Invalid parameters", "Missing params");
    }

    auto paramsExp = InitializeParams::decode(request.params);
    if (!paramsExp) {
        MCP_LOG_WARN("[http_server]", "initialize params parse failed id={} error={}",
                     id, paramsExp.error().message());
        return create_error_response(id, ErrorCodes::INVALID_PARAMS,
                                     "Invalid parameters", paramsExp.error().message());
    }

    std::string result = protocol::build_initialize_result(
        m_serverName, m_serverVersion,
        !m_tools.empty(), !m_resources.empty(), !m_prompts.empty());
    connectionInitialized = true;
    MCP_LOG_INFO("[http_server]", "initialized id={} server={}/{}",
                 id, m_serverName, m_serverVersion);
    return make_result_response(id, result);
}

std::string McpHttpServer::handle_cached_list(const JsonRpcRequestView& request,
                                              bool connectionInitialized,
                                              const std::string& cachedResult,
                                              std::string_view methodName)
{
    if (!request.id.has_value()) {
        return "{}";
    }
    if (!connectionInitialized) {
        MCP_LOG_WARN("[http_server]", "{} before initialization id={}", methodName, request.id.value());
        return create_error_response(request.id.value(), ErrorCodes::INVALID_REQUEST,
                                     "Not initialized", "");
    }
    return make_result_response(request.id.value(), cachedResult);
}

template <typename ParamsT>
std::optional<ParamsT> McpHttpServer::decode_initialized_params(const JsonRpcRequestView& request,
                                                                bool connectionInitialized,
                                                                std::string_view methodName,
                                                                std::string& responseJson)
{
    if (!request.id.has_value()) {
        responseJson = "{}";
        return std::nullopt;
    }
    const int64_t id = request.id.value();
    if (!connectionInitialized) {
        MCP_LOG_WARN("[http_server]", "{} before initialization id={}", methodName, id);
        responseJson = create_error_response(id, ErrorCodes::INVALID_REQUEST, "Not initialized", "");
        return std::nullopt;
    }
    if (!request.hasParams) {
        MCP_LOG_WARN("[http_server]", "{} missing params id={}", methodName, id);
        responseJson = create_error_response(id, ErrorCodes::INVALID_PARAMS,
                                             "Invalid parameters", "Missing params");
        return std::nullopt;
    }
    auto params = json::decode<ParamsT>(request.params);
    if (!params) {
        responseJson = create_error_response(id, ErrorCodes::INVALID_PARAMS,
                                             "Invalid parameters", params.error());
        return std::nullopt;
    }
    return std::move(*params);
}

galay::kernel::Task<void> McpHttpServer::handle_tools_call(const JsonRpcRequestView& request,
                                                           std::string& responseJson,
                                                           bool& connectionInitialized)
{
    auto params = decode_initialized_params<NamedArguments>(
        request, connectionInitialized, Methods::TOOLS_CALL, responseJson);
    if (!params) {
        co_return;
    }
    const int64_t id = request.id.value();
    auto it = m_tools.find(params->name);
    if (it == m_tools.end()) {
        MCP_LOG_WARN("[http_server]", "tool not found id={} tool={}", id, params->name);
        responseJson = create_error_response(id, ErrorCodes::METHOD_NOT_FOUND,
                                             "Tool not found", params->name);
        co_return;
    }

    std::expected<std::string, McpError> result;
    auto call_status = co_await it->second.handler(params->arguments, result);
    if (!call_status) {
        MCP_LOG_ERROR("[http_server]", "tools/call task failed id={} error={}",
                      id, call_status.error().message());
        responseJson = create_error_response(id, ErrorCodes::INTERNAL_ERROR, "Internal error", "");
        co_return;
    }
    if (!result) {
        MCP_LOG_WARN("[http_server]", "tool handler failed id={} tool={} error={}",
                     id, params->name, result.error().message());
        responseJson = create_error_response(id,
                                             result.error().to_json_rpc_error_code(),
                                             result.error().message(),
                                             result.error().details());
        co_return;
    }

    ToolCallResult callResult;
    Content content;
    content.type = ContentType::Text;
    content.text = std::move(*result);
    callResult.content.push_back(std::move(content));
    responseJson = make_result_response(id, callResult.encode());
}

galay::kernel::Task<void> McpHttpServer::handle_resources_read(const JsonRpcRequestView& request,
                                                               std::string& responseJson,
                                                               bool& connectionInitialized)
{
    auto params = decode_initialized_params<ResourceParams>(
        request, connectionInitialized, Methods::RESOURCES_READ, responseJson);
    if (!params) {
        co_return;
    }
    const int64_t id = request.id.value();
    auto it = m_resources.find(params->uri);
    if (it == m_resources.end()) {
        MCP_LOG_WARN("[http_server]", "resource not found id={} uri={}", id, params->uri);
        responseJson = create_error_response(id, ErrorCodes::METHOD_NOT_FOUND,
                                             "Resource not found", params->uri);
        co_return;
    }

    std::expected<std::string, McpError> result;
    auto read_status = co_await it->second.reader(params->uri, result);
    if (!read_status) {
        MCP_LOG_ERROR("[http_server]", "resources/read task failed id={} error={}",
                      id, read_status.error().message());
        responseJson = create_error_response(id, ErrorCodes::INTERNAL_ERROR, "Internal error", "");
        co_return;
    }
    if (!result) {
        MCP_LOG_WARN("[http_server]", "resource reader failed id={} uri={} error={}",
                     id, params->uri, result.error().message());
        responseJson = create_error_response(id,
                                             result.error().to_json_rpc_error_code(),
                                             result.error().message(),
                                             result.error().details());
        co_return;
    }

    Content content;
    content.type = ContentType::Text;
    content.text = std::move(*result);
    auto result_body = json::serialize(
        std::map<std::string, std::vector<Content>>{{"contents", {std::move(content)}}});
    if (!result_body) {
        MCP_LOG_ERROR("[http_server]", "result encode failed id={}", id);
        responseJson = create_error_response(id, ErrorCodes::INTERNAL_ERROR, "Internal error", "");
        co_return;
    }
    responseJson = make_result_response(id, *result_body);
}

galay::kernel::Task<void> McpHttpServer::handle_prompts_get(const JsonRpcRequestView& request,
                                                            std::string& responseJson,
                                                            bool& connectionInitialized)
{
    auto params = decode_initialized_params<NamedArguments>(
        request, connectionInitialized, Methods::PROMPTS_GET, responseJson);
    if (!params) {
        co_return;
    }
    const int64_t id = request.id.value();
    auto it = m_prompts.find(params->name);
    if (it == m_prompts.end()) {
        MCP_LOG_WARN("[http_server]", "prompt not found id={} name={}", id, params->name);
        responseJson = create_error_response(id, ErrorCodes::METHOD_NOT_FOUND,
                                             "Prompt not found", params->name);
        co_return;
    }

    std::expected<std::string, McpError> result;
    auto prompt_status = co_await it->second.getter(params->name, params->arguments, result);
    if (!prompt_status) {
        MCP_LOG_ERROR("[http_server]", "prompts/get task failed id={} error={}",
                      id, prompt_status.error().message());
        responseJson = create_error_response(id, ErrorCodes::INTERNAL_ERROR, "Internal error", "");
        co_return;
    }
    if (!result) {
        MCP_LOG_WARN("[http_server]", "prompt getter failed id={} name={} error={}",
                     id, params->name, result.error().message());
        responseJson = create_error_response(id,
                                             result.error().to_json_rpc_error_code(),
                                             result.error().message(),
                                             result.error().details());
        co_return;
    }
    responseJson = make_result_response(id, *result);
}

std::string McpHttpServer::handle_ping(const JsonRpcRequestView& request)
{
    if (!request.id.has_value()) {
        return "{}";
    }
    return make_result_response(request.id.value(), "{}");
}

std::string McpHttpServer::create_error_response(int64_t id,
                                                 int code,
                                                 const std::string& message,
                                                 const std::string& details)
{
    return protocol::make_error_response(id, code, message, details).encode();
}

} // namespace galay::mcp
