/**
 * @file http_server_support.h
 * @brief Shared internal HTTP transport utilities for MCP servers.
 */

#ifndef GALAY_MCP_COMMON_HTTP_SERVER_SUPPORT_H
#define GALAY_MCP_COMMON_HTTP_SERVER_SUPPORT_H

#include "mcp_error.h"
#include "mcp_log.h"
#include "mcp_policy.h"
#include "../../galay-http/server/http_server.h"

#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <functional>
#include <iterator>
#include <list>
#include <netinet/in.h>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>

namespace galay::mcp::detail {

class AtomicSpinLock {
public:
    void lock() noexcept
    {
        while (m_flag.test_and_set(std::memory_order_acquire)) {
            while (m_flag.test(std::memory_order_relaxed)) {
#if defined(__x86_64__) || defined(__i386__)
                __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
                asm volatile("yield" ::: "memory");
#endif
            }
        }
    }

    void unlock() noexcept
    {
        m_flag.clear(std::memory_order_release);
    }

private:
    std::atomic_flag m_flag = ATOMIC_FLAG_INIT;
};

class SpinLockGuard {
public:
    explicit SpinLockGuard(AtomicSpinLock& lock) noexcept : m_lock(&lock) { m_lock->lock(); }
    ~SpinLockGuard()
    {
        if (m_lock != nullptr) {
            m_lock->unlock();
        }
    }
    SpinLockGuard(const SpinLockGuard&) = delete;
    SpinLockGuard& operator=(const SpinLockGuard&) = delete;

private:
    AtomicSpinLock* m_lock;
};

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
    uint64_t connection_id = 0;
    PeerEndpoint peer{};
    std::size_t keep_alive_requests = 0;
    std::chrono::steady_clock::time_point last_active_at{};
};

struct HttpConnectionLease {
    int fd = -1;
    uint64_t connection_id = 0;
    PeerEndpoint peer{};
    std::size_t keep_alive_requests = 1;
};

class HttpConnectionTracker {
public:
    static constexpr std::size_t kShardCount = 16;

    HttpConnectionLease begin_request(http::HttpConn& conn)
    {
        const int fd = conn.get_socket().handle().fd;
        const uint64_t conn_id = conn.connection_id();
        if (fd < 0) {
            return HttpConnectionLease{fd, conn_id, PeerEndpoint{}, 1};
        }

        Shard& shard = shard_for(fd);
        if (conn_id != 0) {
            SpinLockGuard guard{shard.lock};
            auto it = shard.index.find(fd);
            if (it != shard.index.end() && it->second->second.connection_id == conn_id) {
                const auto now = std::chrono::steady_clock::now();
                auto& rec = it->second->second;
                rec.last_active_at = now;
                shard.lru.splice(shard.lru.end(), shard.lru, it->second);
                return HttpConnectionLease{
                    fd, conn_id, rec.peer, rec.keep_alive_requests + 1};
            }
        }

        const PeerEndpoint peer = read_peer_endpoint(fd);
        SpinLockGuard guard{shard.lock};
        if (!peer.is_valid()) {
            erase_locked(shard, fd);
            return HttpConnectionLease{fd, conn_id, peer, 1};
        }
        const auto now = std::chrono::steady_clock::now();
        evict_expired_locked(shard, now);

        auto it = shard.index.find(fd);
        if (it == shard.index.end()) {
            bool pushed_lru = false;
            try {
                shard.lru.emplace_back(fd, HttpConnectionRecord{conn_id, peer, 0, now});
                pushed_lru = true;
                auto list_it = std::prev(shard.lru.end());
                shard.index.emplace(fd, list_it);
                return HttpConnectionLease{fd, conn_id, peer, 1};
            } catch (...) {
                if (pushed_lru) {
                    shard.lru.pop_back();
                }
                return HttpConnectionLease{fd, conn_id, PeerEndpoint{}, 1};
            }
        }

        auto& rec = it->second->second;
        if ((conn_id != 0 && rec.connection_id != conn_id) || rec.peer != peer) {
            rec = HttpConnectionRecord{conn_id, peer, 0, now};
        } else {
            rec.last_active_at = now;
        }
        shard.lru.splice(shard.lru.end(), shard.lru, it->second);
        return HttpConnectionLease{
            fd, conn_id, rec.peer, rec.keep_alive_requests + 1};
    }

