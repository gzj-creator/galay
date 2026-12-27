#include "http_router.h"
#include "../client/http_client.h"
#include "../common/http_log.h"
#include "../../galay-kernel/common/file_descriptor.h"
#include "http_etag.h"
#include "http_range.h"
#include "static_file_reader.h"
#include "../protoc/http_response.h"
#include "../builder/http_builder.h"
#include <algorithm>
#include <array>
#include <expected>
#include <set>
#include <cctype>
#include <cerrno>
#include <memory>
#include <unordered_map>
#include <vector>
#include <chrono>
#include <filesystem>
#include <limits>
#include <system_error>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

namespace galay::http
{

using galay::kernel::FileDescriptor;

namespace {

struct PooledProxyClient {
    std::unique_ptr<HttpClient> client;
    std::unique_ptr<HttpSession> session;
    std::chrono::steady_clock::time_point idle_since{};
};

struct RouterProxyPoolBucket {
    std::weak_ptr<const std::atomic<bool>> owner_stopping;
    std::unordered_map<std::string, std::vector<PooledProxyClient>> pools_by_upstream;
};

constexpr size_t kProxyRawRelayBufferSize = 16 * 1024;
thread_local std::unordered_map<uint64_t, RouterProxyPoolBucket> g_proxyClientPoolsByRouter;

uint64_t allocate_proxy_pool_owner_id() noexcept {
    static std::atomic<uint64_t> s_next_owner_id{1};
    return s_next_owner_id.fetch_add(1, std::memory_order_relaxed);
}

bool is_idempotent_proxy_method(HttpMethod method) noexcept {
    switch (method) {
        case HttpMethod::GET:
        case HttpMethod::HEAD:
        case HttpMethod::PUT:
        case HttpMethod::DELETE:
        case HttpMethod::OPTIONS:
        case HttpMethod::TRACE:
            return true;
        default:
            return false;
    }
}

bool is_pooled_proxy_entry_clean_and_alive(HttpClient& client, HttpSession* session) noexcept {
    if (session == nullptr || session->get_ring_buffer().readable() != 0) {
        return false;
    }
    auto sock_res = client.socket();
    if (!sock_res) {
        return false;
    }
    const int fd = sock_res->get().handle().fd;
    if (fd < 0) {
        return false;
    }
    char probe = 0;
    const ssize_t peeked = ::recv(fd, &probe, 1, MSG_PEEK | MSG_DONTWAIT);
    return peeked < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
}

Task<void> close_http_client_logged(HttpClient& client, const char* context) {
    auto close_result = co_await client.close();
    if (!close_result) {
        HTTP_LOG_WARN("[proxy] [client-close-fail]",
                      "context={} error={}",
                      context,
                      close_result.error().message());
    } else if (!*close_result && close_result->error().code() != kClosed) {
        HTTP_LOG_WARN("[proxy] [client-close-fail]",
                      "context={} error={}",
                      context,
                      close_result->error().message());
    }
}

Task<void> close_pooled_proxy_entry(PooledProxyClient& entry, const char* context) {
    entry.session.reset();
    if (entry.client) {
        co_await close_http_client_logged(*entry.client, context);
        entry.client.reset();
    }
}

std::vector<PooledProxyClient> take_expired_pooled_proxy_clients(
    std::vector<PooledProxyClient>& pool,
    std::chrono::milliseconds idle_ttl) {
    std::vector<PooledProxyClient> expired;
    if (idle_ttl <= std::chrono::milliseconds(0) || pool.empty()) {
        return expired;
    }
    const auto now = std::chrono::steady_clock::now();
    size_t write_idx = 0;
    for (size_t i = 0; i < pool.size(); ++i) {
        if (pool[i].idle_since != std::chrono::steady_clock::time_point{} &&
            now - pool[i].idle_since >= idle_ttl) {
            expired.push_back(std::move(pool[i]));
        } else {
            if (write_idx != i) {
                pool[write_idx] = std::move(pool[i]);
            }
            ++write_idx;
        }
    }
    pool.resize(write_idx);
    return expired;
}

Task<void> close_pooled_proxy_entries(std::vector<PooledProxyClient>& entries,
                                      const char* context) {
    for (auto& item : entries) {
        co_await close_pooled_proxy_entry(item, context);
    }
}

Task<void> sweep_expired_router_proxy_pools_on_current_thread() {
    std::vector<PooledProxyClient> expired_entries;
    for (auto it = g_proxyClientPoolsByRouter.begin(); it != g_proxyClientPoolsByRouter.end();) {
        const auto stopping_ptr = it->second.owner_stopping.lock();
        if (!stopping_ptr || stopping_ptr->load(std::memory_order_acquire)) {
            for (auto& [_, pool] : it->second.pools_by_upstream) {
                for (auto& entry : pool) {
                    expired_entries.push_back(std::move(entry));
                }
            }
            it = g_proxyClientPoolsByRouter.erase(it);
        } else {
            ++it;
        }
    }
    if (!expired_entries.empty()) {
        co_await close_pooled_proxy_entries(expired_entries, "evict-expired-router");
    }
}

Task<PooledProxyClient> acquire_pooled_proxy_client(uint64_t owner_id,
                                                    const std::string& pool_key,
                                                    std::chrono::milliseconds idle_ttl) {
    co_await sweep_expired_router_proxy_pools_on_current_thread();
    for (;;) {
        std::vector<PooledProxyClient> expired;
        PooledProxyClient candidate;
        bool has_candidate = false;
        {
            auto router_it = g_proxyClientPoolsByRouter.find(owner_id);
            if (router_it == g_proxyClientPoolsByRouter.end()) {
                co_return PooledProxyClient{};
            }
            auto pool_it = router_it->second.pools_by_upstream.find(pool_key);
            if (pool_it == router_it->second.pools_by_upstream.end()) {
                co_return PooledProxyClient{};
            }
            auto& pool = pool_it->second;
            expired = take_expired_pooled_proxy_clients(pool, idle_ttl);
            if (!pool.empty()) {
                candidate = std::move(pool.back());
                pool.pop_back();
                has_candidate = true;
            }
            if (pool.empty()) {
                router_it->second.pools_by_upstream.erase(pool_it);
            }
        }
        if (!expired.empty()) {
            co_await close_pooled_proxy_entries(expired, "evict-idle-ttl");
        }
        if (!has_candidate) {
            co_return PooledProxyClient{};
        }
        if (candidate.client &&
            is_pooled_proxy_entry_clean_and_alive(*candidate.client, candidate.session.get())) {
            co_return candidate;
        }
        co_await close_pooled_proxy_entry(candidate, "discard-stale-pool-entry");
    }
}

Task<void> drain_router_proxy_pool_on_current_thread(uint64_t owner_id) {
    auto node = g_proxyClientPoolsByRouter.extract(owner_id);
    if (!node.empty()) {
        for (auto& [_, pool] : node.mapped().pools_by_upstream) {
            for (auto& entry : pool) {
                co_await close_pooled_proxy_entry(entry, "router-shutdown");
            }
        }
    }
    co_await sweep_expired_router_proxy_pools_on_current_thread();
}

Task<void> close_downstream_on_failure(HttpConn& conn, const char* context) {
    auto close_res = co_await conn.close();
    if (!close_res && close_res.error().code() != kClosed) {
        HTTP_LOG_WARN("[conn] [close-fail]",
                      "context={} error={}",
                      context,
                      close_res.error().message());
    }
}

void remove_header_pair_loose(HeaderPair& headers, std::string_view key) {
    if (key.empty()) {
        return;
    }
    (void)headers.remove_header_pair(key);
}

std::string get_header_value_loose(const HeaderPair& headers, std::string_view key) {
    return headers.get_value(key);
}

bool ascii_iequals_token(std::string_view lhs, std::string_view rhs) noexcept {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (size_t i = 0; i < lhs.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(lhs[i])) !=
            std::tolower(static_cast<unsigned char>(rhs[i]))) {
            return false;
        }
    }
    return true;
}

bool ascii_icontains(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty()) {
        return true;
    }
    if (haystack.size() < needle.size()) {
        return false;
    }
    const size_t limit = haystack.size() - needle.size();
    for (size_t i = 0; i <= limit; ++i) {
        if (ascii_iequals_token(haystack.substr(i, needle.size()), needle)) {
            return true;
        }
    }
    return false;
}

bool is_standard_hop_by_hop_header(std::string_view token) noexcept {
    return ascii_iequals_token(token, "connection") ||
           ascii_iequals_token(token, "proxy-connection") ||
           ascii_iequals_token(token, "keep-alive") ||
           ascii_iequals_token(token, "te") ||
           ascii_iequals_token(token, "trailer") ||
           ascii_iequals_token(token, "transfer-encoding") ||
           ascii_iequals_token(token, "upgrade");
}

template <typename Fn>
void for_each_connection_token(std::string_view value, Fn&& fn) {
    size_t pos = 0;
    while (pos < value.size()) {
        const size_t comma = value.find(',', pos);
        size_t begin = pos;
        size_t end = (comma == std::string_view::npos) ? value.size() : comma;
        while (begin < end && detail::is_ows(value[begin])) {
            ++begin;
        }
        while (end > begin && detail::is_ows(value[end - 1])) {
            --end;
        }
        if (end > begin) {
            fn(value.substr(begin, end - begin));
        }
        if (comma == std::string_view::npos) {
            break;
        }
        pos = comma + 1;
    }
}

void strip_hop_by_hop_headers(HeaderPair& headers) {
    if (const std::string* conn_ptr = headers.get_value_ptr("Connection");
        conn_ptr != nullptr && !conn_ptr->empty()) {
        bool has_custom_token = false;
        for_each_connection_token(*conn_ptr, [&](std::string_view token) {
            if (!is_standard_hop_by_hop_header(token)) {
                has_custom_token = true;
            }
        });
        if (has_custom_token) {
            const std::string conn_copy = *conn_ptr;
            for_each_connection_token(conn_copy, [&](std::string_view token) {
                if (!is_standard_hop_by_hop_header(token)) {
                    remove_header_pair_loose(headers, token);
                }
            });
        }
    }
    remove_header_pair_loose(headers, "Connection");
    remove_header_pair_loose(headers, "Proxy-Connection");
    remove_header_pair_loose(headers, "Keep-Alive");
    remove_header_pair_loose(headers, "TE");
    remove_header_pair_loose(headers, "Trailer");
    remove_header_pair_loose(headers, "Transfer-Encoding");
    remove_header_pair_loose(headers, "Upgrade");
}

std::string normalize_route_prefix(std::string routePrefix) {
    if (routePrefix.empty()) {
        return "/";
    }

    std::string normalized;
    normalized.reserve(routePrefix.size() + 1);
    normalized.push_back('/');
    for (char ch : routePrefix) {
        if (ch == '/' || ch == '\\') {
            if (normalized.back() != '/') {
                normalized.push_back('/');
            }
        } else {
            normalized.push_back(ch);
        }
    }
    if (normalized.size() > 1 && normalized.back() == '/') {
        normalized.pop_back();
    }
    return normalized;
}

std::string build_upstream_key(const std::string& host, uint16_t port) {
    return host + ":" + std::to_string(port);
}

std::string get_client_ip_from_conn(HttpConn& conn) {
    sockaddr_storage addr{};
    socklen_t len = sizeof(addr);

    if (::getpeername(conn.get_socket().handle().fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        return "";
    }

    char ipstr[INET6_ADDRSTRLEN] = {0};
    if (addr.ss_family == AF_INET) {
        auto* in = reinterpret_cast<sockaddr_in*>(&addr);
        if (::inet_ntop(AF_INET, &in->sin_addr, ipstr, sizeof(ipstr)) != nullptr) {
            return ipstr;
        }
    } else if (addr.ss_family == AF_INET6) {
        auto* in6 = reinterpret_cast<sockaddr_in6*>(&addr);
        if (::inet_ntop(AF_INET6, &in6->sin6_addr, ipstr, sizeof(ipstr)) != nullptr) {
            return ipstr;
        }
    }

    return "";
}

void apply_forward_headers(HttpConn& conn, HeaderPair& headers, const std::string& original_host) {
    const std::string client_ip = get_client_ip_from_conn(conn);
    std::string xff = get_header_value_loose(headers, "X-Forwarded-For");

    if (!client_ip.empty()) {
        if (xff.empty()) {
            xff = client_ip;
        } else {
            xff += ", " + client_ip;
        }
        (void)headers.set_header_pair("X-Forwarded-For", xff);
        (void)headers.set_header_pair("X-Real-IP", client_ip);
    }

    (void)headers.set_header_pair("X-Forwarded-Proto", "http");
    if (!original_host.empty()) {
        (void)headers.set_header_pair("X-Forwarded-Host", original_host);
    }
}

std::string rewrite_proxy_uri(const std::string& routePrefix, const std::string& requestUri) {
    if (requestUri.empty()) {
        return "/";
    }

    if (routePrefix == "/") {
        return requestUri;
    }

    if (requestUri == routePrefix) {
        return "/";
    }

    if (requestUri.rfind(routePrefix, 0) == 0) {
        std::string suffix = requestUri.substr(routePrefix.size());
        if (suffix.empty()) {
            return "/";
        }
        if (suffix.front() == '?') {
            return "/" + suffix;
        }
        if (suffix.front() != '/') {
            return "/" + suffix;
        }
        return suffix;
    }

    return requestUri;
}

std::string rewrite_proxy_target(const std::string& routePrefix, const HttpRequestHeader& req_header,
                                 const std::string& decoded_uri) {
    const std::string& raw_target = req_header.raw_target();
    if (!raw_target.empty()) {
        const size_t qpos = raw_target.find('?');
        const std::string_view raw_path =
            (qpos == std::string::npos) ? std::string_view(raw_target)
                                        : std::string_view(raw_target).substr(0, qpos);
        const std::string_view raw_query =
            (qpos == std::string::npos) ? std::string_view{}
                                        : std::string_view(raw_target).substr(qpos);
        std::string rewritten_path;
        if (routePrefix == "/") {
            rewritten_path.assign(raw_path.data(), raw_path.size());
        } else if (raw_path == routePrefix) {
            rewritten_path = "/";
        } else if (raw_path.size() > routePrefix.size() &&
                   raw_path.substr(0, routePrefix.size()) == routePrefix &&
                   raw_path[routePrefix.size()] == '/') {
            rewritten_path.assign(raw_path.data() + routePrefix.size(),
                                  raw_path.size() - routePrefix.size());
        } else {
            // Client percent-encoded part of routePrefix; rewrite decoded path and preserve raw_query verbatim.
            const std::string stripped = rewrite_proxy_uri(routePrefix, decoded_uri);
            static constexpr char kHex[] = "0123456789ABCDEF";
            rewritten_path.reserve(stripped.size());
            for (const char ch : stripped) {
                const auto u = static_cast<unsigned char>(ch);
                if (u <= 0x20 || u >= 0x7F || ch == '%' || ch == '?' || ch == '#') {
                    rewritten_path.push_back('%');
                    rewritten_path.push_back(kHex[(u >> 4) & 0x0F]);
                    rewritten_path.push_back(kHex[u & 0x0F]);
                } else {
                    rewritten_path.push_back(ch);
                }
            }
        }
        if (rewritten_path.empty()) {
            rewritten_path = "/";
        } else if (rewritten_path.front() != '/') {
            rewritten_path.insert(rewritten_path.begin(), '/');
        }
        if (!raw_query.empty()) {
            rewritten_path.append(raw_query.data(), raw_query.size());
        }
        return rewritten_path;
    }

    return rewrite_proxy_uri(routePrefix, decoded_uri);
}
bool ascii_iequals(std::string_view lhs, std::string_view rhs) noexcept {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (size_t i = 0; i < lhs.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(lhs[i])) !=
            std::tolower(static_cast<unsigned char>(rhs[i]))) {
            return false;
        }
    }
    return true;
}

