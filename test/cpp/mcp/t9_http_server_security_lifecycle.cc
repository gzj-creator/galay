/**
 * @file t9_http_server_security_lifecycle.cc
 * @brief 覆盖 v2 HTTP MCP 传输限制、Origin/Auth、keep-alive 关闭、16分片无协程Tracker/SessionStore与 stop 生命周期。
 */

#include <galay/cpp/galay-mcp/v2/server/http_server.h>
#include <galay/cpp/galay-mcp/common/mcp_policy.h>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <arpa/inet.h>
#include <charconv>
#include <chrono>
#include <cstring>
#include <future>
#include <iostream>
#include <netinet/in.h>
#include <optional>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

bool require(bool condition, std::string_view message)
{
    if (!condition) {
        std::cerr << message << '\n';
        return false;
    }
    return true;
}

uint16_t pick_free_port()
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    if (::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) != 1 ||
        ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return 0;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        ::close(fd);
        return 0;
    }
    const auto port = static_cast<uint16_t>(ntohs(addr.sin_port));
    ::close(fd);
    return port;
}

int connect_with_retry(uint16_t port)
{
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) != 1) return -1;

    for (int attempt = 0; attempt < 100; ++attempt) {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return -1;
        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
            timeval timeout{};
            timeout.tv_sec = 2;
            (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
            (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
            return fd;
        }
        ::close(fd);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return -1;
}

bool wait_until_listening(uint16_t port)
{
    const int fd = connect_with_retry(port);
    if (fd >= 0) {
        ::close(fd);
        return true;
    }
    return false;
}

bool send_all(int fd, std::string_view data)
{
    std::size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, 0);
        if (n <= 0) return false;
        sent += static_cast<std::size_t>(n);
    }
    return true;
}

std::optional<std::size_t> content_length(std::string_view header)
{
    constexpr std::string_view kName = "Content-Length: ";
    const auto pos = header.find(kName);
    if (pos == std::string_view::npos) return std::nullopt;
    const auto begin = pos + kName.size();
    const auto end = header.find("\r\n", begin);
    const std::string_view digits = header.substr(begin, end - begin);
    std::size_t val = 0;
    const auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), val);
    if (ec != std::errc{} || ptr != digits.data() + digits.size()) return std::nullopt;
    return val;
}

std::string read_http_response(int fd)
{
    std::string response;
    char buffer[4096];
    std::optional<std::size_t> expected_size;
    while (true) {
        const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
        if (n <= 0) break;
        response.append(buffer, static_cast<std::size_t>(n));
        const auto header_end = response.find("\r\n\r\n");
        if (header_end != std::string::npos && !expected_size.has_value()) {
            const auto cl = content_length(std::string_view(response).substr(0, header_end + 2));
            if (!cl) break;
            expected_size = header_end + 4 + *cl;
        }
        if (expected_size.has_value() && response.size() >= *expected_size) {
            return response;
        }
    }
    return response;
}

std::string extract_header(std::string_view response, std::string_view header_name)
{
    const auto header_end = response.find("\r\n\r\n");
    const auto header_block = header_end == std::string_view::npos ? response : response.substr(0, header_end);
    const std::string needle = std::string(header_name) + ": ";
    const auto pos = header_block.find(needle);
    if (pos == std::string_view::npos) return {};
    const auto val_start = pos + needle.size();
    const auto line_end = header_block.find("\r\n", val_start);
    return std::string(header_block.substr(val_start, line_end - val_start));
}

std::string make_v2_discover_body(int id = 1)
{
    galay::mcp::v2::RequestMeta meta;
    auto params = galay::mcp::v2::make_request_params(meta);
    if (!params) return {};
    galay::mcp::v2::JsonRpcRequest req;
    req.id = id;
    req.method = galay::mcp::v2::Methods::SERVER_DISCOVER;
    req.params = std::move(*params);
    auto encoded = req.encode();
    return encoded ? std::move(*encoded) : std::string{};
}

