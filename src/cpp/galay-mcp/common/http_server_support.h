/**
 * @file http_server_support.h
 * @brief Shared internal HTTP transport utilities for MCP v1/v2 servers.
 */

#ifndef GALAY_MCP_COMMON_HTTP_SERVER_SUPPORT_H
#define GALAY_MCP_COMMON_HTTP_SERVER_SUPPORT_H

#include "mcp_error.h"
#include "mcp_log.h"
#include "mcp_policy.h"
#include "../../galay-http/server/http_server.h"
#include "../../galay-kernel/async/async_mutex.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <fcntl.h>
#include <netinet/in.h>
#include <optional>
#include <string>
#include <string_view>
#include <sys/socket.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#include <unistd.h>
#include <unordered_map>
#include <utility>

namespace galay::mcp::detail {

struct PeerEndpoint {
    uint16_t family = 0;
    uint16_t port = 0;
    std::array<uint8_t, 16> addr{};

    bool is_valid() const noexcept { return family != 0; }
    bool operator==(const PeerEndpoint&) const noexcept = default;
};

inline PeerEndpoint read_peer_endpoint(int fd) noexcept
{
    PeerEndpoint out{};
    if (fd < 0) {
        return out;
    }
    sockaddr_storage storage{};
    socklen_t len = sizeof(storage);
    if (::getpeername(fd, reinterpret_cast<sockaddr*>(&storage), &len) != 0) {
        return out;
    }
    if (storage.ss_family == AF_INET && len >= static_cast<socklen_t>(sizeof(sockaddr_in))) {
        const auto* in = reinterpret_cast<const sockaddr_in*>(&storage);
        out.family = static_cast<uint16_t>(storage.ss_family);
        out.port = in->sin_port;
        std::memcpy(out.addr.data(), &in->sin_addr, sizeof(in->sin_addr));
    } else if (storage.ss_family == AF_INET6 && len >= static_cast<socklen_t>(sizeof(sockaddr_in6))) {
        const auto* in6 = reinterpret_cast<const sockaddr_in6*>(&storage);
        out.family = static_cast<uint16_t>(storage.ss_family);
        out.port = in6->sin6_port;
        std::memcpy(out.addr.data(), &in6->sin6_addr, sizeof(in6->sin6_addr));
    }
    return out;
}

inline std::string generate_session_id()
{
    std::array<uint8_t, 16> bytes{};
    bool filled = false;
#if defined(__linux__) && defined(SYS_getrandom)
    const long gr = ::syscall(SYS_getrandom, bytes.data(), bytes.size(), 0);
    filled = (gr == static_cast<long>(bytes.size()));
#endif
    if (!filled) {
        int flags = O_RDONLY;
#ifdef O_CLOEXEC
        flags |= O_CLOEXEC;
#endif
        const int fd = ::open("/dev/urandom", flags);
        if (fd >= 0) {
            std::size_t offset = 0;
            while (offset < bytes.size()) {
                const ssize_t n = ::read(fd, bytes.data() + offset, bytes.size() - offset);
                if (n <= 0) {
                    break;
                }
                offset += static_cast<std::size_t>(n);
            }
            if (::close(fd) != 0) {
                MCP_LOG_DEBUG("[http_server]", "urandom fd close failed");
            }
            filled = (offset == bytes.size());
        }
    }
    if (!filled) {
        static std::atomic<uint64_t> fallback_seq{1};
        uint64_t seed = static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count()) ^
            fallback_seq.fetch_add(0x9E3779B97F4A7C15ULL, std::memory_order_relaxed);
        for (std::size_t i = 0; i < bytes.size(); i += 8) {
            seed += 0x9E3779B97F4A7C15ULL;
            uint64_t z = seed;
            z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
            z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
            z ^= (z >> 31U);
            std::memcpy(bytes.data() + i, &z, 8);
        }
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(bytes.size() * 2, '\0');
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        out[i * 2] = kHex[(bytes[i] >> 4U) & 0x0FU];
        out[i * 2 + 1] = kHex[bytes[i] & 0x0FU];
    }
    return out;
}