bool has_exact_stream_uri_hint(std::string_view uri) noexcept {
    const size_t qpos = uri.find('?');
    const std::string_view path = (qpos == std::string_view::npos) ? uri : uri.substr(0, qpos);
    const std::string_view query =
        (qpos == std::string_view::npos) ? std::string_view{} : uri.substr(qpos + 1);

    size_t pos = 0;
    while (pos < path.size()) {
        while (pos < path.size() && path[pos] == '/') {
            ++pos;
        }
        if (pos >= path.size()) {
            break;
        }
        const size_t seg_end = path.find('/', pos);
        const std::string_view segment =
            (seg_end == std::string_view::npos) ? path.substr(pos) : path.substr(pos, seg_end - pos);
        if (ascii_iequals(segment, "stream")) {
            return true;
        }
        if (seg_end == std::string_view::npos) {
            break;
        }
        pos = seg_end + 1;
    }

    size_t q_offset = 0;
    while (q_offset < query.size()) {
        const size_t amp = query.find('&', q_offset);
        const std::string_view param =
            (amp == std::string_view::npos) ? query.substr(q_offset)
                                            : query.substr(q_offset, amp - q_offset);
        if (ascii_iequals(param, "stream=true") || ascii_iequals(param, "stream=1")) {
            return true;
        }
        if (amp == std::string_view::npos) {
            break;
        }
        q_offset = amp + 1;
    }

    return false;
}

std::filesystem::path normalize_canonical_dir_path(std::filesystem::path dir) {
    dir = dir.lexically_normal();
    if (dir.filename().empty() && dir != dir.root_path()) {
        dir = dir.parent_path();
    }
    return dir;
}

bool is_canonical_path_within_root(const std::filesystem::path& canonical_root,
                                   const std::filesystem::path& candidate) {
    const std::filesystem::path normalized = candidate.lexically_normal();
    auto [root_it, cand_it] = std::mismatch(
        canonical_root.begin(), canonical_root.end(),
        normalized.begin(), normalized.end());
    (void)cand_it;
    return root_it == canonical_root.end();
}

int clamp_timeout_ms_or_zero(std::chrono::milliseconds timeout) noexcept {
    if (timeout <= std::chrono::milliseconds::zero()) {
        return 0;
    }
    const auto count = timeout.count();
    if (count > static_cast<decltype(count)>(std::numeric_limits<int>::max())) {
        return std::numeric_limits<int>::max();
    }
    return static_cast<int>(count);
}

bool is_likely_streaming_request(std::string_view uri, const HeaderPair& headers) noexcept
{
    if (const std::string* accept = headers.get_value_ptr("Accept");
        accept != nullptr && ascii_icontains(*accept, "text/event-stream")) {
        return true;
    }

    if (const std::string* content_type = headers.get_value_ptr("Content-Type");
        content_type != nullptr && ascii_icontains(*content_type, "text/event-stream")) {
        return true;
    }

    if (const std::string* proxy_stream = headers.get_value_ptr("X-Proxy-Stream");
        proxy_stream != nullptr &&
        (ascii_iequals(*proxy_stream, "1") ||
         ascii_iequals(*proxy_stream, "true") ||
         ascii_iequals(*proxy_stream, "yes"))) {
        return true;
    }

    return has_exact_stream_uri_hint(uri);
}

Task<void> send_proxy_error(HttpConn& conn, HttpStatusCode code, const std::string& message) {
    auto response = Http1_1ResponseBuilder()
        .status(code)
        .header("Server", "Galay-Proxy/1.0")
        .text(message)
        .build_move();

    auto writer = conn.get_writer();
    while (true) {
        auto result = co_await writer.send_response(response);
        if (!result) {
            co_await close_downstream_on_failure(conn, "proxy-error-send-fail");
            break;
        }
        if (result.value()) {
            break;
        }
    }
    co_return;
}

Task<void> connect_proxy_upstream(HttpClient& client,
                                const std::string& url,
                                std::chrono::milliseconds connect_timeout,
                                bool& ok,
                                std::string& err_msg)
{
    ok = false;
    err_msg.clear();

    const std::optional<std::chrono::milliseconds> timeout_opt =
        connect_timeout > std::chrono::milliseconds(0)
            ? std::optional<std::chrono::milliseconds>(connect_timeout)
            : std::nullopt;
    auto connect_result = co_await client.connect(url, timeout_opt);
    if (!connect_result) {
        err_msg = connect_result.error().message();
        co_return;
    }
    ok = true;

    co_return;
}

Task<void> relay_raw_upstream_to_downstream(AsyncTcpSocket& upstream,
                                        AsyncTcpSocket& downstream,
                                        std::chrono::milliseconds upstream_read_timeout,
                                        std::chrono::milliseconds downstream_write_timeout,
                                        bool& ok,
                                        std::string& err_msg)
{
    ok = false;
    err_msg.clear();

    std::array<char, kProxyRawRelayBufferSize> buffer{};
    while (true) {
        auto recv_result = upstream_read_timeout > std::chrono::milliseconds(0)
            ? co_await upstream.recv(buffer.data(), buffer.size()).timeout(upstream_read_timeout)
            : co_await upstream.recv(buffer.data(), buffer.size());
        if (!recv_result) {
            err_msg = recv_result.error().message();
            co_return;
        }

        const size_t bytes = recv_result.value();
        if (bytes == 0) {
            ok = true;
            co_return;
        }

        size_t offset = 0;
        while (offset < bytes) {
            const char* data = buffer.data() + offset;
            auto send_result = downstream_write_timeout > std::chrono::milliseconds(0)
                ? co_await downstream.send(data, bytes - offset).timeout(downstream_write_timeout)
                : co_await downstream.send(data, bytes - offset);
            if (!send_result) {
                err_msg = send_result.error().message();
                co_return;
            }

            const size_t sent = send_result.value();
            if (sent == 0) {
                err_msg = "downstream send returned 0";
                co_return;
            }

            offset += sent;
        }
    }
}

std::chrono::milliseconds response_write_timeout_from_conn(const HttpConn& conn)
{
    return std::chrono::milliseconds(conn.default_writer_setting().get_send_timeout());
}

} // namespace

struct HttpRouter::ProxyRuntimeState {
    uint64_t owner_id = allocate_proxy_pool_owner_id();
    std::atomic<uint64_t> policy_seq{0};
    std::atomic<size_t> max_idle_connections_per_upstream{32};
    std::atomic<std::chrono::milliseconds::rep> idle_ttl_ms{DEFAULT_HTTP_KEEPALIVE_TIME_MS};
    std::atomic<std::chrono::milliseconds::rep> connect_timeout_ms{DEFAULT_HTTP_RECV_TIME_MS};
    std::atomic<std::chrono::milliseconds::rep> upstream_write_timeout_ms{DEFAULT_HTTP_SEND_TIME_MS};
    std::atomic<std::chrono::milliseconds::rep> upstream_read_timeout_ms{DEFAULT_HTTP_RECV_TIME_MS};
    std::atomic<std::chrono::milliseconds::rep> downstream_write_timeout_ms{DEFAULT_HTTP_SEND_TIME_MS};
    std::atomic<bool> retry_stale_pooled_connection{true};
    std::atomic<bool> stopping{false};

    void store_policy(const HttpProxyPolicy& next) noexcept {
        uint64_t seq = policy_seq.load(std::memory_order_relaxed);
        while ((seq & 1u) != 0u ||
               !policy_seq.compare_exchange_weak(
                   seq,
                   seq + 1u,
                   std::memory_order_acq_rel,
                   std::memory_order_relaxed)) {}
        std::atomic_thread_fence(std::memory_order_release);
        max_idle_connections_per_upstream.store(
            next.max_idle_connections_per_upstream, std::memory_order_relaxed);
        idle_ttl_ms.store(next.idle_ttl.count(), std::memory_order_relaxed);
        connect_timeout_ms.store(next.connect_timeout.count(), std::memory_order_relaxed);
        upstream_write_timeout_ms.store(
            next.upstream_write_timeout.count(), std::memory_order_relaxed);
        upstream_read_timeout_ms.store(
            next.upstream_read_timeout.count(), std::memory_order_relaxed);
        downstream_write_timeout_ms.store(
            next.downstream_write_timeout.count(), std::memory_order_relaxed);
        retry_stale_pooled_connection.store(
            next.retry_stale_pooled_connection, std::memory_order_relaxed);
        policy_seq.store(seq + 2u, std::memory_order_release);
    }

    HttpProxyPolicy load_policy() const noexcept {
        while (true) {
            const uint64_t seq1 = policy_seq.load(std::memory_order_acquire);
            if ((seq1 & 1u) != 0u) {
                continue;
            }
            HttpProxyPolicy snapshot;
            snapshot.max_idle_connections_per_upstream =
                max_idle_connections_per_upstream.load(std::memory_order_relaxed);
            snapshot.idle_ttl =
                std::chrono::milliseconds(idle_ttl_ms.load(std::memory_order_relaxed));
            snapshot.connect_timeout =
                std::chrono::milliseconds(connect_timeout_ms.load(std::memory_order_relaxed));
            snapshot.upstream_write_timeout =
                std::chrono::milliseconds(upstream_write_timeout_ms.load(std::memory_order_relaxed));
            snapshot.upstream_read_timeout =
                std::chrono::milliseconds(upstream_read_timeout_ms.load(std::memory_order_relaxed));
            snapshot.downstream_write_timeout =
                std::chrono::milliseconds(downstream_write_timeout_ms.load(std::memory_order_relaxed));
            snapshot.retry_stale_pooled_connection =
                retry_stale_pooled_connection.load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            const uint64_t seq2 = policy_seq.load(std::memory_order_relaxed);
            if (seq1 == seq2) {
                return snapshot;
            }
        }
    }

    ~ProxyRuntimeState() {
        g_proxyClientPoolsByRouter.erase(owner_id);
    }
};

HttpRouter::HttpRouter()
    : m_fallbackProxyHandlerState(std::make_shared<std::optional<HttpRouteHandler>>())
    , m_proxyRuntimeState(std::make_shared<ProxyRuntimeState>())
    , m_routeCount(0)
{
    m_proxyRuntimeState->store_policy(m_defaultPolicy.proxy);
}

void HttpRouter::sync_proxy_runtime_policy() noexcept
{
    if (m_proxyRuntimeState) {
        m_proxyRuntimeState->store_policy(m_defaultPolicy.proxy);
    }
}

void HttpRouter::close_proxy_pools(Runtime& runtime)
{
    if (!m_proxyRuntimeState) {
        return;
    }
    m_proxyRuntimeState->stopping.store(true, std::memory_order_release);
    const uint64_t owner_id = m_proxyRuntimeState->owner_id;
    const size_t io_count = runtime.get_io_scheduler_count();
    std::vector<JoinHandle<void>> pending;
    pending.reserve(io_count);
    for (size_t i = 0; i < io_count; ++i) {
        auto* scheduler = runtime.get_io_scheduler(i);
        if (scheduler == nullptr) {
            continue;
        }
        auto task = drain_router_proxy_pool_on_current_thread(owner_id);
        const auto& reference = galay::kernel::detail::TaskAccess::task_ref(task);
        galay::kernel::detail::set_task_runtime(reference, &runtime);
        galay::kernel::detail::set_task_scheduler(reference, scheduler);
        if (scheduler->schedule(reference)) {
            pending.emplace_back(galay::kernel::detail::TaskAccess::detach_task(std::move(task)));
        } else {
            HTTP_LOG_WARN("[proxy] [drain-schedule-fail]", "index={}", i);
        }
    }
    for (auto& handle : pending) {
        if (const auto joined = handle.join(); !joined) {
            HTTP_LOG_WARN("[proxy] [drain-join-fail]", "error={}", joined.error().message());
        }
    }
    g_proxyClientPoolsByRouter.erase(owner_id);
}

void HttpRouter::add_handler_internal(HttpMethod method, const std::string& path, HttpRouteHandler handler)
{
    add_route(method, path, HttpRouteEntry{std::move(handler), {}, {}});
}

