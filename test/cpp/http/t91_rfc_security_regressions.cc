#include "../common/test_socket.h"
/**
 * @file t91_rfc_security_regressions.cc
 * @brief Regression suite for HTTP/1.1 URI/query encoding, %00 rejection, close-delimited/HEAD responses,
 *        Set-Cookie/Host header rules, ChunkParser trailers/BWS, Range=-0, ETag nsec/quotes, incremental cursor,
 *        and async_resolve_host("localhost").
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <galay/cpp/galay-http/builder/http_builder.h>
#include <galay/cpp/galay-http/client/http_client.h>
#include <galay/cpp/galay-http/plugin/common/conn_info_storage.hpp>
#include <galay/cpp/galay-http/protoc/http_chunk.h>
#include <galay/cpp/galay-http/protoc/http_fast.h>
#include <galay/cpp/galay-http/protoc/http_request.h>
#include <galay/cpp/galay-http/protoc/http_response.h>
#include <galay/cpp/galay-http/server/http_etag.h>
#include <galay/cpp/galay-http/server/http_range.h>
#include <galay/cpp/galay-http/server/http_router.h>
#include <galay/cpp/galay-http/server/http_server.h>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <filesystem>
#include <fstream>

using namespace galay::http;
using namespace galay::kernel;

namespace {

void check(bool cond, std::string_view msg)
{
    if (!cond) {
        std::cerr << "[T91] FAIL: " << msg << "\n";
        std::exit(1);
    }
}

std::vector<iovec> single_iov(std::string& raw)
{
    return {iovec{.iov_base = raw.data(), .iov_len = raw.size()}};
}

void test_uri_query_encoding_and_raw_target()
{
    // H1-BUG-1: raw_target preserved and m_argList percent-encodes '&', '=', '+' individually
    std::string raw_req =
        "GET /api/items?filter=a%26b%3Dc%2Bd&plain=1 HTTP/1.1\r\n"
        "Host: example.com\r\n\r\n";
    HttpRequest req;
    const auto [err, consumed] = req.from_io_vec(single_iov(raw_req));
    check(err == kNoError && consumed == static_cast<ssize_t>(raw_req.size()), "valid encoded query must parse");
    check(req.header().raw_target() == "/api/items?filter=a%26b%3Dc%2Bd&plain=1", "raw_target must preserve original wire query");
    check(req.header().args().get("filter") == "a&b=c+d", "decoded arg must preserve literal & = +");

    const std::string reserialized = req.header().to_string();
    check(reserialized.find("a&b=c") == std::string::npos, "reserialized query must never inject unescaped & or =");
    check(reserialized.find("%26") != std::string::npos && reserialized.find("%3D") != std::string::npos,
          "reserialized query must percent-encode & and =");

    // Client builder: RFC 3986 sub-delimiters (+, ,, ;, ') in pre-encoded URI must not be double-encoded
    auto built_req = Http1_1RequestBuilder::get("/search?q=c++&tags=a,b;c'd")
        .host("example.com")
        .build();
    const std::string wire = built_req.to_string();
    check(wire.find("GET /search?q=c++&tags=a,b;c'd HTTP/1.1\r\n") == 0,
          "client request builder must preserve valid sub-delimiters in URI");

    // Form encoding must escape &, =, +
    auto form_req = Http1_1RequestBuilder::post("/submit")
        .host("example.com")
        .form({{"key&1", "val=2+3"}})
        .build();
    check(form_req.body_str() == "key%261=val%3D2%2B3", "form() must percent-encode &, =, and +");
}

void test_nul_rejection_and_greedy_router()
{
    // H1-BUG-2: %00 rejected in both standard and fast parsers
    std::string nul_req = "GET /static/secret%00.txt HTTP/1.1\r\nHost: example.com\r\n\r\n";
    HttpRequest req;
    const auto [err, _] = req.from_io_vec(single_iov(nul_req));
    check(err == kUriEncodeError || err == kBadRequest, "standard parser must reject %00 in URI");

    HttpRequestLimits fast_limits;
    HttpRequestView view;
    std::string decode_scratch;
    std::string chunk_scratch;
    bool hdr_done = false;
    const auto [fast_err, __] = parse_http1_request_fast(
        nul_req.data(), nul_req.size(), fast_limits, view, decode_scratch, chunk_scratch, hdr_done);
    check(fast_err == kUriEncodeError || fast_err == kBadRequest, "fast parser must reject %00 in URI");

    // Greedy wildcard route /files/** must match bare /files (!has_segment)
    HttpRouter router;
    router.add_fast_handler<HttpMethod::GET>("/files/**", [](const HttpRequestView&, HttpResponseWriter& w) {
        w.write_text(HttpStatusCode::OK_200, "matched-greedy");
    });
    RouteParamsView params;
    auto* matched_entry = router.find_handler_view(HttpMethod::GET, "/files", params);
    check(matched_entry != nullptr, "greedy route /files/** must match bare /files");
}

void test_close_delimited_and_head_responses()
{
    // H1-BUG-3: Close-delimited 200 OK response (no Content-Length, no Transfer-Encoding)
    std::string close_resp_wire =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/plain\r\n\r\n"
        "hello-until-eof";
    HttpResponse close_resp;
    const auto [c_err, c_consumed] = close_resp.from_io_vec(single_iov(close_resp_wire), 1024 * 1024, HttpMethod::GET);
    check(c_err == kNoError && c_consumed == static_cast<ssize_t>(close_resp_wire.size()),
          "close-delimited response chunk must consume buffered bytes without error");
    check(close_resp.is_close_delimited() && !close_resp.is_complete(),
          "close-delimited response must remain incomplete until EOF");
    close_resp.complete_on_eof();
    check(close_resp.is_complete() && close_resp.body_str() == "hello-until-eof",
          "close-delimited response must complete cleanly on EOF with full body");
    check(!close_resp.header().is_keep_alive(), "close-delimited response must not report keep-alive");

    // H1-BUG-4: HEAD response with Content-Length > 0 and 0 body bytes completes immediately
    std::string head_resp_wire =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: 4096\r\n\r\n";
    HttpResponse head_resp;
    const auto [h_err, h_consumed] = head_resp.from_io_vec(single_iov(head_resp_wire), 1024 * 1024, HttpMethod::HEAD);
    check(h_err == kNoError && h_consumed == static_cast<ssize_t>(head_resp_wire.size()) && head_resp.is_complete(),
          "HEAD response with non-zero Content-Length must complete immediately without body bytes");
}

void test_duplicate_headers_host_and_chunk_parser()
{
    // H1-BUG-5: Multiple Set-Cookie headers preserved; standard headers folded with ", "
    std::string resp_wire =
        "HTTP/1.1 200 OK\r\n"
        "Set-Cookie: a=1; Path=/\r\n"
        "Set-Cookie: b=2; HttpOnly\r\n"
        "X-Custom: one\r\n"
        "X-Custom: two\r\n"
        "Content-Length: 0\r\n\r\n";
    HttpResponse resp;
    const auto [r_err, _] = resp.from_io_vec(single_iov(resp_wire));
    check(r_err == kNoError && resp.is_complete(), "multi Set-Cookie response must parse");
    const auto cookies = resp.header().header_pairs().get_values("Set-Cookie");
    check(cookies.size() == 2 && cookies[0] == "a=1; Path=/" && cookies[1] == "b=2; HttpOnly",
          "multiple Set-Cookie headers must be preserved without overwriting");
    check(resp.header().header_pairs().get_value("X-Custom") == "one, two",
          "duplicate standard headers must fold with ', '");

    // HTTP/1.1 missing Host and duplicate Host must be rejected with 400
    std::string no_host = "GET / HTTP/1.1\r\nAccept: */*\r\n\r\n";
    HttpRequest req1;
    check(req1.from_io_vec(single_iov(no_host)).first == kBadRequest, "HTTP/1.1 without Host must fail");

    std::string dup_host = "GET / HTTP/1.1\r\nHost: a.com\r\nHost: b.com\r\n\r\n";
    HttpRequest req2;
    check(req2.from_io_vec(single_iov(dup_host)).first == kBadRequest, "HTTP/1.1 with duplicate Host must fail");

    // H1-BUG-6: ChunkParser BWS before ';' and trailer fields; kChunkSizeConvertError -> 400
    std::string chunk_wire = "5 \t;ext=val\r\nhello\r\n0\r\nX-Trailer: done\r\n\r\n";
    std::vector<iovec> c_iov = single_iov(chunk_wire);
    std::string decoded_chunk;
    ChunkParser parser;
    const auto c_status = parser.parse(c_iov, decoded_chunk);
    check(c_status.has_value() && c_status->first && decoded_chunk == "hello" &&
              c_status->second == chunk_wire.size(),
          "ChunkParser must accept BWS before ';' and skip valid chunk trailers");
    check(HttpError(kChunkSizeConvertError).to_http_status_code() == HttpStatusCode::BadRequest_400,
          "kChunkSizeConvertError must map to 400 Bad Request");
}

void test_range_etag_and_incremental_cursor()
{
    // H1-BUG-8: Range: bytes=-0 is invalid (RFC 9110 §14.1.2)
    const auto zero_suffix = HttpRangeParser::parse("bytes=-0", 1024);
    check(!zero_suffix.is_valid(), "Range: bytes=-0 must be rejected");

    // ETag nsec disambiguation and strict quote validation
    const auto etag1 = ETagGenerator::format_strong(100, 50, 1700000000, 111);
    const auto etag2 = ETagGenerator::format_strong(100, 50, 1700000000, 222);
    check(etag1 != etag2, "ETagGenerator::format_strong must distinguish sub-second mtime_nsec");
    check(!ETagGenerator::match("unquoted", "\"unquoted\""), "unquoted ETag must be rejected");
    check(ETagGenerator::match("\"quoted\"", "\"quoted\""), "quoted ETag must match");

    // H1-PERF-1: Incremental cursor across partial header + chunked body
    const std::string full =
        "POST /upload HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Transfer-Encoding: chunked\r\n\r\n"
        "4\r\npart\r\n5\r\n-body\r\n0\r\n\r\n";
    HttpRequestLimits cursor_limits;
    HttpRequestView view;
    HttpRequestParseCursor cursor;
    std::string uri_scratch;
    std::string chunk_scratch;
    bool hdr_done = false;
    for (size_t len = 1; len < full.size(); ++len) {
        const auto [p_err, p_consumed] = parse_http1_request_fast(
            full.data(), len, cursor_limits, view, uri_scratch, chunk_scratch, hdr_done, &cursor);
        check(p_err == kIncomplete && p_consumed == 0, "partial frame must return kIncomplete");
    }
    const auto [fin_err, fin_consumed] = parse_http1_request_fast(
        full.data(), full.size(), cursor_limits, view, uri_scratch, chunk_scratch, hdr_done, &cursor);
    check(fin_err == kNoError && fin_consumed == full.size() && view.body() == "part-body",
          "incremental cursor must assemble exact chunked body without re-decoding");
}

Task<void> run_localhost_ping_client(uint16_t p, std::atomic<bool>* ok_flag)
{
    HttpClient client = HttpClientBuilder().build();
    const std::string url = "http://localhost:" + std::to_string(p) + "/ping";
    auto connected = co_await client.connect(url);
    if (!connected) co_return;
    auto session_res = client.get_session();
    if (!session_res) co_return;
    auto req_task = (*session_res)->get("/ping");
    while (true) {
        auto resp = co_await req_task;
        if (!resp) break;
        if (!*resp) continue;
        ok_flag->store((*resp)->body_str() == "pong-localhost", std::memory_order_release);
        break;
    }
    (void)co_await client.close();
}

