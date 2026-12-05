#include "http_server.h"
#include "../../common/mcp_log.h"
#include "../../common/protocol_utils.h"
#include <array>
#include <cstdint>
#include <cstring>
#include <netinet/in.h>
#include <random>
#include <sys/socket.h>
#include <utility>
#if defined(__linux__)
#include <sys/random.h>
#endif

namespace galay::mcp {

namespace {

struct PeerEndpoint {
    uint16_t family = 0;
    uint16_t port = 0;
    std::array<uint8_t, 16> addr{};

    bool operator==(const PeerEndpoint&) const noexcept = default;
};

PeerEndpoint read_peer_endpoint(int fd) noexcept {
    PeerEndpoint out{};
    if (fd < 0) {
        return out;
    }
    sockaddr_storage storage{};
    socklen_t len = sizeof(storage);
    if (::getpeername(fd, reinterpret_cast<sockaddr*>(&storage), &len) != 0) {
        return out;
    }
    out.family = static_cast<uint16_t>(storage.ss_family);
    if (storage.ss_family == AF_INET && len >= static_cast<socklen_t>(sizeof(sockaddr_in))) {
        const auto* in = reinterpret_cast<const sockaddr_in*>(&storage);
        out.port = in->sin_port;
        std::memcpy(out.addr.data(), &in->sin_addr, sizeof(in->sin_addr));
    } else if (storage.ss_family == AF_INET6 && len >= static_cast<socklen_t>(sizeof(sockaddr_in6))) {
        const auto* in6 = reinterpret_cast<const sockaddr_in6*>(&storage);
        out.port = in6->sin6_port;
        std::memcpy(out.addr.data(), &in6->sin6_addr, sizeof(in6->sin6_addr));
    }
    return out;
}

std::string generate_session_id() {
    std::array<uint8_t, 16> bytes{};
    bool filled = false;
#if defined(__linux__)
    const ssize_t n = ::getrandom(bytes.data(), bytes.size(), 0);
    filled = (n == static_cast<ssize_t>(bytes.size()));
#endif
    if (!filled) {
        std::random_device rd;
        for (std::size_t i = 0; i < bytes.size(); i += 4) {
            const uint32_t v = rd();
            bytes[i] = static_cast<uint8_t>(v & 0xFFU);
            bytes[i + 1] = static_cast<uint8_t>((v >> 8) & 0xFFU);
            bytes[i + 2] = static_cast<uint8_t>((v >> 16) & 0xFFU);
            bytes[i + 3] = static_cast<uint8_t>((v >> 24) & 0xFFU);
        }
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(bytes.size() * 2);
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        out[i * 2] = kHex[(bytes[i] >> 4) & 0x0FU];
        out[i * 2 + 1] = kHex[bytes[i] & 0x0FU];
    }
    return out;
}

class AsyncMutexGuard {
public:
    explicit AsyncMutexGuard(galay::kernel::AsyncMutex* mutex) noexcept : m_mutex(mutex) {}
    ~AsyncMutexGuard() {
        if (m_mutex != nullptr) {
            m_mutex->unlock();
        }
    }
    AsyncMutexGuard(const AsyncMutexGuard&) = delete;
    AsyncMutexGuard& operator=(const AsyncMutexGuard&) = delete;
private:
    galay::kernel::AsyncMutex* m_mutex;
};

class InFlightLease {
public:
    static InFlightLease try_acquire(std::atomic<std::size_t>& active,
                                     std::size_t limit) noexcept {
        if (limit == 0) {
            return InFlightLease{nullptr, true};
        }
        std::size_t current = active.load(std::memory_order_acquire);
        while (current < limit) {
            if (active.compare_exchange_weak(current, current + 1,
                                             std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
                return InFlightLease{&active, true};
            }
        }
        return InFlightLease{nullptr, false};
    }

    InFlightLease(InFlightLease&& other) noexcept
        : m_active(std::exchange(other.m_active, nullptr))
        , m_acquired(std::exchange(other.m_acquired, false)) {}

    ~InFlightLease() {
        if (m_active != nullptr) {
            m_active->fetch_sub(1, std::memory_order_release);
        }
    }

    explicit operator bool() const noexcept { return m_acquired; }

private:
    InFlightLease(std::atomic<std::size_t>* active, bool acquired) noexcept
        : m_active(active), m_acquired(acquired) {}
    InFlightLease(const InFlightLease&) = delete;
    InFlightLease& operator=(const InFlightLease&) = delete;

    std::atomic<std::size_t>* m_active = nullptr;
    bool m_acquired = false;
};

std::string empty_object_string() {
    return "{}";
}

std::string make_result_response(int64_t id, std::string_view resultJson) {
    return protocol::make_result_response(id, resultJson.empty() ? "{}" : std::string(resultJson)).encode();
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
    , m_toolsCacheDirty(false)
    , m_resourcesCacheDirty(false)
    , m_promptsCacheDirty(false)
    , m_running(false)
    , m_initialized(false) {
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

McpHttpServer::~McpHttpServer() {
    stop();
}

void McpHttpServer::set_server_info(const std::string& name, const std::string& version) {
    m_serverName = name;
    m_serverVersion = version;
}

void McpHttpServer::set_production_policy(McpProductionPolicy policy) {
    m_policy = std::move(policy);
}

void McpHttpServer::add_tool(std::string name,
                             std::string description,
                             std::string inputSchema,
                             McpHttpServer::ToolHandler handler) {
    Tool tool;
    tool.name = std::move(name);
    tool.description = std::move(description);
    tool.inputSchema = std::move(inputSchema);

    ToolInfo info;
    info.tool = std::move(tool);
    info.handler = std::move(handler);

    std::string key = info.tool.name;
    m_tools.insert_or_assign(std::move(key), std::move(info));
    m_toolsListCache = protocol::build_list_result_from_map(
        m_tools, "tools",
        [](const ToolInfo& info) -> const Tool& { return info.tool; });
    m_toolsCacheDirty = false;
}

void McpHttpServer::add_resource(std::string uri,
                                 std::string name,
                                 std::string description,
                                 std::string mimeType,
                                 McpHttpServer::ResourceReader reader) {
    Resource resource;
    resource.uri = std::move(uri);
    resource.name = std::move(name);
    resource.description = std::move(description);
    resource.mimeType = std::move(mimeType);

    ResourceInfo info;
    info.resource = std::move(resource);
    info.reader = std::move(reader);

    std::string key = info.resource.uri;
    m_resources.insert_or_assign(std::move(key), std::move(info));
    m_resourcesListCache = protocol::build_list_result_from_map(
        m_resources, "resources",
        [](const ResourceInfo& info) -> const Resource& { return info.resource; });
    m_resourcesCacheDirty = false;
}

void McpHttpServer::add_prompt(std::string name,
                               std::string description,
                               std::vector<PromptArgument> arguments,
                               McpHttpServer::PromptGetter getter) {
    Prompt prompt;
    prompt.name = std::move(name);
    prompt.description = std::move(description);
    prompt.arguments = std::move(arguments);

    PromptInfo info;
    info.prompt = std::move(prompt);
    info.getter = std::move(getter);

    std::string key = info.prompt.name;
    m_prompts.insert_or_assign(std::move(key), std::move(info));
    m_promptsListCache = protocol::build_list_result_from_map(
        m_prompts, "prompts",
        [](const PromptInfo& info) -> const Prompt& { return info.prompt; });
    m_promptsCacheDirty = false;
}

void McpHttpServer::start() {
    if (m_running) {
        return;
    }

    MCP_LOG_INFO("[http_server]", "starting host={} port={} io_schedulers={} parallel_schedulers={}",
                 m_host,
                 m_port,
                 m_ioSchedulers,
                 m_parallelSchedulers);
    m_router = std::make_unique<http::HttpRouter>();

    auto* serverPtr = this;
    m_router->add_handler<http::HttpMethod::POST>("/mcp",
        [serverPtr](http::HttpConn& conn, http::HttpRequest req) -> galay::kernel::Task<void> {
            auto status = co_await serverPtr->handle_http_request(conn, req);
            if (!status) {
                MCP_LOG_ERROR("[http_server]", "POST /mcp handler task failed error={}",
                              status.error().message());
            }
            co_return;
        });

    m_router->add_handler<http::HttpMethod::DELETE>("/mcp",
        [serverPtr](http::HttpConn& conn, http::HttpRequest req) -> galay::kernel::Task<void> {
            auto status = co_await serverPtr->handle_delete_session(conn, req);
            if (!status) {
                MCP_LOG_ERROR("[http_server]", "DELETE /mcp handler task failed error={}",
                              status.error().message());
            }
            co_return;
        });

    http::HttpServerConfig config;
    config.host = m_host;
    config.port = static_cast<uint16_t>(m_port);
    config.backlog = 128;
    config.io_scheduler_count = m_ioSchedulers;
    config.parallel_scheduler_count = m_parallelSchedulers;
    config.tcp_no_delay = m_tcpNoDelay;
    if (m_policy.transport.max_http_body_bytes > config.policy.request_limits.max_body_size) {
        config.policy.request_limits.max_body_size = m_policy.transport.max_http_body_bytes;
    }
    if (m_policy.transport.max_response_bytes > config.policy.response_limits.max_response_size) {
        config.policy.response_limits.max_response_size = m_policy.transport.max_response_bytes;
    }
    if (m_policy.timeouts.request_timeout_enabled()) {
        config.policy.timeouts.request_header_timeout = m_policy.timeouts.request_timeout;
        config.policy.timeouts.request_body_timeout = m_policy.timeouts.request_timeout;
        config.policy.timeouts.response_write_timeout = m_policy.timeouts.request_timeout;
    }

    m_httpServer = std::make_unique<http::HttpServer>(config);
    m_running = true;
    m_httpServer->start(std::move(*m_router));

    while (m_running) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}

void McpHttpServer::stop() {
    if (m_running) {
        MCP_LOG_INFO("[http_server]", "stopping host={} port={}", m_host, m_port);
    }
    m_running = false;
    m_initialized = false;
    if (m_httpServer) {
        m_httpServer->stop();
        m_httpServer.reset();
    }
    m_sessions.clear();
    m_connections.clear();
    m_router.reset();
}

bool McpHttpServer::is_session_expired(const HttpSessionRecord& record,
                                       std::chrono::steady_clock::time_point now) const noexcept {
    if (m_policy.session.idle_timeout > std::chrono::milliseconds::zero() &&
        (now - record.last_active_at) > m_policy.session.idle_timeout) {
        return true;
    }
    if (m_policy.session.max_age > std::chrono::milliseconds::zero() &&
        (now - record.created_at) > m_policy.session.max_age) {
        return true;
    }
    return false;
}

bool McpHttpServer::is_running() const {
    return m_running;
}

galay::kernel::Task<void> McpHttpServer::handle_http_request(http::HttpConn& conn,
                                                             http::HttpRequest& req) {
    const int fd = conn.get_socket().handle().fd;
    const PeerEndpoint peer = read_peer_endpoint(fd);
    bool connectionInitialized = false;
    std::size_t keepAliveRequests = 0;

    if (fd >= 0) {
        auto locked = co_await m_connectionsMutex.lock();
        if (!locked) {
            auto send_status = co_await send_json_response(
                conn,
                create_error_response(0, ErrorCodes::INTERNAL_ERROR, "Connection lock failed", ""),
                500,
                {},
                false);
            if (!send_status) {
                MCP_LOG_WARN("[http_server]", "send_json_response task failed error={}",
                             send_status.error().message());
            }
            co_return;
        }
        AsyncMutexGuard conn_guard(&m_connectionsMutex);
        const auto now = std::chrono::steady_clock::now();
        if (m_connections.size() >= 256) {
            for (auto it = m_connections.begin(); it != m_connections.end(); ) {
                if ((now - it->second.last_active_at) > std::chrono::seconds(120)) {
                    it = m_connections.erase(it);
                } else {
                    ++it;
                }
            }
        }
        auto [it, inserted] = m_connections.try_emplace(
            fd, HttpConnectionRecord{peer.family, peer.port, peer.addr, 0, now, false});
        if (!inserted &&
            (it->second.family != peer.family ||
             it->second.peer_port != peer.port ||
             it->second.peer_addr != peer.addr)) {
            it->second = HttpConnectionRecord{peer.family, peer.port, peer.addr, 0, now, false};
        }
        connectionInitialized = it->second.initialized;
        keepAliveRequests = it->second.keep_alive_requests;
    }

    const std::string& requestBody = req.body_str();
    std::string responseJson;
    std::string responseSessionId;
    int responseStatus = 200;
    ++keepAliveRequests;

    if (m_policy.http_auth.enabled()) {
        const std::string auth_header = req.header().header_pairs().get_value("Authorization");
        auto auth_result = m_policy.http_auth.validate(auth_header);
        if (!auth_result) {
            responseStatus = 401;
            responseJson = create_error_response(0, ErrorCodes::INVALID_REQUEST,
                                                 auth_result.error().message(), "");
        }
    }

    const bool keep_alive_exceeded = responseJson.empty() &&
        m_policy.transport.max_keep_alive_requests > 0 &&
        keepAliveRequests > m_policy.transport.max_keep_alive_requests;

    if (!responseJson.empty()) {
        // 鉴权失败，直接返回错误响应
    } else if (keep_alive_exceeded) {
        responseJson = create_error_response(0, ErrorCodes::INVALID_REQUEST,
                                             "Keep-alive request limit exceeded", "");
    } else if (requestBody.size() > m_policy.transport.max_http_body_bytes) {
        responseJson = create_error_response(0, ErrorCodes::INVALID_REQUEST,
                                             "Payload too large", "");
    } else {
        auto inFlight = InFlightLease::try_acquire(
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
                responseStatus, responseSessionId, connectionInitialized);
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

    const bool keep_alive = req.header().is_keep_alive() &&
        !req.header().is_connection_close() &&
        !keep_alive_exceeded;

    if (fd >= 0) {
        auto locked = co_await m_connectionsMutex.lock();
        if (locked) {
            AsyncMutexGuard conn_guard(&m_connectionsMutex);
            auto it = m_connections.find(fd);
            if (it != m_connections.end() &&
                it->second.family == peer.family &&
                it->second.peer_port == peer.port &&
                it->second.peer_addr == peer.addr) {
                if (!keep_alive) {
                    m_connections.erase(it);
                } else {
                    it->second.initialized = connectionInitialized;
                    it->second.keep_alive_requests = keepAliveRequests;
                    it->second.last_active_at = std::chrono::steady_clock::now();
                }
            }
        }
    }

    auto send_status = co_await send_json_response(
        conn, responseJson, responseStatus, responseSessionId, keep_alive);
    if (!send_status) {
        MCP_LOG_WARN("[http_server]", "send_json_response task failed error={}",
                     send_status.error().message());
    }
    if (keep_alive_exceeded) {
        auto close_res = co_await conn.close();
        if (!close_res) {
            MCP_LOG_DEBUG("[http_server]", "connection close failed error={}",
                          close_res.error().message());
        }
    }
    co_return;
}

galay::kernel::Task<void> McpHttpServer::handle_delete_session(http::HttpConn& conn, http::HttpRequest& req) {
    const int fd = conn.get_socket().handle().fd;
    const PeerEndpoint peer = read_peer_endpoint(fd);
    std::size_t keepAliveRequests = 0;

    if (fd >= 0) {
        auto locked = co_await m_connectionsMutex.lock();
        if (!locked) {
            auto send_status = co_await send_json_response(
                conn,
                create_error_response(0, ErrorCodes::INTERNAL_ERROR, "Connection lock failed", ""),
                500,
                {},
                false);
            if (!send_status) {
                MCP_LOG_WARN("[http_server]", "send_json_response task failed error={}",
                             send_status.error().message());
            }
            co_return;
        }
        AsyncMutexGuard conn_guard(&m_connectionsMutex);
        const auto now = std::chrono::steady_clock::now();
        auto [it, inserted] = m_connections.try_emplace(
            fd, HttpConnectionRecord{peer.family, peer.port, peer.addr, 0, now, false});
        if (!inserted &&
            (it->second.family != peer.family ||
             it->second.peer_port != peer.port ||
             it->second.peer_addr != peer.addr)) {
            it->second = HttpConnectionRecord{peer.family, peer.port, peer.addr, 0, now, false};
        }
        keepAliveRequests = it->second.keep_alive_requests;
    }

    ++keepAliveRequests;
    const bool keep_alive_exceeded = m_policy.transport.max_keep_alive_requests > 0 &&
        keepAliveRequests > m_policy.transport.max_keep_alive_requests;
    const bool keep_alive = req.header().is_keep_alive() &&
        !req.header().is_connection_close() &&
        !keep_alive_exceeded;

    if (fd >= 0) {
        auto locked = co_await m_connectionsMutex.lock();
        if (locked) {
            AsyncMutexGuard conn_guard(&m_connectionsMutex);
            auto it = m_connections.find(fd);
            if (it != m_connections.end() &&
                it->second.family == peer.family &&
                it->second.peer_port == peer.port &&
                it->second.peer_addr == peer.addr) {
                if (!keep_alive) {
                    m_connections.erase(it);
                } else {
                    it->second.keep_alive_requests = keepAliveRequests;
                    it->second.last_active_at = std::chrono::steady_clock::now();
                }
            }
        }
    }

    if (keep_alive_exceeded) {
        auto send_status = co_await send_json_response(
            conn,
            create_error_response(0, ErrorCodes::INVALID_REQUEST,
                                  "Keep-alive request limit exceeded", ""),
            200,
            {},
            false);
        if (!send_status) {
            MCP_LOG_WARN("[http_server]", "send_json_response task failed error={}",
                         send_status.error().message());
        }
        auto close_res = co_await conn.close();
        if (!close_res) {
            MCP_LOG_DEBUG("[http_server]", "connection close failed error={}",
                          close_res.error().message());
        }
        co_return;
    }

    if (m_policy.http_auth.enabled()) {
        const std::string auth_header = req.header().header_pairs().get_value("Authorization");
        auto auth_result = m_policy.http_auth.validate(auth_header);
        if (!auth_result) {
            auto send_status = co_await send_json_response(
                conn,
                create_error_response(0, ErrorCodes::INVALID_REQUEST,
                                      auth_result.error().message(), ""),
                401,
                {},
                keep_alive);
            if (!send_status) {
                MCP_LOG_WARN("[http_server]", "send_json_response task failed error={}",
                             send_status.error().message());
            }
            co_return;
        }
    }
    if (!m_policy.session.strict_http_sessions) {
        auto send_status = co_await send_json_response(
            conn,
            create_error_response(0, ErrorCodes::INVALID_REQUEST,
                                  "Sessions not enabled", ""),
            404,
            {},
            keep_alive);
        if (!send_status) {
            MCP_LOG_WARN("[http_server]", "send_json_response task failed error={}",
                         send_status.error().message());
        }
        co_return;
    }
    const std::string sessionId = req.header().header_pairs().get_value("Mcp-Session-Id");
    if (sessionId.empty()) {
        auto send_status = co_await send_json_response(
            conn,
            create_error_response(0, ErrorCodes::INVALID_REQUEST,
                                  "Missing Mcp-Session-Id header", ""),
            400,
            {},
            keep_alive);
        if (!send_status) {
            MCP_LOG_WARN("[http_server]", "send_json_response task failed error={}",
                         send_status.error().message());
        }
        co_return;
    }

    bool removed = false;
    {
        auto locked = co_await m_sessionsMutex.lock();
        if (!locked) {
            auto send_status = co_await send_json_response(
                conn,
                create_error_response(0, ErrorCodes::INTERNAL_ERROR,
                                      "Session lock failed", ""),
                500,
                {},
                keep_alive);
            if (!send_status) {
                MCP_LOG_WARN("[http_server]", "send_json_response task failed error={}",
                             send_status.error().message());
            }
            co_return;
        }
        AsyncMutexGuard guard(&m_sessionsMutex);
        const auto now = std::chrono::steady_clock::now();
        auto it = m_sessions.find(sessionId);
        if (it != m_sessions.end()) {
            removed = !is_session_expired(it->second, now);
            m_sessions.erase(it);
        }
    }

    if (!removed) {
        auto send_status = co_await send_json_response(
            conn,
            create_error_response(0, ErrorCodes::INVALID_REQUEST,
                                  "Session not found or expired", ""),
            404,
            {},
            keep_alive);
        if (!send_status) {
            MCP_LOG_WARN("[http_server]", "send_json_response task failed error={}",
                         send_status.error().message());
        }
        co_return;
    }
    auto send_status = co_await send_json_response(conn, empty_object_string(), 200, {}, keep_alive);
    if (!send_status) {
        MCP_LOG_WARN("[http_server]", "send_json_response task failed error={}",
                     send_status.error().message());
    }
    co_return;
}

galay::kernel::Task<void> McpHttpServer::send_json_response(http::HttpConn& conn,
                                                            const std::string& responseJson,
                                                            int status_code,
                                                            std::string_view session_id,
                                                            bool keep_alive) {
    std::string wireBytes;
    const std::string serverHeader = m_serverName + "/" + m_serverVersion;
    const std::string contentLength = std::to_string(responseJson.size());
    const std::string_view reason = http::http_status_code_to_string_view(
        static_cast<http::HttpStatusCode>(status_code));
    const std::string_view reasonText = reason.empty() ? std::string_view("Error") : reason;
    wireBytes.reserve(serverHeader.size() + contentLength.size() + responseJson.size() + session_id.size() + 120);
    wireBytes += "HTTP/1.1 ";
    wireBytes += std::to_string(status_code);
    wireBytes.push_back(' ');
    wireBytes.append(reasonText.data(), reasonText.size());
    wireBytes += "\r\n";
    wireBytes += "Server: ";
    wireBytes += serverHeader;
    if (!session_id.empty()) {
        wireBytes += "\r\nMcp-Session-Id: ";
        wireBytes.append(session_id.data(), session_id.size());
    }
    wireBytes += "\r\nContent-Type: application/json\r\nConnection: ";
    wireBytes += keep_alive ? "keep-alive" : "close";
    wireBytes += "\r\nContent-Length: ";
    wireBytes += contentLength;
    wireBytes += "\r\n\r\n";
    wireBytes += responseJson;

    auto writer = conn.get_writer();
    while (true) {
        auto send_result = co_await writer.send(std::move(wireBytes));
        if (!send_result) {
            MCP_LOG_DEBUG("[http_server]", "response send failed error={}",
                          send_result.error().message());
            auto close_res = co_await conn.close();
            if (!close_res) {
                MCP_LOG_DEBUG("[http_server]", "connection close after send failure failed error={}",
                              close_res.error().message());
            }
            break;
        }
        if (send_result.value()) {
            break;
        }
    }
    co_return;
}

galay::kernel::Task<void> McpHttpServer::process_request(const std::string& requestBody,
                                                         std::string_view requestSessionId,
                                                         std::string& responseJson,
                                                         int& responseStatus,
                                                         std::string& responseSessionId,
                                                         bool& connectionInitialized) {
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

    bool strictInitialized = false;
    bool& effectiveInitialized = m_policy.session.strict_http_sessions
        ? strictInitialized
        : connectionInitialized;

    if (m_policy.session.strict_http_sessions) {
        if (method == Methods::INITIALIZE) {
            responseJson = handle_initialize(request, strictInitialized);
            if (strictInitialized) {
                std::string newSessionId = generate_session_id();
                auto locked = co_await m_sessionsMutex.lock();
                if (!locked) {
                    responseStatus = 500;
                    responseJson = create_error_response(request.id.value_or(0),
                                                         ErrorCodes::INTERNAL_ERROR,
                                                         "Session lock failed", "");
                    co_return;
                }
                AsyncMutexGuard guard(&m_sessionsMutex);
                const auto now = std::chrono::steady_clock::now();
                if (m_sessions.size() >= 64 ||
                    (m_policy.session.max_sessions > 0 &&
                     m_sessions.size() >= m_policy.session.max_sessions)) {
                    for (auto it = m_sessions.begin(); it != m_sessions.end(); ) {
                        if (is_session_expired(it->second, now)) {
                            it = m_sessions.erase(it);
                        } else {
                            ++it;
                        }
                    }
                }
                if (m_policy.session.max_sessions > 0 &&
                    m_sessions.size() >= m_policy.session.max_sessions) {
                    strictInitialized = false;
                    responseStatus = 503;
                    const auto overload = McpError::overload("Too many active sessions");
                    responseJson = create_error_response(request.id.value_or(0),
                                                         overload.to_json_rpc_error_code(),
                                                         overload.message(),
                                                         overload.details());
                    co_return;
                }
                m_sessions.emplace(newSessionId, HttpSessionRecord{now, now});
                responseSessionId = std::move(newSessionId);
            }
            co_return;
        }

        if (requestSessionId.empty()) {
            responseStatus = 400;
            responseJson = create_error_response(request.id.value_or(0),
                                                 ErrorCodes::INVALID_REQUEST,
                                                 "Missing Mcp-Session-Id header", "");
            co_return;
        }

        {
            auto locked = co_await m_sessionsMutex.lock();
            if (!locked) {
                responseStatus = 500;
                responseJson = create_error_response(request.id.value_or(0),
                                                     ErrorCodes::INTERNAL_ERROR,
                                                     "Session lock failed", "");
                co_return;
            }
            AsyncMutexGuard guard(&m_sessionsMutex);
            const auto now = std::chrono::steady_clock::now();
            auto it = m_sessions.find(std::string(requestSessionId));
            if (it == m_sessions.end() || is_session_expired(it->second, now)) {
                if (it != m_sessions.end()) {
                    m_sessions.erase(it);
                }
                responseStatus = 404;
                responseJson = create_error_response(request.id.value_or(0),
                                                     ErrorCodes::INVALID_REQUEST,
                                                     "Session not found or expired", "");
                co_return;
            }
            it->second.last_active_at = now;
        }
        strictInitialized = true;
    }

    if (method == Methods::INITIALIZE) {
        responseJson = handle_initialize(request, effectiveInitialized);
    } else if (method == Methods::TOOLS_LIST) {
        responseJson = handle_tools_list(request, effectiveInitialized);
    } else if (method == Methods::TOOLS_CALL) {
        auto call_status = co_await handle_tools_call(request, responseJson, effectiveInitialized);
        if (!call_status) {
            responseJson = create_error_response(request.id.value_or(0),
                                                 ErrorCodes::INTERNAL_ERROR,
                                                 "Internal error", "");
        }
    } else if (method == Methods::RESOURCES_LIST) {
        responseJson = handle_resources_list(request, effectiveInitialized);
    } else if (method == Methods::RESOURCES_READ) {
        auto read_status = co_await handle_resources_read(request, responseJson, effectiveInitialized);
        if (!read_status) {
            responseJson = create_error_response(request.id.value_or(0),
                                                 ErrorCodes::INTERNAL_ERROR,
                                                 "Internal error", "");
        }
    } else if (method == Methods::PROMPTS_LIST) {
        responseJson = handle_prompts_list(request, effectiveInitialized);
    } else if (method == Methods::PROMPTS_GET) {
        auto prompt_status = co_await handle_prompts_get(request, responseJson, effectiveInitialized);
        if (!prompt_status) {
            responseJson = create_error_response(request.id.value_or(0),
                                                 ErrorCodes::INTERNAL_ERROR,
                                                 "Internal error", "");
        }
    } else if (method == Methods::PING) {
        responseJson = handle_ping(request);
    } else {
        if (request.id.has_value()) {
            MCP_LOG_WARN("[http_server]", "method not found method={} id={}", method, request.id.value());
            responseJson = create_error_response(request.id.value(),
                                     ErrorCodes::METHOD_NOT_FOUND,
                                     "Method not found", method);
        } else {
            responseJson = empty_object_string();
        }
    }
    co_return;
}

std::string McpHttpServer::handle_initialize(const JsonRpcRequestView& request, bool& connectionInitialized) {
    if (!request.id.has_value()) {
        return empty_object_string();
    }

    if (connectionInitialized) {
        return create_error_response(request.id.value(), ErrorCodes::INVALID_REQUEST,
                                  "Already initialized", "");
    }

    if (!request.hasParams) {
        MCP_LOG_WARN("[http_server]", "initialize missing params id={}", request.id.value());
        return create_error_response(request.id.value(), ErrorCodes::INVALID_PARAMS,
                                  "Invalid parameters", "Missing params");
    }

    auto paramsExp = InitializeParams::decode(request.params);
    if (!paramsExp) {
        MCP_LOG_WARN("[http_server]", "initialize params parse failed id={} error={}",
                     request.id.value(),
                     paramsExp.error().message());
        return create_error_response(request.id.value(), ErrorCodes::INVALID_PARAMS,
                                  "Invalid parameters", paramsExp.error().message());
    }

    std::string result = protocol::build_initialize_result(
        m_serverName,
        m_serverVersion,
        !m_tools.empty(),
        !m_resources.empty(),
        !m_prompts.empty());

    connectionInitialized = true;
    MCP_LOG_INFO("[http_server]", "initialized id={} server={}/{}",
                 request.id.value(),
                 m_serverName,
                 m_serverVersion);

    return make_result_response(request.id.value(), result);
}

std::string McpHttpServer::handle_tools_list(const JsonRpcRequestView& request, bool& connectionInitialized) {
    if (!request.id.has_value()) {
        return empty_object_string();
    }

    if (!connectionInitialized) {
        MCP_LOG_WARN("[http_server]", "tools/list before initialization id={}", request.id.value());
        return create_error_response(request.id.value(), ErrorCodes::INVALID_REQUEST,
                                  "Not initialized", "");
    }

    return make_result_response(request.id.value(), get_tools_list_result());
}

galay::kernel::Task<void> McpHttpServer::handle_tools_call(const JsonRpcRequestView& request, std::string& responseJson, bool& connectionInitialized) {
    if (!request.id.has_value()) {
        responseJson = empty_object_string();
        co_return;
    }

    if (!connectionInitialized) {
        MCP_LOG_WARN("[http_server]", "tools/call before initialization id={}", request.id.value());
        responseJson = create_error_response(request.id.value(), ErrorCodes::INVALID_REQUEST,
                                  "Not initialized", "");
        co_return;
    }

    if (!request.hasParams) {
        MCP_LOG_WARN("[http_server]", "tools/call missing params id={}", request.id.value());
        responseJson = create_error_response(request.id.value(), ErrorCodes::INVALID_PARAMS,
                                  "Invalid parameters", "Missing params");
        co_return;
    }

    auto params = json::decode<NamedArguments>(request.params);
    if (!params) {
        responseJson = create_error_response(request.id.value(), ErrorCodes::INVALID_PARAMS,
                                  "Invalid parameters", params.error());
        co_return;
    }
    const std::string& toolName = params->name;

    auto it = m_tools.find(toolName);
    if (it == m_tools.end()) {
        MCP_LOG_WARN("[http_server]", "tool not found id={} tool={}", request.id.value(), toolName);
        responseJson = create_error_response(request.id.value(), ErrorCodes::METHOD_NOT_FOUND,
                                  "Tool not found", toolName);
        co_return;
    }

    const auto& handler = it->second.handler;

    std::expected<std::string, McpError> result;
    auto call_status = co_await handler(params->arguments, result);
    if (!call_status) {
        MCP_LOG_ERROR("[http_server]", "tools/call task failed id={} error={}",
                      request.id.value(), call_status.error().message());
        responseJson = create_error_response(request.id.value(), ErrorCodes::INTERNAL_ERROR,
                                  "Internal error", "");
        co_return;
    }

    if (!result) {
        MCP_LOG_WARN("[http_server]", "tool handler failed id={} tool={} error={}",
                     request.id.value(),
                     toolName,
                     result.error().message());
        responseJson = create_error_response(request.id.value(),
                                  result.error().to_json_rpc_error_code(),
                                  result.error().message(),
                                  result.error().details());
        co_return;
    }

    ToolCallResult callResult;
    Content content;
    content.type = ContentType::Text;
    content.text = result.value();
    callResult.content.push_back(content);

    responseJson = make_result_response(request.id.value(), callResult.encode());
    co_return;
}

std::string McpHttpServer::handle_resources_list(const JsonRpcRequestView& request, bool& connectionInitialized) {
    if (!request.id.has_value()) {
        return empty_object_string();
    }

    if (!connectionInitialized) {
        MCP_LOG_WARN("[http_server]", "resources/list before initialization id={}", request.id.value());
        return create_error_response(request.id.value(), ErrorCodes::INVALID_REQUEST,
                                  "Not initialized", "");
    }

    return make_result_response(request.id.value(), get_resources_list_result());
}

galay::kernel::Task<void> McpHttpServer::handle_resources_read(const JsonRpcRequestView& request, std::string& responseJson, bool& connectionInitialized) {
    if (!request.id.has_value()) {
        responseJson = empty_object_string();
        co_return;
    }

    if (!connectionInitialized) {
        MCP_LOG_WARN("[http_server]", "resources/read before initialization id={}", request.id.value());
        responseJson = create_error_response(request.id.value(), ErrorCodes::INVALID_REQUEST,
                                  "Not initialized", "");
        co_return;
    }

    if (!request.hasParams) {
        MCP_LOG_WARN("[http_server]", "resources/read missing params id={}", request.id.value());
        responseJson = create_error_response(request.id.value(), ErrorCodes::INVALID_PARAMS,
                                  "Invalid parameters", "Missing params");
        co_return;
    }

    auto params = json::decode<ResourceParams>(request.params);
    if (!params) {
        responseJson = create_error_response(request.id.value(), ErrorCodes::INVALID_PARAMS,
                                  "Invalid parameters", params.error());
        co_return;
    }
    const std::string& uri = params->uri;

    auto it = m_resources.find(uri);
    if (it == m_resources.end()) {
        MCP_LOG_WARN("[http_server]", "resource not found id={} uri={}", request.id.value(), uri);
        responseJson = create_error_response(request.id.value(), ErrorCodes::METHOD_NOT_FOUND,
                                  "Resource not found", uri);
        co_return;
    }

    const auto& reader = it->second.reader;

    std::expected<std::string, McpError> result;
    auto read_status = co_await reader(uri, result);
    if (!read_status) {
        MCP_LOG_ERROR("[http_server]", "resources/read task failed id={} error={}",
                      request.id.value(), read_status.error().message());
        responseJson = create_error_response(request.id.value(), ErrorCodes::INTERNAL_ERROR,
                                  "Internal error", "");
        co_return;
    }

    if (!result) {
        MCP_LOG_WARN("[http_server]", "resource reader failed id={} uri={} error={}",
                     request.id.value(),
                     uri,
                     result.error().message());
        responseJson = create_error_response(request.id.value(),
                                  result.error().to_json_rpc_error_code(),
                                  result.error().message(),
                                  result.error().details());
        co_return;
    }

    Content content;
    content.type = ContentType::Text;
    content.text = result.value();

    auto result_body = json::serialize(std::map<std::string, std::vector<Content>>{{"contents", {content}}});
    if (!result_body) {
        MCP_LOG_ERROR("[http_server]", "result encode failed id={}", request.id.value());
        responseJson = create_error_response(request.id.value(), ErrorCodes::INTERNAL_ERROR,
                                  "Internal error", "");
        co_return;
    }

    responseJson = make_result_response(request.id.value(), *result_body);
    co_return;
}

std::string McpHttpServer::handle_prompts_list(const JsonRpcRequestView& request, bool& connectionInitialized) {
    if (!request.id.has_value()) {
        return empty_object_string();
    }

    if (!connectionInitialized) {
        MCP_LOG_WARN("[http_server]", "prompts/list before initialization id={}", request.id.value());
        return create_error_response(request.id.value(), ErrorCodes::INVALID_REQUEST,
                                  "Not initialized", "");
    }

    return make_result_response(request.id.value(), get_prompts_list_result());
}

galay::kernel::Task<void> McpHttpServer::handle_prompts_get(const JsonRpcRequestView& request, std::string& responseJson, bool& connectionInitialized) {
    if (!request.id.has_value()) {
        responseJson = empty_object_string();
        co_return;
    }

    if (!connectionInitialized) {
        MCP_LOG_WARN("[http_server]", "prompts/get before initialization id={}", request.id.value());
        responseJson = create_error_response(request.id.value(), ErrorCodes::INVALID_REQUEST,
                                  "Not initialized", "");
        co_return;
    }

    if (!request.hasParams) {
        MCP_LOG_WARN("[http_server]", "prompts/get missing params id={}", request.id.value());
        responseJson = create_error_response(request.id.value(), ErrorCodes::INVALID_PARAMS,
                                  "Invalid parameters", "Missing params");
        co_return;
    }

    auto params = json::decode<NamedArguments>(request.params);
    if (!params) {
        responseJson = create_error_response(request.id.value(), ErrorCodes::INVALID_PARAMS,
                                  "Invalid parameters", params.error());
        co_return;
    }
    const std::string& name = params->name;

    auto it = m_prompts.find(name);
    if (it == m_prompts.end()) {
        MCP_LOG_WARN("[http_server]", "prompt not found id={} name={}", request.id.value(), name);
        responseJson = create_error_response(request.id.value(), ErrorCodes::METHOD_NOT_FOUND,
                                  "Prompt not found", name);
        co_return;
    }

    const auto& getter = it->second.getter;

    std::expected<std::string, McpError> result;
    auto prompt_status = co_await getter(name, params->arguments, result);
    if (!prompt_status) {
        MCP_LOG_ERROR("[http_server]", "prompts/get task failed id={} error={}",
                      request.id.value(), prompt_status.error().message());
        responseJson = create_error_response(request.id.value(), ErrorCodes::INTERNAL_ERROR,
                                  "Internal error", "");
        co_return;
    }

    if (!result) {
        MCP_LOG_WARN("[http_server]", "prompt getter failed id={} name={} error={}",
                     request.id.value(),
                     name,
                     result.error().message());
        responseJson = create_error_response(request.id.value(),
                                  result.error().to_json_rpc_error_code(),
                                  result.error().message(),
                                  result.error().details());
        co_return;
    }

    responseJson = make_result_response(request.id.value(), result.value());
    co_return;
}

std::string McpHttpServer::handle_ping(const JsonRpcRequestView& request) {
    if (!request.id.has_value()) {
        return empty_object_string();
    }

    return make_result_response(request.id.value(), empty_object_string());
}

std::string McpHttpServer::create_error_response(int64_t id, int code,
                                        const std::string& message,
                                        const std::string& details) {
    return protocol::make_error_response(id, code, message, details).encode();
}

const std::string& McpHttpServer::get_tools_list_result() {
    return m_toolsListCache;
}

const std::string& McpHttpServer::get_resources_list_result() {
    return m_resourcesListCache;
}

const std::string& McpHttpServer::get_prompts_list_result() {
    return m_promptsListCache;
}

} // namespace galay::mcp