void HttpRouter::add_route(HttpMethod method, const std::string& path, HttpRouteEntry handlers)
{
    // 验证路径格式
    std::string error;
    if (!validate_path(path, error)) {
        // 路径格式错误，记录日志并返回
        HTTP_LOG_ERROR("[route] [invalid]", "path={} error={}", path, error);
        return;
    }

    const size_t idx = method_index(method);
    if (is_fuzzy_pattern(path)) {
        // 模糊匹配路由 - 使用Trie树
        auto& root = m_fuzzyRoutes[idx];
        if (!root) {
            root = std::make_unique<RouteTrieNode>();
        }

        auto segments = split_path(path);
        if (insert_route(root.get(), segments, std::move(handlers))) {
            m_routeCount++;
        }
    } else {
        // 精确匹配路由 - 按 HttpMethod 直接索引 + 透明 string_view 查找
        auto& methodRoutes = m_exactRoutes[idx];
        const bool isNewRoute = methodRoutes.find(path) == methodRoutes.end();

        if (!isNewRoute) {
            HTTP_LOG_WARN("[route] [overwrite]",
                          "method={} path={}",
                          static_cast<int>(method),
                          path);
        }

        methodRoutes[path] = std::move(handlers);

        if (isNewRoute) {
            m_routeCount++;
        }
    }
}

HttpRouteEntry* HttpRouter::find_handler_view(HttpMethod method,
                                              std::string_view path,
                                              RouteParamsView& params_out) noexcept
{
    params_out.clear();
    const size_t idx = method_index(method);

    // 1. 精确匹配（O(1)，零 std::string 构造，零堆分配）
    auto& exactRoutes = m_exactRoutes[idx];
    if (!exactRoutes.empty()) {
        if (auto pathIt = exactRoutes.find(path); pathIt != exactRoutes.end()) {
            return &pathIt->second;
        }
    }

    // 2. 模糊匹配（Trie 树，零堆分配）
    if (auto& root = m_fuzzyRoutes[idx]; root != nullptr) {
        return search_route_path_view(root.get(), path, params_out);
    }

    return nullptr;
}

RouteMatch HttpRouter::find_handler(HttpMethod method, std::string_view path)
{
    RouteMatch result;
    const size_t idx = method_index(method);

    // 1. 先尝试精确匹配（O(1)）
    auto& exactRoutes = m_exactRoutes[idx];
    if (!exactRoutes.empty()) {
        if (auto pathIt = exactRoutes.find(path); pathIt != exactRoutes.end()) {
            auto& entry = pathIt->second;
            result.handler = entry.handler ? &entry.handler : nullptr;
            result.request_handler = entry.request_handler ? &entry.request_handler : nullptr;
            result.fast_handler = entry.fast_handler ? &entry.fast_handler : nullptr;
            return result;
        }
    }

    // 2. 尝试模糊匹配 - 使用Trie树（O(k)，k为路径段数）
    if (auto& root = m_fuzzyRoutes[idx]; root != nullptr) {
        if (auto* entry = search_route_path(root.get(), path, result.params)) {
            result.handler = entry->handler ? &entry->handler : nullptr;
            result.request_handler = entry->request_handler ? &entry->request_handler : nullptr;
            result.fast_handler = entry->fast_handler ? &entry->fast_handler : nullptr;
        }
    }

    return result;
}

bool HttpRouter::has_connection_handlers() const
{
    if (m_fallbackProxyHandlerState && m_fallbackProxyHandlerState->has_value()) return true;
    for (const auto& routes : m_exactRoutes) {
        for (const auto& [path, entry] : routes) {
            if (entry.handler) return true;
        }
    }
    const auto contains = [](auto&& self, const RouteTrieNode* node) -> bool {
        if (!node) return false;
        if (node->handlers.handler) return true;
        if (self(self, node->param_child.get())) return true;
        if (self(self, node->wildcard_child.get())) return true;
        if (self(self, node->greedy_child.get())) return true;
        for (const auto& [segment, child] : node->children) {
            if (self(self, child.get())) return true;
        }
        return false;
    };
    for (const auto& root : m_fuzzyRoutes) {
        if (contains(contains, root.get())) return true;
    }
    return false;
}

bool HttpRouter::del_handler(HttpMethod method, const std::string& path)
{
    const size_t idx = method_index(method);
    if (is_fuzzy_pattern(path)) {
        auto& root = m_fuzzyRoutes[idx];
        if (!root) {
            return false;
        }
        const auto segments = split_path(path);
        auto is_empty_node = [](const RouteTrieNode* n) noexcept {
            return !n->isEnd && n->children.empty() && !n->param_child &&
                   !n->wildcard_child && !n->greedy_child;
        };
        auto erase_dfs = [&](auto&& self, RouteTrieNode* node, size_t depth) -> bool {
            if (node == nullptr) {
                return false;
            }
            if (depth == segments.size()) {
                if (!node->isEnd) {
                    return false;
                }
                node->isEnd = false;
                node->handlers = HttpRouteEntry{};
                node->paramNames.clear();
                return true;
            }
            const std::string& seg = segments[depth];
            if (seg == "*") {
                if (!self(self, node->wildcard_child.get(), depth + 1)) {
                    return false;
                }
                if (is_empty_node(node->wildcard_child.get())) {
                    node->wildcard_child.reset();
                }
                return true;
            }
            if (seg == "**") {
                if (!self(self, node->greedy_child.get(), depth + 1)) {
                    return false;
                }
                if (is_empty_node(node->greedy_child.get())) {
                    node->greedy_child.reset();
                }
                return true;
            }
            if (!seg.empty() && seg[0] == ':') {
                if (!self(self, node->param_child.get(), depth + 1)) {
                    return false;
                }
                if (is_empty_node(node->param_child.get())) {
                    node->param_child.reset();
                }
                return true;
            }
            auto it = node->children.find(seg);
            if (it == node->children.end() || !self(self, it->second.get(), depth + 1)) {
                return false;
            }
            if (is_empty_node(it->second.get())) {
                node->children.erase(it);
            }
            return true;
        };
        if (erase_dfs(erase_dfs, root.get(), 0)) {
            if (is_empty_node(root.get())) {
                root.reset();
            }
            if (m_routeCount > 0) {
                --m_routeCount;
            }
            return true;
        }
        return false;
    }

    auto& methodRoutes = m_exactRoutes[idx];
    if (const auto removed = methodRoutes.erase(path); removed > 0) {
        if (m_routeCount > 0) {
            m_routeCount--;
        }
        return true;
    }
    return false;
}

void HttpRouter::clear()
{
    for (auto& routes : m_exactRoutes) {
        routes.clear();
    }
    for (auto& root : m_fuzzyRoutes) {
        root.reset();
    }
    if (m_fallbackProxyHandlerState) {
        m_fallbackProxyHandlerState->reset();
    }
    const HttpProxyPolicy saved_policy = m_proxyRuntimeState
        ? m_proxyRuntimeState->load_policy()
        : m_defaultPolicy.proxy;
    if (m_proxyRuntimeState) {
        m_proxyRuntimeState->stopping.store(true, std::memory_order_release);
    }
    m_proxyRuntimeState = std::make_shared<ProxyRuntimeState>();
    m_proxyRuntimeState->store_policy(saved_policy);
    m_routeCount = 0;
}

size_t HttpRouter::size() const
{
    return m_routeCount;
}

bool HttpRouter::is_fuzzy_pattern(const std::string& path) const
{
    // 检查是否包含路径参数（:param）或通配符（*）
    return path.find(':') != std::string::npos ||
           path.find('*') != std::string::npos;
}

std::vector<std::string> HttpRouter::split_path(const std::string& path)
{
    std::vector<std::string> segments;
    size_t offset = 0;
    while (offset < path.size()) {
        while (offset < path.size() && path[offset] == '/') {
            ++offset;
        }
        if (offset >= path.size()) {
            break;
        }
        const size_t segment_begin = offset;
        while (offset < path.size() && path[offset] != '/') {
            ++offset;
        }
        std::string& inserted = segments.emplace_back(
            path.substr(segment_begin, offset - segment_begin));
        if (inserted.empty()) {
            segments.pop_back();
        }
    }

    return segments;
}

bool HttpRouter::insert_route(RouteTrieNode* root, const std::vector<std::string>& segments,
                             HttpRouteEntry handlers)
{
    RouteTrieNode* node = root;
    std::vector<std::string> paramNames;

    for (const auto& segment : segments) {
        if (segment == "*") {
            if (!node->wildcard_child) {
                node->wildcard_child = std::make_unique<RouteTrieNode>();
                node->wildcard_child->isWildcard = true;
            }
            node = node->wildcard_child.get();
        } else if (segment == "**") {
            if (!node->greedy_child) {
                node->greedy_child = std::make_unique<RouteTrieNode>();
                node->greedy_child->isWildcard = true;
            }
            node = node->greedy_child.get();
        } else if (!segment.empty() && segment[0] == ':') {
            std::string paramName = segment.substr(1);
            paramNames.push_back(std::move(paramName));

            if (!node->param_child) {
                node->param_child = std::make_unique<RouteTrieNode>();
                node->param_child->isParam = true;
            }
            node = node->param_child.get();
        } else {
            auto& child = node->children[segment];
            if (!child) {
                child = std::make_unique<RouteTrieNode>();
            }
            node = child.get();
        }
    }

    const bool is_new = !node->isEnd;
    node->isEnd = true;
    node->handlers = std::move(handlers);
    node->paramNames = std::move(paramNames);
    return is_new;
}

namespace {

bool next_route_segment(std::string_view path,
                        size_t offset,
                        std::string_view& segment,
                        size_t& next_offset) noexcept
{
    while (offset < path.size() && path[offset] == '/') {
        ++offset;
    }
    if (offset >= path.size()) {
        segment = {};
        next_offset = offset;
        return false;
    }

    const size_t segment_begin = offset;
    while (offset < path.size() && path[offset] != '/') {
        ++offset;
    }
    segment = path.substr(segment_begin, offset - segment_begin);
    next_offset = offset;
    return true;
}

} // namespace

HttpRouteEntry* HttpRouter::search_route_path(RouteTrieNode* root,
                                              std::string_view path,
                                              RouteParams& params)
{
    params.clear();
    std::array<std::string_view, kMaxStackRouteParams> paramValues{};
    return search_route_path_recursive(root, path, 0, paramValues, 0, params);
}

HttpRouteEntry* HttpRouter::search_route_path_view(RouteTrieNode* root,
                                                   std::string_view path,
                                                   RouteParamsView& params) noexcept
{
    params.clear();
    std::array<std::string_view, kMaxStackRouteParams> paramValues{};
    return search_route_path_recursive(root, path, 0, paramValues, 0, params);
}

template<typename ParamsTarget>
HttpRouteEntry* HttpRouter::search_route_path_recursive(
    RouteTrieNode* node,
    std::string_view path,
    size_t offset,
    std::array<std::string_view, kMaxStackRouteParams>& paramValues,
    size_t paramDepth,
    ParamsTarget& params)
{
    if (node == nullptr) {
        return nullptr;
    }

    std::string_view segment;
    size_t next_offset = offset;
    const bool has_segment = next_route_segment(path, offset, segment, next_offset);
    if (!has_segment) {
        if (node->isEnd) {
            for (size_t i = 0; i < node->paramNames.size() && i < paramDepth; ++i) {
                (void)params.emplace(node->paramNames[i], paramValues[i]);
            }
            return &node->handlers;
        }
        if (node->greedy_child != nullptr && node->greedy_child->isEnd) {
            for (size_t i = 0; i < node->greedy_child->paramNames.size() && i < paramDepth; ++i) {
                (void)params.emplace(node->greedy_child->paramNames[i], paramValues[i]);
            }
            return &node->greedy_child->handlers;
        }
        return nullptr;
    }

    if (!node->children.empty()) {
        if (auto exactIt = node->children.find(segment); exactIt != node->children.end()) {
            if (auto* result = search_route_path_recursive(
                    exactIt->second.get(), path, next_offset, paramValues, paramDepth, params)) {
                return result;
            }
        }
    }

    if (node->param_child != nullptr && paramDepth < kMaxStackRouteParams) {
        paramValues[paramDepth] = segment;
        if (auto* result = search_route_path_recursive(
                node->param_child.get(), path, next_offset, paramValues, paramDepth + 1, params)) {
            return result;
        }
    }

    if (node->wildcard_child != nullptr) {
        if (auto* result = search_route_path_recursive(
                node->wildcard_child.get(), path, next_offset, paramValues, paramDepth, params)) {
            return result;
        }
    }

    if (node->greedy_child != nullptr && node->greedy_child->isEnd) {
        for (size_t i = 0; i < node->greedy_child->paramNames.size() && i < paramDepth; ++i) {
            (void)params.emplace(node->greedy_child->paramNames[i], paramValues[i]);
        }
        return &node->greedy_child->handlers;
    }

    return nullptr;
}

bool HttpRouter::validate_path(const std::string& path, std::string& error)
{
    // 1. 检查路径是否为空
    if (path.empty()) {
        error = "Path cannot be empty";
        return false;
    }

    // 2. 检查是否以 / 开头
    if (path[0] != '/') {
        error = "Path must start with '/'";
        return false;
    }

    // 3. 检查路径长度
    if (path.length() > 2048) {
        error = "Path is too long (max 2048 characters)";
        return false;
    }

    // 4. 分割路径并检查每个段
    auto segments = split_path(path);

    if (segments.empty() && path != "/") {
        error = "Invalid path format";
        return false;
    }

    // 5. 检查参数名是否重复
    std::set<std::string> paramNames;
    bool hasWildcard = false;

    for (size_t i = 0; i < segments.size(); ++i) {
        const auto& segment = segments[i];

        // 检查空段
        if (segment.empty()) {
            error = "Path contains empty segment";
            return false;
        }

        // 检查参数节点
        if (segment[0] == ':') {
            if (segment.length() == 1) {
                error = "Parameter name cannot be empty (found ':' without name)";
                return false;
            }

            std::string paramName = segment.substr(1);

            // 检查参数名第一个字符（必须是字母或下划线）
            if (!std::isalpha(static_cast<unsigned char>(paramName[0])) && paramName[0] != '_') {
                error = "Parameter name '" + paramName + "' must start with a letter or underscore";
                return false;
            }

            // 检查参数名是否合法（只能包含字母、数字、下划线）
            for (char c : paramName) {
                if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') {
                    error = "Parameter name '" + paramName + "' contains invalid character '" + std::string(1, c) + "'";
                    return false;
                }
            }

            // 检查参数名是否重复
            if (paramNames.count(paramName)) {
                error = "Duplicate parameter name: '" + paramName + "'";
                return false;
            }
            paramNames.insert(paramName);
        }
        // 检查通配符节点
        else if (segment == "*" || segment == "**") {
            if (hasWildcard) {
                error = "Path can only contain one wildcard";
                return false;
            }

            // 通配符必须是最后一个段
            if (i != segments.size() - 1) {
                error = "Wildcard '" + segment + "' must be the last segment";
                return false;
            }

            hasWildcard = true;
        }
        // 普通段
        else {
            // 检查是否包含非法字符
            for (char c : segment) {
                if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_' && c != '.' && c != '~') {
                    error = "Segment '" + segment + "' contains invalid character '" + std::string(1, c) + "'";
                    return false;
                }
            }
        }
    }

    return true;
}

