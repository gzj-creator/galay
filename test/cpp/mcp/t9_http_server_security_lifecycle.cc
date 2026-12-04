/**
 * @file t9_http_server_security_lifecycle.cc
 * @brief 覆盖 HTTP MCP per-connection 初始化、传输限制和 stop 生命周期。
 */

#include <galay/cpp/galay-mcp/v1/server/http_server.h>
#include <galay/cpp/galay-mcp/common/mcp_policy.h>
#include <galay/cpp/galay-kernel/async/async_waiter.h>

#include <arpa/inet.h>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <future>
#include <iostream>
#include <netinet/in.h>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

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
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        throw std::runtime_error("socket failed");
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    if (::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) != 1) {
        ::close(fd);
        throw std::runtime_error("inet_pton failed");
    }
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        throw std::runtime_error("bind failed");
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        ::close(fd);
        throw std::runtime_error("getsockname failed");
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
    if (::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) != 1) {
        return -1;
    }

    for (int attempt = 0; attempt < 100; ++attempt) {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            return -1;
        }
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

bool can_connect(uint16_t port)
{
    const int fd = connect_with_retry(port);
    if (fd >= 0) {
        ::close(fd);
        return true;
    }
    return false;
}

void send_all(int fd, const std::string& data)
{
    std::size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, 0);
        if (n <= 0) {
            throw std::runtime_error(std::string("send failed: ") + std::strerror(errno));
        }
        sent += static_cast<std::size_t>(n);
    }
}

std::optional<std::size_t> content_length(std::string_view header)
{
    constexpr std::string_view kName = "Content-Length: ";
    const auto pos = header.find(kName);
    if (pos == std::string_view::npos) {
        return std::nullopt;
    }
    const auto begin = pos + kName.size();
    const auto end = header.find("\r\n", begin);
    return static_cast<std::size_t>(std::stoull(std::string(header.substr(begin, end - begin))));
}

std::string read_http_response(int fd)
{
    std::string response;
    char buffer[4096];
    std::optional<std::size_t> expectedSize;
    while (true) {
        const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
        if (n <= 0) {
            throw std::runtime_error(std::string("recv failed: ") + std::strerror(errno));
        }
        response.append(buffer, static_cast<std::size_t>(n));
        const auto headerEnd = response.find("\r\n\r\n");
        if (headerEnd != std::string::npos && !expectedSize.has_value()) {
            expectedSize = headerEnd + 4 + content_length(std::string_view(response).substr(0, headerEnd + 2)).value();
        }
        if (expectedSize.has_value() && response.size() >= *expectedSize) {
            return response;
        }
    }
}

std::string make_request(std::string_view method,
                         std::string_view body,
                         std::string_view connection = "keep-alive",
                         std::string_view sessionId = {})
{
    std::string request;
    request.reserve(body.size() + sessionId.size() + 200);
    request.append(method.data(), method.size());
    request += " /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nConnection: ";
    request += connection;
    if (!sessionId.empty()) {
        request += "\r\nMcp-Session-Id: ";
        request.append(sessionId.data(), sessionId.size());
    }
    request += "\r\nContent-Length: ";
    request += std::to_string(body.size());
    request += "\r\n\r\n";
    request.append(body.data(), body.size());
    return request;
}

std::string make_post(std::string_view body, std::string_view connection = "keep-alive")
{
    return make_request("POST", body, connection);
}

std::string extract_header(std::string_view response, std::string_view headerName)
{
    const auto headerEnd = response.find("\r\n\r\n");
    const auto headerBlock = headerEnd == std::string_view::npos
        ? response
        : response.substr(0, headerEnd);
    const std::string needle = std::string(headerName) + ": ";
    const auto pos = headerBlock.find(needle);
    if (pos == std::string_view::npos) {
        return {};
    }
    const auto valueStart = pos + needle.size();
    const auto lineEnd = headerBlock.find("\r\n", valueStart);
    return std::string(headerBlock.substr(valueStart, lineEnd - valueStart));
}