class AsyncMutexGuard {
public:
    explicit AsyncMutexGuard(galay::kernel::AsyncMutex* mutex) noexcept : m_mutex(mutex) {}
    ~AsyncMutexGuard()
    {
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
                                     std::size_t limit) noexcept
    {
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
        , m_acquired(std::exchange(other.m_acquired, false))
    {
    }

    ~InFlightLease() { release(); }

    void release() noexcept
    {
        if (m_active != nullptr) {
            m_active->fetch_sub(1, std::memory_order_release);
            m_active = nullptr;
        }
    }

    explicit operator bool() const noexcept { return m_acquired; }

private:
    InFlightLease(std::atomic<std::size_t>* active, bool acquired) noexcept
        : m_active(active), m_acquired(acquired)
    {
    }
    InFlightLease(const InFlightLease&) = delete;
    InFlightLease& operator=(const InFlightLease&) = delete;

    std::atomic<std::size_t>* m_active = nullptr;
    bool m_acquired = false;
};

struct HttpConnectionRecord {
    PeerEndpoint peer{};
    std::size_t keep_alive_requests = 0;
    std::chrono::steady_clock::time_point last_active_at{};
    bool initialized = false;
};

struct HttpConnectionLease {
    int fd = -1;
    PeerEndpoint peer{};
    std::size_t keep_alive_requests = 1;
    bool initialized = false;
};

class HttpConnectionTracker {
public:
    galay::kernel::Task<std::optional<HttpConnectionLease>> begin_request(http::HttpConn& conn)
    {
        const int fd = conn.get_socket().handle().fd;
        const PeerEndpoint peer = read_peer_endpoint(fd);
        if (fd < 0) {
            co_return HttpConnectionLease{fd, peer, 1, false};
        }
        auto locked = co_await m_mutex.lock();
        if (!locked) {
            co_return std::nullopt;
        }
        AsyncMutexGuard guard(&m_mutex);
        if (!peer.is_valid()) {
            m_connections.erase(fd);
            co_return HttpConnectionLease{fd, peer, 1, false};
        }
        const auto now = std::chrono::steady_clock::now();
        if (m_connections.size() >= 256) {
            for (auto it = m_connections.begin(); it != m_connections.end();) {
                if ((now - it->second.last_active_at) > std::chrono::seconds(120)) {
                    it = m_connections.erase(it);
                } else {
                    ++it;
                }
            }
        }
        auto [it, inserted] = m_connections.try_emplace(
            fd, HttpConnectionRecord{peer, 0, now, false});
        if (!inserted && it->second.peer != peer) {
            it->second = HttpConnectionRecord{peer, 0, now, false};
        }
        co_return HttpConnectionLease{
            fd, peer, it->second.keep_alive_requests + 1, it->second.initialized};
    }

    galay::kernel::Task<void> finish_request(const HttpConnectionLease& lease,
                                             bool keep_alive,
                                             std::optional<bool> initialized = std::nullopt)
    {
        if (lease.fd < 0) {
            co_return;
        }
        auto locked = co_await m_mutex.lock();
        if (!locked) {
            co_return;
        }
        AsyncMutexGuard guard(&m_mutex);
        if (!lease.peer.is_valid()) {
            m_connections.erase(lease.fd);
            co_return;
        }
        auto it = m_connections.find(lease.fd);
        if (it == m_connections.end() || it->second.peer != lease.peer) {
            co_return;
        }
        if (!keep_alive) {
            m_connections.erase(it);
        } else {
            if (initialized.has_value()) {
                it->second.initialized = *initialized;
            }
            it->second.keep_alive_requests = lease.keep_alive_requests;
            it->second.last_active_at = std::chrono::steady_clock::now();
        }
    }

    galay::kernel::Task<void> erase(const HttpConnectionLease& lease)
    {
        if (lease.fd < 0) {
            co_return;
        }
        auto locked = co_await m_mutex.lock();
        if (!locked) {
            co_return;
        }
        AsyncMutexGuard guard(&m_mutex);
        auto it = m_connections.find(lease.fd);
        if (it == m_connections.end()) {
            co_return;
        }
        if (!lease.peer.is_valid() || it->second.peer == lease.peer) {
            m_connections.erase(it);
        }
    }

    galay::kernel::Task<void> erase_fd(int fd)
    {
        if (fd < 0) {
            co_return;
        }
        auto locked = co_await m_mutex.lock();
        if (!locked) {
            co_return;
        }
        AsyncMutexGuard guard(&m_mutex);
        m_connections.erase(fd);
    }

