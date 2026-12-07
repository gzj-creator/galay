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
#include <galay/cpp/galay-http/protoc/http_chunk.h>
#include <galay/cpp/galay-http/protoc/http_fast.h>
#include <galay/cpp/galay-http/protoc/http_request.h>
#include <galay/cpp/galay-http/protoc/http_response.h>
#include <galay/cpp/galay-http/server/http_etag.h>
#include <galay/cpp/galay-http/server/http_range.h>
#include <galay/cpp/galay-http/server/http_router.h>
#include <galay/cpp/galay-http/server/http_server.h>
#include <galay/cpp/galay-kernel/core/runtime.h>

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
    auto join = rt.spawn_io([](uint16_t p, std::atomic<bool>* ok_flag) -> Task<void> {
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
    }(port, &ok));
    if (join) {
        (void)join->join();
    }
    rt.stop();
    server.stop();
    check(ok.load(std::memory_order_acquire), "HttpClient must resolve and connect to 'localhost'");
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
    std::cout << "T91-RfcSecurityRegressions PASS\n";
    return 0;
}
