/**
 * @file t23_v2_security_and_https_regressions.cc
 * @brief Regression suite for MCP v2:
 *        - MCP-BUG-1: Wedged SSE subscriber shutdown without deadlock
 *        - MCP-BUG-2: max_subscriptions cap, slow SSE subscriber overflow disconnect, maxSseEventBytes cap
 *        - MCP-BUG-3..5: .encode() UTF-8 error propagation, "id": null error envelopes, valid id echoing on _meta error
 *        - MCP-BUG-8 & async_resolve_host: Authorization header + HTTPS ("https://localhost:.../mcp") end-to-end
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <future>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>

#include <galay/cpp/galay-http/server/http_server.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-mcp/v2/client/client.h>
#include <galay/cpp/galay-mcp/v2/common/http_headers.h>
#include <galay/cpp/galay-mcp/v2/server/http_server.h>
#include <galay/cpp/galay-mcp/v2/server/stdio_server.h>

#ifndef GALAY_PROJECT_SOURCE_DIR
#define GALAY_PROJECT_SOURCE_DIR "."
#endif

namespace galay::mcp::v2 {
struct McpHttpServerTestAccess {
    static bool test_subscription_fd_sync() {
        int fds_a[2]{-1, -1};
        int fds_b[2]{-1, -1};
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds_a) != 0) {
            return false;
        }
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds_b) != 0) {
            ::close(fds_a[0]);
            ::close(fds_a[1]);
            return false;
        }

        McpHttpServer::Subscription sub{std::int64_t{1}, SubscriptionFilter{}};
        sub.attach_socket_fd(fds_a[0]);
        sub.detach_socket_fd();
        ::close(fds_a[0]);

        // After detach_socket_fd(), abort_socket_fd() must be a no-op and return false
        const bool aborted_after_detach = sub.abort_socket_fd();

        // While attached, abort_socket_fd() must shut down the active socket and return true
        sub.attach_socket_fd(fds_b[0]);
        const bool aborted_attached = sub.abort_socket_fd();
        char c = 0;
        const ssize_t n = ::recv(fds_b[1], &c, 1, MSG_DONTWAIT);
        sub.detach_socket_fd();

        ::close(fds_a[1]);
        ::close(fds_b[0]);
        ::close(fds_b[1]);
        return !aborted_after_detach && aborted_attached && n == 0;
    }
};
} // namespace galay::mcp::v2

using namespace galay::mcp;
using namespace std::chrono_literals;

namespace {

void check(bool cond, std::string_view msg)
{
    if (!cond) {
        std::cerr << "[T23] FAIL: " << msg << "\n";
        std::exit(1);
    }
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
    const uint16_t p = ntohs(addr.sin_port);
    ::close(fd);
    return p;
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
            return fd;
        }
        if (fd >= 0) ::close(fd);
        std::this_thread::sleep_for(15ms);
    }
    return -1;
}

bool send_all(int fd, std::string_view data)
{
    size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

std::string make_listen_http_req()
{
    v2::RequestMeta meta;
    auto params = v2::make_request_params(meta, R"({"notifications":{"toolsListChanged":true}})");
    check(params.has_value(), "make_request_params failed");
    v2::JsonRpcRequest req;
    req.id = 1;
    req.method = v2::Methods::SUBSCRIPTIONS_LISTEN;
    req.params = std::move(*params);
    auto body = req.encode();
    check(body.has_value(), "req.encode failed");

    return "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\n"
           "Content-Type: application/json\r\n"
           "Accept: application/json, text/event-stream\r\n"
           "MCP-Protocol-Version: 2026-07-28\r\n"
           "Mcp-Method: subscriptions/listen\r\n"
           "Connection: close\r\n"
           "Content-Length: " + std::to_string(body->size()) + "\r\n\r\n" + *body;
}

void test_encode_errors_null_id_and_echoed_id()
{
    // MCP-BUG-3: Invalid UTF-8 propagates std::unexpected instead of silent ""
    const std::string bad_utf8("\xFF\xFE\xFD", 3);
    check(!v2::ToolCallResult::text(bad_utf8).has_value(), "ToolCallResult::text must reject invalid UTF-8");
    check(!v2::ReadResourceResult::text("mem://x", bad_utf8).has_value(),
          "ReadResourceResult::text must reject invalid UTF-8");
    v2::Implementation bad_impl{.name = bad_utf8, .version = "1"};
    check(!bad_impl.encode().has_value(), "Implementation::encode must reject invalid UTF-8");

    // MCP-BUG-4: make_error_response(std::nullopt, ...) emits "id":null and McpStdioClient accepts it without hanging
    const auto null_err = v2::make_error_response(std::nullopt, v2::ErrorCodes::PARSE_ERROR, "Parse error");
    check(null_err.has_value() && null_err->find("\"id\":null") != std::string::npos,
          "make_error_response(nullopt) must emit \"id\":null");
    const auto parsed_null_err = v2::parse_response(*null_err);
    check(parsed_null_err.has_value() && parsed_null_err->response.hasError && parsed_null_err->response.hasNullId,
          "parse_response must accept \"id\":null error responses");

    std::istringstream stdio_in(*null_err + "\n");
    std::ostringstream stdio_out;
    v2::McpStdioClient stdio_client(stdio_in, stdio_out);
    const auto discover_err = stdio_client.discover();
    check(!discover_err.has_value() && discover_err.error().code() == McpErrorCode::kParseError,
          "McpStdioClient must return error immediately on \"id\":null error response");

    // MCP-BUG-5: Valid request id echoed even when _meta or params validation fails
    std::istringstream srv_in(
        std::string("not-json\n") +
        R"({"jsonrpc":"2.0","id":"req-42","method":"tools/list","params":{}})" + "\n");
    std::ostringstream srv_out;
    v2::McpStdioServer srv;
    srv.set_streams(srv_in, srv_out);
    srv.run();

    std::istringstream lines(srv_out.str());
    std::string line1;
    std::string line2;
    check(static_cast<bool>(std::getline(lines, line1)) && static_cast<bool>(std::getline(lines, line2)),
          "expected two error responses from stdio server");
    check(line1.find("\"id\":null") != std::string::npos, "parse error must carry \"id\":null");
    check(line2.find("\"id\":\"req-42\"") != std::string::npos,
          "missing _meta error must echo original string request id");
}

void test_max_subscriptions_slow_overflow_and_wedged_shutdown()
{
    const uint16_t port = pick_port();
    check(port != 0, "pick_port failed");

    v2::McpHttpServer server("127.0.0.1", port, 2, 0);
    McpProductionPolicy policy;
    policy.transport.max_subscriptions = 1;
    policy.timeouts.request_timeout = 300ms;
    check(server.set_production_policy(policy).has_value(), "HTTP configuration failed");
    check(server.add_tool("t", "t", R"({"type":"object"})",
        [](const json::Json&, std::expected<std::string, McpError>& res) -> galay::kernel::Task<void> {
            res = "ok";
            co_return;
        }).has_value(), "HTTP configuration failed");

    std::thread srv_thread([&server] { server.start(); });
    const int probe = connect_retry(port);
    check(probe >= 0, "server did not start");
    ::close(probe);

    const std::string listen_req = make_listen_http_req();
    const int sub1 = connect_retry(port);
    check(sub1 >= 0, "sub1 connect failed");
    int tiny_rcv = 4096;
    (void)::setsockopt(sub1, SOL_SOCKET, SO_RCVBUF, &tiny_rcv, sizeof(tiny_rcv));
    check(send_all(sub1, listen_req), "sub1 send failed");

    // Wait for sub1 acknowledgement
    std::string ack_buf;
    char tmp[1024];
    while (ack_buf.find("notifications/subscriptions/acknowledged") == std::string::npos) {
        const ssize_t n = ::recv(sub1, tmp, sizeof(tmp), 0);
        if (n <= 0) break;
        ack_buf.append(tmp, static_cast<size_t>(n));
    }
    check(ack_buf.find("notifications/subscriptions/acknowledged") != std::string::npos, "sub1 not acknowledged");

    // MCP-BUG-2: 2nd subscription exceeds max_subscriptions = 1 -> 503 Service Unavailable
    const int sub2 = connect_retry(port);
    check(sub2 >= 0 && send_all(sub2, listen_req), "sub2 send failed");
    std::string sub2_resp;
    while (true) {
        const ssize_t n = ::recv(sub2, tmp, sizeof(tmp), 0);
        if (n <= 0) break;
        sub2_resp.append(tmp, static_cast<size_t>(n));
    }
    ::close(sub2);
    check(sub2_resp.find("503 Service Unavailable") != std::string::npos &&
              sub2_resp.find("Too many active subscriptions") != std::string::npos,
          "exceeding max_subscriptions must return 503 Too many active subscriptions");

    // Stop reading sub1 and flood >300 notifications so sub1 overflows its 256-event channel & wedges socket
    for (int i = 0; i < 320; ++i) {
        (void)server.notify_tools_list_changed();
    }

    // MCP-BUG-1: stop() must complete promptly without deadlocking on wedged sub1
    auto stop_future = std::async(std::launch::async, [&server] { server.stop(); });
    const bool stopped_in_time = stop_future.wait_for(3s) == std::future_status::ready;
    ::close(sub1);
    stop_future.get();
    srv_thread.join();
    check(stopped_in_time, "McpHttpServer::stop() deadlocked on wedged/overflowed SSE subscriber");
}

void test_auth_bearer_sse_cap_and_https_client()
{
    // 1. Authorization bearerToken on McpHttpClient ("http://localhost:...") + bounded maxSseEventBytes
    {
        const uint16_t port = pick_port();
        check(port != 0, "pick_port failed");
        v2::McpHttpServer server("127.0.0.1", port, 1, 0);
        McpProductionPolicy policy;
        policy.http_auth.mode = McpHttpAuthPolicy::Mode::BearerToken;
        policy.http_auth.bearer_token = "mcp-secret-token";
        check(server.set_production_policy(policy).has_value(), "HTTP configuration failed");
        check(server.add_tool("ping_tool", "ping", R"({"type":"object"})",
            [](const json::Json&, std::expected<std::string, McpError>& res) -> galay::kernel::Task<void> {
                res = "authed-pong";
                co_return;
            }).has_value(), "HTTP configuration failed");

        std::thread srv_thread([&server] { server.start(); });
        const int probe = connect_retry(port);
        check(probe >= 0, "auth server start failed");
        ::close(probe);

        galay::kernel::Runtime rt =
            galay::kernel::RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        check(rt.start().has_value(), "rt start failed");

        v2::ClientConfig good_cfg;
        good_cfg.bearerToken = "mcp-secret-token";
        v2::McpHttpClient authed_client(rt, "http://localhost:" + std::to_string(port) + "/mcp", good_cfg);

        v2::ClientConfig tiny_sse_cfg = good_cfg;
        tiny_sse_cfg.maxSseEventBytes = 16;
        v2::McpHttpClient tiny_sse_client(rt, "http://localhost:" + std::to_string(port) + "/mcp", tiny_sse_cfg);

        std::atomic<bool> auth_and_sse_cap_ok{false};
        auto j = rt.spawn_io([](v2::McpHttpClient* authed,
                                v2::McpHttpClient* tiny_sse,
                                std::atomic<bool>* ok) -> galay::kernel::Task<void> {
            std::expected<std::string, McpError> call_res;
            co_await authed->call_tool("ping_tool", "{}", call_res);
            if (!call_res || call_res->find("authed-pong") == std::string::npos) co_return;

            std::expected<v2::SubscriptionFilter, McpError> sse_res;
            v2::SubscriptionFilter f;
            f.toolsListChanged = true;
            co_await tiny_sse->listen(f, [](std::string) { return true; }, sse_res);
            if (!sse_res && sse_res.error().code() == McpErrorCode::kPayloadTooLarge) {
                ok->store(true, std::memory_order_release);
            }
            if (auto c = authed->close()) (void)co_await std::move(*c);
        }(&authed_client, &tiny_sse_client, &auth_and_sse_cap_ok));
        if (j) (void)j->join();
        rt.stop();
        server.stop();
        srv_thread.join();
        check(auth_and_sse_cap_ok.load(std::memory_order_acquire),
              "McpHttpClient bearerToken auth or maxSseEventBytes cap failed");
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    // 2. HTTPS end-to-end: McpHttpClient over https://localhost:<port>/mcp with CA verification
    {
        const uint16_t tls_port = pick_port();
        check(tls_port != 0, "tls pick_port failed");
        const std::string cert_dir = std::string(GALAY_PROJECT_SOURCE_DIR) + "/test/cpp/ssl/certs/";

        galay::http::HttpsServer tls_server(galay::http::HttpsServerBuilder<>()
            .host("127.0.0.1")
            .port(tls_port)
            .cert_path(cert_dir + "server.crt")
            .key_path(cert_dir + "server.key")
            .io_scheduler_count(1)
            .build_config());

        galay::http::HttpRouter router;
        router.add_request_handler<galay::http::HttpMethod::POST>("/mcp",
            [](galay::http::HttpRequest req)
                -> galay::kernel::Task<std::expected<galay::http::HttpResponse, galay::http::HttpError>> {
                const std::string auth = req.header().header_pairs().get_value("Authorization");
                auto parsed = v2::parse_request(req.body_str());
                if (!parsed || auth != "Bearer tls-token") {
                    co_return galay::http::Http1_1ResponseBuilder::unauthorized().text("bad").build();
                }
                v2::DiscoverResult disc;
                disc.serverInfo = v2::Implementation{.name = "https-mcp", .version = "2.0"};
                auto disc_json = disc.encode();
                auto wire = v2::make_result_response(parsed->request.id, *disc_json);
                co_return galay::http::Http1_1ResponseBuilder::ok()
                    .header("Content-Type", "application/json")
                    .body(*wire)
                    .build();
            });
        tls_server.start(std::move(router));
        std::this_thread::sleep_for(50ms);

        galay::kernel::Runtime rt =
            galay::kernel::RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        check(rt.start().has_value(), "tls rt start failed");

        v2::ClientConfig tls_cfg;
        tls_cfg.caPath = cert_dir + "ca.crt";
        tls_cfg.verifyPeer = true;
        tls_cfg.bearerToken = "tls-token";
        v2::McpHttpClient https_client(
            rt, "https://localhost:" + std::to_string(tls_port) + "/mcp", tls_cfg);

        std::atomic<bool> https_ok{false};
        auto j = rt.spawn_io([](v2::McpHttpClient* https_cli,
                                std::atomic<bool>* ok) -> galay::kernel::Task<void> {
            std::expected<v2::DiscoverResult, McpError> disc;
            co_await https_cli->discover(disc);
            if (disc && disc->serverInfo && disc->serverInfo->name == "https-mcp") {
                ok->store(true, std::memory_order_release);
            }
            if (auto c = https_cli->close()) (void)co_await std::move(*c);
        }(&https_client, &https_ok));
        if (j) (void)j->join();
        rt.stop();
        tls_server.stop();
        check(https_ok.load(std::memory_order_acquire),
              "McpHttpClient https://localhost CA-verified discover with bearerToken failed");
    }
#endif
}

void test_p1_mcp_header_bijection_and_subscription_fd_sync()
{
    // P1-49: encode_header_value / decode_header_value bijection for empty string and "?=" / "=?base64?" literals
    const std::string samples[] = {
        "",
        "foo?=",
        "=?base64?not-valid",
        "=?base64?YWJj?=",
        "normal-ascii_123",
        "leading-and-trailing ",
    };
    for (const auto& s : samples) {
        const std::string encoded = v2::encode_header_value(s);
        auto decoded = v2::decode_header_value(encoded);
        check(decoded.has_value() && *decoded == s,
              "P1-49: encode_header_value/decode_header_value round-trip failed");
    }

    // P1-45: synchronized Subscription socket_fd attach/detach/abort prevents post-close FD reuse shutdown
    check(v2::McpHttpServerTestAccess::test_subscription_fd_sync(),
          "P1-45: Subscription socket_fd attach/detach/abort synchronization failed");
}

void test_p2_stdio_notifications_and_non_chunked_sse()
{
    // P2-30: McpStdioClient skips interleaved server JSON-RPC notifications before matching response
    {
        v2::DiscoverResult expected_disc;
        expected_disc.serverInfo = v2::Implementation{.name = "stdio-p2", .version = "2.0"};
        auto disc_json = expected_disc.encode();
        check(disc_json.has_value(), "P2-30: encode discover failed");
        auto resp_wire = v2::make_result_response(std::int64_t{1}, *disc_json);
        check(resp_wire.has_value(), "P2-30: make_result_response failed");

        std::stringstream in_stream;
        in_stream << R"({"jsonrpc":"2.0","method":"notifications/tools/list_changed","params":{}})" << "\n"
                  << *resp_wire << "\n";
        std::ostringstream out_stream;

        v2::McpStdioClient stdio_client(in_stream, out_stream);
        auto disc = stdio_client.discover();
        check(disc.has_value() && disc->serverInfo && disc->serverInfo->name == "stdio-p2",
              "P2-30: McpStdioClient failed when interleaved notification preceded response");
    }

    // P2-31: The event limit applies independently of HTTP framing.
    enum class Stream { Coalesced, SplitDelimiter, OversizedTail };
    constexpr std::size_t event_limit = 256;
    for (auto stream : {Stream::Coalesced, Stream::SplitDelimiter, Stream::OversizedTail}) {
        const uint16_t port = pick_port();
        check(port != 0, "P2-31: pick_port failed");
        int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        check(listen_fd >= 0, "P2-31: socket failed");
        int opt = 1;
        (void)::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        check(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
                  ::listen(listen_fd, 4) == 0,
              "P2-31: bind/listen failed");

        std::thread raw_sse_srv([listen_fd, stream] {
            int cfd = ::accept(listen_fd, nullptr, nullptr);
            if (cfd >= 0) {
                std::string req_buf;
                char tmp[1024];
                while (req_buf.find("\r\n\r\n") == std::string::npos) {
                    const ssize_t n = ::recv(cfd, tmp, sizeof(tmp), 0);
                    if (n <= 0) break;
                    req_buf.append(tmp, static_cast<size_t>(n));
                }
                const auto hdr_end = req_buf.find("\r\n\r\n");
                std::string body = (hdr_end != std::string::npos) ? req_buf.substr(hdr_end + 4) : std::string{};
                while (body.find('}') == std::string::npos) {
                    const ssize_t n = ::recv(cfd, tmp, sizeof(tmp), 0);
                    if (n <= 0) break;
                    body.append(tmp, static_cast<size_t>(n));
                }
                auto parsed = v2::parse_request(body);
                const v2::RequestId rid = parsed ? parsed->request.id : v2::RequestId{std::int64_t{1}};
                v2::SubscriptionFilter ack_filter;
                ack_filter.toolsListChanged = true;
                auto ack_notif = v2::make_subscription_acknowledged_notification(rid, ack_filter);
                auto upd_notif = v2::make_subscription_notification(
                    v2::NotificationMethods::TOOLS_LIST_CHANGED, rid);
                auto done_resp = v2::make_subscription_complete_response(rid);
                check(ack_notif && upd_notif && done_resp, "SSE message encoding failed");
                const std::string prefix = ":" + std::string(event_limit - 5, 'x') + "\r\n\r\n";
                const std::string sse_body = prefix +
                    "data: " + *ack_notif + "\n\n" +
                    "data: " + *upd_notif + "\r\n\r\n" +
                    (stream == Stream::OversizedTail ? std::string(event_limit + 1, ':')
                                                     : "data: " + *done_resp + "\n\n");
                std::ostringstream raw_http;
                raw_http <<
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: text/event-stream; charset=utf-8\r\n"
                    "Connection: close\r\n";
                if (stream == Stream::SplitDelimiter) {
                    const auto split = prefix.size() - 1;
                    raw_http << "Transfer-Encoding: chunked\r\n\r\n" << std::hex
                             << split << "\r\n" << sse_body.substr(0, split) << "\r\n"
                             << sse_body.size() - split << "\r\n" << sse_body.substr(split)
                             << "\r\n0\r\n\r\n";
                } else {
                    raw_http << "Content-Length: " << sse_body.size() << "\r\n\r\n" << sse_body;
                }
                check(send_all(cfd, raw_http.str()), "SSE response send failed");
                check(::close(cfd) == 0, "SSE response socket close failed");
            }
            check(::close(listen_fd) == 0, "SSE listener close failed");
        });

        galay::kernel::Runtime rt =
            galay::kernel::RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        check(rt.start().has_value(), "P2-31: rt start failed");

        v2::ClientConfig config;
        config.maxSseEventBytes = event_limit;
        v2::McpHttpClient cli(rt, "http://127.0.0.1:" + std::to_string(port) + "/mcp", config);
        std::atomic<int> events{0};
        std::expected<v2::SubscriptionFilter, McpError> listen_res;
        v2::SubscriptionFilter filter;
        filter.toolsListChanged = true;
        auto listened = rt.block_on_io(cli.listen(filter, [&](std::string) {
            events.fetch_add(1, std::memory_order_acq_rel);
            return true;
        }, listen_res));
        rt.stop();
        raw_sse_srv.join();

        check(listened && events.load(std::memory_order_acquire) == 1,
              "SSE client failed to deliver the complete event within the limit");
        if (stream == Stream::OversizedTail) {
            check(!listen_res && listen_res.error().code() == McpErrorCode::kPayloadTooLarge,
                  "SSE client accepted an oversized unfinished event");
        } else {
            check(listen_res && listen_res->toolsListChanged, "bounded SSE subscription failed");
        }
    }
}

galay::kernel::Task<void> check_http_tools(v2::McpHttpClient& cli, std::atomic<bool>& http_ok)
{
    // Pre-connect invalid JSON and empty name/uri checks
    std::expected<std::string, McpError> bad_json_before_connect;
    co_await cli.call_tool("plain_echo", "{bad-json", bad_json_before_connect);
    if (bad_json_before_connect ||
        bad_json_before_connect.error().code() != McpErrorCode::kInvalidMessage) {
        co_return;
    }
    std::expected<std::string, McpError> empty_name_res;
    co_await cli.call_tool("", "{}", empty_name_res);
    if (empty_name_res || empty_name_res.error().code() != McpErrorCode::kInvalidParams) {
        co_return;
    }
    std::expected<std::string, McpError> empty_uri_res;
    co_await cli.read_resource("", empty_uri_res);
    if (empty_uri_res || empty_uri_res.error().code() != McpErrorCode::kInvalidParams) {
        co_return;
    }

    std::expected<std::vector<v2::Tool>, McpError> tools;
    co_await cli.list_tools(tools);
    if (!tools || tools->size() != 2) co_return;

    std::expected<std::string, McpError> annotated_call;
    co_await cli.call_tool("annotated_echo", R"({"region":"us west","count":7})", annotated_call);
    if (!annotated_call || annotated_call->find("us west:7") == std::string::npos) co_return;

    std::expected<std::string, McpError> non_obj_args;
    co_await cli.call_tool("annotated_echo", "[1,2]", non_obj_args);
    if (non_obj_args || non_obj_args.error().code() != McpErrorCode::kInvalidParams) co_return;

    std::expected<std::string, McpError> plain_call;
    co_await cli.call_tool("plain_echo", "", plain_call);
    if (!plain_call || plain_call->find("plain-ok") == std::string::npos) co_return;

    std::expected<std::string, McpError> res_read;
    co_await cli.read_resource("mem://doc", res_read);
    if (!res_read || *res_read != "resource:mem://doc") co_return;

    std::expected<std::string, McpError> prompt_get;
    co_await cli.get_prompt("review", R"({"lang":"cpp23"})", prompt_get);
    if (!prompt_get || prompt_get->find("cpp23") == std::string::npos) co_return;

    if (auto c = cli.close()) {
        auto closed = co_await std::move(*c);
        if (!closed || !*closed) co_return;
    }
    http_ok.store(true, std::memory_order_release);
}

#ifdef GALAY_SSL_FEATURE_ENABLED
galay::kernel::Task<void> check_https_tools(v2::McpHttpClient& https_cli, std::atomic<bool>& https_ok)
{
    std::expected<std::vector<v2::Tool>, McpError> tools;
    co_await https_cli.list_tools(tools);
    if (!tools || tools->size() != 1 || tools->front().name != "tls_echo") co_return;

    // Server returned Connection: close on list_tools; call_tool must auto-reconnect over TLS
    // and mirror Mcp-Name + Mcp-Param-Region
    std::expected<std::string, McpError> call_res;
    co_await https_cli.call_tool("tls_echo", R"({"region":"eu central"})", call_res);
    if (!call_res || call_res->find("tls:eu central") == std::string::npos) co_return;

    // Non-200 JSON-RPC error status (404 METHOD_NOT_FOUND) must parse into McpErrorCode::kMethodNotFound
    std::expected<std::vector<v2::Prompt>, McpError> prompts;
    co_await https_cli.list_prompts(prompts);
    if (prompts || prompts.error().code() != McpErrorCode::kMethodNotFound) co_return;

    if (auto c = https_cli.close()) {
        auto closed = co_await std::move(*c);
        if (!closed || !*closed) co_return;
    }
    https_ok.store(true, std::memory_order_release);
}
#endif

void test_r1_94_http_and_https_tool_header_mirroring_and_single_parse()
{
    // 1. HTTP end-to-end: list_tools annotation cache, single-parse call_tool/get_prompt/read_resource, and validation
    {
        const uint16_t port = pick_port();
        check(port != 0, "R1-94: pick_port failed");
        v2::McpHttpServer server("127.0.0.1", port, 1, 0);
        check(server.add_tool(
            "annotated_echo",
            "Annotated tool",
            R"({"type":"object","properties":{"region":{"type":"string","x-mcp-header":"Region"},"count":{"type":"integer","x-mcp-header":"Count"}}})",
            [](const json::Json& args, std::expected<std::string, McpError>& res) -> galay::kernel::Task<void> {
                auto region = args.at("region").as_string();
                auto count = args.at("count").as_int64();
                if (!region || !count) {
                    res = std::unexpected(McpError::invalid_params("missing region or count"));
                    co_return;
                }
                res = std::string(*region) + ":" + std::to_string(*count);
                co_return;
            }).has_value(), "R1-94: add annotated_echo failed");
        check(server.add_tool(
            "plain_echo",
            "Plain tool",
            R"({"type":"object"})",
            [](const json::Json&, std::expected<std::string, McpError>& res) -> galay::kernel::Task<void> {
                res = "plain-ok";
                co_return;
            }).has_value(), "R1-94: add plain_echo failed");
        check(server.add_resource(
            "mem://doc",
            "doc",
            "Doc resource",
            "text/plain",
            [](const std::string& uri, std::expected<std::string, McpError>& res) -> galay::kernel::Task<void> {
                res = "resource:" + uri;
                co_return;
            }).has_value(), "R1-94: add_resource failed");
        check(server.add_prompt(
            "review",
            "Review prompt",
            {v2::PromptArgument{.name = "lang", .description = "Language", .required = true}},
            [](const std::string&, const json::Json& args, std::expected<std::string, McpError>& res)
                -> galay::kernel::Task<void> {
                auto lang = args.at("lang").as_string();
                if (!lang) {
                    res = std::unexpected(McpError::invalid_params("missing lang"));
                    co_return;
                }
                v2::GetPromptResult out;
                out.description = std::string(*lang);
                auto encoded = out.encode();
                if (!encoded) {
                    res = std::unexpected(encoded.error());
                    co_return;
                }
                res = std::move(*encoded);
                co_return;
            }).has_value(), "R1-94: add_prompt failed");

        std::thread srv_thread([&server] { server.start(); });
        const int probe = connect_retry(port);
        check(probe >= 0, "R1-94: HTTP server start failed");
        ::close(probe);

        galay::kernel::Runtime rt =
            galay::kernel::RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        check(rt.start().has_value(), "R1-94: rt start failed");

        v2::McpHttpClient cli(rt, "http://127.0.0.1:" + std::to_string(port) + "/mcp");
        std::atomic<bool> http_ok{false};
        auto j = rt.spawn_io(check_http_tools(cli, http_ok));
        if (j) (void)j->join();
        rt.stop();
        server.stop();
        srv_thread.join();
        check(http_ok.load(std::memory_order_acquire),
              "R1-94: HTTP tool annotation mirroring or single-parse arguments failed");
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    // 2. HTTPS post_json_rpc_http: tool header mirroring + Connection: close reconnect + JSON-RPC error status
    {
        const uint16_t tls_port = pick_port();
        check(tls_port != 0, "R1-94: tls pick_port failed");
        const std::string cert_dir = std::string(GALAY_PROJECT_SOURCE_DIR) + "/test/cpp/ssl/certs/";

        galay::http::HttpsServer tls_server(galay::http::HttpsServerBuilder<>()
            .host("127.0.0.1")
            .port(tls_port)
            .cert_path(cert_dir + "server.crt")
            .key_path(cert_dir + "server.key")
            .io_scheduler_count(1)
            .build_config());

        galay::http::HttpRouter router;
        router.add_request_handler<galay::http::HttpMethod::POST>("/mcp",
            [](galay::http::HttpRequest req)
                -> galay::kernel::Task<std::expected<galay::http::HttpResponse, galay::http::HttpError>> {
                auto parsed = v2::parse_request(req.body_str());
                if (!parsed) {
                    co_return galay::http::Http1_1ResponseBuilder::bad_request().text("bad").build();
                }
                if (parsed->request.method == v2::Methods::TOOLS_LIST) {
                    v2::Tool tool;
                    tool.name = "tls_echo";
                    tool.inputSchema = R"({"type":"object","properties":{"region":{"type":"string","x-mcp-header":"Region"}}})";
                    auto tool_json = tool.encode();
                    v2::ListResult list;
                    list.field = "tools";
                    list.items.push_back(*tool_json);
                    auto list_json = list.encode();
                    auto wire = v2::make_result_response(parsed->request.id, *list_json);
                    co_return galay::http::Http1_1ResponseBuilder::ok()
                        .header("Content-Type", "application/json")
                        .header("Connection", "close")
                        .body(*wire)
                        .build();
                }
                if (parsed->request.method == v2::Methods::TOOLS_CALL) {
                    const auto name_hdr = v2::decode_header_value(
                        req.header().header_pairs().get_value("Mcp-Name"));
                    const auto region_hdr = v2::decode_header_value(
                        req.header().header_pairs().get_value("Mcp-Param-Region"));
                    if (!name_hdr || *name_hdr != "tls_echo" || !region_hdr || *region_hdr != "eu central") {
                        auto err_wire = v2::make_error_response(
                            parsed->request.id, v2::ErrorCodes::HEADER_MISMATCH, "Header mismatch");
                        co_return galay::http::Http1_1ResponseBuilder::bad_request()
                            .header("Content-Type", "application/json")
                            .body(*err_wire)
                            .build();
                    }
                    auto res_obj = v2::ToolCallResult::text("tls:" + *region_hdr);
                    auto res_json = res_obj->encode();
                    auto wire = v2::make_result_response(parsed->request.id, *res_json);
                    co_return galay::http::Http1_1ResponseBuilder::ok()
                        .header("Content-Type", "application/json")
                        .body(*wire)
                        .build();
                }
                auto err_wire = v2::make_error_response(
                    parsed->request.id, v2::ErrorCodes::METHOD_NOT_FOUND, "Method not found");
                co_return galay::http::Http1_1ResponseBuilder::not_found()
                    .header("Content-Type", "application/json")
                    .body(*err_wire)
                    .build();
            });
        tls_server.start(std::move(router));
        std::this_thread::sleep_for(50ms);

        galay::kernel::Runtime rt =
            galay::kernel::RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        check(rt.start().has_value(), "R1-94: tls rt start failed");

        v2::ClientConfig tls_cfg;
        tls_cfg.caPath = cert_dir + "ca.crt";
        tls_cfg.verifyPeer = true;
        v2::McpHttpClient https_cli(
            rt, "https://localhost:" + std::to_string(tls_port) + "/mcp", tls_cfg);

        std::atomic<bool> https_ok{false};
        auto j = rt.spawn_io(check_https_tools(https_cli, https_ok));
        if (j) (void)j->join();
        rt.stop();
        tls_server.stop();
        check(https_ok.load(std::memory_order_acquire),
              "R1-94: HTTPS post_json_rpc_http tool header mirroring, reconnect, or RPC error parsing failed");
    }
#endif
}

} // namespace

int main()
{
    test_encode_errors_null_id_and_echoed_id();
    test_max_subscriptions_slow_overflow_and_wedged_shutdown();
    test_auth_bearer_sse_cap_and_https_client();
    test_p1_mcp_header_bijection_and_subscription_fd_sync();
    test_p2_stdio_notifications_and_non_chunked_sse();
    test_r1_94_http_and_https_tool_header_mirroring_and_single_parse();
    std::cout << "T23-V2SecurityAndHttpsRegressions PASS\n";
    return 0;
}