    void finish_request(const HttpConnectionLease& lease,
                        bool keep_alive) noexcept
    {
        if (lease.fd < 0) {
            return;
        }
        Shard& shard = shard_for(lease.fd);
        SpinLockGuard guard{shard.lock};
        if (!lease.peer.is_valid()) {
            erase_locked(shard, lease.fd);
            return;
        }
        auto it = shard.index.find(lease.fd);
        if (it == shard.index.end()) {
            return;
        }
        auto& rec = it->second->second;
        if ((lease.connection_id != 0 && rec.connection_id != lease.connection_id) ||
            rec.peer != lease.peer) {
            return;
        }
        if (!keep_alive) {
            shard.lru.erase(it->second);
            shard.index.erase(it);
        } else {
            rec.keep_alive_requests = lease.keep_alive_requests;
            rec.last_active_at = std::chrono::steady_clock::now();
            shard.lru.splice(shard.lru.end(), shard.lru, it->second);
        }
    }

    void erase(const HttpConnectionLease& lease) noexcept
    {
        if (lease.fd < 0) {
            return;
        }
        Shard& shard = shard_for(lease.fd);
        SpinLockGuard guard{shard.lock};
        auto it = shard.index.find(lease.fd);
        if (it == shard.index.end()) {
            return;
        }
        const auto& rec = it->second->second;
        if (!lease.peer.is_valid() ||
            ((lease.connection_id == 0 || rec.connection_id == lease.connection_id) &&
             rec.peer == lease.peer)) {
            shard.lru.erase(it->second);
            shard.index.erase(it);
        }
    }

    void erase_fd(int fd) noexcept
    {
        if (fd < 0) {
            return;
        }
        Shard& shard = shard_for(fd);
        SpinLockGuard guard{shard.lock};
        erase_locked(shard, fd);
    }

    void clear() noexcept
    {
        for (auto& shard : m_shards) {
            SpinLockGuard guard{shard.lock};
            shard.index.clear();
            shard.lru.clear();
        }
    }

private:
    using EntryList = std::list<std::pair<int, HttpConnectionRecord>>;

    struct alignas(64) Shard {
        AtomicSpinLock lock;
        EntryList lru;
        std::unordered_map<int, EntryList::iterator> index;
    };

    Shard& shard_for(int fd) noexcept
    {
        const auto h = static_cast<std::size_t>(static_cast<unsigned int>(fd)) * 0x9E3779B97F4A7C15ULL;
        return m_shards[(h >> 4U) & (kShardCount - 1)];
    }

    static void erase_locked(Shard& shard, int fd) noexcept
    {
        auto it = shard.index.find(fd);
        if (it != shard.index.end()) {
            shard.lru.erase(it->second);
            shard.index.erase(it);
        }
    }

    static void evict_expired_locked(Shard& shard,
                                     std::chrono::steady_clock::time_point now) noexcept
    {
        while (!shard.lru.empty() &&
               (now - shard.lru.front().second.last_active_at) > std::chrono::seconds(120)) {
            shard.index.erase(shard.lru.front().first);
            shard.lru.pop_front();
        }
    }

    std::array<Shard, kShardCount> m_shards;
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
    dst.request_limits.max_body_size = src.transport.max_http_body_bytes;
    if (apply_keep_alive_limit && src.transport.max_keep_alive_requests > 0) {
        dst.keep_alive.max_requests_per_connection = src.transport.max_keep_alive_requests;
    }
    if (src.timeouts.request_timeout_enabled()) {
        dst.timeouts.request_header_timeout = src.timeouts.request_timeout;
        dst.timeouts.request_body_timeout = src.timeouts.request_timeout;
        dst.timeouts.response_write_timeout = src.timeouts.request_timeout;
    }
}

inline bool ascii_iequals(std::string_view a, std::string_view b) noexcept
{
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb + ('a' - 'A'));
        if (ca != cb) return false;
    }
    return true;
}