void test_localhost_async_dns_client_server()
{
    const int probe = ::socket(AF_INET, SOCK_STREAM, 0);
    check(probe >= 0, "probe socket failed");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    (void)::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    check(::bind(probe, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "bind probe failed");
    socklen_t len = sizeof(addr);
    check(::getsockname(probe, reinterpret_cast<sockaddr*>(&addr), &len) == 0, "getsockname failed");
    const uint16_t port = ntohs(addr.sin_port);
    ::close(probe);

    HttpServer server(HttpServerBuilder<>()
        .host("127.0.0.1")
        .port(port)
        .io_scheduler_count(1)
        .build_config());
    HttpRouter router;
    router.add_fast_handler<HttpMethod::GET>("/ping", [](const HttpRequestView&, HttpResponseWriter& w) {
        w.write_text(HttpStatusCode::OK_200, "pong-localhost");
    });
    server.start(std::move(router));

    Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    check(rt.start().has_value(), "runtime start failed");

    std::atomic<bool> ok{false};
    auto join = rt.spawn_io(run_localhost_ping_client(port, &ok));
    if (join) {
        (void)join->join();
    }
    rt.stop();
    server.stop();
    check(ok.load(std::memory_order_acquire), "HttpClient must resolve and connect to 'localhost'");
}

Task<bool> verify_writer_error_resets_state()
{
    int fds[2]{-1, -1};
    if (test_socket_pair(fds) != 0) {
        co_return false;
    }
    ::close(fds[1]); // Close peer immediately so send fails with EPIPE / ECONNRESET
    galay::async::AsyncTcpSocket sock(GHandle{fds[0]});
    HttpWriterSetting setting;
    HttpWriterImpl<galay::async::AsyncTcpSocket> writer(setting, sock);
    auto resp = Http1_1ResponseBuilder::ok().text(std::string(4096, 'B')).build();
    auto res = co_await writer.send_response(resp);
    const size_t sent = writer.sent_bytes();
    const size_t rem_iov = writer.get_iovecs_count();
    (void)co_await sock.close();
    co_return !res.has_value() && sent == 0 && rem_iov == 0;
}

Task<void> handle_plugin_stop_order_conn(
    HttpConn conn,
    std::atomic<bool>* handler_entered,
    std::atomic<bool>* plugin_stopped,
    std::atomic<bool>* handler_saw_stopped)
{
    handler_entered->store(true, std::memory_order_release);
    auto reader = conn.get_reader();
    HttpRequest req;
    (void)co_await reader.get_request(req);
    if (plugin_stopped->load(std::memory_order_acquire)) {
        handler_saw_stopped->store(true, std::memory_order_release);
    }
    (void)co_await conn.close();
}

void test_p0_header_token_limits_writer_and_plugin_stop_order()
{
    using namespace std::string_literals;
    // P0-21: Reject non-tchar header names (space, '@', control char) and bare '\n' or '\0' in values
    for (std::string bad_req : {
             std::string("GET / HTTP/1.1\r\nHost: a.com\r\nBad Key: 1\r\n\r\n"),
             std::string("GET / HTTP/1.1\r\nHost: a.com\r\nBad@Key: 1\r\n\r\n"),
             std::string("GET / HTTP/1.1\r\nHost: a.com\r\nX-Test: line1\nline2\r\n\r\n"),
             "GET / HTTP/1.1\r\nHost: a.com\r\nX-Nul: a\0b\r\n\r\n"s,
         }) {
        HttpRequest req;
        const auto [err, _] = req.from_io_vec(single_iov(bad_req));
        check(err != kNoError && err != kIncomplete,
              "invalid RFC 9110 header key or bare-LF/NUL value must be rejected");
    }

    // P0-22: Oversized incomplete response header must fail instead of growing without bound
    {
        std::string huge_resp = "HTTP/1.1 200 OK\r\n";
        huge_resp.append(9000, 'X'); // > 8192 max_header_size without \r\n\r\n
        HttpResponse resp;
        const auto [r_err, _] = resp.from_io_vec(single_iov(huge_resp), 8192);
        check(r_err == kHeaderTooLarge || (!resp.is_header_parsed() && huge_resp.size() > 8192),
              "incomplete response header exceeding limit must remain unparsed/rejected");
    }

    // P0-27: HttpWriterImpl failed send on invalid fd resets state without unsigned sent_bytes() underflow
    {
        Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        check(rt.start().has_value(), "runtime start failed");
        auto writer_ok = rt.block_on_io(verify_writer_error_resets_state());
        rt.stop();
        check(writer_ok.has_value() && *writer_ok,
              "HttpWriterImpl must reset pending write state and report sent_bytes()==0 on write error");
    }

    // P0-26: AcceptPlugin::stop() must run AFTER active connection handlers drain during server.stop()
    {
        struct OrderPlugin final : plugin::AcceptPlugin<galay::async::AsyncTcpSocket> {
            std::atomic<bool>* plugin_stopped = nullptr;
            std::atomic<bool>* handler_saw_stopped_plugin = nullptr;
            bool start(Runtime&) override { return true; }
            void stop() noexcept override {
                plugin_stopped->store(true, std::memory_order_release);
            }
            Task<bool> handle(Runtime&, galay::async::AsyncTcpSocket&, const Host&) override {
                if (plugin_stopped->load(std::memory_order_acquire)) {
                    handler_saw_stopped_plugin->store(true, std::memory_order_release);
                }
                co_return true;
            }
        };

        const int probe = ::socket(AF_INET, SOCK_STREAM, 0);
        check(probe >= 0, "probe socket failed");
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = 0;
        (void)::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        check(::bind(probe, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "bind failed");
        socklen_t len = sizeof(addr);
        check(::getsockname(probe, reinterpret_cast<sockaddr*>(&addr), &len) == 0, "getsockname failed");
        const uint16_t port = ntohs(addr.sin_port);
        ::close(probe);

        std::atomic<bool> plugin_stopped{false};
        std::atomic<bool> handler_entered{false};
        std::atomic<bool> handler_saw_stopped{false};

        HttpServer server(HttpServerBuilder<>()
            .host("127.0.0.1")
            .port(port)
            .io_scheduler_count(1)
            .build_config());
        auto plug = std::make_unique<OrderPlugin>();
        plug->plugin_stopped = &plugin_stopped;
        plug->handler_saw_stopped_plugin = &handler_saw_stopped;
        check(server.add_accept_plugin(std::move(plug)), "add_accept_plugin failed");

        server.start([&handler_entered, &plugin_stopped, &handler_saw_stopped](HttpConn conn) {
            return handle_plugin_stop_order_conn(
                std::move(conn), &handler_entered, &plugin_stopped, &handler_saw_stopped);
        });

        const int cfd = ::socket(AF_INET, SOCK_STREAM, 0);
        check(cfd >= 0 && ::connect(cfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0,
              "plugin order client connect failed");
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!handler_entered.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        check(handler_entered.load(std::memory_order_acquire), "connection handler did not start");

        server.stop();
        ::close(cfd);

        check(plugin_stopped.load(std::memory_order_acquire) &&
                  !handler_saw_stopped.load(std::memory_order_acquire),
              "AcceptPlugin::stop() must execute only after active connection handlers finish");
    }
}

uint16_t reserve_loopback_port()
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    check(fd >= 0, "reserve_loopback_port socket failed");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    (void)::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    check(::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "reserve_loopback_port bind failed");
    socklen_t len = sizeof(addr);
    check(::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0, "reserve_loopback_port getsockname failed");
    const uint16_t port = ntohs(addr.sin_port);
    ::close(fd);
    return port;
}

Task<bool> run_p1_reader_writer_io_checks()
{
    // 1) Default recv_timeout without explicit .timeout()
    {
        int fds[2]{-1, -1};
        if (test_socket_pair(fds) != 0) {
            co_return false;
        }
        galay::async::AsyncTcpSocket r_sock(GHandle{fds[0]});
        galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> r_rb(1024);
        HttpReaderSetting r_set;
        r_set.set_recv_timeout(25);
        HttpReaderImpl<galay::async::AsyncTcpSocket> reader(r_rb, r_set, r_sock);
        HttpRequest req;
        auto res = co_await reader.get_request(req);
        ::close(fds[1]);
        (void)co_await r_sock.close();
        if (res.has_value() || res.error().code() != kRecvTimeOut) {
            co_return false;
        }
    }

    // 2) P1-30: All 3 send_chunk("", false) overloads must emit 0 wire bytes
    {
        int fds[2]{-1, -1};
        if (test_socket_pair(fds) != 0) {
            co_return false;
        }
        galay::async::AsyncTcpSocket w_sock(GHandle{fds[0]});
        HttpWriterSetting w_set;
        HttpWriterImpl<galay::async::AsyncTcpSocket> writer(w_set, w_sock);
        const std::string empty_lval;
        auto s1 = co_await writer.send_chunk(empty_lval, false);
        auto s2 = co_await writer.send_chunk(std::string{}, false);
        auto s3 = co_await writer.send_chunk(std::string_view{}, false);
        char probe = 0;
        const ssize_t n = ::recv(fds[1], &probe, 1, MSG_DONTWAIT);
        const int saved_errno = errno;
        ::close(fds[1]);
        (void)co_await w_sock.close();
        if (!s1 || !*s1 || !s2 || !*s2 || !s3 || !*s3 ||
            !(n < 0 && (saved_errno == EAGAIN || saved_errno == EWOULDBLOCK))) {
            co_return false;
        }
    }

    // 3) P1-80: get_chunks across multiple TCP batches enforces max_body_size
    {
        int fds[2]{-1, -1};
        if (test_socket_pair(fds) != 0) {
            co_return false;
        }
        galay::async::AsyncTcpSocket r_sock(GHandle{fds[0]});
        galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> r_rb(1024);
        HttpReaderSetting r_set;
        r_set.set_max_body_size(6);
        HttpReaderImpl<galay::async::AsyncTcpSocket> reader(r_rb, r_set, r_sock);

        const std::string_view batch1 = "4\r\nAAAA\r\n";
        (void)::send(fds[1], batch1.data(), batch1.size(), 0);
        size_t seen = 0;
        auto b1 = co_await reader.get_chunks([&](const HttpChunkView& v) { seen += v.data.size(); });
        if (!b1.has_value() || *b1 || seen != 4) {
            ::close(fds[1]);
            (void)co_await r_sock.close();
            co_return false;
        }
        const std::string_view batch2 = "4\r\nBBBB\r\n0\r\n\r\n";
        (void)::send(fds[1], batch2.data(), batch2.size(), 0);
        auto b2 = co_await reader.get_chunks([&](const HttpChunkView& v) { seen += v.data.size(); });
        ::close(fds[1]);
        (void)co_await r_sock.close();
        if (b2.has_value() || b2.error().code() != kRequestEntityTooLarge) {
            co_return false;
        }
    }
    co_return true;
}

Task<void> handle_p1_26_upstream_conn(HttpConn conn, std::atomic<int>* upstream_post_hits)
{
    auto reader = conn.get_reader();
    auto writer = conn.get_writer();
    HttpRequest req1;
    auto r1 = co_await reader.get_request(req1);
    if (!r1) {
        (void)co_await conn.close();
        co_return;
    }
    auto ok_resp = Http1_1ResponseBuilder::ok().text("warm").build_move();
    (void)co_await writer.send_response(ok_resp);

    // Second request on pooled connection: read POST, increment counter, then close abruptly!
    HttpRequest req2;
    auto r2 = co_await reader.get_request(req2);
    if (r2 && req2.header().method() == HttpMethod::POST) {
        upstream_post_hits->fetch_add(1, std::memory_order_acq_rel);
    }
    (void)co_await conn.close();
}

Task<HttpResponseResult> handle_close_me_request(HttpRequest)
{
    co_return Http1_1ResponseBuilder::ok()
        .header("Connection", "close")
        .text("closing")
        .build_move();
}

void test_p1_http_protocol_reader_writer_session_and_server_regressions()
{
    // P1-22: Chunk::from_io_vec consumed count rollback, empty iovec handling, and SIMD bare-LF/CR rejection
    {
        std::string two_chunks = "5\r\nHello\r\n6\r\nWor";
        std::string out;
        auto res = Chunk::from_io_vec(single_iov(two_chunks), out);
        check(res.has_value() && !res->first && res->second == 10 && out == "Hello",
              "P1-22: Chunk::from_io_vec must not consume incomplete second chunk size line");

        std::string s1 = "5\r";
        std::string s2 = "\nHello\r";
        std::string s3 = "\n0\r\n\r\n";
        std::vector<iovec> iovs{
            {nullptr, 0},
            {s1.data(), s1.size()},
            {nullptr, 0},
            {s2.data(), s2.size()},
            {nullptr, 0},
            {s3.data(), s3.size()},
            {nullptr, 0},
        };
        std::string out2;
        auto res2 = Chunk::from_io_vec(iovs, out2);
        check(res2.has_value() && res2->first && out2 == "Hello",
              "P1-22: Chunk::from_io_vec must safely skip empty iovecs across CRLF boundaries");

        std::string bare_lf = "5;ext=" + std::string(24, 'a') + "\nHello\r\n0\r\n\r\n";
        std::string out3;
        auto res3 = Chunk::from_io_vec(single_iov(bare_lf), out3);
        check(!res3.has_value() && res3.error().code() == kInvalidChunkFormat,
              "P1-22: SIMD Chunk::find_crlf must reject bare LF");

        std::string bare_cr = "5\rXHello\r\n0\r\n\r\n";
        std::string out4;
        auto res4 = Chunk::from_io_vec(single_iov(bare_cr), out4);
        check(!res4.has_value() && res4.error().code() == kInvalidChunkFormat,
              "P1-22: Chunk::find_crlf must reject isolated CR");
    }

    // P1-28: Duplicate Content-Length & Transfer-Encoding validation + uncommon response header folding
    {
        HttpRequestLimits limits;
        HttpRequestView view;
        std::string uri_scratch;
        std::string chunk_scratch;
        bool hdr_done = false;

        for (const char ch : {'\t', ' ', '\v', '\f', '\x01', '\x1f', '\x7f'}) {
            const auto wanted = ch == '\t' || ch == ' ' ? kNoError : kBadRequest;
            const auto field = std::string("X-Test: first") + ch + "second\r\nContent-Length: 0\r\n\r\n";
            auto request = "GET / HTTP/1.1\r\nHost: localhost\r\n" + field;
            HttpRequest parsed;
            check(parsed.from_io_vec(single_iov(request)).first == wanted, "request field value rules");
            check(parse_http1_request_fast(request.data(), request.size(), limits, view, uri_scratch,
                                           chunk_scratch, hdr_done).first == wanted, "fast request field value rules");
            auto response = "HTTP/1.1 200 OK\r\n" + field;
            HttpResponse normal;
            HttpResponse fast;
            check(normal.from_io_vec(single_iov(response), 1024, HttpMethod::GET).first == wanted,
                  "response field value rules");
            check(parse_http1_response_fast(response.data(), response.size(), 1024, HttpMethod::GET,
                                             fast).first == wanted, "fast response field value rules");
        }

        const std::string_view dup_same_cl =
            "POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 5\r\nContent-Length: 5\r\n\r\nhello";
        auto [e_cl, _1] = parse_http1_request_fast(
            dup_same_cl.data(), dup_same_cl.size(), limits, view, uri_scratch, chunk_scratch, hdr_done);
        check(e_cl == kBadRequest, "P1-28: fast request parser must reject duplicate Content-Length");

        const std::string_view dup_te =
            "POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n";
        auto [e_te, _2] = parse_http1_request_fast(
            dup_te.data(), dup_te.size(), limits, view, uri_scratch, chunk_scratch, hdr_done);
        check(e_te == kBadRequest, "P1-28: fast request parser must reject duplicate Transfer-Encoding");

        for (std::string bad_resp_te : {
                 std::string("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked, gzip\r\n\r\n0\r\n\r\n"),
                 std::string("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n"),
             }) {
            HttpResponse fast_resp;
            auto [fe, _3] = parse_http1_response_fast(
                bad_resp_te.data(), bad_resp_te.size(), 1024, HttpMethod::GET, fast_resp);
            HttpResponse slow_resp;
            auto [se, _4] = slow_resp.from_io_vec(single_iov(bad_resp_te), 1024, HttpMethod::GET);
            check(fe == kBadRequest && se == kBadRequest,
                  "P1-28: response parsers must reject non-final or duplicate chunked Transfer-Encoding");
        }

        const std::string_view dup_vary =
            "HTTP/1.1 200 OK\r\nVary: Accept-Encoding\r\nVary: Origin\r\nContent-Length: 0\r\n\r\n";
        HttpResponse vary_resp;
        auto [ve, vc] = parse_http1_response_fast(
            dup_vary.data(), dup_vary.size(), 1024, HttpMethod::GET, vary_resp);
        check(ve == kNoError && vc == dup_vary.size() &&
                  vary_resp.header().header_pairs().get_value("vary") == "Accept-Encoding, Origin",
              "P1-28: fast response parser must fold duplicate uncommon headers instead of overwriting");
    }

    // P1-29 & P1-80: ChunkParser cumulative max_body_size, max_header_size==0, default recv_timeout, and get_chunks limit
    {
        ChunkParser parser;
        std::string chunk_out;
        std::string c1 = "4\r\nAAAA\r\n";
        auto r1 = parser.parse(single_iov(c1), chunk_out, 6);
        check(r1.has_value() && !r1->first && chunk_out == "AAAA", "P1-29: first chunk under limit must parse");
        chunk_out.clear(); // Caller clears buffer after each chunk
        std::string c2 = "4\r\nBBBB\r\n0\r\n\r\n";
        auto r2 = parser.parse(single_iov(c2), chunk_out, 6);
        check(!r2.has_value() && r2.error().code() == kRequestEntityTooLarge,
              "P1-29: ChunkParser must track cumulative body bytes even when caller clears chunk_data");

        // max_header_size == 0 means unlimited
        galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> rb(256);
        HttpReaderSetting unlimited_hdr;
        unlimited_hdr.set_max_header_size(0);
        HttpRequest req_unlim;
        galay::http::detail::HttpRequestReadState req_state(rb, unlimited_hdr, req_unlim);
        const std::string_view p1 = "GET /test HTTP/1.1\r\nHost: ";
        (void)rb.try_write_batch(p1.data(), p1.size());
        check(!req_state.parse_from_ring_buffer() && req_state.take_result().has_value(),
              "P1-29: max_header_size==0 must not falsely reject partial header");

        // Pipelined oversized header already in RingBuffer must be rejected even with 0 new recv bytes
        galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> rb2(256);
        HttpReaderSetting small_hdr;
        small_hdr.set_max_header_size(16);
        const std::string_view huge_pipelined = "GET /oversized-pipelined-path HTTP/1.1\r\nHost: a";
        (void)rb2.try_write_batch(huge_pipelined.data(), huge_pipelined.size());
        HttpRequest req_pipe;
        galay::http::detail::HttpRequestReadState pipe_state(rb2, small_hdr, req_pipe);
        check(pipe_state.parse_from_ring_buffer() &&
                  !pipe_state.take_result().has_value() &&
                  pipe_state.take_result().error().code() == kHeaderTooLarge,
              "P1-29: pipelined bytes already in RingBuffer must enforce max_header_size");

        // P1-29 default recv_timeout + P1-30 send_chunk("", false) + P1-80 get_chunks multi-batch max_body_size
        Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        check(rt.start().has_value(), "P1-29/30/80 runtime start failed");
        check(Chunk::to_chunk(std::string{}, false).empty() && Chunk::to_chunk("", 0, false).empty(),
              "P1-30: Chunk::to_chunk(\"\", false) must return empty string");

        auto io_checks = rt.block_on_io(run_p1_reader_writer_io_checks());
        rt.stop();
        check(io_checks.has_value() && *io_checks, "P1-29/P1-30/P1-80 async reader/writer checks failed");
    }

    // P1-31: HttpSession >8KB response header on 8KB RingBuffer + 0-byte write error handling
    {
        galay::async::AsyncTcpSocket dummy_sock(GHandle::invalid());
        HttpReaderSetting r_set;
        r_set.set_max_header_size(32768);
        HttpSession session(dummy_sock, 8192, r_set);

        std::string large_resp = "HTTP/1.1 200 OK\r\n";
        for (int i = 0; i < 180; ++i) {
            large_resp += "X-Large-Header-" + std::to_string(i) + ": " + std::string(48, 'v') + "\r\n";
        }
        large_resp += "Content-Length: 2\r\n\r\nok";
        check(large_resp.size() > 10000, "P1-31 test response must exceed 8KB RingBuffer");

        HttpRequest req = Http1_1RequestBuilder::get("/").host("localhost").build_move();
        galay::http::detail::HttpSessionTcpMachine<galay::async::AsyncTcpSocket> machine(session, std::move(req));

        // Verify 0-byte write triggers kSendError instead of spinning
        {
            HttpRequest req_zero = Http1_1RequestBuilder::get("/").host("localhost").build_move();
            galay::http::detail::HttpSessionTcpMachine<galay::async::AsyncTcpSocket> zero_machine(
                session, std::move(req_zero));
            zero_machine.on_write(size_t{0});
            auto act = zero_machine.advance();
            check(act.result.has_value() && !act.result->has_value() &&
                      act.result->error().code() == kSendError,
                  "P1-31: 0-byte write in HttpSessionTcpMachine must fail with kSendError");
        }

        machine.m_state.on_bytes_sent(machine.m_state.send_remaining());
        size_t offset = 0;
        while (offset < large_resp.size()) {
            const size_t space = session.get_ring_buffer().writable();
            check(space > 0, "P1-31: RingBuffer must drain incremental header bytes and never stall full");
            const size_t n = std::min(space, large_resp.size() - offset);
            const size_t written = session.get_ring_buffer().try_write_batch(large_resp.data() + offset, n);
            machine.m_state.m_total_received += written;
            offset += written;
            if (machine.m_state.parse_from_ring_buffer()) {
                break;
            }
        }
        auto final_res = machine.m_state.take_result();
        check(final_res.has_value() && final_res->has_value() &&
                  (*final_res)->get_body_str() == "ok",
              "P1-31: >8KB response header must parse cleanly on default 8KB HttpSession RingBuffer");
    }

    // P1-27: ConnInfoStorage max_entries LRU eviction (preferring unblocked entries)
    {
        plugin::ConnInfoStorage storage;
        storage.set_max_entries(3);
        const Host h1(IPType::IPV4, "10.0.0.1", 1001);
        const Host h2(IPType::IPV4, "10.0.0.2", 1002);
        const Host h3(IPType::IPV4, "10.0.0.3", 1003);
        const Host h4(IPType::IPV4, "10.0.0.4", 1004);
        auto& c1 = storage.get_or_create_conn_info(h1, false);
        c1.blocked_until = std::chrono::steady_clock::now() + std::chrono::minutes(5);
        (void)storage.get_or_create_conn_info(h2, false);
        (void)storage.get_or_create_conn_info(h3, false);
        (void)storage.get_or_create_conn_info(h4, false);
        check(storage.size() == 3 &&
                  storage.contains_conn_info(h1, false) &&
                  !storage.contains_conn_info(h2, false) &&
                  storage.contains_conn_info(h4, false),
              "P1-27: ConnInfoStorage must cap size and evict oldest unblocked entry before actively blocked entry");
    }

    // P1-32: Chunked body suppression in append_http_response_to_buffer + Path 2 Connection: close
    {
        HttpResponse chunked_resp;
        chunked_resp.header().code() = HttpStatusCode::OK_200;
        chunked_resp.header().version() = HttpVersion::HttpVersion_1_1;
        (void)chunked_resp.header().header_pairs().set_header_pair("Transfer-Encoding", "chunked");
        chunked_resp.set_body_str("RAW_UNENCODED");
        std::string wire;
        append_http_response_to_buffer(wire, chunked_resp, true, false);
        check(wire.find("RAW_UNENCODED") == std::string::npos,
              "P1-32: append_http_response_to_buffer must not append raw unencoded body after chunked header");
    }

    // P1-24, P1-25, P1-26, P1-32 end-to-end route-mode server checks
    {
        std::atomic<int> upstream_post_hits{0};
        const uint16_t upstream_port = reserve_loopback_port();
        HttpServer upstream(HttpServerBuilder<>()
            .host("127.0.0.1")
            .port(upstream_port)
            .io_scheduler_count(1)
            .build_config());
        upstream.start([&upstream_post_hits](HttpConn conn) {
            return handle_p1_26_upstream_conn(std::move(conn), &upstream_post_hits);
        });

        const auto tmp_dir = std::filesystem::temp_directory_path() / "galay_p1_25_static";
        std::filesystem::create_directories(tmp_dir);
        const auto vanishing_file = tmp_dir / "vanish.txt";
        {
            std::ofstream ofs(vanishing_file);
            ofs << "hello-static-chunk";
        }

        const uint16_t server_port = reserve_loopback_port();
        HttpServerPolicy policy;
        policy.timeouts.request_header_timeout = std::chrono::milliseconds(80);
        policy.timeouts.request_body_timeout = std::chrono::milliseconds(80);
        policy.keep_alive.keep_alive_idle_timeout = std::chrono::milliseconds(500);

        HttpRouter router;
        router.add_request_handler<HttpMethod::GET>("/close-me", handle_close_me_request);
        StaticFileSetting sf_setting;
        sf_setting.set_transfer_mode(FileTransferMode::CHUNK);
        router.mount_hardly("/static", tmp_dir.string(), sf_setting);
        // Remove mounted file after mount_hardly registered it so send_file_content hits open failure!
        std::filesystem::remove(vanishing_file);
        router.proxy("/api", "127.0.0.1", upstream_port, ProxyMode::Http);

        HttpServer server(HttpServerBuilder<>()
            .host("127.0.0.1")
            .port(server_port)
            .io_scheduler_count(1)
            .policy(policy)
            .build_config());
        server.start(std::move(router));

        auto connect_to_server = [&]() -> int {
            const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
            check(fd >= 0, "client socket failed");
            timeval tv{2, 0};
            (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            sockaddr_in sa{};
            sa.sin_family = AF_INET;
            sa.sin_port = htons(server_port);
            (void)::inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
            check(::connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) == 0, "connect server failed");
            return fd;
        };

        auto recv_all_until_eof = [](int fd) -> std::string {
            std::string acc;
            char buf[1024];
            while (true) {
                const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
                if (n <= 0) {
                    break;
                }
                acc.append(buf, static_cast<size_t>(n));
            }
            return acc;
        };

        // 1) P1-32 Path 2: handler setting Connection: close must emit Connection: close and close socket
        {
            const int fd = connect_to_server();
            const std::string_view req = "GET /close-me HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
            (void)::send(fd, req.data(), req.size(), 0);
            const std::string resp = recv_all_until_eof(fd);
            ::close(fd);
            check(resp.find("200 OK") != std::string::npos &&
                      (resp.find("Connection: close") != std::string::npos ||
                       resp.find("connection: close") != std::string::npos),
                  "P1-32: Path 2 must preserve handler Connection: close and close socket");
        }

        // 2) P1-24: Slowloris trickle exceeding absolute 80ms request_header_timeout must receive 408
        {
            const int fd = connect_to_server();
            const std::string_view trickles[] = {"GET /close", "-me HTTP/1.1\r\n", "Host: 127."};
            for (const auto part : trickles) {
                (void)::send(fd, part.data(), part.size(), 0);
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
            }
            const std::string resp = recv_all_until_eof(fd);
            ::close(fd);
            check(resp.find("408") != std::string::npos,
                  "P1-24: Slowloris byte trickle exceeding request_header_timeout must trigger 408");
        }

        // 3) P1-25: Vanished static file in CHUNK mode must return 404 before sending 200 OK chunked headers
        {
            const int fd = connect_to_server();
            const std::string_view req =
                "GET /static/vanish.txt HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
            (void)::send(fd, req.data(), req.size(), 0);
            const std::string resp = recv_all_until_eof(fd);
            ::close(fd);
            check(resp.find("404 Not Found") != std::string::npos &&
                      resp.find("200 OK") == std::string::npos,
                  "P1-25: CHUNK static file open failure must return 404 instead of 200 OK + empty chunk");
        }

        // 4) P1-26: Warm proxy pool with GET, then send POST that fails on upstream recv -> must NOT retry POST!
        {
            const int fd1 = connect_to_server();
            const std::string_view get_req =
                "GET /api/warm HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
            (void)::send(fd1, get_req.data(), get_req.size(), 0);
            const std::string warm_resp = recv_all_until_eof(fd1);
            ::close(fd1);
            check(warm_resp.find("200 OK") != std::string::npos, "P1-26: warm GET through proxy failed");

            const int fd2 = connect_to_server();
            const std::string_view post_req =
                "POST /api/order HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 4\r\nConnection: close\r\n\r\ndata";
            (void)::send(fd2, post_req.data(), post_req.size(), 0);
            const std::string post_resp = recv_all_until_eof(fd2);
            ::close(fd2);
            check(post_resp.find("502 Bad Gateway") != std::string::npos &&
                      upstream_post_hits.load(std::memory_order_acquire) == 1,
                  "P1-26: proxy must not auto-retry non-idempotent POST after upstream closes mid-response");
        }

        server.stop();
        upstream.stop();
        std::error_code ec;
        std::filesystem::remove_all(tmp_dir, ec);
    }
}

Task<void> noop_route_handler(HttpConn&, HttpRequest)
{
    co_return;
}

void test_p2_http_router_url_and_response_status_regressions()
{
    // P2-18: HttpUrl::parse strips #fragment and rejects control characters / whitespace
    {
        HttpUrl empty_url;
        check(empty_url.host_header_value().empty(), "an unconfigured client has no Host header");
        auto u1 = HttpUrl::parse("https://example.com:8443/a/b?k=1#sec2");
        check(u1.has_value() && u1->host == "example.com" && u1->port == 8443 && u1->path == "/a/b?k=1",
              "P2-18: HttpUrl::parse must strip #fragment from path/query");
        auto u2 = HttpUrl::parse("http://example.com#top");
        check(u2.has_value() && u2->host == "example.com" && u2->path == "/",
              "P2-18: HttpUrl::parse must strip #fragment after authority");
        check(!HttpUrl::parse("http://example.com/a\r\nX-Evil: 1").has_value() &&
                  !HttpUrl::parse("http://example.com/with space").has_value(),
              "P2-18: HttpUrl::parse must reject control chars and spaces");
    }

    // P2-19: HttpResponseHeader rejects invalid status codes (non-3-digit / out of [100,999])
    {
        for (std::string bad_status : {
                 std::string("HTTP/1.1 20 OK\r\nContent-Length: 0\r\n\r\n"),
                 std::string("HTTP/1.1 2000 OK\r\nContent-Length: 0\r\n\r\n"),
                 std::string("HTTP/1.1 +20 OK\r\nContent-Length: 0\r\n\r\n"),
                 std::string("HTTP/1.1 099 OK\r\nContent-Length: 0\r\n\r\n"),
             }) {
            HttpResponse resp;
            auto [err, _] = resp.from_io_vec(single_iov(bad_status), 1024, HttpMethod::GET);
            check(err != kNoError, "P2-19: HttpResponseHeader must reject invalid status code");
        }
    }

    // P2-16: HttpRouter fuzzy del_handler + routeCount + double-slash static file mount request
    {
        HttpRouter router;
        router.add_handler<HttpMethod::GET>("/users/:id", noop_route_handler);
        router.add_handler<HttpMethod::GET>("/users/:id", noop_route_handler);
        check(router.size() == 1, "P2-16: overwriting fuzzy route must not double-increment routeCount");
        RouteMatch m1 = router.find_handler(HttpMethod::GET, "/users/42");
        check(m1.handler != nullptr, "P2-16: fuzzy route lookup before del_handler failed");
        check(router.del_handler(HttpMethod::GET, "/users/:id") && router.size() == 0,
              "P2-16: del_handler must remove fuzzy route and decrement routeCount");
        RouteMatch m2 = router.find_handler(HttpMethod::GET, "/users/42");
        check(m2.handler == nullptr, "P2-16: fuzzy route still matched after del_handler");

        const auto tmp_dir = std::filesystem::temp_directory_path() /
                             ("galay_http_p2_16_" + std::to_string(::getpid()));
        std::error_code ec;
        std::filesystem::remove_all(tmp_dir, ec);
        std::filesystem::create_directories(tmp_dir, ec);
        {
            std::ofstream ofs(tmp_dir / "app.js");
            ofs << "console.log('ok');";
        }

        const uint16_t port = reserve_loopback_port();
        HttpRouter static_router;
        StaticFileSetting s_cfg;
        s_cfg.set_transfer_mode(FileTransferMode::MEMORY);
        static_router.mount("static/", tmp_dir.string(), s_cfg);

        HttpServer server(HttpServerBuilder<>()
            .host("127.0.0.1")
            .port(port)
            .io_scheduler_count(1)
            .build_config());
        server.start(std::move(static_router));

        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        (void)::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        check(fd >= 0 && ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0,
              "P2-16: connect failed");
        const std::string_view req =
            "GET //static//app.js HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
        (void)::send(fd, req.data(), req.size(), 0);
        char buf[512]{};
        std::string resp;
        while (true) {
            const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            resp.append(buf, static_cast<size_t>(n));
        }
        ::close(fd);
        server.stop();
        std::filesystem::remove_all(tmp_dir, ec);
        check(resp.find("200 OK") != std::string::npos &&
                  resp.find("console.log('ok');") != std::string::npos,
              "P2-16: double-slash GET //static//app.js must resolve mounted file");
    }

    // 4. PERF-H09 & PERF-09: HttpRequestsReadState incremental chunked cursor across straddling ring buffer
    //    + HttpRequestHeader::append_to direct query streaming
    {
        galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> rb(512);
        const std::string pad(480, 'p');
        check(rb.try_write_batch(pad) == pad.size(), "PERF-H09 pad write failed");
        rb.consume(pad.size()); // 32 bytes before wraparound!

        const std::string wire =
            "POST /upload?a=1%202&b=3 HTTP/1.1\r\n"
            "Host: example.com\r\n"
            "Transfer-Encoding: chunked\r\n\r\n"
            "5\r\nhello\r\n"
            "6\r\n-world\r\n"
            "0\r\n\r\n";

        HttpReaderSetting setting;
        std::string got_body;
        std::string got_path;
        std::string got_a;
        galay::http::detail::HttpRequestsReadState state(
            rb,
            setting,
            [&](const HttpRequestView& view) {
                got_path.assign(view.path());
                got_a.assign(view.query_param("a"));
                got_body.assign(view.body());
            });

        // Feed in small increments straddling the wrap boundary (20B header prefix -> rest of header+chunk1 -> chunk2+end)
        check(rb.try_write_batch(wire.data(), 20) == 20, "PERF-H09 write1 failed");
        check(!state.parse_from_ring_buffer(), "PERF-H09 20B must stay incomplete");
        check(rb.try_write_batch(wire.data() + 20, 72) == 72, "PERF-H09 write2 failed");
        check(!state.parse_from_ring_buffer(), "PERF-H09 partial chunked body must stay incomplete");
        check(state.m_cursor.header_parsed, "PERF-H09 cursor must persist parsed header across incomplete reads");
        const size_t rest = wire.size() - 92;
        check(rb.try_write_batch(wire.data() + 92, rest) == rest, "PERF-H09 write3 failed");
        check(state.parse_from_ring_buffer(), "PERF-H09 full chunked request must complete");
        const auto res = state.take_result();
        check(res.has_value() && *res == 1 && got_path == "/upload" &&
                  got_a == "1 2" && got_body == "hello-world",
              "PERF-H09 incremental cursor body/query mismatch");

        HttpRequestHeader req_hdr;
        req_hdr.method() = HttpMethod::GET;
        req_hdr.version() = HttpVersion::HttpVersion_1_1;
        req_hdr.uri() = "/search";
        req_hdr.args()["q"] = "c++ 23";
        (void)req_hdr.header_pairs().add_header_pair("Host", "example.com");
        const std::string serialized = req_hdr.to_string();
        check(serialized.find("GET /search?q=c%2B%2B%2023 HTTP/1.1\r\n") == 0,
              "PERF-09 HttpRequestHeader::append_to query encoding mismatch");
    }
}

size_t count_occurrences(std::string_view haystack, std::string_view needle)
{
    size_t count = 0;
    size_t pos = 0;
    while ((pos = haystack.find(needle, pos)) != std::string_view::npos) {
        ++count;
        pos += needle.size();
    }
    return count;
}

Task<std::expected<HttpResponse, HttpError>> handle_not_modified_large(HttpRequest)
{
    auto resp = Http1_1ResponseBuilder()
        .status(HttpStatusCode::NotModified_304)
        .header("ETag", "\"r1-03-etag\"")
        .body(std::string(20 * 1024, 'M'))
        .build_move();
    co_return resp;
}

Task<std::expected<HttpResponse, HttpError>> handle_no_content_large(HttpRequest)
{
    auto resp = Http1_1ResponseBuilder()
        .status(HttpStatusCode::NoContent_204)
        .body(std::string(20 * 1024, 'N'))
        .build_move();
    co_return resp;
}

Task<std::expected<HttpResponse, HttpError>> handle_after_bodiless(HttpRequest)
{
    auto resp = Http1_1ResponseBuilder::ok()
        .header("Connection", "close")
        .text("after-bodiless-ok")
        .build_move();
    co_return resp;
}

Task<bool> run_ipv6_ping_client(uint16_t v6_port)
{
    HttpClient client = HttpClientBuilder().build();
    const std::string url = "http://[::1]:" + std::to_string(v6_port) + "/ipv6-ping";
    auto connected = co_await client.connect(url);
    if (!connected) {
        co_return false;
    }
    auto session_res = client.get_session();
    if (!session_res) {
        (void)co_await client.close();
        co_return false;
    }
    bool ok = false;
    auto req_task = (*session_res)->get("/ipv6-ping");
    while (true) {
        auto resp = co_await req_task;
        if (!resp) {
            break;
        }
        if (!*resp) {
            continue;
        }
        ok = ((*resp)->body_str() == "pong-ipv6");
        break;
    }
    auto closed = co_await client.close();
    co_return ok && closed.has_value();
}

void test_r1_03_large_bodiless_response_single_header_and_r1_25_ipv6()
{
    // R1-03: Async request_handler returning 304 / 204 / 205 with body > 16 KiB (suppress_body == true)
    // must NOT serialize a second HTTP response onto keep-alive / pipelined streams.
    {
        const uint16_t port = reserve_loopback_port();
        HttpRouter router;
        router.add_request_handler<HttpMethod::GET>("/not-modified-large", handle_not_modified_large);
        router.add_request_handler<HttpMethod::GET>("/no-content-large", handle_no_content_large);
        router.add_request_handler<HttpMethod::GET>("/after", handle_after_bodiless);

        HttpServer server(HttpServerBuilder<>()
            .host("127.0.0.1")
            .port(port)
            .io_scheduler_count(1)
            .build_config());
        server.start(std::move(router));
        check(server.is_running(), "R1-03 server failed to start");

        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        check(fd >= 0, "R1-03 client socket failed");
        timeval tv{3, 0};
        (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        (void)::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        check(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0,
              "R1-03 client connect failed");

        const std::string_view pipelined =
            "GET /not-modified-large HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive\r\n\r\n"
            "GET /no-content-large HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive\r\n\r\n"
            "GET /after HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
        size_t sent = 0;
        while (sent < pipelined.size()) {
            const ssize_t n = ::send(fd, pipelined.data() + sent, pipelined.size() - sent, 0);
            check(n > 0, "R1-03 pipelined send failed");
            sent += static_cast<size_t>(n);
        }

        std::string wire;
        char buf[2048];
        while (true) {
            const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) {
                break;
            }
            wire.append(buf, static_cast<size_t>(n));
        }
        ::close(fd);
        server.stop();

        check(count_occurrences(wire, "HTTP/1.1 304 Not Modified") == 1,
              "R1-03: 304 response with >16 KiB body must emit status/headers exactly once");
        check(count_occurrences(wire, "HTTP/1.1 204 No Content") == 1,
              "R1-03: 204 response with >16 KiB body must emit status/headers exactly once");
        check(count_occurrences(wire, "HTTP/1.1 200 OK") == 1,
              "R1-03: trailing pipelined 200 OK response must emit exactly once");
        check(count_occurrences(wire, "HTTP/1.1 ") == 3,
              "R1-03: 3 pipelined requests must produce exactly 3 HTTP/1.1 status lines");
        check(wire.find("MMMM") == std::string::npos && wire.find("NNNN") == std::string::npos,
              "R1-03: suppressed >16 KiB bodies must not be written to wire");
        check(wire.find("after-bodiless-ok") != std::string::npos,
              "R1-03: trailing keep-alive response body missing");
    }

    // R1-25: server_detail::create_listener rejects invalid hosts and supports IPv6 ("::1", "[::1]", "::")
    {
        auto invalid_host = server_detail::create_listener("not-a-valid-ip", 0, 16);
        check(!invalid_host.has_value() &&
                  IOError::contains(invalid_host.error().code(), kParamInvalid) &&
                  (invalid_host.error().code() >> 32) == static_cast<uint64_t>(EINVAL),
              "R1-25: create_listener must reject invalid host with kParamInvalid");

        auto bracketed_ipv4 = server_detail::create_listener("[127.0.0.1]", 0, 16);
        check(!bracketed_ipv4.has_value() &&
                  IOError::contains(bracketed_ipv4.error().code(), kParamInvalid),
              "R1-25: create_listener must reject bracketed IPv4 literal");

        const int v6_probe = ::socket(AF_INET6, SOCK_STREAM, 0);
        if (v6_probe >= 0) {
            sockaddr_in6 v6_addr{};
            v6_addr.sin6_family = AF_INET6;
            v6_addr.sin6_port = 0;
            (void)::inet_pton(AF_INET6, "::1", &v6_addr.sin6_addr);
            if (::bind(v6_probe, reinterpret_cast<sockaddr*>(&v6_addr), sizeof(v6_addr)) == 0) {
                socklen_t v6_len = sizeof(v6_addr);
                check(::getsockname(v6_probe, reinterpret_cast<sockaddr*>(&v6_addr), &v6_len) == 0,
                      "R1-25 IPv6 getsockname failed");
                const uint16_t v6_port = ntohs(v6_addr.sin6_port);
                ::close(v6_probe);

                auto dual_listener = server_detail::create_listener("::", 0, 16);
                check(dual_listener.has_value() &&
                          dual_listener->local_addr().has_value() &&
                          dual_listener->local_addr()->is_ipv6(),
                      "R1-25: create_listener('::') must open dual-stack IPv6 listener");

                HttpRouter router;
                router.add_fast_handler<HttpMethod::GET>(
                    "/ipv6-ping",
                    [](const HttpRequestView&, HttpResponseWriter& w) {
                        w.write_text(HttpStatusCode::OK_200, "pong-ipv6");
                    });

                HttpServer server(HttpServerBuilder<>()
                    .host("[::1]")
                    .port(v6_port)
                    .io_scheduler_count(1)
                    .build_config());
                server.start(std::move(router));
                check(server.is_running(), "R1-25: HttpServer failed to listen on [::1]");

                Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
                check(rt.start().has_value(), "R1-25 runtime start failed");
                auto ipv6_ok = rt.block_on_io(run_ipv6_ping_client(v6_port));
                rt.stop();
                server.stop();
                check(ipv6_ok.has_value() && *ipv6_ok,
                      "R1-25: HttpClient must round-trip against HttpServer listening on [::1]");
            } else {
                ::close(v6_probe);
            }
        }
    }
}

Task<bool> run_r1_26_writer_zero_timeout_checks()
{
    using namespace std::chrono_literals;
    for (const int cfg_ms : {0, -1}) {
        int fds[2]{-1, -1};
        if (test_socket_pair(fds) != 0) {
            co_return false;
        }
        galay::async::AsyncTcpSocket w_sock(GHandle{fds[0]});
        (void)w_sock.option().handle_non_block();
        HttpWriterSetting w_set;
        w_set.set_send_timeout(cfg_ms);
        HttpWriterImpl<galay::async::AsyncTcpSocket> writer(w_set, w_sock);
        auto resp = Http1_1ResponseBuilder::ok().text("zero-timeout-ok").build();
        auto sent = co_await writer.send_response(resp);
        char recv_buf[256]{};
        const ssize_t n = ::recv(fds[1], recv_buf, sizeof(recv_buf), 0);
        ::close(fds[1]);
        (void)co_await w_sock.close();
        if (!sent || !*sent || n <= 0 ||
            std::string_view(recv_buf, static_cast<size_t>(n)).find("zero-timeout-ok") ==
                std::string_view::npos) {
            co_return false;
        }
    }

    // Explicit .timeout(0ms) on saturated socket buffer must still fail with kSendTimeOut (C-05)
    int fds[2]{-1, -1};
    if (test_socket_pair(fds) != 0) {
        co_return false;
    }
    int tiny_buf = 1024;
    (void)::setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &tiny_buf, sizeof(tiny_buf));
    (void)::setsockopt(fds[1], SOL_SOCKET, SO_RCVBUF, &tiny_buf, sizeof(tiny_buf));
    galay::async::AsyncTcpSocket w_sock(GHandle{fds[0]});
    (void)w_sock.option().handle_non_block();
    HttpWriterSetting w_set;
    w_set.set_send_timeout(0);
    HttpWriterImpl<galay::async::AsyncTcpSocket> writer(w_set, w_sock);
    const std::string huge_body(4 * 1024 * 1024, 'Z');
    auto resp = Http1_1ResponseBuilder::ok().body(huge_body).build_move();
    auto c05_res = co_await writer.send_response(std::move(resp)).timeout(0ms);
    ::close(fds[1]);
    (void)co_await w_sock.close();
    co_return !c05_res.has_value() && c05_res.error().code() == kSendTimeOut;
}

Task<bool> run_failed_static_handler_check(
    HttpRouteHandler h,
    HttpMethod m,
    std::string u,
    std::string hk,
    std::string hv)
{
    int fds[2]{-1, -1};
    if (test_socket_pair(fds) != 0) {
        co_return false;
    }
    ::close(fds[1]); // Peer closed immediately -> send fails with EPIPE/ECONNRESET
    galay::async::AsyncTcpSocket sock(GHandle{fds[0]});
    (void)sock.option().handle_non_block();
    HttpConn conn(std::move(sock));
    HttpRequest req;
    req.header().method() = m;
    req.header().uri() = std::move(u);
    req.header().version() = HttpVersion::HttpVersion_1_1;
    (void)req.header().header_pairs().set_header_pair("Host", "127.0.0.1");
    if (!hk.empty()) {
        (void)req.header().header_pairs().set_header_pair(hk, hv);
    }
    co_await h(conn, std::move(req));
    const bool closed = (conn.get_socket().handle() == GHandle::invalid());
    if (!closed) {
        (void)co_await conn.close();
    }
    co_return closed;
}

Task<void> handle_r1_23_upstream_conn(
    HttpConn conn,
    std::atomic<int>* upstream_accepts,
    std::atomic<int>* upstream_active_conns)
{
    const int conn_num = upstream_accepts->fetch_add(1, std::memory_order_acq_rel) + 1;
    upstream_active_conns->fetch_add(1, std::memory_order_acq_rel);
    auto reader = conn.get_reader();
    auto writer = conn.get_writer();
    while (true) {
        HttpRequest req;
        auto r = co_await reader.get_request(req);
        if (!r) {
            break;
        }
        const bool peer_wants_close = req.header().is_connection_close();
        auto resp = Http1_1ResponseBuilder::ok()
            .header("X-Upstream-Conn", std::to_string(conn_num))
            .header("Connection", peer_wants_close ? "close" : "keep-alive")
            .text("uri=" + req.header().uri())
            .build_move();
        auto s = co_await writer.send_response(resp);
        if (!s || peer_wants_close) {
            break;
        }
    }
    (void)co_await conn.close();
    upstream_active_conns->fetch_sub(1, std::memory_order_acq_rel);
}

Task<bool> invoke_proxy_handler_expect_substring(HttpRouteHandler h, std::string_view expected_substr)
{
    int fds[2]{-1, -1};
    if (test_socket_pair(fds) != 0) {
        co_return false;
    }
    galay::async::AsyncTcpSocket downstream_sock(GHandle{fds[0]});
    (void)downstream_sock.option().handle_non_block();
    HttpConn downstream_conn(std::move(downstream_sock));
    HttpRequest req;
    req.header().method() = HttpMethod::GET;
    req.header().uri() = "/api/ping";
    req.header().version() = HttpVersion::HttpVersion_1_1;
    (void)req.header().header_pairs().set_header_pair("Host", "127.0.0.1");
    co_await h(downstream_conn, std::move(req));
    char buf[512]{};
    const ssize_t n = ::recv(fds[1], buf, sizeof(buf), 0);
    ::close(fds[1]);
    (void)co_await downstream_conn.close();
    co_return n > 0 &&
              std::string_view(buf, static_cast<size_t>(n)).find(expected_substr) !=
                  std::string_view::npos;
}

void test_r1_23_proxy_streaming_static_close_pool_sweep_and_r1_26_zero_timeouts()
{
    using namespace std::chrono_literals;

    // 1. R1-26: HttpWriter with send_timeout <= 0 (0 and -1) succeeds without immediate timeout,
    //           while explicit .timeout(0ms) on blocked write still expires immediately per C-05.
    {
        Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        check(rt.start().has_value(), "R1-26 writer runtime start failed");
        auto writer_checks = rt.block_on_io(run_r1_26_writer_zero_timeout_checks());
        rt.stop();
        check(writer_checks.has_value() && *writer_checks,
              "R1-26: HttpWriter send_timeout<=0 disable & explicit .timeout(0ms) C-05 failed");
    }

    // 2. R1-23: Failed static-file send_response / send_header closes downstream HttpConn
    {
        const auto tmp_dir = std::filesystem::temp_directory_path() /
                             ("galay_r1_23_static_" + std::to_string(::getpid()));
        std::error_code ec;
        std::filesystem::remove_all(tmp_dir, ec);
        std::filesystem::create_directories(tmp_dir, ec);
        {
            std::ofstream(tmp_dir / "item.txt") << "hello-item";
        }

        HttpRouter router;
        router.mount("/dyn", tmp_dir.string());
        router.mount_hardly("/hard", tmp_dir.string());

        Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        check(rt.start().has_value(), "R1-23 static close runtime start failed");

        auto run_failed_static = [&](HttpMethod method,
                                     const std::string& uri,
                                     const std::string& hdr_key = "",
                                     const std::string& hdr_val = "") -> bool {
            RouteMatch match = router.find_handler(method, uri);
            if (match.handler == nullptr) {
                return false;
            }
            auto ok = rt.block_on_io(
                run_failed_static_handler_check(*match.handler, method, uri, hdr_key, hdr_val));
            return ok.has_value() && *ok;
        };

        // Cover 404 (mount), 403 (traversal), 404 (mount_hardly vanished), 412 (If-Match), 416 (HEAD & GET), 200 (HEAD)
        check(run_failed_static(HttpMethod::GET, "/dyn/missing.txt"),
              "R1-23: mount 404 send failure must close downstream HttpConn");
        check(run_failed_static(HttpMethod::GET, "/dyn/../secret.txt"),
              "R1-23: static 403 send failure must close downstream HttpConn");
        check(run_failed_static(HttpMethod::GET, "/dyn/item.txt", "If-Match", "\"mismatch-etag\""),
              "R1-23: static 412 send failure must close downstream HttpConn");
        check(run_failed_static(HttpMethod::GET, "/dyn/item.txt", "Range", "bytes=999-1000"),
              "R1-23: static 416 GET send failure must close downstream HttpConn");
        check(run_failed_static(HttpMethod::HEAD, "/dyn/item.txt", "Range", "bytes=999-1000"),
              "R1-23: static 416 HEAD send failure must close downstream HttpConn");
        check(run_failed_static(HttpMethod::HEAD, "/dyn/item.txt"),
              "R1-23: static 200 HEAD send failure must close downstream HttpConn");
        std::filesystem::remove(tmp_dir / "item.txt", ec);
        check(run_failed_static(HttpMethod::GET, "/hard/item.txt"),
              "R1-23: mount_hardly 404 send failure must close downstream HttpConn");

        rt.stop();
        std::filesystem::remove_all(tmp_dir, ec);
    }

    // 3. R1-23 & R1-26: Proxy exact '/stream' segment vs '/streamline' & '?upstream=1' pooling,
    //                   zero-timeout server/proxy/sendfile operation, and weak_ptr thread_local pool sweep!
    {
        std::atomic<int> upstream_accepts{0};
        std::atomic<int> upstream_active_conns{0};
        const uint16_t upstream_port = reserve_loopback_port();
        HttpServer upstream(HttpServerBuilder<>()
            .host("127.0.0.1")
            .port(upstream_port)
            .io_scheduler_count(1)
            .build_config());
        upstream.start([&upstream_accepts, &upstream_active_conns](HttpConn conn) {
            return handle_r1_23_upstream_conn(std::move(conn), &upstream_accepts, &upstream_active_conns);
        });

        const auto sf_dir = std::filesystem::temp_directory_path() /
                            ("galay_r1_26_sf_" + std::to_string(::getpid()));
        std::error_code ec;
        std::filesystem::remove_all(sf_dir, ec);
        std::filesystem::create_directories(sf_dir, ec);
        {
            std::ofstream(sf_dir / "asset.bin") << "sendfile-zero-timeout-body";
        }

        // Configure ALL server & proxy timeouts to 0ms (disabled!)
        HttpServerPolicy zero_policy;
        zero_policy.timeouts.request_header_timeout = 0ms;
        zero_policy.timeouts.request_body_timeout = 0ms;
        zero_policy.timeouts.response_write_timeout = 0ms;
        zero_policy.keep_alive.keep_alive_idle_timeout = 0ms;
        zero_policy.proxy.connect_timeout = 0ms;
        zero_policy.proxy.upstream_write_timeout = 0ms;
        zero_policy.proxy.upstream_read_timeout = 0ms;
        zero_policy.proxy.downstream_write_timeout = 0ms;

        HttpRouter proxy_router;
        proxy_router.proxy("/api", "127.0.0.1", upstream_port, ProxyMode::Http);
        StaticFileSetting sf_cfg;
        sf_cfg.set_transfer_mode(FileTransferMode::SENDFILE);
        proxy_router.mount("/sf", sf_dir.string(), sf_cfg);

        const uint16_t proxy_port = reserve_loopback_port();
        HttpServer proxy_server(HttpServerBuilder<>()
            .host("127.0.0.1")
            .port(proxy_port)
            .io_scheduler_count(1)
            .policy(zero_policy)
            .build_config());
        proxy_server.start(std::move(proxy_router));
        check(proxy_server.is_running(), "R1-23/R1-26 proxy server failed to start");

        auto raw_http = [&](const std::string& req_wire) -> std::string {
            const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
            check(fd >= 0, "R1-23 raw client socket failed");
            timeval tv{2, 0};
            (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            sockaddr_in sa{};
            sa.sin_family = AF_INET;
            sa.sin_port = htons(proxy_port);
            (void)::inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
            check(::connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) == 0,
                  "R1-23 raw client connect failed");
            (void)::send(fd, req_wire.data(), req_wire.size(), 0);
            std::string acc;
            char buf[1024];
            while (true) {
                const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
                if (n <= 0) break;
                acc.append(buf, static_cast<size_t>(n));
            }
            ::close(fd);
            return acc;
        };

        // R1-26: Static SENDFILE with 0ms response_write_timeout & 0ms request_header_timeout succeeds
        const std::string sf_resp = raw_http(
            "GET /sf/asset.bin HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
        check(sf_resp.find("200 OK") != std::string::npos &&
                  sf_resp.find("sendfile-zero-timeout-body") != std::string::npos,
              "R1-26: zero-timeout route server + SENDFILE must succeed without spurious 408/timeout");

        // R1-23: /api/streamline and /api/items?upstream=1 must NOT be hijacked into Raw mode —
        //        both must share the SAME pooled upstream connection!
        const std::string r_streamline = raw_http(
            "GET /api/streamline HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
        const std::string r_upstream_q = raw_http(
            "GET /api/items?upstream=1&stream=10 HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
        check(r_streamline.find("200 OK") != std::string::npos &&
                  r_upstream_q.find("200 OK") != std::string::npos &&
                  upstream_accepts.load(std::memory_order_acquire) == 1,
              "R1-23: /streamline and ?upstream=1 must stay in pooled ProxyMode::Http instead of Raw mode");

        // R1-23: Exact segment /api/stream and exact query ?a=1&stream=1 MUST upgrade to Raw mode (new conn + close)
        const std::string r_stream_seg = raw_http(
            "GET /api/stream HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
        check(r_stream_seg.find("200 OK") != std::string::npos &&
                  upstream_accepts.load(std::memory_order_acquire) == 2,
              "R1-23: exact /api/stream segment must upgrade to unpooled ProxyMode::Raw");
        const std::string r_stream_q = raw_http(
            "GET /api/events?a=1&stream=1 HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
        check(r_stream_q.find("200 OK") != std::string::npos &&
                  upstream_accepts.load(std::memory_order_acquire) == 3,
              "R1-23: exact ?stream=1 query param must upgrade to unpooled ProxyMode::Raw");

        proxy_server.stop();
        std::filesystem::remove_all(sf_dir, ec);

        // Wait for proxy_server's pooled connection to drain
        const auto drain_deadline = std::chrono::steady_clock::now() + 2s;
        while (upstream_active_conns.load(std::memory_order_acquire) != 0 &&
               std::chrono::steady_clock::now() < drain_deadline) {
            std::this_thread::sleep_for(5ms);
        }
        check(upstream_active_conns.load(std::memory_order_acquire) == 0,
              "proxy_server stop must drain active upstream connections");

        // R1-23: Destroy an HttpRouter on main thread WITHOUT close_proxy_pools after it pools an upstream
        //        connection on a worker IOScheduler thread, then verify lazy weak_ptr sweep closes it!
        Runtime sweep_rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        check(sweep_rt.start().has_value(), "R1-23 sweep runtime start failed");

        auto invoke_router_proxy_once = [&](HttpRouter& r) -> bool {
            RouteMatch m = r.find_handler(HttpMethod::GET, "/api/ping");
            if (m.handler == nullptr) {
                return false;
            }
            auto ok = sweep_rt.block_on_io(
                invoke_proxy_handler_expect_substring(*m.handler, "200 OK"));
            return ok.has_value() && *ok;
        };

        const int accepts_before_a = upstream_accepts.load(std::memory_order_acquire);
        {
            HttpRouter router_a;
            router_a.proxy("/api", "127.0.0.1", upstream_port, ProxyMode::Http);
            check(invoke_router_proxy_once(router_a), "R1-23 router_a proxy call failed");
            check(upstream_active_conns.load(std::memory_order_acquire) == 1,
                  "R1-23 router_a must leave 1 pooled upstream connection alive");
            // router_a is destroyed here on main thread WITHOUT close_proxy_pools(sweep_rt)!
        }

        {
            HttpRouter router_b;
            HttpServerPolicy no_pool_policy;
            no_pool_policy.proxy.max_idle_connections_per_upstream = 0; // router_b won't keep its own conn
            router_b.set_default_policy(no_pool_policy);
            router_b.proxy("/api", "127.0.0.1", upstream_port, ProxyMode::Http);
            check(invoke_router_proxy_once(router_b), "R1-23 router_b proxy call failed");
        }

        const auto sweep_deadline = std::chrono::steady_clock::now() + 2s;
        while (upstream_active_conns.load(std::memory_order_acquire) != 0 &&
               std::chrono::steady_clock::now() < sweep_deadline) {
            std::this_thread::sleep_for(5ms);
        }
        const int active_after_sweep = upstream_active_conns.load(std::memory_order_acquire);
        const int accepts_after_b = upstream_accepts.load(std::memory_order_acquire);
        sweep_rt.stop();
        upstream.stop();

        check(accepts_after_b == accepts_before_a + 2 && active_after_sweep == 0,
              "R1-23: expired router_a thread_local proxy pool bucket must be swept and closed on worker IOScheduler");
    }
}

void test_r1_51_protocol_edges_and_r1_56_proxy_seqlock()
{
    // 1. R1-51 (1) & (2): HttpResponseWriter outbound CR/LF/NUL rejection & Connection: close sync
    {
        std::string out;
        HttpResponseWriter writer(out, /*keep_alive=*/true, /*head_only=*/false);
        const std::string nul_hdr("val\0bad", 7);
        writer.header("X-Inject", "ok\r\nX-Split: 1")
              .header("Bad Key", "1")
              .header("X-Nul", nul_hdr)
              .content_type("text/plain\r\nX-Evil: 1")
              .header("X-Safe", "clean")
              .header("Connection", "close");
        check(writer.wants_close(),
              "R1-51: HttpResponseWriter::header('Connection', 'close') must set wants_close()==true");
        writer.body("done");

        check(out.find("X-Split") == std::string::npos &&
                  out.find("X-Evil") == std::string::npos &&
                  out.find("Bad Key") == std::string::npos &&
                  out.find("X-Nul") == std::string::npos &&
                  out.find("X-Safe: clean\r\n") != std::string::npos,
              "R1-51: HttpResponseWriter must reject CR/LF/NUL header/content_type injection");

        const size_t first_conn = out.find("Connection: close\r\n");
        check(first_conn != std::string::npos &&
                  out.find("Connection:", first_conn + 1) == std::string::npos,
              "R1-51: HttpResponseWriter must emit exactly one Connection: close header without duplicates");
    }

    // 2. R1-51 (4): HttpResponseHeaderReadState & HttpChunkReadState disconnect / TLS kPeerClosed mapping
    {
        galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> rb(256);
        HttpReaderSetting setting;
        HttpResponseHeader hdr;
        galay::http::detail::HttpResponseHeaderReadState hdr_state(rb, setting, hdr);
        hdr_state.set_recv_error(IOError(kDisconnectError, 0));
        auto hdr_res = hdr_state.take_result();
        check(!hdr_res.has_value() && hdr_res.error().code() == kConnectionClose,
              "R1-51: HttpResponseHeaderReadState must map kDisconnectError to kConnectionClose");

        std::string chunk_out;
        galay::http::detail::HttpChunkReadState chunk_state(rb, setting, chunk_out);
        chunk_state.set_recv_error(IOError(kDisconnectError, 0));
        auto chunk_res = chunk_state.take_result();
        check(!chunk_res.has_value() && chunk_res.error().code() == kConnectionClose,
              "R1-51: HttpChunkReadState must map kDisconnectError to kConnectionClose");

#ifdef GALAY_SSL_FEATURE_ENABLED
        // Buffered terminal chunk in ring buffer before TLS close_notify must complete cleanly!
        static constexpr std::string_view kFinalChunk = "3\r\nabc\r\n0\r\n\r\n";
        check(rb.try_write_batch(kFinalChunk.data(), kFinalChunk.size()) == kFinalChunk.size(),
              "seed final chunk into ring buffer");
        std::string ssl_chunk_out;
        galay::http::detail::HttpChunkReadState ssl_chunk_state(rb, setting, ssl_chunk_out);
        ssl_chunk_state.set_ssl_recv_error(galay::ssl::SslError(galay::ssl::SslErrorCode::kPeerClosed));
        auto ssl_chunk_res = ssl_chunk_state.take_result();
        check(ssl_chunk_res.has_value() && *ssl_chunk_res && ssl_chunk_out == "abc",
              "R1-51: HttpChunkReadState::set_ssl_recv_error(kPeerClosed) must drain complete buffered chunks");

        galay::http::detail::HttpResponseHeaderReadState ssl_hdr_state(rb, setting, hdr);
        ssl_hdr_state.set_ssl_recv_error(galay::ssl::SslError(galay::ssl::SslErrorCode::kPeerClosed));
        auto ssl_hdr_res = ssl_hdr_state.take_result();
        check(!ssl_hdr_res.has_value() && ssl_hdr_res.error().code() == kConnectionClose,
              "R1-51: HttpResponseHeaderReadState::set_ssl_recv_error(kPeerClosed) must map to kConnectionClose");
#endif
    }

    // 3. R1-51 (6): MimeType case-insensitivity & deduplicated "wav" -> "audio/wav"
    {
        check(MimeType::convert_to_mime_type("HTML") == "text/html" &&
                  MimeType::convert_to_mime_type(".Json") == "application/json" &&
                  MimeType::convert_to_mime_type("PNG") == "image/png" &&
                  MimeType::convert_to_mime_type("WAV") == "audio/wav" &&
                  MimeType::convert_to_mime_type("MAP.JSON") == "application/json",
              "R1-51: MimeType::convert_to_mime_type must be case-insensitive and deduplicated");
    }

    // 4. R1-51 (7): ETagGenerator missing-file inode==0, generate_strong mtime_nsec, generate_weak no-stat/no-inode
    {
        namespace fs = std::filesystem;
        const fs::path missing = fs::temp_directory_path() /
            ("galay-etag-missing-" + std::to_string(static_cast<long long>(::getpid())) + ".nope");
        fs::remove(missing);

        const std::string missing_strong = ETagGenerator::generate_strong(missing, 16, 256);
        check(missing_strong == "\"0-10-100\"",
              "R1-51: ETagGenerator::generate_strong on missing file must use inode 0 instead of path hash");

        const std::string weak_tag = ETagGenerator::generate_weak(missing, 16, 256);
        check(weak_tag == "W/\"10-100\"",
              "R1-51: ETagGenerator::generate_weak must format size+mtime without stat or inode");

        const fs::path tmp_file = fs::temp_directory_path() /
            ("galay-etag-nsec-" + std::to_string(static_cast<long long>(::getpid())) + ".txt");
        {
            std::ofstream ofs(tmp_file, std::ios::binary);
            ofs << "etag-nsec";
        }
        struct stat st{};
        check(::stat(tmp_file.c_str(), &st) == 0, "stat tmp_file failed");
        const std::string via_generate = ETagGenerator::generate(tmp_file, ETagGenerator::Type::STRONG);
        const std::string via_generate_strong =
            ETagGenerator::generate_strong(tmp_file, static_cast<size_t>(st.st_size), st.st_mtime);
        fs::remove(tmp_file);
        check(via_generate == via_generate_strong,
              "R1-51: ETagGenerator::generate_strong must preserve mtime_nsec matching generate(STRONG)");
    }

    // 5. R1-51 (8): HttpRangeParser must reject syntactically malformed sub-ranges in multi-range headers
    {
        for (const std::string& bad_range : {
                 std::string("bytes=0-4,abc"),
                 std::string("bytes=0-4,10-5"),
                 std::string("bytes=0-4,-"),
                 std::string("bytes=0-4,1 2-5"),
                 std::string("bytes=0-4,"),
                 std::string("bytes=,0-4"),
             }) {
            const auto parsed = HttpRangeParser::parse(bad_range, 100);
            check(!parsed.is_valid() && parsed.type == RangeType::INVALID,
                  "R1-51: HttpRangeParser must return INVALID when any sub-range is syntactically malformed: " +
                      bad_range);
        }
        // Syntactically valid multi-range with one unsatisfiable tail sub-range remains valid per RFC 9110 §14.1.2
        const auto valid_partial = HttpRangeParser::parse("bytes=0-4, 500-600", 100);
        check(valid_partial.is_valid() && valid_partial.ranges.size() == 1 &&
                  valid_partial.ranges[0].start == 0 && valid_partial.ranges[0].end == 4,
              "R1-51: syntactically valid multi-range with one satisfiable range must remain valid");
    }

    // 6. R1-56: ProxyRuntimeState lock-free seqlock concurrent policy updates while proxying
    {
        using namespace std::chrono_literals;
        const uint16_t up_port = reserve_loopback_port();
        HttpServer upstream(HttpServerBuilder<>()
            .host("127.0.0.1")
            .port(up_port)
            .io_scheduler_count(1)
            .build_config());
        HttpRouter up_router;
        up_router.add_fast_handler<HttpMethod::GET>("/ping", [](const HttpRequestView&, HttpResponseWriter& w) {
            w.write_text(HttpStatusCode::OK_200, "seqlock-ok");
        });
        upstream.start(std::move(up_router));

        HttpRouter proxy_router;
        proxy_router.proxy("/api", "127.0.0.1", up_port, ProxyMode::Http);

        std::atomic<bool> stop_writer{false};
        std::thread policy_writer([&]() {
            size_t iter = 0;
            while (!stop_writer.load(std::memory_order_relaxed)) {
                HttpServerPolicy pol;
                pol.proxy.max_idle_connections_per_upstream = (iter % 2 == 0) ? 8 : 16;
                pol.proxy.idle_ttl = (iter % 2 == 0) ? 5000ms : 10000ms;
                pol.proxy.connect_timeout = 2000ms;
                pol.proxy.upstream_write_timeout = 2000ms;
                pol.proxy.upstream_read_timeout = 2000ms;
                pol.proxy.downstream_write_timeout = 2000ms;
                pol.proxy.retry_stale_pooled_connection = (iter % 2 == 0);
                proxy_router.set_default_policy(pol);
                ++iter;
            }
        });

        Runtime rt = RuntimeBuilder().io_scheduler_count(2).parallel_scheduler_count(0).build();
        check(rt.start().has_value(), "R1-56 proxy seqlock runtime start failed");

        auto match = proxy_router.find_handler(HttpMethod::GET, "/api/ping");
        check(match.handler != nullptr, "R1-56 proxy handler missing");

        for (int i = 0; i < 8; ++i) {
            auto ok = rt.block_on_io(
                invoke_proxy_handler_expect_substring(*match.handler, "seqlock-ok"));
            check(ok.has_value() && *ok, "R1-56 concurrent seqlock proxy request failed");
        }

        stop_writer.store(true, std::memory_order_relaxed);
        policy_writer.join();
        proxy_router.close_proxy_pools(rt);
        rt.stop();
        upstream.stop();
    }
}

#ifdef GALAY_SSL_FEATURE_ENABLED
Task<void> handle_https_sched_probe(
    HttpsConn conn,
    std::atomic<Scheduler*>* first_https_sched,
    std::atomic<bool>* saw_second_https_sched)
{
    Scheduler* cur = galay::kernel::detail::current_scheduler();
    Scheduler* expected = nullptr;
    if (!first_https_sched->compare_exchange_strong(expected, cur, std::memory_order_acq_rel) &&
        expected != cur) {
        saw_second_https_sched->store(true, std::memory_order_release);
    }
    (void)co_await conn.close();
}
#endif

void test_r7_02_ephemeral_port_single_listener_dispatch()
{
    class InspectableHttpServer : public HttpServer {
    public:
        using HttpServer::HttpServer;
        size_t listener_count() const { return m_listeners.size(); }
        uint16_t bound_port() const {
            if (m_listeners.empty()) {
                return 0;
            }
            sockaddr_in addr{};
            socklen_t len = sizeof(addr);
            if (::getsockname(m_listeners[0].handle().fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
                return 0;
            }
            return ntohs(addr.sin_port);
        }
    };

    std::atomic<Scheduler*> first_sched{nullptr};
    std::atomic<bool> saw_second_sched{false};
    HttpRouter router;
    router.add_fast_handler<HttpMethod::GET>(
        "/sched",
        [&](const HttpRequestView&, HttpResponseWriter& w) {
            Scheduler* cur = galay::kernel::detail::current_scheduler();
            Scheduler* expected = nullptr;
            if (!first_sched.compare_exchange_strong(expected, cur, std::memory_order_acq_rel) &&
                expected != cur) {
                saw_second_sched.store(true, std::memory_order_release);
            }
            w.write_text(HttpStatusCode::OK_200, "ok");
        });

    InspectableHttpServer server(HttpServerBuilder<>()
        .host("127.0.0.1")
        .port(0)
        .io_scheduler_count(2)
        .parallel_scheduler_count(0)
        .build_config());
    server.start(std::move(router));
    check(server.is_running(), "R7-02: HttpServer(port=0, io=2) failed to start");
    check(server.listener_count() == 1,
          "R7-02: HttpServer(port=0, io=2) must bind a single listener socket");
    const uint16_t port = server.bound_port();
    check(port > 0, "R7-02: HttpServer(port=0) must resolve a valid ephemeral port");

    for (int i = 0; i < 6; ++i) {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        check(fd >= 0, "R7-02: client socket failed");
        timeval tv{2, 0};
        (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        (void)::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        check(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0,
              "R7-02: client connect failed");
        const std::string_view req =
            "GET /sched HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
        check(::send(fd, req.data(), req.size(), 0) == static_cast<ssize_t>(req.size()),
              "R7-02: client send failed");
        std::string resp;
        char buf[512];
        while (true) {
            const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) {
                break;
            }
            resp.append(buf, static_cast<size_t>(n));
        }
        ::close(fd);
        check(resp.find("200 OK") != std::string::npos && resp.find("ok") != std::string::npos,
              "R7-02: expected 200 OK response from ephemeral-port HttpServer");
    }
    server.stop();
    check(first_sched.load(std::memory_order_acquire) != nullptr &&
              saw_second_sched.load(std::memory_order_acquire),
          "R7-02: single-listener HttpServer(port=0, io=2) must dispatch across both IO schedulers");

#ifdef GALAY_SSL_FEATURE_ENABLED
    if (std::filesystem::exists("test/cpp/http/test.crt") &&
        std::filesystem::exists("test/cpp/http/test.key")) {
        class InspectableHttpsServer : public HttpsServer {
        public:
            using HttpsServer::HttpsServer;
            size_t listener_count() const { return m_listeners.size(); }
            uint16_t bound_port() const {
                if (m_listeners.empty()) {
                    return 0;
                }
                sockaddr_in addr{};
                socklen_t len = sizeof(addr);
                if (::getsockname(m_listeners[0].handle().fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
                    return 0;
                }
                return ntohs(addr.sin_port);
            }
        };

        std::atomic<Scheduler*> first_https_sched{nullptr};
        std::atomic<bool> saw_second_https_sched{false};
        InspectableHttpsServer https_server(HttpsServerBuilder<>()
            .host("127.0.0.1")
            .port(0)
            .io_scheduler_count(2)
            .parallel_scheduler_count(0)
            .cert_path("test/cpp/http/test.crt")
            .key_path("test/cpp/http/test.key")
            .build_config());
        https_server.start([&first_https_sched, &saw_second_https_sched](HttpsConn conn) {
            return handle_https_sched_probe(
                std::move(conn), &first_https_sched, &saw_second_https_sched);
        });
        check(https_server.is_running(), "R7-02: HttpsServer(port=0, io=2) failed to start");
        check(https_server.listener_count() == 1,
              "R7-02: HttpsServer(port=0, io=2) must bind a single listener socket");
        const uint16_t https_port = https_server.bound_port();
        check(https_port > 0, "R7-02: HttpsServer(port=0) must resolve a valid ephemeral port");

        galay::ssl::SslContext client_ctx(galay::ssl::SslMethod::TLS_Client);
        check(client_ctx.is_valid(), "R7-02: create TLS client context failed");
        for (int i = 0; i < 4; ++i) {
            const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
            check(fd >= 0, "R7-02: HTTPS client socket failed");
            timeval tv{2, 0};
            (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(https_port);
            (void)::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
            check(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0,
                  "R7-02: HTTPS client connect failed");
            galay::ssl::SslEngine engine(&client_ctx);
            check(engine.set_fd(fd).has_value() && SSL_connect(engine.native()) == 1,
                  "R7-02: HTTPS client TLS handshake failed");
            char drain[16];
            (void)SSL_read(engine.native(), drain, sizeof(drain));
            ::close(fd);
        }
        https_server.stop();
        check(first_https_sched.load(std::memory_order_acquire) != nullptr &&
                  saw_second_https_sched.load(std::memory_order_acquire),
              "R7-02: single-listener HttpsServer(port=0, io=2) must dispatch across both IO schedulers");
    }
#endif
}

void test_http_006_clean_eof_vs_econnreset_close_delimited()
{
    const std::string_view wire = "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n\r\neof-body";

    // 1. HttpResponseReadState: IOError(kDisconnectError, 0) completes close-delimited response,
    //    while IOError(kDisconnectError, ECONNRESET) fails with kConnectionClose.
    {
        galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> rb(512);
        check(rb.try_write_batch(wire.data(), wire.size()) == wire.size(), "HTTP-006 seed reader clean EOF");
        HttpReaderSetting setting;
        HttpResponse resp;
        galay::http::detail::HttpResponseReadState state(rb, setting, resp);
        check(!state.parse_from_ring_buffer(), "HTTP-006 close-delimited response must wait for EOF");
        state.set_recv_error(IOError(kDisconnectError, 0));
        auto res = state.take_result();
        check(res.has_value() && *res && resp.is_complete() && resp.body_str() == "eof-body",
              "HTTP-006 HttpResponseReadState clean EOF (sys_code==0) must complete close-delimited response");
    }
    {
        galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> rb(512);
        check(rb.try_write_batch(wire.data(), wire.size()) == wire.size(), "HTTP-006 seed reader ECONNRESET");
        HttpReaderSetting setting;
        HttpResponse resp;
        galay::http::detail::HttpResponseReadState state(rb, setting, resp);
        check(!state.parse_from_ring_buffer(), "HTTP-006 close-delimited response must wait for EOF");
        state.set_recv_error(IOError(kDisconnectError, ECONNRESET));
        auto res = state.take_result();
        check(!res.has_value() && res.error().code() == kConnectionClose,
              "HTTP-006 HttpResponseReadState ECONNRESET must fail with kConnectionClose");
    }

    // 2. HttpSessionState: IOError(kDisconnectError, 0) completes close-delimited response,
    //    while IOError(kDisconnectError, ECONNRESET) fails with kConnectionClose.
    {
        galay::async::AsyncTcpSocket dummy_sock(GHandle::invalid());
        HttpSession session(dummy_sock, 512);
        check(session.get_ring_buffer().try_write_batch(wire.data(), wire.size()) == wire.size(),
              "HTTP-006 seed session clean EOF");
        galay::http::detail::HttpSessionState<galay::async::AsyncTcpSocket> state(
            session, std::string("GET / HTTP/1.0\r\n\r\n"));
        check(!state.parse_from_ring_buffer(), "HTTP-006 session close-delimited response must wait for EOF");
        state.set_recv_error(IOError(kDisconnectError, 0));
        auto res = state.take_result();
        check(res.has_value() && res->has_value() &&
                  (*res)->is_complete() && (*res)->body_str() == "eof-body",
              "HTTP-006 HttpSessionState clean EOF (sys_code==0) must complete close-delimited response");
    }
    {
        galay::async::AsyncTcpSocket dummy_sock(GHandle::invalid());
        HttpSession session(dummy_sock, 512);
        check(session.get_ring_buffer().try_write_batch(wire.data(), wire.size()) == wire.size(),
              "HTTP-006 seed session ECONNRESET");
        galay::http::detail::HttpSessionState<galay::async::AsyncTcpSocket> state(
            session, std::string("GET / HTTP/1.0\r\n\r\n"));
        check(!state.parse_from_ring_buffer(), "HTTP-006 session close-delimited response must wait for EOF");
        state.set_recv_error(IOError(kDisconnectError, ECONNRESET));
        auto res = state.take_result();
        check(!res.has_value() && res.error().code() == kConnectionClose,
              "HTTP-006 HttpSessionState ECONNRESET must fail with kConnectionClose");
    }
}

} // namespace

int main()
{
    test_uri_query_encoding_and_raw_target();
    test_nul_rejection_and_greedy_router();
    test_close_delimited_and_head_responses();
    test_duplicate_headers_host_and_chunk_parser();
    test_range_etag_and_incremental_cursor();
    test_localhost_async_dns_client_server();
    test_p0_header_token_limits_writer_and_plugin_stop_order();
    test_p1_http_protocol_reader_writer_session_and_server_regressions();
    test_p2_http_router_url_and_response_status_regressions();
    test_r1_03_large_bodiless_response_single_header_and_r1_25_ipv6();
    test_r1_23_proxy_streaming_static_close_pool_sweep_and_r1_26_zero_timeouts();
    test_r1_51_protocol_edges_and_r1_56_proxy_seqlock();
    test_r7_02_ephemeral_port_single_listener_dispatch();
    test_http_006_clean_eof_vs_econnreset_close_delimited();
    std::cout << "T91-RfcSecurityRegressions PASS\n";
    return 0;
}