// ==================== 静态文件服务实现 ====================

void HttpRouter::mount(const std::string& routePrefix, const std::string& dirPath,
                       const StaticFileSetting& config)
{
    namespace fs = std::filesystem;

    // 验证目录是否存在
    std::error_code ec;
    if (!fs::is_directory(dirPath, ec) || ec) {
        HTTP_LOG_ERROR("[mount] [fail]", "dir={}", dirPath);
        return;
    }

    const std::string normalizedPrefix = normalize_route_prefix(routePrefix);

    // 创建动态文件处理器。文件未命中时，优先走 fallback proxy（如已配置）
    auto fallback_state = m_fallbackProxyHandlerState;
    HttpRouteHandler fallback = [fallback_state](HttpConn& conn, HttpRequest req) -> Task<void> {
        if (fallback_state && fallback_state->has_value()) {
            co_await fallback_state->value()(conn, std::move(req));
            co_return;
        }

        auto response = Http1_1ResponseBuilder()
            .status(HttpStatusCode::NotFound_404)
            .body("404 Not Found")
            .build_move();
        auto writer = conn.get_writer();
        while (true) {
            auto send_result = co_await writer.send_response(response);
            if (!send_result) {
                co_await close_downstream_on_failure(conn, "mount-fallback-404-send-fail");
                break;
            }
            if (send_result.value()) {
                break;
            }
        }
        co_return;
    };

    auto handler = create_static_file_handler(normalizedPrefix, dirPath, config, std::move(fallback));

    // 注册通配符路由：normalizedPrefix/**
    std::string wildcardPath = normalizedPrefix;
    if (wildcardPath.back() != '/') {
        wildcardPath += '/';
    }
    wildcardPath += "**";

    // 为 GET 和 HEAD 方法注册路由
    add_managed_handler<HttpMethod::GET, HttpMethod::HEAD>(wildcardPath, handler);

    HTTP_LOG_INFO("[mount]", "dir={} route={}", dirPath, normalizedPrefix);
}

void HttpRouter::mount_hardly(const std::string& routePrefix, const std::string& dirPath,
                             const StaticFileSetting& config)
{
    namespace fs = std::filesystem;

    // 验证目录是否存在
    std::error_code ec;
    if (!fs::is_directory(dirPath, ec) || ec) {
        HTTP_LOG_ERROR("[mount-hard] [fail]", "dir={}", dirPath);
        return;
    }

    fs::path canonicalRoot = fs::canonical(dirPath, ec);
    if (ec) {
        HTTP_LOG_ERROR("[mount-hard] [canonical-fail]", "dir={} error={}", dirPath, ec.message());
        return;
    }
    canonicalRoot = normalize_canonical_dir_path(std::move(canonicalRoot));

    const std::string normalizedPrefix = normalize_route_prefix(routePrefix);

    // 递归遍历目录并注册所有文件
    register_files_recursively(normalizedPrefix, dirPath, canonicalRoot.string(), config);

    HTTP_LOG_INFO("[mount-hard]", "dir={} route={}", dirPath, normalizedPrefix);
}

void HttpRouter::try_files(const std::string& routePrefix,
                          const std::string& dirPath,
                          const std::string& upstreamHost,
                          uint16_t upstreamPort,
                          const StaticFileSetting& config,
                          ProxyMode mode)
{
    namespace fs = std::filesystem;

    std::error_code ec;
    if (!fs::is_directory(dirPath, ec) || ec) {
        HTTP_LOG_ERROR("[try-files] [mount-fail]", "dir={}", dirPath);
        return;
    }

    if (upstreamHost.empty() || upstreamPort == 0) {
        HTTP_LOG_ERROR("[try-files] [invalid-upstream]",
                       "host={} port={}",
                       upstreamHost,
                       upstreamPort);
        return;
    }

    std::string normalizedPrefix = normalize_route_prefix(routePrefix);
    auto fallbackProxy = create_proxy_handler("/", upstreamHost, upstreamPort, mode);
    auto handler = create_static_file_handler(normalizedPrefix, dirPath, config, std::move(fallbackProxy));

    std::string wildcardPath = normalizedPrefix;
    if (wildcardPath.back() != '/') {
        wildcardPath += '/';
    }
    wildcardPath += "**";

    add_managed_handler<HttpMethod::GET, HttpMethod::HEAD>(wildcardPath, handler);
    if (normalizedPrefix != "/") {
        add_managed_handler<HttpMethod::GET, HttpMethod::HEAD>(normalizedPrefix, handler);
    }

    HTTP_LOG_INFO("[try-files]",
                  "dir={} route={} upstream={}:{}",
                  dirPath,
                  normalizedPrefix,
                  upstreamHost,
                  upstreamPort);
}

void HttpRouter::proxy(const std::string& routePrefix,
                       const std::string& upstreamHost,
                       uint16_t upstreamPort,
                       ProxyMode mode)
{
    if (upstreamHost.empty() || upstreamPort == 0) {
        HTTP_LOG_ERROR("[proxy] [invalid-upstream]",
                       "host={} port={}",
                       upstreamHost,
                       upstreamPort);
        return;
    }

    std::string normalizedPrefix = normalize_route_prefix(routePrefix);
    auto handler = create_proxy_handler(normalizedPrefix, upstreamHost, upstreamPort, mode);

    std::string wildcardPath = normalizedPrefix == "/" ? "/**" : normalizedPrefix + "/**";
    add_managed_handler<HttpMethod::GET, HttpMethod::POST, HttpMethod::PUT,
                        HttpMethod::PATCH, HttpMethod::DELETE, HttpMethod::HEAD,
                        HttpMethod::OPTIONS>(wildcardPath, handler);

    // 让 /api 本身也命中代理，等价转发为上游 /
    if (normalizedPrefix != "/") {
        add_managed_handler<HttpMethod::GET, HttpMethod::POST, HttpMethod::PUT,
                            HttpMethod::PATCH, HttpMethod::DELETE, HttpMethod::HEAD,
                            HttpMethod::OPTIONS>(normalizedPrefix, handler);
    } else {
        // 统一语义：proxy("/") 同时作为本地路由未命中时的 fallback proxy
        if (!m_fallbackProxyHandlerState) {
            m_fallbackProxyHandlerState = std::make_shared<std::optional<HttpRouteHandler>>();
        }
        *m_fallbackProxyHandlerState = create_proxy_handler("/", upstreamHost, upstreamPort, mode);
        HTTP_LOG_INFO("[proxy-fallback] [enable]",
                      "upstream={}:{} mode={}",
                      upstreamHost,
                      upstreamPort,
                      mode == ProxyMode::Raw ? "raw" : "http");
    }

    HTTP_LOG_INFO("[proxy] [mount]",
                  "upstream={}:{} route={}",
                  upstreamHost,
                  upstreamPort,
                  normalizedPrefix);
}

bool HttpRouter::has_fallback_proxy() const
{
    return m_fallbackProxyHandlerState && m_fallbackProxyHandlerState->has_value();
}

HttpRouteHandler* HttpRouter::fallback_proxy_handler()
{
    if (!m_fallbackProxyHandlerState || !m_fallbackProxyHandlerState->has_value()) {
        return nullptr;
    }
    return &m_fallbackProxyHandlerState->value();
}

HttpRouteHandler HttpRouter::create_static_file_handler(const std::string& routePrefix,
                                                     const std::string& dirPath,
                                                     const StaticFileSetting& config,
                                                     HttpRouteHandler fallback_handler)
{
    namespace fs = std::filesystem;

    std::error_code canonical_dir_error;
    fs::path canonicalDir = fs::canonical(dirPath, canonical_dir_error);
    if (canonical_dir_error) {
        canonicalDir = fs::path(dirPath);
    }
    canonicalDir = canonicalDir.lexically_normal();
    if (canonicalDir.filename().empty() && canonicalDir != canonicalDir.root_path()) {
        canonicalDir = canonicalDir.parent_path();
    }
    fs::path lexicalRoot = fs::path(dirPath).lexically_normal();
    if (lexicalRoot.filename().empty() && lexicalRoot != lexicalRoot.root_path()) {
        lexicalRoot = lexicalRoot.parent_path();
    }

    // 捕获 routePrefix、dirPath 和 config，返回一个协程处理器
    return [routePrefix, dirPath, canonicalDir, lexicalRoot, config, fallback_handler](HttpConn& conn, HttpRequest req) -> Task<void> {
        namespace fs = std::filesystem;

        auto send_forbidden = [&]() -> Task<void> {
            auto response = Http1_1ResponseBuilder()
                .status(HttpStatusCode::Forbidden_403)
                .body("403 Forbidden")
                .build_move();
            auto writer = conn.get_writer();
            while (true) {
                auto send_result = co_await writer.send_response(response);
                if (!send_result) {
                    co_await close_downstream_on_failure(conn, "static-403-send-fail");
                    break;
                }
                if (send_result.value()) {
                    break;
                }
            }
        };

        // 获取请求的路径参数（通配符匹配的部分）
        std::string requestPath = req.header().uri();
        if (requestPath.find('\0') != std::string::npos) {
            co_await send_forbidden();
            co_return;
        }

        // 从 URI 中按路径段剥离挂载前缀（兼容 //static//app.js 等连续斜杠），防止下标错位与绝对路径覆盖
        std::string relativePath;
        {
            const std::string normalizedMount = normalize_route_prefix(routePrefix);
            size_t reqIdx = 0;
            size_t pfxIdx = 0;
            bool matchedPrefix = true;
            while (pfxIdx < normalizedMount.size()) {
                while (pfxIdx < normalizedMount.size() && normalizedMount[pfxIdx] == '/') {
                    ++pfxIdx;
                }
                if (pfxIdx >= normalizedMount.size()) {
                    break;
                }
                const size_t pfxSegBegin = pfxIdx;
                while (pfxIdx < normalizedMount.size() && normalizedMount[pfxIdx] != '/') {
                    ++pfxIdx;
                }
                const std::string_view pfxSeg(normalizedMount.data() + pfxSegBegin, pfxIdx - pfxSegBegin);

                while (reqIdx < requestPath.size() &&
                       (requestPath[reqIdx] == '/' || requestPath[reqIdx] == '\\')) {
                    ++reqIdx;
                }
                const size_t reqSegBegin = reqIdx;
                while (reqIdx < requestPath.size() &&
                       requestPath[reqIdx] != '/' && requestPath[reqIdx] != '\\') {
                    ++reqIdx;
                }
                if (std::string_view(requestPath.data() + reqSegBegin, reqIdx - reqSegBegin) != pfxSeg) {
                    matchedPrefix = false;
                    break;
                }
            }
            if (matchedPrefix) {
                while (reqIdx < requestPath.size() &&
                       (requestPath[reqIdx] == '/' || requestPath[reqIdx] == '\\')) {
                    ++reqIdx;
                }
                if (reqIdx < requestPath.size()) {
                    relativePath = requestPath.substr(reqIdx);
                }
            }
        }
        std::replace(relativePath.begin(), relativePath.end(), '\\', '/');
        while (!relativePath.empty() && relativePath.front() == '/') {
            relativePath.erase(relativePath.begin());
        }

        // 在调用 inspect() 之前先做词法根目录包含性校验，阻断越界路径存在性探测
        fs::path relFsPath(relativePath);
        if (relFsPath.is_absolute()) {
            HTTP_LOG_WARN("[path] [traversal]", "request={}", requestPath);
            co_await send_forbidden();
            co_return;
        }
        for (const auto& comp : relFsPath.lexically_normal()) {
            if (comp == "..") {
                HTTP_LOG_WARN("[path] [traversal]", "request={}", requestPath);
                co_await send_forbidden();
                co_return;
            }
        }
        fs::path fullPath = (lexicalRoot / relFsPath).lexically_normal();
        {
            auto [rootIt, fullIt] = std::mismatch(
                lexicalRoot.begin(), lexicalRoot.end(), fullPath.begin(), fullPath.end());
            (void)fullIt;
            if (rootIt != lexicalRoot.end()) {
                HTTP_LOG_WARN("[path] [traversal]", "request={}", requestPath);
                co_await send_forbidden();
                co_return;
            }
        }

        auto inspected = co_await StaticFileReader::inspect(fullPath.string());
        if (!inspected.has_value() || !inspected.value().has_value()) {
            if (fallback_handler) {
                co_await fallback_handler(conn, std::move(req));
                co_return;
            }
            // 文件不存在
            auto response = Http1_1ResponseBuilder()
                .status(HttpStatusCode::NotFound_404)
                .body("404 Not Found")
                .build_move();
            auto writer = conn.get_writer();
            while (true) {
                auto send_result = co_await writer.send_response(response);
                if (!send_result) {
                    co_await close_downstream_on_failure(conn, "static-404-send-fail");
                    break;
                }
                if (send_result.value()) {
                    break;
                }
            }
            co_return;
        }

        StaticFileMetadata metadata = std::move(inspected.value().value());
        fs::path canonicalFile = fs::path(metadata.canonical_path).lexically_normal();

        // 4 迭代器检查解析符号链接后的真实路径仍在允许的目录内
        auto [dirIt, fileIt] = std::mismatch(canonicalDir.begin(), canonicalDir.end(),
                                              canonicalFile.begin(), canonicalFile.end());
        (void)fileIt;
        if (dirIt != canonicalDir.end()) {
            // 路径遍历攻击
            HTTP_LOG_WARN("[path] [traversal]", "request={}", requestPath);
            co_await send_forbidden();
            co_return;
        }

        const size_t fileSize = metadata.file_size;

        // 设置 Content-Type
        std::string extension = canonicalFile.extension().string();
        std::string ext = extension.empty() ? "" : extension.substr(1);
        std::string mimeType = MimeType::convert_to_mime_type(ext);
        HTTP_LOG_DEBUG("[static]",
                       "request={} file={} size={} mime={}",
                       requestPath,
                       canonicalFile.string(),
                       fileSize,
                       mimeType);
        co_await send_file_content(conn,
                                 req,
                                 canonicalFile.string(),
                                 fileSize,
                                 mimeType,
                                 config,
                                 metadata.last_modified,
                                 metadata.inode,
                                 metadata.last_modified_nsec,
                                 metadata.status_changed,
                                 metadata.status_changed_nsec);
        co_return;
    };
}