std::string send_raw_once(uint16_t port, const std::string& request)
{
    const int fd = connect_with_retry(port);
    if (fd < 0) {
        throw std::runtime_error("connect failed");
    }
    send_all(fd, request);
    const auto response = read_http_response(fd);
    ::close(fd);
    return response;
}

std::string body_of(std::string_view response)
{
    const auto pos = response.find("\r\n\r\n");
    if (pos == std::string_view::npos) {
        return {};
    }
    return std::string(response.substr(pos + 4));
}

std::string initialize_body(int id)
{
    return std::string(R"({"jsonrpc":"2.0","id":)") + std::to_string(id) +
           R"(,"method":"initialize","params":{"protocolVersion":"2024-11-05","capabilities":{},"clientInfo":{"name":"test","version":"1"}}})";
}

std::string post_once(uint16_t port, std::string_view body)
{
    const int fd = connect_with_retry(port);
    if (fd < 0) {
        throw std::runtime_error("connect failed");
    }
    send_all(fd, make_post(body, "close"));
    const auto response = read_http_response(fd);
    ::close(fd);
    return body_of(response);
}

bool wait_until_listening(uint16_t port)
{
    for (int i = 0; i < 100; ++i) {
        if (can_connect(port)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

} // namespace

int main()
{
    const uint16_t port = pick_free_port();
    galay::mcp::McpHttpServer server("127.0.0.1", port, 1, 1);
    galay::mcp::McpProductionPolicy policy;
    policy.transport.max_http_body_bytes = 512;
    policy.transport.max_response_bytes = 512;
    policy.transport.max_keep_alive_requests = 2;
    server.set_production_policy(policy);

    server.add_tool("large", "large result", "{}", [](const json::Json&,
                                                      std::expected<std::string, galay::mcp::McpError>& result)
        -> galay::kernel::Task<void> {
        result = std::string(1024, 'x');
        co_return;
    });

    std::thread serverThread([&server] {
        server.start();
    });

    if (!require(wait_until_listening(port), "HTTP MCP server did not start listening")) {
        server.stop();
        serverThread.join();
        return 1;
    }

    const auto initResponse = post_once(port, initialize_body(1));
    if (!require(initResponse.find("\"result\"") != std::string::npos,
                 "initialize request did not succeed")) {
        server.stop();
        serverThread.join();
        return 1;
    }

    const auto secondConnectionList =
        post_once(port, R"({"jsonrpc":"2.0","id":2,"method":"tools/list","params":{}})");
    if (!require(secondConnectionList.find("Not initialized") != std::string::npos,
                 "tools/list on a different HTTP connection reused global initialization")) {
        server.stop();
        serverThread.join();
        return 1;
    }

    const auto oversizedBody = post_once(port, std::string(513, 'x'));
    if (!require(oversizedBody.find("Payload too large") != std::string::npos,
                 "oversized HTTP body was not rejected at MCP boundary")) {
        server.stop();
        serverThread.join();
        return 1;
    }

    const int largeFd = connect_with_retry(port);
    if (!require(largeFd >= 0, "large-response connect failed")) {
        server.stop();
        serverThread.join();
        return 1;
    }
    send_all(largeFd, make_post(initialize_body(5)));
    (void)read_http_response(largeFd);
    send_all(largeFd, make_post(R"({"jsonrpc":"2.0","id":6,"method":"tools/call","params":{"name":"large","arguments":{}}})"));
    const auto largeResponseBody = body_of(read_http_response(largeFd));
    ::close(largeFd);
    if (!require(largeResponseBody.find("Payload too large") != std::string::npos,
                 "oversized MCP response was not rejected before HTTP send")) {
        server.stop();
        serverThread.join();
        return 1;
    }

    const int fd = connect_with_retry(port);
    if (!require(fd >= 0, "keep-alive connect failed")) {
        server.stop();
        serverThread.join();
        return 1;
    }
    send_all(fd, make_post(initialize_body(3)));
    (void)read_http_response(fd);
    send_all(fd, make_post(R"({"jsonrpc":"2.0","id":4,"method":"tools/list","params":{}})"));
    (void)read_http_response(fd);
    send_all(fd, make_post(R"({"jsonrpc":"2.0","id":7,"method":"tools/list","params":{}})"));
    const auto keepAliveBody = body_of(read_http_response(fd));
    ::close(fd);
    if (!require(keepAliveBody.find("Keep-alive request limit exceeded") != std::string::npos,
                 "keep-alive request cap was not enforced")) {
        server.stop();
        serverThread.join();
        return 1;
    }

    server.stop();
    serverThread.join();

    if (!require(!can_connect(port), "McpHttpServer::stop left the underlying HTTP server accepting connections")) {
        return 1;
    }

    {
        const uint16_t authPort = pick_free_port();
        galay::mcp::McpHttpServer authServer("127.0.0.1", authPort, 1, 1);
        galay::mcp::McpProductionPolicy authPolicy;
        authPolicy.http_auth.mode = galay::mcp::McpHttpAuthPolicy::Mode::BearerToken;
        authPolicy.http_auth.bearer_token = "v1-secret";
        authServer.set_production_policy(authPolicy);
        std::thread authThread([&authServer] { authServer.start(); });
        if (!require(wait_until_listening(authPort), "v1 auth server did not start")) {
            authServer.stop();
            authThread.join();
            return 1;
        }
        const int authFd = connect_with_retry(authPort);
        send_all(authFd, make_post(initialize_body(99), "close"));
        const auto authResp = read_http_response(authFd);
        ::close(authFd);
        authServer.stop();
        authThread.join();
        if (!require(authResp.find("HTTP/1.1 401 Unauthorized\r\n") != std::string::npos,
                     "v1 HTTP server auth failure must return HTTP 401 Unauthorized")) {
            return 1;
        }
    }

    {
        const uint16_t capPort = pick_free_port();
        galay::mcp::McpHttpServer capServer("127.0.0.1", capPort, 2, 1);
        galay::mcp::McpProductionPolicy capPolicy;
        capPolicy.transport.max_in_flight_requests = 1;
        capServer.set_production_policy(capPolicy);

        std::promise<void> entered;
        auto enteredFuture = entered.get_future();
        galay::kernel::AsyncWaiter<bool> releaseGate;
        capServer.add_tool("hold", "blocks until released", "{}",
            [&entered, &releaseGate](const json::Json&,
                                     std::expected<std::string, galay::mcp::McpError>& result)
                -> galay::kernel::Task<void> {
                entered.set_value();
                auto woken = co_await releaseGate.wait();
                if (!woken) {
                    result = std::unexpected(galay::mcp::McpError::internal_error("wait failed"));
                    co_return;
                }
                result = std::string("released");
                co_return;
            });

        std::thread capThread([&capServer] { capServer.start(); });
        if (!require(wait_until_listening(capPort), "v1 in-flight cap server did not start")) {
            capServer.stop();
            capThread.join();
            return 1;
        }

        const int holdFd = connect_with_retry(capPort);
        if (!require(holdFd >= 0, "v1 in-flight hold connect failed")) {
            capServer.stop();
            capThread.join();
            return 1;
        }
        send_all(holdFd, make_post(initialize_body(101)));
        (void)read_http_response(holdFd);
        send_all(holdFd, make_post(R"({"jsonrpc":"2.0","id":102,"method":"tools/call","params":{"name":"hold","arguments":{}}})"));

        if (!require(enteredFuture.wait_for(std::chrono::seconds(5)) == std::future_status::ready,
                     "v1 hold tool did not enter handler")) {
            (void)releaseGate.notify(true);
            ::close(holdFd);
            capServer.stop();
            capThread.join();
            return 1;
        }

        const int overflowFd = connect_with_retry(capPort);
        if (!require(overflowFd >= 0, "v1 in-flight overflow connect failed")) {
            (void)releaseGate.notify(true);
            ::close(holdFd);
            capServer.stop();
            capThread.join();
            return 1;
        }
        send_all(overflowFd, make_post(initialize_body(103), "close"));
        const auto overflowResp = read_http_response(overflowFd);
        ::close(overflowFd);

        (void)releaseGate.notify(true);
        const auto holdResp = read_http_response(holdFd);
        ::close(holdFd);

        const auto afterReleaseResp = post_once(capPort, initialize_body(104));
        capServer.stop();
        capThread.join();

        if (!require(overflowResp.find("HTTP/1.1 503 Service Unavailable\r\n") != std::string::npos &&
                         overflowResp.find("Too many in-flight requests") != std::string::npos,
                     "v1 HTTP server must reject excess in-flight requests with HTTP 503")) {
            return 1;
        }
        if (!require(holdResp.find("released") != std::string::npos,
                     "v1 held request did not complete after gate release")) {
            return 1;
        }
        if (!require(afterReleaseResp.find("\"result\"") != std::string::npos,
                     "v1 server did not release in-flight lease after completion")) {
            return 1;
        }
    }

    {
        const uint16_t sessionPort = pick_free_port();
        galay::mcp::McpHttpServer sessionServer("127.0.0.1", sessionPort, 1, 1);
        galay::mcp::McpProductionPolicy sessionPolicy;
        sessionPolicy.session.strict_http_sessions = true;
        sessionPolicy.session.idle_timeout = std::chrono::milliseconds(150);
        sessionPolicy.session.max_age = std::chrono::milliseconds(320);
        sessionServer.set_production_policy(sessionPolicy);

        std::thread sessionThread([&sessionServer] { sessionServer.start(); });
        auto stopSessionServer = [&] {
            sessionServer.stop();
            sessionThread.join();
        };

        if (!require(wait_until_listening(sessionPort), "v1 strict-session server did not start")) {
            stopSessionServer();
            return 1;
        }

        const std::string listBody = R"({"jsonrpc":"2.0","id":201,"method":"tools/list","params":{}})";

        // 1. Missing Mcp-Session-Id -> 400 Bad Request
        const auto missingResp = send_raw_once(sessionPort, make_request("POST", listBody, "close"));
        if (!require(missingResp.find("HTTP/1.1 400 Bad Request\r\n") != std::string::npos &&
                         missingResp.find("Missing Mcp-Session-Id header") != std::string::npos,
                     "strict session mode must reject missing Mcp-Session-Id with HTTP 400")) {
            stopSessionServer();
            return 1;
        }

        // 2. Unknown Mcp-Session-Id -> 404 Not Found
        const auto unknownResp =
            send_raw_once(sessionPort, make_request("POST", listBody, "close", "deadbeef0000"));
        if (!require(unknownResp.find("HTTP/1.1 404 Not Found\r\n") != std::string::npos &&
                         unknownResp.find("Session not found or expired") != std::string::npos,
                     "strict session mode must reject unknown Mcp-Session-Id with HTTP 404")) {
            stopSessionServer();
            return 1;
        }

        // 3. initialize issues 32-hex Mcp-Session-Id header
        const auto initRaw =
            send_raw_once(sessionPort, make_request("POST", initialize_body(200), "close"));
        const auto sessionId = extract_header(initRaw, "Mcp-Session-Id");
        if (!require(initRaw.find("HTTP/1.1 200 OK\r\n") != std::string::npos &&
                         sessionId.size() == 32,
                     "strict session initialize must return HTTP 200 with 32-char Mcp-Session-Id")) {
            stopSessionServer();
            return 1;
        }

        // 4. Separate TCP connection with valid Mcp-Session-Id succeeds
        const auto validListResp =
            send_raw_once(sessionPort, make_request("POST", listBody, "close", sessionId));
        if (!require(validListResp.find("HTTP/1.1 200 OK\r\n") != std::string::npos &&
                         validListResp.find("\"tools\"") != std::string::npos,
                     "strict session mode must authorize subsequent connection carrying valid Mcp-Session-Id")) {
            stopSessionServer();
            return 1;
        }

        // 5. Idle timeout expiry -> 404 Not Found
        std::this_thread::sleep_for(std::chrono::milliseconds(190));
        const auto idleExpiredResp =
            send_raw_once(sessionPort, make_request("POST", listBody, "close", sessionId));
        if (!require(idleExpiredResp.find("HTTP/1.1 404 Not Found\r\n") != std::string::npos &&
                         idleExpiredResp.find("Session not found or expired") != std::string::npos,
                     "strict session must expire after idle_timeout")) {
            stopSessionServer();
            return 1;
        }

        // 6. DELETE /mcp terminates session immediately
        const auto initDelRaw =
            send_raw_once(sessionPort, make_request("POST", initialize_body(202), "close"));
        const auto delSessionId = extract_header(initDelRaw, "Mcp-Session-Id");
        if (!require(delSessionId.size() == 32 && delSessionId != sessionId,
                     "second strict session initialize must allocate a distinct Mcp-Session-Id")) {
            stopSessionServer();
            return 1;
        }
        const auto delResp =
            send_raw_once(sessionPort, make_request("DELETE", "", "close", delSessionId));
        if (!require(delResp.find("HTTP/1.1 200 OK\r\n") != std::string::npos,
                     "DELETE /mcp with valid Mcp-Session-Id must return HTTP 200")) {
            stopSessionServer();
            return 1;
        }
        const auto afterDelResp =
            send_raw_once(sessionPort, make_request("POST", listBody, "close", delSessionId));
        if (!require(afterDelResp.find("HTTP/1.1 404 Not Found\r\n") != std::string::npos,
                     "session deleted by DELETE /mcp must subsequently return HTTP 404")) {
            stopSessionServer();
            return 1;
        }
        const auto secondDelResp =
            send_raw_once(sessionPort, make_request("DELETE", "", "close", delSessionId));
        if (!require(secondDelResp.find("HTTP/1.1 404 Not Found\r\n") != std::string::npos,
                     "repeated DELETE /mcp for already-removed session must return HTTP 404")) {
            stopSessionServer();
            return 1;
        }

        // 7. max_age expiry even when actively kept alive below idle_timeout
        const auto initMaxAgeRaw =
            send_raw_once(sessionPort, make_request("POST", initialize_body(203), "close"));
        const auto maxAgeSessionId = extract_header(initMaxAgeRaw, "Mcp-Session-Id");
        if (!require(maxAgeSessionId.size() == 32,
                     "third strict session initialize must return Mcp-Session-Id")) {
            stopSessionServer();
            return 1;
        }
        bool sawActiveOk = false;
        bool sawMaxAgeExpired = false;
        for (int attempt = 0; attempt < 12; ++attempt) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            const auto pingResp =
                send_raw_once(sessionPort, make_request("POST", listBody, "close", maxAgeSessionId));
            if (pingResp.find("HTTP/1.1 200 OK\r\n") != std::string::npos) {
                sawActiveOk = true;
            } else if (pingResp.find("HTTP/1.1 404 Not Found\r\n") != std::string::npos) {
                sawMaxAgeExpired = true;
                break;
            } else {
                stopSessionServer();
                return require(false, "unexpected response status during max_age polling") ? 0 : 1;
            }
        }
        stopSessionServer();

        if (!require(sawActiveOk && sawMaxAgeExpired,
                     "strict session must remain valid before max_age and expire once max_age elapses")) {
            return 1;
        }
    }

    std::cout << "T9-HttpServerSecurityLifecycle PASS\n";
    return 0;
}