std::string make_v2_http_post(std::string_view body,
                              std::string_view connection = "keep-alive",
                              std::string_view method = "server/discover",
                              std::string_view extra_headers = {})
{
    std::string req = "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                      "Content-Type: application/json\r\n"
                      "Accept: application/json, text/event-stream\r\n"
                      "MCP-Protocol-Version: 2026-07-28\r\n";
    if (!method.empty()) {
        req += "Mcp-Method: ";
        req.append(method.data(), method.size());
        req += "\r\n";
    }
    req += "Connection: ";
    req.append(connection.data(), connection.size());
    req += "\r\n";
    req.append(extra_headers.data(), extra_headers.size());
    req += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
    req.append(body.data(), body.size());
    return req;
}

} // namespace

int main()
{
    // 1. 401 Unauthorized responses must count against max_keep_alive_requests AND close the socket on limit
    {
        const uint16_t auth_port = pick_free_port();
        if (!require(auth_port != 0, "pick_free_port failed")) return 1;
        galay::mcp::v2::McpHttpServer server("127.0.0.1", auth_port, 1, 1);
        galay::mcp::McpProductionPolicy policy;
        policy.http_auth.mode = galay::mcp::McpHttpAuthPolicy::Mode::BearerToken;
        policy.http_auth.bearer_token = "v2-keepalive-secret";
        policy.transport.max_keep_alive_requests = 2;
        server.set_production_policy(policy);

        std::thread srv_thread([&server] { server.start(); });
        auto stop_srv = [&] { server.stop(); srv_thread.join(); };

        if (!require(wait_until_listening(auth_port), "v2 auth keep-alive server did not start")) {
            stop_srv();
            return 1;
        }

        const int ka_fd = connect_with_retry(auth_port);
        if (!require(ka_fd >= 0, "v2 auth keep-alive connect failed")) {
            stop_srv();
            return 1;
        }
        const auto discover_body = make_v2_discover_body(1);
        (void)send_all(ka_fd, make_v2_http_post(discover_body, "keep-alive"));
        const auto r1 = read_http_response(ka_fd);
        (void)send_all(ka_fd, make_v2_http_post(discover_body, "keep-alive"));
        const auto r2 = read_http_response(ka_fd);
        char eof_buf[16];
        const ssize_t eof_read = ::recv(ka_fd, eof_buf, sizeof(eof_buf), 0);
        ::close(ka_fd);
        stop_srv();

        if (!require(r1.find("HTTP/1.1 401 Unauthorized\r\n") != std::string::npos &&
                         extract_header(r1, "Connection") == "keep-alive" &&
                         r2.find("HTTP/1.1 401 Unauthorized\r\n") != std::string::npos &&
                         extract_header(r2, "Connection") == "close" &&
                         eof_read == 0,
                     "401 Unauthorized responses must enforce max_keep_alive_requests and close the socket")) {
            return 1;
        }
    }

    // 2. [::1] / case-insensitive Origin acceptance + HTTP 202 Accepted notifications + pipelined >64KiB POST
    {
        const uint16_t port = pick_free_port();
        if (!require(port != 0, "pick_free_port failed")) return 1;
        galay::mcp::v2::McpHttpServer server("127.0.0.1", port, 1, 1);
        std::thread srv_thread([&server] { server.start(); });
        auto stop_srv = [&] { server.stop(); srv_thread.join(); };

        if (!require(wait_until_listening(port), "v2 security server did not start")) {
            stop_srv();
            return 1;
        }

        const auto discover_body = make_v2_discover_body(10);
        const int fd = connect_with_retry(port);
        if (!require(fd >= 0, "connect failed")) {
            stop_srv();
            return 1;
        }

        // Case-insensitive IPv6 local Origin
        (void)send_all(fd, make_v2_http_post(discover_body, "keep-alive", "server/discover", "Origin: HTTP://[::1]:8080\r\n"));
        const auto ipv6_origin_resp = read_http_response(fd);

        // JSON-RPC 2.0 notification -> 202 Accepted with Content-Length: 0
        const std::string notif_body = R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":99}})";
        (void)send_all(fd, make_v2_http_post(notif_body, "keep-alive", "notifications/cancelled"));
        const auto notif_resp = read_http_response(fd);

        // Padded >64KiB POST followed by close
        const std::string padded_discover = discover_body + std::string(68 * 1024, ' ');
        (void)send_all(fd, make_v2_http_post(padded_discover, "close", "server/discover", "Origin: Https://LocalHost:8443\r\n"));
        const auto padded_resp = read_http_response(fd);
        ::close(fd);
        stop_srv();

        if (!require(ipv6_origin_resp.find("HTTP/1.1 200 OK\r\n") != std::string::npos,
                     "valid http://[::1]:8080 Origin was rejected")) {
            return 1;
        }
        if (!require(notif_resp.find("HTTP/1.1 202 Accepted\r\n") != std::string::npos &&
                         extract_header(notif_resp, "Content-Length") == "0",
                     "HTTP JSON-RPC notification did not return 202 Accepted with empty body")) {
            return 1;
        }
        if (!require(padded_resp.find("HTTP/1.1 200 OK\r\n") != std::string::npos &&
                         extract_header(padded_resp, "Connection") == "close",
                     "padded >64KiB request or case-insensitive https://localhost Origin failed")) {
            return 1;
        }
    }

    // 3. 16-shard HttpSessionStore & HttpConnectionTracker: synchronous 0-frame-alloc + O(1) expiry
    {
        galay::mcp::detail::HttpSessionStore store;
        galay::mcp::McpSessionPolicy policy;
        policy.max_sessions = 2;
        policy.idle_timeout = std::chrono::milliseconds(100);
        policy.max_age = std::chrono::milliseconds(220);

        galay::kernel::detail::set_frame_allocation_failure_for_testing(true);
        const auto s1 = store.create(policy);
        const auto s2 = store.create(policy);
        const auto s3_overflow = store.create(policy);
        const bool touch_ok = s1.has_value() && store.touch(*s1, policy);
        const bool remove_ok = s2.has_value() && store.remove(*s2, policy);
        const bool remove_twice = s2.has_value() && store.remove(*s2, policy);
        galay::kernel::detail::set_frame_allocation_failure_for_testing(false);

        if (!require(s1.has_value() && s2.has_value() &&
                         !s3_overflow.has_value() &&
                         s3_overflow.error().code() == galay::mcp::McpErrorCode::kOverload &&
                         touch_ok && remove_ok && !remove_twice,
                     "sharded HttpSessionStore failed basic max_sessions / touch / remove checks under 0-frame-alloc")) {
            return 1;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(130));
        if (!require(!store.touch(*s1, policy), "idle session did not expire")) {
            return 1;
        }

        // Unconnected socket in HttpConnectionTracker
        const int unconnected_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (!require(unconnected_fd >= 0, "socket failed")) return 1;
        galay::http::HttpConn unconnected_conn{
            galay::async::AsyncTcpSocket(::GHandle{.fd = unconnected_fd})};
        galay::mcp::detail::HttpConnectionTracker tracker;

        galay::kernel::detail::set_frame_allocation_failure_for_testing(true);
        const auto l1 = tracker.begin_request(unconnected_conn);
        tracker.finish_request(l1, true, true);
        const auto l2 = tracker.begin_request(unconnected_conn);
        galay::kernel::detail::set_frame_allocation_failure_for_testing(false);

        ::close(unconnected_fd);
        if (!require(!l1.peer.is_valid() && !l1.initialized &&
                         !l2.initialized && l2.keep_alive_requests == 1,
                     "HttpConnectionTracker leaked invalid peer state")) {
            return 1;
        }
    }

    // 4. McpHttpServer::start() returns promptly when bind fails
    {
        galay::mcp::v2::McpHttpServer bad_bind_server("invalid.host.999.999.999.999", 54321, 1, 0);
        auto start_done = std::async(std::launch::async, [&bad_bind_server] {
            bad_bind_server.start();
        });
        const bool returned_promptly =
            start_done.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
        if (!returned_promptly) {
            bad_bind_server.stop();
        }
        start_done.get();
        if (!require(returned_promptly && !bad_bind_server.is_running(),
                     "v2 McpHttpServer::start() must stop and return immediately when HttpServer fails to start")) {
            return 1;
        }
    }

    std::cout << "T9-HttpServerSecurityLifecycle PASS\n";
    return 0;
}