void HttpRouter::register_files_recursively(const std::string& routePrefix,
                                          const std::string& dirPath,
                                          const std::string& canonicalRoot,
                                          const StaticFileSetting& config)
{
    namespace fs = std::filesystem;

    const fs::path canonical_root_path = normalize_canonical_dir_path(fs::path(canonicalRoot));
    std::set<fs::path> active_ancestors;
    active_ancestors.insert(canonical_root_path);

    auto walk = [&](auto&& self, const std::string& currentPath) -> void {
        const fs::path fullPath = currentPath.empty() ? fs::path(dirPath) : (fs::path(dirPath) / currentPath);

        std::error_code iterator_error;
        fs::directory_iterator dir_it(fullPath, iterator_error);
        fs::directory_iterator end_it;
        if (iterator_error) {
            HTTP_LOG_ERROR("[dir] [read-fail]",
                           "dir={} error={}",
                           fullPath.string(),
                           iterator_error.message());
            return;
        }

        for (; dir_it != end_it; dir_it.increment(iterator_error)) {
            if (iterator_error) {
                HTTP_LOG_ERROR("[dir] [read-fail]",
                               "dir={} error={}",
                               fullPath.string(),
                               iterator_error.message());
                return;
            }

            const auto& entry = *dir_it;
            const std::string entryName = entry.path().filename().string();
            const std::string relativePath = currentPath.empty() ? entryName : currentPath + "/" + entryName;

            std::error_code entry_error;
            if (entry.is_directory(entry_error)) {
                if (entry_error) {
                    HTTP_LOG_ERROR("[dir] [entry-fail]",
                                   "path={} error={}",
                                   entry.path().string(),
                                   entry_error.message());
                    continue;
                }
                std::error_code canon_error;
                fs::path canonicalSubdir = fs::canonical(entry.path(), canon_error);
                if (canon_error) {
                    HTTP_LOG_WARN("[mount-hard] [dir-canonical-fail]",
                                  "path={} error={}",
                                  entry.path().string(),
                                  canon_error.message());
                    continue;
                }
                canonicalSubdir = normalize_canonical_dir_path(std::move(canonicalSubdir));
                if (!is_canonical_path_within_root(canonical_root_path, canonicalSubdir)) {
                    HTTP_LOG_WARN("[mount-hard] [symlink-escape]",
                                  "path={} target={}",
                                  entry.path().string(),
                                  canonicalSubdir.string());
                    continue;
                }
                auto [anc_it, inserted] = active_ancestors.insert(canonicalSubdir);
                if (!inserted) {
                    HTTP_LOG_WARN("[mount-hard] [symlink-cycle]",
                                  "path={} target={}",
                                  entry.path().string(),
                                  canonicalSubdir.string());
                    continue;
                }
                self(self, relativePath);
                active_ancestors.erase(anc_it);
                continue;
            }

            if (entry.is_regular_file(entry_error)) {
                if (entry_error) {
                    HTTP_LOG_ERROR("[file] [entry-fail]",
                                   "path={} error={}",
                                   entry.path().string(),
                                   entry_error.message());
                    continue;
                }
                std::error_code canon_error;
                fs::path canonicalFile = fs::canonical(entry.path(), canon_error);
                if (canon_error) {
                    HTTP_LOG_WARN("[mount-hard] [file-canonical-fail]",
                                  "path={} error={}",
                                  entry.path().string(),
                                  canon_error.message());
                    continue;
                }
                if (!is_canonical_path_within_root(canonical_root_path, canonicalFile)) {
                    HTTP_LOG_WARN("[mount-hard] [symlink-escape]",
                                  "path={} target={}",
                                  entry.path().string(),
                                  canonicalFile.string());
                    continue;
                }

                std::string routePath = routePrefix;
                if (routePath.back() != '/') {
                    routePath += '/';
                }
                routePath += relativePath;

                std::error_code symlink_error;
                const bool is_symlink_entry = entry.is_symlink(symlink_error);
                const std::string canonicalFileStr = canonicalFile.string();
                const std::string lookupPath =
                    is_symlink_entry ? entry.path().string() : canonicalFileStr;
                const std::string extension = canonicalFile.extension().string();
                const std::string ext = extension.empty() ? "" : extension.substr(1);
                const std::string mimeType = MimeType::convert_to_mime_type(ext);
                auto handler = create_single_file_handler(
                    lookupPath, canonicalFileStr, canonical_root_path.string(), mimeType, config);
                add_managed_handler<HttpMethod::GET, HttpMethod::HEAD>(routePath, handler);
            } else if (entry_error) {
                HTTP_LOG_ERROR("[file] [entry-fail]",
                               "path={} error={}",
                               entry.path().string(),
                               entry_error.message());
            }
        }
    };

    walk(walk, "");
}

HttpRouteHandler HttpRouter::create_single_file_handler(const std::string& lookupPath,
                                                     const std::string& precomputedCanonicalFile,
                                                     const std::string& canonicalRoot,
                                                     const std::string& precomputedMimeType,
                                                     const StaticFileSetting& config)
{
    const std::filesystem::path canonicalRootPath =
        normalize_canonical_dir_path(std::filesystem::path(canonicalRoot));

    return [lookupPath, precomputedCanonicalFile, canonicalRootPath, precomputedMimeType, config](
               HttpConn& conn, HttpRequest req) -> Task<void> {
        auto inspected = co_await StaticFileReader::inspect_canonical(lookupPath);
        if (!inspected.has_value() || !inspected.value().has_value()) {
            auto response = Http1_1ResponseBuilder()
                .status(HttpStatusCode::NotFound_404)
                .body("404 Not Found")
                .build_move();
            auto writer = conn.get_writer();
            while (true) {
                auto send_result = co_await writer.send_response(response);
                if (!send_result) {
                    co_await close_downstream_on_failure(conn, "single-static-404-send-fail");
                    break;
                }
                if (send_result.value()) {
                    break;
                }
            }
            co_return;
        }

        StaticFileMetadata metadata = std::move(inspected.value().value());
        std::string resolvedMime;
        const std::string* mimePtr = &precomputedMimeType;
        if (metadata.canonical_path != precomputedCanonicalFile) {
            std::filesystem::path canonicalFile(metadata.canonical_path);
            if (!is_canonical_path_within_root(canonicalRootPath, canonicalFile)) {
                HTTP_LOG_WARN("[path] [traversal]", "file={}", lookupPath);
                auto response = Http1_1ResponseBuilder()
                    .status(HttpStatusCode::Forbidden_403)
                    .body("403 Forbidden")
                    .build_move();
                auto writer = conn.get_writer();
                while (true) {
                    auto send_result = co_await writer.send_response(response);
                    if (!send_result) {
                        co_await close_downstream_on_failure(conn, "single-static-403-send-fail");
                        break;
                    }
                    if (send_result.value()) {
                        break;
                    }
                }
                co_return;
            }
            const std::string extension = canonicalFile.extension().string();
            const std::string ext = extension.empty() ? "" : extension.substr(1);
            resolvedMime = MimeType::convert_to_mime_type(ext);
            mimePtr = &resolvedMime;
        }

        co_await send_file_content(conn,
                                 req,
                                 metadata.canonical_path,
                                 metadata.file_size,
                                 *mimePtr,
                                 config,
                                 metadata.last_modified,
                                 metadata.inode,
                                 metadata.last_modified_nsec,
                                 metadata.status_changed,
                                 metadata.status_changed_nsec);
        co_return;
    };
}