    void clear() { m_connections.clear(); }

private:
    galay::kernel::AsyncMutex m_mutex;
    std::unordered_map<int, HttpConnectionRecord> m_connections;
};

struct HttpSessionRecord {
    std::chrono::steady_clock::time_point created_at{};
    std::chrono::steady_clock::time_point last_active_at{};
};

class HttpSessionStore {
public:
    static bool is_expired(const HttpSessionRecord& record,
                           const McpSessionPolicy& policy,
                           std::chrono::steady_clock::time_point now) noexcept
    {
        if (policy.idle_timeout > std::chrono::milliseconds::zero() &&
            (now - record.last_active_at) > policy.idle_timeout) {
            return true;
        }
        if (policy.max_age > std::chrono::milliseconds::zero() &&
            (now - record.created_at) > policy.max_age) {
            return true;
        }
        return false;
    }

    galay::kernel::Task<std::expected<std::string, McpError>> create(const McpSessionPolicy& policy)
    {
        std::string session_id = generate_session_id();
        auto locked = co_await m_mutex.lock();
        if (!locked) {
            co_return std::unexpected(McpError{McpErrorCode::kInternalError, "Session lock failed"});
        }
        AsyncMutexGuard guard(&m_mutex);
        const auto now = std::chrono::steady_clock::now();
        if (m_sessions.size() >= 64 ||
            (policy.max_sessions > 0 && m_sessions.size() >= policy.max_sessions)) {
            for (auto it = m_sessions.begin(); it != m_sessions.end();) {
                if (is_expired(it->second, policy, now)) {
                    it = m_sessions.erase(it);
                } else {
                    ++it;
                }
            }
        }
        if (policy.max_sessions > 0 && m_sessions.size() >= policy.max_sessions) {
            co_return std::unexpected(McpError::overload("Too many active sessions"));
        }
        m_sessions.emplace(session_id, HttpSessionRecord{now, now});
        co_return session_id;
    }

    galay::kernel::Task<std::optional<bool>> touch(std::string_view session_id,
                                                   const McpSessionPolicy& policy)
    {
        auto locked = co_await m_mutex.lock();
        if (!locked) {
            co_return std::nullopt;
        }
        AsyncMutexGuard guard(&m_mutex);
        const auto now = std::chrono::steady_clock::now();
        auto it = m_sessions.find(std::string(session_id));
        if (it == m_sessions.end()) {
            co_return false;
        }
        if (is_expired(it->second, policy, now)) {
            m_sessions.erase(it);
            co_return false;
        }
        it->second.last_active_at = now;
        co_return true;
    }

    galay::kernel::Task<std::optional<bool>> remove(const std::string& session_id,
                                                    const McpSessionPolicy& policy)
    {
        auto locked = co_await m_mutex.lock();
        if (!locked) {
            co_return std::nullopt;
        }
        AsyncMutexGuard guard(&m_mutex);
        const auto now = std::chrono::steady_clock::now();
        auto it = m_sessions.find(session_id);
        if (it == m_sessions.end()) {
            co_return false;
        }
        const bool active = !is_expired(it->second, policy, now);
        m_sessions.erase(it);
        co_return active;
    }