inline bool is_valid_local_origin(http::HttpRequest& req)
{
    const std::string origin = req.header().header_pairs().get_value("Origin");
    if (origin.empty()) {
        return true;
    }
    auto matches_prefix = [](std::string_view value, std::string_view prefix) noexcept {
        if (value.size() < prefix.size() || !ascii_iequals(value.substr(0, prefix.size()), prefix)) {
            return false;
        }
        if (value.size() == prefix.size()) {
            return true;
        }
        if (value[prefix.size()] != ':') {
            return false;
        }
        const std::string_view port_str = value.substr(prefix.size() + 1);
        if (port_str.empty() || port_str.size() > 5) {
            return false;
        }
        uint32_t port = 0;
        const auto [ptr, ec] = std::from_chars(
            port_str.data(), port_str.data() + port_str.size(), port);
        return ec == std::errc{} && ptr == port_str.data() + port_str.size() &&
               port >= 1 && port <= 65535;
    };
    return matches_prefix(origin, "http://localhost") ||
           matches_prefix(origin, "https://localhost") ||
           matches_prefix(origin, "http://127.0.0.1") ||
           matches_prefix(origin, "https://127.0.0.1") ||
           matches_prefix(origin, "http://[::1]") ||
           matches_prefix(origin, "https://[::1]");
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
                                                bool close_after_send = false,
                                                HttpConnectionTracker* tracker = nullptr,
                                                const HttpConnectionLease* lease = nullptr)
{
    char status_digits[16]{};
    const auto status_conv = std::to_chars(
        status_digits, status_digits + sizeof(status_digits), status_code);
    const std::string_view status_sv(
        status_digits,
        status_conv.ec == std::errc{} ? static_cast<std::size_t>(status_conv.ptr - status_digits) : 0);

    char cl_digits[32]{};
    const auto cl_conv = std::to_chars(
        cl_digits, cl_digits + sizeof(cl_digits), response_json.size());
    const std::string_view content_length_sv(
        cl_digits,
        cl_conv.ec == std::errc{} ? static_cast<std::size_t>(cl_conv.ptr - cl_digits) : 0);

    const std::string_view reason = http::http_status_code_to_string_view(
        static_cast<http::HttpStatusCode>(status_code));
    const std::string_view reason_text = reason.empty() ? std::string_view("Error") : reason;
    const bool omit_content_type = (status_code == 202 || status_code == 204) && response_json.empty();

    const std::size_t header_estimate =
        server_name.size() + server_version.size() + content_length_sv.size() +
        reason_text.size() + 128;

    std::array<char, 512> stack_header{};
    std::string overflow_header;
    std::string_view header_view;

    auto format_headers = [&](auto&& append_fn, auto&& append_sanitized_fn) {
        append_fn("HTTP/1.1 ");
        append_fn(status_sv);
        append_fn(" ");
        append_fn(reason_text);
        append_fn("\r\nServer: ");
        append_sanitized_fn(server_name);
        append_fn("/");
        append_sanitized_fn(server_version);
        if (!omit_content_type) {
            append_fn("\r\nContent-Type: application/json");
        }
        append_fn("\r\nConnection: ");
        append_fn(keep_alive ? std::string_view("keep-alive") : std::string_view("close"));
        append_fn("\r\nContent-Length: ");
        append_fn(content_length_sv);
        append_fn("\r\n\r\n");
    };

    if (header_estimate <= stack_header.size()) {
        std::size_t pos = 0;
        auto append_raw = [&](std::string_view part) noexcept {
            if (!part.empty()) {
                std::memcpy(stack_header.data() + pos, part.data(), part.size());
                pos += part.size();
            }
        };
        auto append_clean = [&](std::string_view part) noexcept {
            for (const char ch : part) {
                const auto uch = static_cast<unsigned char>(ch);
                if (uch >= 0x20U && uch != 0x7FU) {
                    stack_header[pos++] = ch;
                }
            }
        };
        format_headers(append_raw, append_clean);
        header_view = std::string_view(stack_header.data(), pos);
    } else {
        overflow_header.reserve(header_estimate);
        auto append_raw = [&](std::string_view part) {
            overflow_header.append(part.data(), part.size());
        };
        auto append_clean = [&](std::string_view part) {
            for (const char ch : part) {
                const auto uch = static_cast<unsigned char>(ch);
                if (uch >= 0x20U && uch != 0x7FU) {
                    overflow_header.push_back(ch);
                }
            }
        };
        format_headers(append_raw, append_clean);
        header_view = overflow_header;
    }

    std::array<std::string_view, 2> segments{header_view, response_json};
    const std::size_t segment_count = response_json.empty() ? 1 : 2;
    const std::span<const std::string_view> wire_views(segments.data(), segment_count);

    auto erase_tracked_connection = [&]() noexcept {
        if (tracker == nullptr) {
            return;
        }
        if (lease != nullptr) {
            tracker->erase(*lease);
        } else {
            tracker->erase_fd(conn.get_socket().handle().fd);
        }
    };

    auto writer = conn.get_writer();
    auto sent = co_await writer.send(wire_views);
    if (!sent || !sent.value()) {
        if (!sent) {
            MCP_LOG_DEBUG("[http_server]", "response send failed error={}",
                          sent.error().message());
        } else {
            MCP_LOG_DEBUG("[http_server]", "response send incomplete");
        }
        erase_tracked_connection();
        auto close_res = co_await conn.close();
        if (!close_res) {
            MCP_LOG_DEBUG("[http_server]", "connection close after send failure failed error={}",
                          close_res.error().message());
        }
        co_return;
    }
    if (close_after_send) {
        erase_tracked_connection();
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