HttpRouteHandler HttpRouter::create_proxy_handler(const std::string& routePrefix,
                                                const std::string& upstreamHost,
                                                uint16_t upstreamPort,
                                                ProxyMode mode)
{
    auto proxy_state = m_proxyRuntimeState;
    return [routePrefix, upstreamHost, mode, upstreamPort, proxy_state](HttpConn& conn, HttpRequest req) -> Task<void> {
        const HttpProxyPolicy proxy_policy = proxy_state ? proxy_state->load_policy() : HttpProxyPolicy{};
        const uint64_t pool_owner_id = proxy_state ? proxy_state->owner_id : 0;
        const bool idempotent_method = is_idempotent_proxy_method(req.header().method());
        HttpReaderSetting upstream_reader_setting;
        upstream_reader_setting.set_recv_timeout(
            clamp_timeout_ms_or_zero(proxy_policy.upstream_read_timeout));
        HttpWriterSetting upstream_writer_setting;
        upstream_writer_setting.set_send_timeout(
            clamp_timeout_ms_or_zero(proxy_policy.upstream_write_timeout));
        const std::chrono::milliseconds downstream_write_timeout = proxy_policy.downstream_write_timeout;
        const bool downstream_keep_alive =
            req.header().is_keep_alive() && !req.header().is_connection_close();
        const std::string request_uri = req.header().uri();
        const std::string upstream_uri = rewrite_proxy_target(routePrefix, req.header(), request_uri);
        const bool is_ipv6_upstream = upstreamHost.find(':') != std::string::npos &&
                                      upstreamHost.front() != '[';
        const std::string formatted_upstream_host =
            is_ipv6_upstream ? ("[" + upstreamHost + "]") : upstreamHost;
        const std::string pool_key = build_upstream_key(formatted_upstream_host, upstreamPort);
        const std::string upstream_connect_url = "http://" + formatted_upstream_host + ":" +
                                                 std::to_string(upstreamPort) + "/";

        auto& headers = req.header().header_pairs();
        const std::string original_host = get_header_value_loose(headers, "Host");

        ProxyMode effective_mode = mode;
        if (mode == ProxyMode::Http && is_likely_streaming_request(upstream_uri, headers)) {
            effective_mode = ProxyMode::Raw;
            HTTP_LOG_INFO("[proxy] [stream-upgrade]",
                          "uri={} upstream={}:{}",
                          upstream_uri,
                          upstreamHost,
                          upstreamPort);
        }

        strip_hop_by_hop_headers(headers);

        apply_forward_headers(conn, headers, original_host);
        remove_header_pair_loose(headers, "Host");
        (void)headers.set_header_pair("Host", formatted_upstream_host + ":" + std::to_string(upstreamPort));
        (void)headers.set_header_pair("Connection", effective_mode == ProxyMode::Raw ? "close" : "keep-alive");

        // upstream_uri already carries the validated raw query verbatim; clear m_argList to avoid re-encoding/injection.
        req.header().args().clear();
        req.header().uri() = upstream_uri;

        if (effective_mode == ProxyMode::Raw) {
            auto client = std::make_unique<HttpClient>();
            bool connect_ok = false;
            std::string connect_err;
            co_await connect_proxy_upstream(
                *client, upstream_connect_url, proxy_policy.connect_timeout, connect_ok, connect_err);
            if (!connect_ok) {
                HTTP_LOG_ERROR("[proxy-raw] [connect-fail]", "error={}", connect_err);
                co_await send_proxy_error(conn, HttpStatusCode::BadGateway_502,
                                        "Bad Gateway: connect upstream failed");
                co_return;
            }

            auto session_result = client->get_session(8192, upstream_reader_setting, upstream_writer_setting);
            if (!session_result) {
                HTTP_LOG_ERROR("[proxy-raw] [session-fail]", "error={}", session_result.error().message());
                co_await close_http_client_logged(*client, "raw-session-fail");
                co_await send_proxy_error(conn, HttpStatusCode::BadGateway_502,
                                        "Bad Gateway: upstream session failed");
                co_return;
            }
            auto& upstream_writer = session_result.value()->get_writer();
            bool send_ok = false;
            while (true) {
                auto send_result = co_await upstream_writer.send_request(req);
                if (!send_result) {
                    HTTP_LOG_WARN("[proxy-raw] [send-fail]",
                                  "error={}",
                                  send_result.error().message());
                    break;
                }
                if (send_result.value()) {
                    send_ok = true;
                    break;
                }
            }

            if (!send_ok) {
                co_await close_http_client_logged(*client, "raw-send-fail");
                co_await send_proxy_error(conn, HttpStatusCode::BadGateway_502,
                                        "Bad Gateway: send upstream failed");
                co_return;
            }

            bool relay_ok = false;
            std::string relay_err;
            auto upstream_socket = client->socket();
            if (!upstream_socket) {
                HTTP_LOG_ERROR("[proxy-raw] [socket-fail]", "error={}", upstream_socket.error().message());
                co_await close_http_client_logged(*client, "raw-socket-fail");
                co_await send_proxy_error(conn, HttpStatusCode::BadGateway_502,
                                        "Bad Gateway: upstream socket failed");
                co_return;
            }
            co_await relay_raw_upstream_to_downstream(upstream_socket.value().get(),
                                                  conn.get_socket(),
                                                  proxy_policy.upstream_read_timeout,
                                                  downstream_write_timeout,
                                                  relay_ok,
                                                  relay_err);
            if (!relay_ok && !relay_err.empty()) {
                HTTP_LOG_WARN("[proxy-raw] [relay-fail]", "error={}", relay_err);
            }

            co_await close_http_client_logged(*client, "raw-complete");
            auto downstream_close = co_await conn.close();
            if (!downstream_close && downstream_close.error().code() != kClosed) {
                HTTP_LOG_WARN("[proxy-raw] [downstream-close-fail]",
                              "error={}",
                              downstream_close.error().message());
            }
            co_return;
        }
        
        std::unique_ptr<HttpClient> client;
        std::unique_ptr<HttpSession> session;
        bool borrowed_from_pool = false;
        if (pool_owner_id != 0 &&
            !(proxy_state && proxy_state->stopping.load(std::memory_order_acquire))) {
            if (auto pooled_entry = co_await acquire_pooled_proxy_client(
                    pool_owner_id, pool_key, proxy_policy.idle_ttl);
                pooled_entry.has_value() && pooled_entry->client) {
                client = std::move(pooled_entry->client);
                session = std::move(pooled_entry->session);
                borrowed_from_pool = true;
            }
        }

        if (!client) {
            client = std::make_unique<HttpClient>();
            bool connect_ok = false;
            std::string connect_err;
            co_await connect_proxy_upstream(
                *client, upstream_connect_url, proxy_policy.connect_timeout, connect_ok, connect_err);
            if (!connect_ok) {
                HTTP_LOG_ERROR("[proxy] [connect-fail]", "error={}", connect_err);
                co_await send_proxy_error(conn, HttpStatusCode::BadGateway_502,
                                        "Bad Gateway: connect upstream failed");
                co_return;
            }
        }

        HttpResponse upstream_response;
        bool request_ok = false;
        bool retried = false;

        while (!request_ok) {
            if (!session) {
                auto session_result = client->get_session(8192, upstream_reader_setting, upstream_writer_setting);
                if (!session_result) {
                    HTTP_LOG_ERROR("[proxy] [session-fail]", "error={}", session_result.error().message());
                    co_await close_http_client_logged(*client, "session-fail");
                    co_await send_proxy_error(conn, HttpStatusCode::BadGateway_502,
                                            "Bad Gateway: upstream session failed");
                    co_return;
                }
                session = std::move(session_result.value());
            }
            auto& upstream_writer = session->get_writer();
            bool send_ok = false;
            while (true) {
                auto send_result = co_await upstream_writer.send_request(req);
                if (!send_result) {
                    HTTP_LOG_WARN("[proxy] [send-fail]",
                                  "error={}",
                                  send_result.error().message());
                    break;
                }
                if (send_result.value()) {
                    send_ok = true;
                    break;
                }
            }

            if (!send_ok) {
                session.reset();
                co_await close_http_client_logged(*client, "send-fail");
                if (proxy_policy.retry_stale_pooled_connection &&
                    idempotent_method &&
                    borrowed_from_pool &&
                    !retried) {
                    retried = true;
                    borrowed_from_pool = false;
                    client = std::make_unique<HttpClient>();
                    bool reconnect_ok = false;
                    std::string reconnect_err;
                    co_await connect_proxy_upstream(
                        *client, upstream_connect_url, proxy_policy.connect_timeout, reconnect_ok, reconnect_err);
                    if (!reconnect_ok) {
                        HTTP_LOG_ERROR("[proxy] [reconnect-fail]", "error={}", reconnect_err);
                        co_await send_proxy_error(conn, HttpStatusCode::BadGateway_502,
                                                "Bad Gateway: send upstream failed");
                        co_return;
                    }
                    continue;
                }

                co_await send_proxy_error(conn, HttpStatusCode::BadGateway_502,
                                        "Bad Gateway: send upstream failed");
                co_return;
            }

            auto& upstream_reader = session->get_reader();
            upstream_response.reset();
            bool recv_ok = false;
            while (true) {
                std::expected<bool, HttpError> recv_result =
                    proxy_policy.upstream_read_timeout > std::chrono::milliseconds(0)
                        ? co_await upstream_reader.get_response(upstream_response, req.header().method())
                              .timeout(proxy_policy.upstream_read_timeout)
                        : co_await upstream_reader.get_response(upstream_response, req.header().method());
                if (!recv_result) {
                    HTTP_LOG_WARN("[proxy] [recv-fail]",
                                  "error={}",
                                  recv_result.error().message());
                    break;
                }
                if (recv_result.value()) {
                    recv_ok = true;
                    break;
                }
            }

            if (!recv_ok) {
                session.reset();
                co_await close_http_client_logged(*client, "recv-fail");
                if (proxy_policy.retry_stale_pooled_connection &&
                    idempotent_method &&
                    borrowed_from_pool &&
                    !retried) {
                    retried = true;
                    borrowed_from_pool = false;
                    client = std::make_unique<HttpClient>();
                    bool reconnect_ok = false;
                    std::string reconnect_err;
                    co_await connect_proxy_upstream(
                        *client, upstream_connect_url, proxy_policy.connect_timeout, reconnect_ok, reconnect_err);
                    if (!reconnect_ok) {
                        HTTP_LOG_ERROR("[proxy] [reconnect-fail]", "error={}", reconnect_err);
                        co_await send_proxy_error(conn, HttpStatusCode::BadGateway_502,
                                                "Bad Gateway: recv upstream failed");
                        co_return;
                    }
                    continue;
                }

                co_await send_proxy_error(conn, HttpStatusCode::BadGateway_502,
                                        "Bad Gateway: recv upstream failed");
                co_return;
            }

            request_ok = true;
        }

        const bool is_head_request = (req.header().method() == HttpMethod::HEAD);
        const int upstream_status = static_cast<int>(upstream_response.header().code());
        const bool body_suppressed_response =
            is_head_request ||
            (upstream_status >= 100 && upstream_status < 200) ||
            upstream_status == 204 ||
            upstream_status == 205 ||
            upstream_status == 304;
        const bool has_explicit_framing =
            body_suppressed_response ||
            upstream_response.header().is_chunked() ||
            upstream_response.header().header_pairs().has_key("content-length");
        const bool upstream_wants_keep_alive =
            has_explicit_framing &&
            !upstream_response.is_close_delimited() &&
            upstream_response.header().is_keep_alive() &&
            !upstream_response.header().is_connection_close();

        // Strip RFC 9110 §7.6.1 hop-by-hop headers from upstream response before forwarding downstream
        auto& resp_headers = upstream_response.header().header_pairs();
        strip_hop_by_hop_headers(resp_headers);
        (void)resp_headers.set_header_pair("Connection", downstream_keep_alive ? "keep-alive" : "close");

        HttpWriterSetting downstream_writer_setting = conn.default_writer_setting();
        downstream_writer_setting.set_send_timeout(clamp_timeout_ms_or_zero(downstream_write_timeout));
        auto downstream_writer = conn.get_writer(downstream_writer_setting);
        bool downstream_ok = false;
        while (true) {
            auto forward_result = is_head_request
                ? co_await downstream_writer.send_header(upstream_response.header())
                : co_await downstream_writer.send_response(upstream_response);
            if (!forward_result) {
                HTTP_LOG_ERROR("[proxy] [forward-fail]",
                               "error={}",
                               forward_result.error().message());
                break;
            }
            if (forward_result.value()) {
                downstream_ok = true;
                break;
            }
        }

        co_await sweep_expired_router_proxy_pools_on_current_thread();
        const bool pool_stopping =
            proxy_state && proxy_state->stopping.load(std::memory_order_acquire);
        const bool keep_upstream =
            downstream_ok &&
            proxy_state != nullptr &&
            !pool_stopping &&
            pool_owner_id != 0 &&
            proxy_policy.max_idle_connections_per_upstream > 0 &&
            session != nullptr &&
            session->get_ring_buffer().readable() == 0 &&
            upstream_wants_keep_alive;

        if (keep_upstream) {
            std::vector<PooledProxyClient> expired;
            PooledProxyClient overflow;
            {
                auto& bucket = g_proxyClientPoolsByRouter[pool_owner_id];
                bucket.owner_stopping = std::shared_ptr<const std::atomic<bool>>(
                    proxy_state, &proxy_state->stopping);
                auto& idle = bucket.pools_by_upstream[pool_key];
                expired = take_expired_pooled_proxy_clients(idle, proxy_policy.idle_ttl);
                if (!proxy_state->stopping.load(std::memory_order_acquire) &&
                    idle.size() < proxy_policy.max_idle_connections_per_upstream) {
                    idle.push_back(PooledProxyClient{
                        std::move(client),
                        std::move(session),
                        std::chrono::steady_clock::now(),
                    });
                } else if (client) {
                    overflow = PooledProxyClient{std::move(client), std::move(session), {}};
                }
            }
            if (!expired.empty()) {
                co_await close_pooled_proxy_entries(expired, "evict-idle-ttl");
            }
            if (overflow.client) {
                co_await close_pooled_proxy_entry(overflow, "pool-full");
            }
        } else if (client) {
            PooledProxyClient discard{std::move(client), std::move(session), {}};
            co_await close_pooled_proxy_entry(discard, "not-keepalive");
        }

        if (!downstream_ok) {
            co_await close_downstream_on_failure(conn, "proxy-downstream-forward-fail");
        }

        co_return;
    };
}

// ==================== 文件传输实现 ====================