    void clear() { m_sessions.clear(); }

private:
    galay::kernel::AsyncMutex m_mutex;
    std::unordered_map<std::string, HttpSessionRecord> m_sessions;
};

inline std::expected<void, McpError> validate_http_auth(const McpHttpAuthPolicy& auth_policy,
                                                        http::HttpRequest& req)
{
    if (!auth_policy.enabled()) {
        return {};
    }
    return auth_policy.validate(req.header().header_pairs().get_value("Authorization"));
}

inline bool is_keep_alive_exceeded(std::size_t keep_alive_requests,
                                   const McpTransportLimits& limits) noexcept
{
    return limits.max_keep_alive_requests > 0 &&
           keep_alive_requests > limits.max_keep_alive_requests;
}

inline bool should_keep_alive(http::HttpRequest& req,
                              bool keep_alive_exceeded = false,
                              bool peer_valid = true)
{
    return peer_valid &&
           req.header().is_keep_alive() &&
           !req.header().is_connection_close() &&
           !keep_alive_exceeded;
}

inline void apply_http_server_policy(http::HttpServerPolicy& dst,
                                     const McpProductionPolicy& src,
                                     bool apply_keep_alive_limit)
{
    if (src.transport.max_http_body_bytes > dst.request_limits.max_body_size) {
        dst.request_limits.max_body_size = src.transport.max_http_body_bytes;
    }
    if (src.transport.max_response_bytes > dst.response_limits.max_response_size) {
        dst.response_limits.max_response_size = src.transport.max_response_bytes;
    }
    if (apply_keep_alive_limit && src.transport.max_keep_alive_requests > 0) {
        dst.keep_alive.max_requests_per_connection = src.transport.max_keep_alive_requests;
    }
    if (src.timeouts.request_timeout_enabled()) {
        dst.timeouts.request_header_timeout = src.timeouts.request_timeout;
        dst.timeouts.request_body_timeout = src.timeouts.request_timeout;
        dst.timeouts.response_write_timeout = src.timeouts.request_timeout;
    }
}

inline bool is_valid_local_origin(http::HttpRequest& req)
{
    const std::string origin = req.header().header_pairs().get_value("Origin");
    if (origin.empty()) {
        return true;
    }
    auto matches_prefix = [](std::string_view value, std::string_view prefix) {
        if (value == prefix) {
            return true;
        }
        if (value.size() > prefix.size() + 1 &&
            value.substr(0, prefix.size()) == prefix &&
            value[prefix.size()] == ':') {
            for (char c : value.substr(prefix.size() + 1)) {
                if (c < '0' || c > '9') {
                    return false;
                }
            }
            return true;
        }
        return false;
    };
    return matches_prefix(origin, "http://localhost") ||
           matches_prefix(origin, "http://127.0.0.1") ||
           matches_prefix(origin, "https://localhost") ||
           matches_prefix(origin, "https://127.0.0.1");
}

template <typename Expected>
inline void log_task_status(const Expected& status, std::string_view context)
{
    if (!status) {
        MCP_LOG_WARN("[http_server]", "{} task failed error={}",
                     context, status.error().message());
    }
}

inline galay::kernel::Task<void> send_http_json(http::HttpConn& conn,
                                                int status_code,
                                                std::string_view server_name,
                                                std::string_view server_version,
                                                std::string_view response_json,
                                                bool keep_alive,
                                                std::string_view session_id = {},
                                                bool close_after_send = false,
                                                HttpConnectionTracker* tracker = nullptr,
                                                const HttpConnectionLease* lease = nullptr)
{
    const std::string content_length = std::to_string(response_json.size());
    const std::string_view reason = http::http_status_code_to_string_view(
        static_cast<http::HttpStatusCode>(status_code));
    const std::string_view reason_text = reason.empty() ? std::string_view("Error") : reason;

    std::string wire;
    wire.reserve(server_name.size() + server_version.size() + content_length.size() +
                 response_json.size() + session_id.size() + 128);
    wire += "HTTP/1.1 ";
    wire += std::to_string(status_code);
    wire.push_back(' ');
    wire.append(reason_text.data(), reason_text.size());
    wire += "\r\nServer: ";
    wire.append(server_name.data(), server_name.size());
    wire.push_back('/');
    wire.append(server_version.data(), server_version.size());
    if (!session_id.empty()) {
        wire += "\r\nMcp-Session-Id: ";
        wire.append(session_id.data(), session_id.size());
    }
    wire += "\r\nContent-Type: application/json\r\nConnection: ";
    wire += keep_alive ? "keep-alive" : "close";
    wire += "\r\nContent-Length: ";
    wire += content_length;
    wire += "\r\n\r\n";
    wire.append(response_json.data(), response_json.size());

    auto erase_tracked_connection = [&]() -> galay::kernel::Task<void> {
        if (tracker == nullptr) {
            co_return;
        }
        if (lease != nullptr) {
            log_task_status(co_await tracker->erase(*lease), "erase_connection");
        } else {
            log_task_status(
                co_await tracker->erase_fd(conn.get_socket().handle().fd),
                "erase_connection");
        }
    };

    auto writer = conn.get_writer();
    while (true) {
        auto sent = co_await writer.send(std::move(wire));
        if (!sent) {
            MCP_LOG_DEBUG("[http_server]", "response send failed error={}",
                          sent.error().message());
            log_task_status(co_await erase_tracked_connection(), "erase_tracked_connection");
            auto close_res = co_await conn.close();
            if (!close_res) {
                MCP_LOG_DEBUG("[http_server]", "connection close after send failure failed error={}",
                              close_res.error().message());
            }
            co_return;
        }
        if (sent.value()) {
            break;
        }
    }
    if (close_after_send) {
        log_task_status(co_await erase_tracked_connection(), "erase_tracked_connection");
        auto close_res = co_await conn.close();
        if (!close_res) {
            MCP_LOG_DEBUG("[http_server]", "connection close failed error={}",
                          close_res.error().message());
        }
    }
    co_return;
}

} // namespace galay::mcp::detail

#endif // GALAY_MCP_COMMON_HTTP_SERVER_SUPPORT_H
