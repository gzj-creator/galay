/**
 * @file t25_v2_r2_regressions.cc
 * @brief Regression suite for MCP v2 R2 items (MCP-R2-01, MCP-R2-02, MCP-R2-03).
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-mcp/common/mcp_policy.h>
#include <galay/cpp/galay-mcp/v2/client/client.h>
#include <galay/cpp/galay-mcp/v2/server/http_server.h>

using namespace galay::mcp;
using namespace std::chrono_literals;

namespace {

void check(bool cond, std::string_view msg)
{
    if (!cond) {
        std::cerr << "[T25] FAIL: " << msg << "\n";
        std::exit(1);
    }
}

std::string to_lower_ascii(std::string_view input)
{
    std::string out;
    out.reserve(input.size());
    for (unsigned char ch : input) {
        out.push_back(static_cast<char>(std::tolower(ch)));
    }
    return out;
}

uint16_t pick_port()
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    (void)::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return 0;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        ::close(fd);
        return 0;
    }
    const uint16_t port = ntohs(addr.sin_port);
    ::close(fd);
    return port;
}

int connect_retry(uint16_t port)
{
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    (void)::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    for (int i = 0; i < 100; ++i) {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0 && ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
            timeval tv{2, 0};
            (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
            return fd;
        }
        if (fd >= 0) ::close(fd);
        std::this_thread::sleep_for(15ms);
    }
    return -1;
}

bool send_all(int fd, std::string_view data)
{
    std::size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t n = ::send(fd, data.data() + offset, data.size() - offset, 0);
        if (n <= 0) return false;
        offset += static_cast<std::size_t>(n);
    }
    return true;
}

void wait_server_running(v2::McpHttpServer& server)
{
    for (int i = 0; i < 200 && !server.is_running(); ++i) {
        std::this_thread::sleep_for(10ms);
    }
    check(server.is_running(), "McpHttpServer failed to start");
}

std::string make_rpc_body(const v2::RequestId& id,
                          std::string_view method,
                          std::string_view fields = "{}",
                          std::string_view protocol_version = v2::MCP_VERSION)
{
    v2::RequestMeta meta;
    meta.protocolVersion = std::string(protocol_version);
    auto params = v2::make_request_params(meta, fields);
    check(params.has_value(), "make_request_params failed");
    v2::JsonRpcRequest req;
    req.id = id;
    req.method = std::string(method);
    req.params = std::move(*params);
    auto encoded = req.encode();
    check(encoded.has_value(), "req.encode failed");
    return std::move(*encoded);
}

std::string build_http_post_request(std::string_view body,
                                    std::string_view extra_headers,
                                    bool keep_alive,
                                    std::string_view protocol_version = v2::MCP_VERSION)
{
    std::string req =
        "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\n"
        "Content-Type: application/json\r\n"
        "Accept: application/json, text/event-stream\r\n"
        "MCP-Protocol-Version: ";
    req.append(protocol_version.data(), protocol_version.size());
    req += "\r\n";
    req += keep_alive ? "Connection: keep-alive\r\n" : "Connection: close\r\n";
    req.append(extra_headers.data(), extra_headers.size());
    req += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
    req.append(body.data(), body.size());
    return req;
}

struct ParsedHttpResponse {
    std::string headers;
    std::string body;
};

ParsedHttpResponse parse_http_response(std::string_view raw)
{
    const std::size_t sep = raw.find("\r\n\r\n");
    check(sep != std::string_view::npos, "HTTP response missing header separator");
    return ParsedHttpResponse{
        std::string(raw.substr(0, sep)),
        std::string(raw.substr(sep + 4))
    };
}

ParsedHttpResponse http_post_close(uint16_t port,
                                   std::string_view body,
                                   std::string_view extra_headers = {},
                                   std::string_view protocol_version = v2::MCP_VERSION)
{
    const int fd = connect_retry(port);
    check(fd >= 0, "connect_retry failed");
    const std::string req = build_http_post_request(body, extra_headers, false, protocol_version);
    check(send_all(fd, req), "send_all failed");
    std::string resp;
    char buf[4096];
    while (true) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        resp.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);
    return parse_http_response(resp);
}

ParsedHttpResponse read_one_http_response(int fd, std::string& carry)
{
    std::size_t sep = carry.find("\r\n\r\n");
    char buf[4096];
    while (sep == std::string::npos) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        check(n > 0, "unexpected EOF while reading HTTP response headers");
        carry.append(buf, static_cast<std::size_t>(n));
        sep = carry.find("\r\n\r\n");
    }

    const std::string headers = carry.substr(0, sep);
    const std::string lower_headers = to_lower_ascii(headers);
    std::size_t content_length = 0;
    const std::size_t cl_pos = lower_headers.find("content-length:");
    check(cl_pos != std::string::npos, "HTTP response missing Content-Length");
    std::size_t val_start = cl_pos + std::strlen("content-length:");
    while (val_start < lower_headers.size() &&
           (lower_headers[val_start] == ' ' || lower_headers[val_start] == '\t')) {
        ++val_start;
    }
    std::size_t val_end = lower_headers.find("\r\n", val_start);
    if (val_end == std::string::npos) {
        val_end = lower_headers.size();
    }
    const auto [ptr, ec] = std::from_chars(
        lower_headers.data() + val_start,
        lower_headers.data() + val_end,
        content_length);
    check(ec == std::errc{}, "failed to parse Content-Length");

    const std::size_t total_needed = sep + 4 + content_length;
    while (carry.size() < total_needed) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        check(n > 0, "unexpected EOF while reading HTTP response body");
        carry.append(buf, static_cast<std::size_t>(n));
    }

    ParsedHttpResponse out;
    out.headers = headers;
    out.body = carry.substr(sep + 4, content_length);
    carry.erase(0, total_needed);
    return out;
}

galay::kernel::Task<void> large_tool_handler(
    const json::Json&,
    std::expected<std::string, McpError>& res)
{
    res = std::string(2048, 'x');
    co_return;
}

galay::kernel::Task<void> run_discover_call(
    v2::McpHttpClient* client,
    std::expected<v2::DiscoverResult, McpError>* out)
{
    co_await client->discover(*out);
}

void verify_bounded_payload_too_large(const ParsedHttpResponse& resp,
                                      std::size_t max_response_bytes,
                                      std::string_view label)
{
    check(resp.headers.find("400") != std::string::npos,
          std::string(label) + ": expected HTTP 400");
    check(resp.body.size() <= max_response_bytes,
          std::string(label) + ": response body exceeds max_response_bytes");
    check(resp.body.find("\"id\":null") != std::string::npos,
          std::string(label) + ": expected id:null in bounded error envelope");
    check(resp.body.find("-32600") != std::string::npos,
          std::string(label) + ": expected -32600 error code");
    check(resp.body.find("Payload too large") != std::string::npos,
          std::string(label) + ": expected Payload too large message");
}

void test_r2_01_oversized_error_responses()
{
    constexpr std::size_t kMaxResponseBytes = 100;
    const uint16_t port = pick_port();
    check(port != 0, "R2-01: pick_port failed");

    v2::McpHttpServer server("127.0.0.1", port, 1, 0);
    McpProductionPolicy policy;
    policy.transport.max_response_bytes = kMaxResponseBytes;
    check(server.set_production_policy(policy).has_value(), "R2-01: set_production_policy failed");
    check(server.add_tool("large_echo", "large echo", "{}", large_tool_handler).has_value(),
          "R2-01: add_tool failed");

    std::thread server_thread([&] { server.start(); });
    wait_server_running(server);

    const std::string long_id(120, 'a');

    // (a) Header mismatch error with long string RequestId (previously triggered UAF in finish_and_send)
    {
        const std::string body = make_rpc_body(long_id, v2::Methods::TOOLS_LIST);
        const auto resp = http_post_close(port, body, "Mcp-Method: resources/list\r\n");
        verify_bounded_payload_too_large(resp, kMaxResponseBytes, "R2-01 header mismatch");
    }

    // (b) Unsupported protocol version error with long string RequestId
    {
        const std::string body = make_rpc_body(long_id, v2::Methods::TOOLS_LIST, "{}", "1999-01-01");
        const auto resp = http_post_close(port, body, "Mcp-Method: tools/list\r\n", "1999-01-01");
        verify_bounded_payload_too_large(resp, kMaxResponseBytes, "R2-01 unsupported version");
    }

    // (c) Oversized dispatch response with long string RequestId -> falls back to id:null in send_response()
    {
        const std::string body = make_rpc_body(
            long_id, v2::Methods::TOOLS_CALL, R"({"name":"large_echo","arguments":{}})");
        const auto resp = http_post_close(
            port, body, "Mcp-Method: tools/call\r\nMcp-Name: large_echo\r\n");
        verify_bounded_payload_too_large(resp, kMaxResponseBytes, "R2-01 oversized dispatch long id");
    }

    // (d) Oversized dispatch response with short numeric RequestId -> preserves id:42 within bound
    {
        const std::string body = make_rpc_body(
            std::int64_t{42}, v2::Methods::TOOLS_CALL, R"({"name":"large_echo","arguments":{}})");
        const auto resp = http_post_close(
            port, body, "Mcp-Method: tools/call\r\nMcp-Name: large_echo\r\n");
        check(resp.headers.find("400") != std::string::npos, "R2-01 short id: expected HTTP 400");
        check(resp.body.size() <= kMaxResponseBytes, "R2-01 short id: body exceeds bound");
        check(resp.body.find("\"id\":42") != std::string::npos, "R2-01 short id: expected id:42");
        check(resp.body.find("Payload too large") != std::string::npos,
              "R2-01 short id: expected Payload too large");
    }

    server.stop();
    server_thread.join();
    std::cout << "[T25] PASS: MCP-R2-01 oversized error responses bounded without UAF\n";
}

struct MockHttpCase {
    std::string label;
    std::string raw_response;
    McpErrorCode expected_code;
    std::string expected_details_substr;
    std::string expected_message_substr;
};

std::string make_mock_http_response(std::string_view status_line,
                                    std::string_view content_type,
                                    std::string_view body)
{
    std::string resp = "HTTP/1.1 ";
    resp.append(status_line.data(), status_line.size());
    resp += "\r\n";
    if (!content_type.empty()) {
        resp += "Content-Type: ";
        resp.append(content_type.data(), content_type.size());
        resp += "\r\n";
    }
    resp += "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
    resp.append(body.data(), body.size());
    return resp;
}

void test_r2_02_non_200_http_error_mapping()
{
    const std::vector<MockHttpCase> cases = {
        {
            "502 HTML body",
            make_mock_http_response(
                "502 Bad Gateway", "text/html", "<html><body>502 Bad Gateway</body></html>"),
            McpErrorCode::kConnectionFailed,
            "HTTP error: 502",
            ""
        },
        {
            "401 empty body",
            make_mock_http_response("401 Unauthorized", "", ""),
            McpErrorCode::kConnectionFailed,
            "HTTP error: 401",
            ""
        },
        {
            "503 empty body",
            make_mock_http_response("503 Service Unavailable", "", ""),
            McpErrorCode::kConnectionFailed,
            "HTTP error: 503",
            ""
        },
        {
            "400 valid JSON-RPC error matching id",
            make_mock_http_response(
                "400 Bad Request",
                "application/json",
                R"({"jsonrpc":"2.0","id":1,"error":{"code":-32022,"message":"Header mismatch"}})"),
            McpErrorCode::kProtocolError,
            "",
            "Header mismatch"
        },
        {
            "400 valid JSON-RPC error null id",
            make_mock_http_response(
                "400 Bad Request",
                "application/json",
                R"({"jsonrpc":"2.0","id":null,"error":{"code":-32600,"message":"Invalid Request"}})"),
            McpErrorCode::kInvalidRequest,
            "",
            "Invalid Request"
        },
        {
            "400 JSON-RPC error mismatched id",
            make_mock_http_response(
                "400 Bad Request",
                "application/json",
                R"({"jsonrpc":"2.0","id":999,"error":{"code":-32022,"message":"Header mismatch"}})"),
            McpErrorCode::kConnectionFailed,
            "HTTP error: 400",
            ""
        },
    };

    const int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    check(listen_fd >= 0, "R2-02: socket failed");
    int opt = 1;
    (void)::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    (void)::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    check(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0,
          "R2-02: bind failed");
    socklen_t len = sizeof(addr);
    check(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0,
          "R2-02: getsockname failed");
    const uint16_t port = ntohs(addr.sin_port);
    check(::listen(listen_fd, 16) == 0, "R2-02: listen failed");

    std::thread mock_server([&] {
        for (const auto& tc : cases) {
            const int client_fd = ::accept(listen_fd, nullptr, nullptr);
            if (client_fd < 0) break;
            timeval tv{2, 0};
            (void)::setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            std::string carry;
            (void)read_one_http_response(client_fd, carry);
            (void)send_all(client_fd, tc.raw_response);
            ::shutdown(client_fd, SHUT_WR);
            ::close(client_fd);
        }
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    check(runtime.start().has_value(), "R2-02: runtime.start failed");

    for (const auto& tc : cases) {
        v2::McpHttpClient client(
            runtime, "http://127.0.0.1:" + std::to_string(port) + "/mcp");
        std::expected<v2::DiscoverResult, McpError> out;
        auto joined = runtime.spawn_io(run_discover_call(&client, &out));
        check(joined && joined->join().has_value(), "R2-02: discover join failed for " + tc.label);
        check(!out.has_value(), "R2-02: expected error for " + tc.label);
        check(out.error().code() == tc.expected_code,
              "R2-02: wrong error code for " + tc.label + " (got " + out.error().to_string() + ")");
        if (!tc.expected_details_substr.empty()) {
            check(out.error().details().find(tc.expected_details_substr) != std::string::npos,
                  "R2-02: wrong details for " + tc.label + " (got " + out.error().to_string() + ")");
        }
        if (!tc.expected_message_substr.empty()) {
            check(out.error().message().find(tc.expected_message_substr) != std::string::npos,
                  "R2-02: wrong message for " + tc.label + " (got " + out.error().to_string() + ")");
        }
    }

    runtime.stop();
    mock_server.join();
    ::close(listen_fd);
    std::cout << "[T25] PASS: MCP-R2-02 non-200 HTTP error mapping\n";
}

void test_r2_03_listen_bounds_and_keep_alive_tracking()
{
    // Part (a): oversized listen() error responses are bounded by max_response_bytes
    {
        constexpr std::size_t kMaxResponseBytes = 100;
        const uint16_t port = pick_port();
        check(port != 0, "R2-03a: pick_port failed");

        v2::McpHttpServer server("127.0.0.1", port, 1, 0);
        McpProductionPolicy policy;
        policy.transport.max_response_bytes = kMaxResponseBytes;
        policy.transport.max_subscriptions = 1;
        check(server.set_production_policy(policy).has_value(),
              "R2-03a: set_production_policy failed");

        std::thread server_thread([&] { server.start(); });
        wait_server_running(server);

        const std::string long_id(120, 'b');

        // Early validation failure in listen() with long RequestId
        {
            const std::string body = make_rpc_body(
                long_id, v2::Methods::SUBSCRIPTIONS_LISTEN, R"({"notifications":"bad"})");
            const auto resp = http_post_close(
                port, body, "Mcp-Method: subscriptions/listen\r\n");
            verify_bounded_payload_too_large(
                resp, kMaxResponseBytes, "R2-03a listen invalid params");
        }

        // Hold 1 active subscription so a second listen() hits the 503 max_subscriptions limit
        const int sse_fd = connect_retry(port);
        check(sse_fd >= 0, "R2-03a: connect_retry for SSE failed");
        const std::string valid_listen = make_rpc_body(
            std::int64_t{1},
            v2::Methods::SUBSCRIPTIONS_LISTEN,
            R"({"notifications":{"toolsListChanged":true}})");
        check(send_all(sse_fd, build_http_post_request(
                  valid_listen, "Mcp-Method: subscriptions/listen\r\n", false)),
              "R2-03a: send SSE listen failed");
        std::string sse_buf;
        char buf[4096];
        while (sse_buf.find("notifications/subscriptions/acknowledged") == std::string::npos) {
            const ssize_t n = ::recv(sse_fd, buf, sizeof(buf), 0);
            check(n > 0, "R2-03a: failed waiting for SSE acknowledgement");
            sse_buf.append(buf, static_cast<std::size_t>(n));
        }

        // Second listen() with long RequestId hits 503 limit exceeded -> bounded to HTTP 400
        {
            const std::string body = make_rpc_body(
                long_id,
                v2::Methods::SUBSCRIPTIONS_LISTEN,
                R"({"notifications":{"toolsListChanged":true}})");
            const auto resp = http_post_close(
                port, body, "Mcp-Method: subscriptions/listen\r\n");
            verify_bounded_payload_too_large(
                resp, kMaxResponseBytes, "R2-03a listen 503 limit exceeded");
        }

        ::close(sse_fd);
        server.stop();
        server_thread.join();
    }

    // Part (b): early validation errors in listen() track keep-alive requests up to max_keep_alive_requests
    {
        const uint16_t port = pick_port();
        check(port != 0, "R2-03b: pick_port failed");

        v2::McpHttpServer server("127.0.0.1", port, 1, 0);
        McpProductionPolicy policy;
        policy.transport.max_keep_alive_requests = 2;
        check(server.set_production_policy(policy).has_value(),
              "R2-03b: set_production_policy failed");

        std::thread server_thread([&] { server.start(); });
        wait_server_running(server);

        const int fd = connect_retry(port);
        check(fd >= 0, "R2-03b: connect_retry failed");

        const std::string bad_listen = make_rpc_body(
            std::int64_t{10}, v2::Methods::SUBSCRIPTIONS_LISTEN, R"({"notifications":"bad"})");
        const std::string req = build_http_post_request(
            bad_listen, "Mcp-Method: subscriptions/listen\r\n", true);
        std::string carry;

        // 1st failed listen() request: tracked, keep-alive preserved
        check(send_all(fd, req), "R2-03b: 1st send_all failed");
        const auto resp1 = read_one_http_response(fd, carry);
        check(resp1.headers.find("400") != std::string::npos, "R2-03b: 1st expected HTTP 400");
        check(to_lower_ascii(resp1.headers).find("connection: keep-alive") != std::string::npos,
              "R2-03b: 1st expected Connection: keep-alive");

        // 2nd failed listen() request on same socket: reaches max_keep_alive_requests=2 -> Connection: close & EOF
        check(send_all(fd, req), "R2-03b: 2nd send_all failed");
        const auto resp2 = read_one_http_response(fd, carry);
        check(resp2.headers.find("400") != std::string::npos, "R2-03b: 2nd expected HTTP 400");
        check(to_lower_ascii(resp2.headers).find("connection: close") != std::string::npos,
              "R2-03b: 2nd expected Connection: close");

        char eof_probe = 0;
        const ssize_t eof_n = ::recv(fd, &eof_probe, 1, 0);
        check(eof_n == 0, "R2-03b: expected server to close socket after 2nd keep-alive request");

        ::close(fd);
        server.stop();
        server_thread.join();
    }

    std::cout << "[T25] PASS: MCP-R2-03 listen() bounds and keep-alive tracking\n";
}

} // namespace

int main()
{
    test_r2_01_oversized_error_responses();
    test_r2_02_non_200_http_error_mapping();
    test_r2_03_listen_bounds_and_keep_alive_tracking();
    std::cout << "[T25] ALL PASS\n";
    return 0;
}