Task<void> HttpRouter::send_file_content(HttpConn& conn,
                                       HttpRequest& req,
                                       const std::string& filePath,
                                       size_t fileSize,
                                       const std::string& mimeType,
                                       const StaticFileSetting& config,
                                       std::time_t lastModified,
                                       uint64_t inode,
                                       int64_t lastModifiedNsec,
                                       std::time_t statusChanged,
                                       int64_t statusChangedNsec)
{
    // 生成稳定 ETag（mtime + size + inode，优先复用 inspect 结果避免 IO 线程阻塞 stat）
    if (lastModified < 0) {
        // fallback: 仅在未提供有效 mtime 时使用当前时间；st_mtime == 0 (SOURCE_DATE_EPOCH=0) 属合法值
        lastModified = std::time(nullptr);
    }

    const bool enableEtag = config.is_enable_e_tag();
    std::string etag;
    if (enableEtag) {
        etag = (inode != 0)
            ? ETagGenerator::format_strong(inode, fileSize, lastModified, static_cast<long>(lastModifiedNsec))
            : ETagGenerator::generate_strong(filePath, fileSize, lastModified);
    }
    std::string lastModifiedStr = ETagGenerator::format_http_date(lastModified);

    auto writer = conn.get_writer();
    const bool isHeadRequest = req.header().method() == HttpMethod::HEAD;

    // 1. 处理 If-Match (前置条件)
    std::string ifMatch = req.header().header_pairs().get_value("If-Match");
    if (enableEtag && !ifMatch.empty() && !ETagGenerator::match_if_match(etag, ifMatch)) {
        auto response = Http1_1ResponseBuilder()
            .status(HttpStatusCode::PreconditionFailed_412)
            .header("ETag", etag)
            .header("Last-Modified", lastModifiedStr)
            .build_move();
        while (true) {
            auto send_result = co_await writer.send_response(response);
            if (!send_result) {
                co_await close_downstream_on_failure(conn, "static-412-send-fail");
                break;
            }
            if (send_result.value()) {
                break;
            }
        }
        co_return;
    }

    // 2. 处理 If-None-Match (ETag 条件请求)
    std::string ifNoneMatch = req.header().header_pairs().get_value("If-None-Match");
    if (enableEtag && ETagGenerator::match_if_none_match(etag, ifNoneMatch)) {
        // ETag 匹配，返回 304 Not Modified
        auto response = Http1_1ResponseBuilder()
            .status(HttpStatusCode::NotModified_304)
            .header("ETag", etag)
            .header("Last-Modified", lastModifiedStr)
            .build_move();
        while (true) {
            auto send_result = co_await writer.send_response(response);
            if (!send_result) {
                co_await close_downstream_on_failure(conn, "static-304-send-fail");
                break;
            }
            if (send_result.value()) {
                break;
            }
        }
        co_return;
    }

    // 3. 处理 Range 请求
    std::string rangeHeader = req.header().header_pairs().get_value("Range");
    bool hasRange = !rangeHeader.empty();
    RangeParseResult rangeResult;

    if (hasRange) {
        // 解析 Range 请求
        rangeResult = HttpRangeParser::parse(rangeHeader, fileSize);

        // 3. 处理 If-Range 条件请求
        std::string ifRangeHeader = req.header().header_pairs().get_value("If-Range");
        if (!ifRangeHeader.empty()) {
            // 检查 If-Range 条件
            if (!HttpRangeParser::check_if_range(ifRangeHeader, etag, lastModified)) {
                // If-Range 条件不满足，忽略 Range 请求，返回完整文件
                hasRange = false;
                rangeResult = RangeParseResult();
            }
        }

        // 验证 Range 是否有效
        if (hasRange && !rangeResult.is_valid()) {
            // Range 无效，返回 416 Range Not Satisfiable
            const std::string body = "416 Range Not Satisfiable";
            auto response = Http1_1ResponseBuilder()
                .status(HttpStatusCode::RangeNotSatisfiable_416)
                .header("Content-Range", "bytes */" + std::to_string(fileSize))
                .header("Content-Length", std::to_string(body.size()))
                .body(body)
                .build_move();
            if (isHeadRequest) {
                HttpResponseHeader header = response.header().clone();
                while (true) {
                    auto send_result = co_await writer.send_header(std::move(header));
                    if (!send_result) {
                        co_await close_downstream_on_failure(conn, "static-416-head-send-fail");
                        break;
                    }
                    if (send_result.value()) {
                        break;
                    }
                }
                co_return;
            }
            while (true) {
                auto send_result = co_await writer.send_response(response);
                if (!send_result) {
                    co_await close_downstream_on_failure(conn, "static-416-send-fail");
                    break;
                }
                if (send_result.value()) {
                    break;
                }
            }
            co_return;
        }
    }

    // 4. 根据是否有 Range 请求决定响应方式
    if (hasRange && rangeResult.is_valid()) {
        // 处理 Range 请求
        if (rangeResult.type == RangeType::SINGLE_RANGE) {
            // 单范围请求
            co_await send_single_range(conn, req, filePath, fileSize, mimeType, etag, lastModifiedStr, rangeResult.ranges[0], config);
        } else if (rangeResult.type == RangeType::MULTIPLE_RANGES) {
            // 多范围请求 (multipart/byteranges)
            co_await send_multiple_ranges(conn, req, filePath, fileSize, mimeType, etag, lastModifiedStr, rangeResult, config);
        }
        co_return;
    }

    // 5. 发送完整文件（无 Range 请求或 Range 无效）
    // 根据配置决定传输模式
    FileTransferMode mode = config.decide_transfer_mode(fileSize);
    // 构建响应头
    Http1_1ResponseBuilder responseBuilder;
    responseBuilder
        .status(HttpStatusCode::OK_200)
        .header("Content-Type", mimeType)
        .header("Last-Modified", lastModifiedStr)
        .header("Accept-Ranges", "bytes");
    if (enableEtag) {
        responseBuilder.header("ETag", etag);
    }
    auto response = responseBuilder.build_move();
    HTTP_LOG_DEBUG("[send]",
                   "file={} size={} mode={}",
                   filePath,
                   fileSize,
                   static_cast<int>(mode));

    if (isHeadRequest) {
        response.header().header_pairs().add_header_pair("Content-Length", std::to_string(fileSize));
        HttpResponseHeader header = response.header().clone();
        while (true) {
            auto result = co_await writer.send_header(std::move(header));
            if (!result) {
                HTTP_LOG_ERROR("[send] [head-fail]",
                               "error={}",
                               result.error().message());
                co_await close_downstream_on_failure(conn, "static-head-send-fail");
                break;
            }
            if (result.value()) {
                break;
            }
        }
        co_return;
    }

    auto send_static_open_error = [&](int err_no, const char* context) -> Task<void> {
        const HttpStatusCode status = (err_no == ENOENT)
            ? HttpStatusCode::NotFound_404
            : HttpStatusCode::InternalServerError_500;
        const std::string_view text = (err_no == ENOENT)
            ? std::string_view("404 Not Found")
            : std::string_view("500 Internal Server Error");
        auto error_response = Http1_1ResponseBuilder()
            .status(status)
            .body(std::string(text))
            .build_move();
        auto send_result = co_await writer.send(error_response.to_string());
        if (!send_result) {
            HTTP_LOG_ERROR("[send] [static-open-error-fail]",
                           "context={} error={}",
                           context,
                           send_result.error().message());
            co_await close_downstream_on_failure(conn, context);
        }
    };

    switch (mode) {
        case FileTransferMode::MEMORY: {
            auto awaited_read = co_await StaticFileReader::read_all(filePath,
                                                                    fileSize,
                                                                    inode,
                                                                    lastModified,
                                                                    lastModifiedNsec,
                                                                    statusChanged,
                                                                    statusChangedNsec);
            if (!awaited_read.has_value()) {
                HTTP_LOG_ERROR("[file] [async-read-await-fail]",
                               "path={} error={}",
                               filePath,
                               awaited_read.error().message());
                co_await send_static_open_error(EIO, "static-memory-await-fail");
                co_return;
            }

            StaticFileReadResult file_read = std::move(awaited_read.value());
            if (!file_read.has_value()) {
                const StaticFileReadError& read_error = file_read.error();
                HTTP_LOG_ERROR("[file] [async-read-fail]",
                               "path={} code={} errno={} close_errno={} expected={} actual={}",
                               filePath,
                               static_file_read_error_name(read_error.code),
                               read_error.error_number,
                               read_error.close_error_number,
                               read_error.expected_bytes,
                               read_error.actual_bytes);
                co_await send_static_open_error(read_error.error_number, "static-memory-read-fail");
                co_return;
            }

            std::string content = std::move(file_read.value());
            response.set_body_str(std::move(content));

            while (true) {
                auto result = co_await writer.send_response(response);
                if (!result) {
                    HTTP_LOG_ERROR("[send] [fail]",
                                   "error={}",
                                   result.error().message());
                    co_await close_downstream_on_failure(conn, "static-memory-send-fail");
                    break;
                }
                if (result.value()) {
                    break;
                }
            }
            break;
        }

        case FileTransferMode::CHUNK: {
            auto opened = co_await StaticFileReader::open(filePath);
            if (!opened.has_value()) {
                HTTP_LOG_ERROR("[file] [open-await-fail] [chunk]",
                               "path={} error={}",
                               filePath,
                               opened.error().message());
                co_await send_static_open_error(EIO, "static-chunk-open-await-fail");
                co_return;
            }
            StaticFileSessionResult session_result = std::move(opened.value());
            if (!session_result.has_value()) {
                const auto& open_error = session_result.error();
                HTTP_LOG_ERROR("[file] [open-fail] [chunk]",
                               "path={} code={} errno={}",
                               filePath,
                               static_file_read_error_name(open_error.code),
                               open_error.error_number);
                co_await send_static_open_error(open_error.error_number, "static-chunk-open-fail");
                co_return;
            }
            StaticFileSession session = std::move(session_result.value());

            // Chunk 模式：使用 HTTP chunked 编码分块传输
            (void)response.header().header_pairs().set_header_pair("Transfer-Encoding", "chunked");

            // 发送响应头（只发送头部，不包含 body）
            HttpResponseHeader header = response.header().clone();
            auto headerResult = co_await writer.send_header(std::move(header));
            if (!headerResult) {
                HTTP_LOG_ERROR("[send] [header-fail]",
                               "error={}",
                               headerResult.error().message());
                co_await close_downstream_on_failure(conn, "static-chunk-header-fail");
                co_return;
            }

            // 分块读取并发送
            const size_t chunkSize = std::max<size_t>(1, config.get_chunk_size());
            size_t offset = 0;
            bool hasError = false;

            while (offset < fileSize) {
                const size_t toRead = std::min(fileSize - offset, chunkSize);
                auto read_result = co_await session.read_at(offset, toRead);
                if (!read_result.has_value()) {
                    HTTP_LOG_ERROR("[file] [read-await-fail] [chunk]",
                                   "path={} error={}",
                                   filePath,
                                   read_result.error().message());
                    hasError = true;
                    break;
                }
                StaticFileReadResult chunk_result = std::move(read_result.value());
                if (!chunk_result.has_value()) {
                    const auto& read_error = chunk_result.error();
                    HTTP_LOG_ERROR("[file] [read-fail] [chunk]",
                                   "path={} code={} errno={} expected={} actual={}",
                                   filePath,
                                   static_file_read_error_name(read_error.code),
                                   read_error.error_number,
                                   read_error.expected_bytes,
                                   read_error.actual_bytes);
                    hasError = true;
                    break;
                }

                std::string chunk = std::move(chunk_result.value());
                if (chunk.empty() || chunk.size() != toRead) {
                    HTTP_LOG_ERROR("[file] [short-read] [chunk]",
                                   "path={} expected={} actual={}",
                                   filePath,
                                   toRead,
                                   chunk.size());
                    hasError = true;
                    break;
                }

                auto result = co_await writer.send_chunk(std::move(chunk), false);
                if (!result) {
                    HTTP_LOG_ERROR("[send] [chunk-fail]",
                                   "error={}",
                                   result.error().message());
                    hasError = true;
                    break;
                }
                offset += toRead;
            }

            if (!hasError) {
                auto end_res = co_await writer.send_chunk("", true);
                if (!end_res) {
                    HTTP_LOG_ERROR("[send] [last-chunk-fail]",
                                   "error={}",
                                   end_res.error().message());
                    hasError = true;
                }
            }
            if (hasError) {
                co_await close_downstream_on_failure(conn, "static-chunk-transfer-fail");
            }

            break;
        }

        case FileTransferMode::SENDFILE: {
            if (static_cast<uint64_t>(fileSize) >
                static_cast<uint64_t>(std::numeric_limits<off_t>::max())) {
                HTTP_LOG_ERROR("[sendfile] [offset-overflow]",
                               "file={} size={}",
                               filePath,
                               fileSize);
                co_await send_static_open_error(EOVERFLOW, "static-sendfile-offset-overflow");
                co_return;
            }
            auto opened = co_await StaticFileReader::open_for_sendfile(filePath);
            if (!opened.has_value()) {
                HTTP_LOG_ERROR("[file] [open-await-fail] [sendfile]",
                               "path={} error={}",
                               filePath,
                               opened.error().message());
                co_await send_static_open_error(EIO, "static-sendfile-open-await-fail");
                co_return;
            }
            StaticFileDescriptorResult descriptor_result = std::move(opened.value());
            if (!descriptor_result.has_value()) {
                HTTP_LOG_ERROR("[file] [open-fail] [sendfile]",
                               "path={} code={} errno={}",
                               filePath,
                               static_file_read_error_name(descriptor_result.error().code),
                               descriptor_result.error().error_number);
                co_await send_static_open_error(descriptor_result.error().error_number, "static-sendfile-open-fail");
                co_return;
            }
            FileDescriptor fd = std::move(descriptor_result.value());

            // SendFile 模式：使用零拷贝 sendfile 系统调用
            (void)response.header().header_pairs().set_header_pair("Content-Length", std::to_string(fileSize));

            // 发送响应头（只发送头部，不包含 body）
            HttpResponseHeader header = response.header().clone();
            auto headerResult = co_await writer.send_header(std::move(header));
            if (!headerResult) {
                HTTP_LOG_ERROR("[send] [header-fail]",
                               "error={}",
                               headerResult.error().message());
                co_await close_downstream_on_failure(conn, "static-sendfile-header-fail");
                co_return;
            }

            // 使用 sendfile 零拷贝发送文件内容
            off_t offset = 0;
            size_t remaining = fileSize;
            const size_t sendfileChunkSize = std::max<size_t>(1, config.get_send_file_chunk_size());
            const auto response_write_timeout = response_write_timeout_from_conn(conn);

            while (remaining > 0) {
                const size_t toSend = std::min(remaining, sendfileChunkSize);
                auto result = response_write_timeout > std::chrono::milliseconds(0)
                    ? co_await conn.socket().sendfile(fd.get(), offset, toSend).timeout(response_write_timeout)
                    : co_await conn.socket().sendfile(fd.get(), offset, toSend);

                if (!result) {
                    HTTP_LOG_ERROR("[sendfile] [fail]",
                                   "error={}",
                                   result.error().message());
                    break;
                }

                const size_t sent = result.value();
                if (sent == 0 || sent > remaining) {
                    HTTP_LOG_WARN("[sendfile] [zero]", "file={}", filePath);
                    break;
                }

                offset += static_cast<off_t>(sent);
                remaining -= sent;
            }
            if (remaining > 0) {
                co_await close_downstream_on_failure(conn, "static-sendfile-incomplete");
            }

            // fd 会在作用域结束时自动关闭
            break;
        }

        case FileTransferMode::AUTO:
            // AUTO 模式应该在 decide_transfer_mode 中已经被转换为具体模式
            HTTP_LOG_ERROR("[mode] [auto] [invalid]", "file={}", filePath);
            co_await send_static_open_error(EINVAL, "static-auto-mode-invalid");
            break;
    }

    co_return;
}

// ==================== Range 请求处理实现 ====================

Task<void> HttpRouter::send_single_range(HttpConn& conn,
                                       HttpRequest& req,
                                       const std::string& filePath,
                                       size_t fileSize,
                                       const std::string& mimeType,
                                       const std::string& etag,
                                       const std::string& lastModified,
                                       const HttpRange& range,
                                       const StaticFileSetting& config)
{
    auto writer = conn.get_writer();
    const bool is_head = (req.header().method() == HttpMethod::HEAD);
    const FileTransferMode mode = config.decide_transfer_mode(range.length);

    auto send_range_open_error = [&](int err_no, const char* context) -> Task<void> {
        const HttpStatusCode status = (err_no == ENOENT)
            ? HttpStatusCode::NotFound_404
            : HttpStatusCode::InternalServerError_500;
        const std::string_view text = (err_no == ENOENT)
            ? std::string_view("404 Not Found")
            : std::string_view("500 Internal Server Error");
        auto error_response = Http1_1ResponseBuilder()
            .status(status)
            .body(std::string(text))
            .build_move();
        auto send_result = co_await writer.send(error_response.to_string());
        if (!send_result) {
            HTTP_LOG_ERROR("[send] [range-open-error-fail]",
                           "context={} error={}",
                           context,
                           send_result.error().message());
            co_await close_downstream_on_failure(conn, context);
        }
    };

    constexpr uint64_t kMaxOffT = static_cast<uint64_t>(std::numeric_limits<off_t>::max());
    constexpr uint64_t kMaxSizeT = static_cast<uint64_t>(std::numeric_limits<size_t>::max());
    if (range.start > kMaxOffT || range.length > kMaxOffT ||
        range.length > kMaxOffT - range.start ||
        range.start > kMaxSizeT || range.length > kMaxSizeT ||
        range.length > kMaxSizeT - range.start) {
        HTTP_LOG_ERROR("[range] [offset-overflow]",
                       "file={} start={} length={}",
                       filePath,
                       range.start,
                       range.length);
        co_await send_range_open_error(EOVERFLOW, "range-offset-overflow");
        co_return;
    }

    std::optional<FileDescriptor> sendfile_fd;
    std::optional<StaticFileSession> read_session;
    if (!is_head) {
        if (mode == FileTransferMode::SENDFILE) {
            auto opened = co_await StaticFileReader::open_for_sendfile(filePath);
            if (!opened.has_value()) {
                HTTP_LOG_ERROR("[file] [open-await-fail] [range]",
                               "path={} error={}",
                               filePath,
                               opened.error().message());
                co_await send_range_open_error(EIO, "range-sendfile-open-await-fail");
                co_return;
            }
            StaticFileDescriptorResult descriptor_result = std::move(opened.value());
            if (!descriptor_result.has_value()) {
                HTTP_LOG_ERROR("[file] [open-fail] [range]",
                               "path={} code={} errno={}",
                               filePath,
                               static_file_read_error_name(descriptor_result.error().code),
                               descriptor_result.error().error_number);
                co_await send_range_open_error(descriptor_result.error().error_number, "range-sendfile-open-fail");
                co_return;
            }
            sendfile_fd.emplace(std::move(descriptor_result.value()));
        } else {
            auto opened = co_await StaticFileReader::open(filePath);
            if (!opened.has_value()) {
                HTTP_LOG_ERROR("[file] [open-await-fail] [range]",
                               "path={} error={}",
                               filePath,
                               opened.error().message());
                co_await send_range_open_error(EIO, "range-read-open-await-fail");
                co_return;
            }
            StaticFileSessionResult session_result = std::move(opened.value());
            if (!session_result.has_value()) {
                const auto& open_error = session_result.error();
                HTTP_LOG_ERROR("[file] [open-fail] [range]",
                               "path={} code={} errno={}",
                               filePath,
                               static_file_read_error_name(open_error.code),
                               open_error.error_number);
                co_await send_range_open_error(open_error.error_number, "range-read-open-fail");
                co_return;
            }
            read_session.emplace(std::move(session_result.value()));
        }
    }

    // 构建 206 Partial Content 响应
    Http1_1ResponseBuilder responseBuilder;
    responseBuilder
        .status(HttpStatusCode::PartialContent_206)
        .header("Content-Type", mimeType)
        .header("Content-Range", HttpRangeParser::make_content_range(range, fileSize))
        .header("Content-Length", std::to_string(range.length))
        .header("Last-Modified", lastModified)
        .header("Accept-Ranges", "bytes");
    if (!etag.empty()) {
        responseBuilder.header("ETag", etag);
    }
    auto response = responseBuilder.build_move();

    // 发送响应头
    HttpResponseHeader header = response.header().clone();
    auto headerResult = co_await writer.send_header(std::move(header));
    if (!headerResult) {
        HTTP_LOG_ERROR("[send] [header-fail]",
                       "error={}",
                       headerResult.error().message());
        co_await close_downstream_on_failure(conn, "range-single-header-fail");
        co_return;
    }

    if (is_head) {
        co_return;
    }

    if (mode == FileTransferMode::SENDFILE) {
        // 使用 sendfile 零拷贝发送范围内容
        off_t offset = static_cast<off_t>(range.start);
        size_t remaining = static_cast<size_t>(range.length);
        const size_t sendfileChunkSize = std::max<size_t>(1, config.get_send_file_chunk_size());
        const auto response_write_timeout = response_write_timeout_from_conn(conn);

        while (remaining > 0) {
            const size_t toSend = std::min(remaining, sendfileChunkSize);
            auto result = response_write_timeout > std::chrono::milliseconds(0)
                ? co_await conn.socket().sendfile(sendfile_fd->get(), offset, toSend).timeout(response_write_timeout)
                : co_await conn.socket().sendfile(sendfile_fd->get(), offset, toSend);

            if (!result) {
                HTTP_LOG_ERROR("[sendfile] [fail]",
                               "error={}",
                               result.error().message());
                break;
            }

            const size_t sent = result.value();
            if (sent == 0 || sent > remaining) {
                HTTP_LOG_WARN("[sendfile] [zero]", "file={}", filePath);
                break;
            }

            offset += static_cast<off_t>(sent);
            remaining -= sent;
        }
        if (remaining > 0) {
            co_await close_downstream_on_failure(conn, "range-sendfile-incomplete");
        }
    } else {
        // 使用统一 reader 读取范围内容，避免在 IO scheduler 上执行同步文件操作。
        const size_t chunkSize = std::max<size_t>(1, config.get_chunk_size());
        size_t offset = static_cast<size_t>(range.start);
        size_t remaining = static_cast<size_t>(range.length);

        while (remaining > 0) {
            const size_t toRead = std::min(remaining, chunkSize);
            auto read_result = co_await read_session->read_at(offset, toRead);
            if (!read_result.has_value()) {
                HTTP_LOG_ERROR("[file] [read-await-fail] [range]",
                               "path={} error={}",
                               filePath,
                               read_result.error().message());
                break;
            }
            StaticFileReadResult chunk_result = std::move(read_result.value());
            if (!chunk_result.has_value()) {
                const auto& read_error = chunk_result.error();
                HTTP_LOG_ERROR("[file] [read-fail] [range]",
                               "path={} code={} errno={} expected={} actual={}",
                               filePath,
                               static_file_read_error_name(read_error.code),
                               read_error.error_number,
                               read_error.expected_bytes,
                               read_error.actual_bytes);
                break;
            }

            std::string chunk = std::move(chunk_result.value());
            if (chunk.size() != toRead) {
                HTTP_LOG_ERROR("[file] [short-read] [range]",
                               "path={} expected={} actual={}",
                               filePath,
                               toRead,
                               chunk.size());
                break;
            }
            auto result = co_await writer.send(std::move(chunk));
            if (!result) {
                HTTP_LOG_ERROR("[send] [chunk-fail]",
                               "error={}",
                               result.error().message());
                break;
            }

            offset += toRead;
            remaining -= toRead;
        }
        if (remaining > 0) {
            co_await close_downstream_on_failure(conn, "range-read-incomplete");
        }
    }

    co_return;
}

Task<void> HttpRouter::send_multiple_ranges(HttpConn& conn,
                                          HttpRequest& req,
                                          const std::string& filePath,
                                          size_t fileSize,
                                          const std::string& mimeType,
                                          const std::string& etag,
                                          const std::string& lastModified,
                                          const RangeParseResult& rangeResult,
                                          const StaticFileSetting& config)
{
    auto writer = conn.get_writer();
    const bool is_head = (req.header().method() == HttpMethod::HEAD);
    constexpr uint64_t kMaxOffT = static_cast<uint64_t>(std::numeric_limits<off_t>::max());
    constexpr uint64_t kMaxSizeT = static_cast<uint64_t>(std::numeric_limits<size_t>::max());
    for (const auto& range : rangeResult.ranges) {
        if (range.start > kMaxOffT || range.length > kMaxOffT ||
            range.length > kMaxOffT - range.start ||
            range.start > kMaxSizeT || range.length > kMaxSizeT ||
            range.length > kMaxSizeT - range.start) {
            HTTP_LOG_ERROR("[range-multi] [offset-overflow]",
                           "file={} start={} length={}",
                           filePath,
                           range.start,
                           range.length);
            auto error_response = Http1_1ResponseBuilder()
                .status(HttpStatusCode::InternalServerError_500)
                .body("500 Internal Server Error")
                .build_move();
            if (!co_await writer.send(error_response.to_string())) {
                co_await close_downstream_on_failure(conn, "range-multi-offset-overflow-send");
            }
            co_return;
        }
    }

    std::optional<StaticFileSession> session;
    if (!is_head) {
        auto opened = co_await StaticFileReader::open(filePath);
        if (!opened.has_value()) {
            HTTP_LOG_ERROR("[file] [open-await-fail] [range-multi]",
                           "path={} error={}",
                           filePath,
                           opened.error().message());
            auto error_response = Http1_1ResponseBuilder()
                .status(HttpStatusCode::InternalServerError_500)
                .body("500 Internal Server Error")
                .build_move();
            if (!co_await writer.send(error_response.to_string())) {
                co_await close_downstream_on_failure(conn, "range-multi-open-await-error-send");
            }
            co_return;
        }
        StaticFileSessionResult session_result = std::move(opened.value());
        if (!session_result.has_value()) {
            const auto& open_error = session_result.error();
            HTTP_LOG_ERROR("[file] [open-fail] [range-multi]",
                           "path={} code={} errno={}",
                           filePath,
                           static_file_read_error_name(open_error.code),
                           open_error.error_number);
            const HttpStatusCode status = (open_error.error_number == ENOENT)
                ? HttpStatusCode::NotFound_404
                : HttpStatusCode::InternalServerError_500;
            const std::string_view text = (open_error.error_number == ENOENT)
                ? std::string_view("404 Not Found")
                : std::string_view("500 Internal Server Error");
            auto error_response = Http1_1ResponseBuilder()
                .status(status)
                .body(std::string(text))
                .build_move();
            if (!co_await writer.send(error_response.to_string())) {
                co_await close_downstream_on_failure(conn, "range-multi-open-error-send");
            }
            co_return;
        }
        session.emplace(std::move(session_result.value()));
    }

    // 构建 206 Partial Content 响应（multipart/byteranges）
    std::string boundary = rangeResult.boundary;
    Http1_1ResponseBuilder responseBuilder;
    responseBuilder
        .status(HttpStatusCode::PartialContent_206)
        .header("Content-Type", "multipart/byteranges; boundary=" + boundary)
        .header("Last-Modified", lastModified)
        .header("Accept-Ranges", "bytes");
    if (!etag.empty()) {
        responseBuilder.header("ETag", etag);
    }
    auto response = responseBuilder.build_move();

    const auto boundary_line = "--" + boundary + "\r\n";
    const auto content_type_line = "Content-Type: " + mimeType + "\r\n";
    constexpr std::string_view range_prefix = "Content-Range: ";
    auto closing_boundary = "--" + boundary + "--\r\n";
    size_t totalLength = closing_boundary.size();
    for (const auto& range : rangeResult.ranges) {
        const auto content_range = HttpRangeParser::make_content_range(range, fileSize);
        // CRLF after Content-Range, the empty line and the part body.
        totalLength += boundary_line.size() + content_type_line.size() +
                       range_prefix.size() + content_range.size() + 6 + range.length;
    }

    (void)response.header().header_pairs().set_header_pair("Content-Length", std::to_string(totalLength));

    // 发送响应头
    HttpResponseHeader header = response.header().clone();
    auto headerResult = co_await writer.send_header(std::move(header));
    if (!headerResult) {
        HTTP_LOG_ERROR("[send] [header-fail]",
                       "error={}",
                       headerResult.error().message());
        co_await close_downstream_on_failure(conn, "range-multi-header-fail");
        co_return;
    }

    if (is_head) {
        co_return;
    }

    // 发送每个范围（响应头已发出，后续任何失败必须立即关闭连接，防止 Content-Length 帧长不匹配）
    for (const auto& range : rangeResult.ranges) {
        // 发送边界
        auto boundaryResult = co_await writer.send(std::string(boundary_line));
        if (!boundaryResult) {
            HTTP_LOG_ERROR("[send] [boundary-fail]",
                           "error={}",
                           boundaryResult.error().message());
            co_await close_downstream_on_failure(conn, "range-multi-boundary-fail");
            co_return;
        }

        // 发送 Content-Type 头
        auto ctResult = co_await writer.send(std::string(content_type_line));
        if (!ctResult) {
            HTTP_LOG_ERROR("[send] [ctype-fail]",
                           "error={}",
                           ctResult.error().message());
            co_await close_downstream_on_failure(conn, "range-multi-ctype-fail");
            co_return;
        }

        // 发送 Content-Range 头
        std::string contentRangeHeader = std::string(range_prefix) +
            HttpRangeParser::make_content_range(range, fileSize) + "\r\n";
        auto crResult = co_await writer.send(std::move(contentRangeHeader));
        if (!crResult) {
            HTTP_LOG_ERROR("[send] [crange-fail]",
                           "error={}",
                           crResult.error().message());
            co_await close_downstream_on_failure(conn, "range-multi-crange-fail");
            co_return;
        }

        // 发送空行
        std::string emptyLine = "\r\n";
        auto emptyLineResult = co_await writer.send(std::move(emptyLine));
        if (!emptyLineResult) {
            HTTP_LOG_ERROR("[send] [emptyline-fail]",
                           "error={}",
                           emptyLineResult.error().message());
            co_await close_downstream_on_failure(conn, "range-multi-emptyline-fail");
            co_return;
        }

        // 读取并发送范围内容
        const size_t chunkSize = std::max<size_t>(1, config.get_chunk_size());
        size_t offset = static_cast<size_t>(range.start);
        size_t remaining = static_cast<size_t>(range.length);

        while (remaining > 0) {
            const size_t toRead = std::min(remaining, chunkSize);
            auto read_result = co_await session->read_at(offset, toRead);
            if (!read_result.has_value()) {
                HTTP_LOG_ERROR("[file] [read-await-fail] [range-multi]",
                               "path={} error={}",
                               filePath,
                               read_result.error().message());
                co_await close_downstream_on_failure(conn, "range-multi-read-await-fail");
                co_return;
            }
            StaticFileReadResult chunk_result = std::move(read_result.value());
            if (!chunk_result.has_value()) {
                const auto& read_error = chunk_result.error();
                HTTP_LOG_ERROR("[file] [read-fail] [range-multi]",
                               "path={} code={} errno={} expected={} actual={}",
                               filePath,
                               static_file_read_error_name(read_error.code),
                               read_error.error_number,
                               read_error.expected_bytes,
                               read_error.actual_bytes);
                co_await close_downstream_on_failure(conn, "range-multi-read-fail");
                co_return;
            }

            std::string chunk = std::move(chunk_result.value());
            if (chunk.size() != toRead) {
                HTTP_LOG_ERROR("[file] [short-read] [range-multi]",
                               "path={} expected={} actual={}",
                               filePath,
                               toRead,
                               chunk.size());
                co_await close_downstream_on_failure(conn, "range-multi-short-read");
                co_return;
            }
            auto result = co_await writer.send(std::move(chunk));
            if (!result) {
                HTTP_LOG_ERROR("[send] [chunk-fail]",
                               "error={}",
                               result.error().message());
                co_await close_downstream_on_failure(conn, "range-multi-chunk-send-fail");
                co_return;
            }

            offset += toRead;
            remaining -= toRead;
        }

        // 发送换行
        std::string newline = "\r\n";
        auto newlineResult = co_await writer.send(std::move(newline));
        if (!newlineResult) {
            HTTP_LOG_ERROR("[send] [newline-fail]",
                           "error={}",
                           newlineResult.error().message());
            co_await close_downstream_on_failure(conn, "range-multi-newline-fail");
            co_return;
        }
    }

    // 发送最后的边界
    auto finalResult = co_await writer.send(std::move(closing_boundary));
    if (!finalResult) {
        HTTP_LOG_ERROR("[send] [final-boundary-fail]",
                       "error={}",
                       finalResult.error().message());
        co_await close_downstream_on_failure(conn, "range-multi-final-boundary-fail");
    }

    co_return;
}

} // namespace galay::http
