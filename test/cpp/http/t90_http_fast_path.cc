/**
 * @file t90_http_fast_path.cc
 * @brief 验证零拷贝 HTTP/1.1 快速解析器、零分配路由视图与直写响应器
 */

#include <galay/cpp/galay-http/kernel/http_reader.h>
#include <galay/cpp/galay-http/kernel/http_session.h>
#include <galay/cpp/galay-http/protoc/http_fast.h>
#include <galay/cpp/galay-http/protoc/http_request.h>
#include <galay/cpp/galay-http/server/http_etag.h>
#include <galay/cpp/galay-http/server/http_router.h>
#include <galay/cpp/galay-http/server/http_server.h>

#include <cassert>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <new>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace {

bool g_count_allocations = false;
std::size_t g_allocations = 0;

void* tracked_alloc(std::size_t size)
{
    if (g_count_allocations) {
        ++g_allocations;
    }
    if (void* ptr = std::malloc(size == 0 ? 1 : size)) {
        return ptr;
    }
    std::abort();
}

std::size_t count_allocations(auto&& fn)
{
    g_allocations = 0;
    g_count_allocations = true;
    fn();
    g_count_allocations = false;
    return g_allocations;
}

bool require(bool cond, const char* msg)
{
    if (!cond) {
        std::cerr << "[T90 FAIL] " << msg << "\n";
        return false;
    }
    return true;
}

bool test_zero_allocation_hot_path()
{
    using namespace galay::http;

    HttpRouter router;
    router.add_fast_handler<HttpMethod::GET>("/baseline11", [](const HttpRequestView& req, HttpResponseWriter& w) {
        const auto a = req.query_param("a");
        const auto b = req.query_param("b");
        if (a == "1" && b == "2") {
            w.write_text(HttpStatusCode::OK_200, "3");
        } else {
            w.write_text(HttpStatusCode::OK_200, "0");
        }
    });
    router.add_fast_handler<HttpMethod::POST>("/baseline11", [](const HttpRequestView& req, HttpResponseWriter& w) {
        w.write_text(HttpStatusCode::OK_200, req.body());
    });
    router.add_fast_handler<HttpMethod::GET>("/users/:id/items/:item", [](const HttpRequestView& req, HttpResponseWriter& w) {
        w.write_text(HttpStatusCode::OK_200, req.route_param("item"));
    });

    const std::string_view raw_get =
        "GET /baseline11?a=1&b=2 HTTP/1.1\r\n"
        "Host: localhost:8080\r\n"
        "User-Agent: gcannon\r\n"
        "\r\n";
    const std::string_view raw_post =
        "POST /baseline11?a=5&b=7 HTTP/1.1\r\n"
        "Host: localhost:8080\r\n"
        "Content-Length: 3\r\n"
        "\r\n"
        "100";
    const std::string_view raw_fuzzy =
        "GET /users/42/items/sword HTTP/1.1\r\n"
        "Host: localhost:8080\r\n"
        "\r\n";

    std::string pipelined;
    pipelined.append(raw_get);
    pipelined.append(raw_post);
    pipelined.append(raw_fuzzy);

    HttpRequestLimits limits;
    HttpRequestView req_view;
    RouteParamsView params_view;
    std::string decode_scratch;
    std::string chunk_scratch;
    std::string write_buf;
    write_buf.reserve(4096);

    bool header_done = false;
    std::size_t dispatched = 0;

    const std::size_t allocs = count_allocations([&] {
        std::size_t pos = 0;
        while (pos < pipelined.size()) {
            auto [err, consumed] = parse_http1_request_fast(
                pipelined.data() + pos,
                pipelined.size() - pos,
                limits,
                req_view,
                decode_scratch,
                chunk_scratch,
                header_done);
            assert(err == kNoError);
            pos += consumed;

            auto* entry = router.find_handler_view(req_view.method(), req_view.path(), params_view);
            assert(entry != nullptr && entry->fast_handler);
            req_view.mutable_route_params() = params_view;

            HttpResponseWriter writer(write_buf, req_view.is_keep_alive(), false);
            entry->fast_handler(req_view, writer);
            ++dispatched;
        }
    });

    if (!require(allocs == 0, "pipelined parse + route + response serialization must allocate 0 bytes")) {
        std::cerr << "actual allocations=" << allocs << "\n";
        return false;
    }
    if (!require(dispatched == 3, "expected 3 pipelined requests dispatched")) {
        return false;
    }
    if (!require(write_buf.find("Content-Length: 1\r\n\r\n3") != std::string::npos,
                 "missing GET /baseline11 response")) {
        return false;
    }
    if (!require(write_buf.find("Content-Length: 3\r\n\r\n100") != std::string::npos,
                 "missing POST /baseline11 response")) {
        return false;
    }
    if (!require(write_buf.find("Content-Length: 5\r\n\r\nsword") != std::string::npos,
                 "missing fuzzy route response")) {
        return false;
    }
    return true;
}

bool test_security_and_chunked_and_populate()
{
    using namespace galay::http;

    HttpRequestLimits limits;
    HttpRequestView view;
    RouteParamsView params;
    std::string decode_scratch;
    std::string chunk_scratch;
    bool header_done = false;

    // 1. TE + CL smuggling must be rejected
    const std::string_view smuggle =
        "POST / HTTP/1.1\r\n"
        "Host: a\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Content-Length: 5\r\n"
        "\r\n0\r\n\r\n";
    auto [err1, c1] = parse_http1_request_fast(
        smuggle.data(), smuggle.size(), limits, view, decode_scratch, chunk_scratch, header_done);
    if (!require(err1 == kBadRequest && c1 == 0, "TE+CL smuggling must return kBadRequest")) {
        return false;
    }

    // 2. Conflicting duplicate Content-Length must be rejected
    const std::string_view dup_cl =
        "POST / HTTP/1.1\r\n"
        "Content-Length: 3\r\n"
        "Content-Length: 4\r\n"
        "\r\nabcd";
    auto [err2, c2] = parse_http1_request_fast(
        dup_cl.data(), dup_cl.size(), limits, view, decode_scratch, chunk_scratch, header_done);
    if (!require(err2 == kBadRequest, "conflicting Content-Length must return kBadRequest")) {
        return false;
    }

    // 3. Chunked request body + percent-decoded URI + populate_from_view
    const std::string_view chunked =
        "POST /hello%20world?x=1&y=2 HTTP/1.1\r\n"
        "Host: test.local\r\n"
        "X-Trace: first\r\n"
        "x-trace: second\r\n"
        "Transfer-Encoding: chunked\r\n"
        "\r\n"
        "5\r\nHello\r\n"
        "6\r\n World\r\n"
        "0\r\n\r\n";
    auto [err3, c3] = parse_http1_request_fast(
        chunked.data(), chunked.size(), limits, view, decode_scratch, chunk_scratch, header_done);
    if (!require(err3 == kNoError && c3 == chunked.size(), "chunked request parse failed")) {
        return false;
    }
    if (!require(view.path() == "/hello world", "percent-decoded path mismatch")) {
        return false;
    }
    if (!require(view.body() == "Hello World", "chunked body mismatch")) {
        return false;
    }

    params.emplace("id", "99");
    HttpRequest owned;
    owned.populate_from_view(view, params);
    if (!require(owned.header().uri() == "/hello world", "owned uri mismatch") ||
        !require(owned.header().args().get("x") == "1", "owned query x mismatch") ||
        !require(owned.header().args().get("y") == "2", "owned query y mismatch") ||
        !require(owned.header().header_pairs().get_value("x-trace") == "first, second",
                 "duplicate rare header merge mismatch") ||
        !require(owned.body_str() == "Hello World", "owned body mismatch") ||
        !require(owned.get_route_param("id") == "99", "owned route param mismatch")) {
        return false;
    }

    // 4. Body size limit enforcement
    HttpRequestLimits tight_limits;
    tight_limits.max_body_size = 4;
    const std::string_view big_body =
        "POST / HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Content-Length: 5\r\n"
        "\r\n12345";
    auto [err4, c4] = parse_http1_request_fast(
        big_body.data(), big_body.size(), tight_limits, view, decode_scratch, chunk_scratch, header_done);
    if (!require(err4 == kRequestEntityTooLarge && header_done, "max_body_size must return kRequestEntityTooLarge")) {
        return false;
    }

    // 5. Partial request returns kIncomplete with header_done == true
    const std::string_view partial_body =
        "POST / HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Content-Length: 10\r\n"
        "\r\n1234";
    auto [err5, c5] = parse_http1_request_fast(
        partial_body.data(), partial_body.size(), limits, view, decode_scratch, chunk_scratch, header_done);
    if (!require(err5 == kIncomplete && header_done, "partial body must report kIncomplete + header_done")) {
        return false;
    }

    return true;
}

bool test_response_fast_parser()
{
    using namespace galay::http;

    // 1. Standard 200 OK with Content-Length
    const std::string_view resp1 =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/json\r\n"
        "X-Request-Id: req-42\r\n"
        "Content-Length: 13\r\n"
        "\r\n"
        "{\"ok\":\"true\"}";
    HttpResponse out;
    auto [e1, n1] = parse_http1_response_fast(resp1.data(), resp1.size(), 1024, HttpMethod::GET, out);
    if (!require(e1 == kNoError && n1 == resp1.size() && out.is_complete(),
                 "fast response 200 parse failed") ||
        !require(out.header().version() == HttpVersion::HttpVersion_1_1, "version mismatch") ||
        !require(out.header().code() == HttpStatusCode::OK_200, "status mismatch") ||
        !require(out.header().header_pairs().get_value("content-type") == "application/json",
                 "content-type mismatch") ||
        !require(out.header().header_pairs().get_value("x-request-id") == "req-42",
                 "custom header mismatch") ||
        !require(out.body_str() == "{\"ok\":\"true\"}", "body mismatch")) {
        return false;
    }

    // 2. HEAD response suppresses body even with non-zero Content-Length
    const std::string_view resp_head =
        "HTTP/1.1 200 OK\r\n"
        "Content-Length: 999\r\n"
        "\r\n";
    HttpResponse head_out;
    auto [e2, n2] = parse_http1_response_fast(
        resp_head.data(), resp_head.size(), 1024, HttpMethod::HEAD, head_out);
    if (!require(e2 == kNoError && n2 == resp_head.size() && head_out.is_complete() &&
                 head_out.body_str().empty(),
                 "HEAD fast response parse failed")) {
        return false;
    }

    // 3. Complete chunked response decoded in one pass
    const std::string_view resp_chunked =
        "HTTP/1.1 200 OK\r\n"
        "Transfer-Encoding: chunked\r\n"
        "\r\n"
        "5\r\nhello\r\n"
        "6\r\n world\r\n"
        "0\r\n\r\n";
    HttpResponse chunk_out;
    auto [e3, n3] = parse_http1_response_fast(
        resp_chunked.data(), resp_chunked.size(), 1024, HttpMethod::GET, chunk_out);
    if (!require(e3 == kNoError && n3 == resp_chunked.size() && chunk_out.is_complete(),
                 "chunked fast response parse failed") ||
        !require(chunk_out.body_str() == "hello world", "chunked fast response body mismatch") ||
        !require(!chunk_out.header().is_chunked(), "transfer-encoding should be removed after full decode")) {
        return false;
    }

    // 4. Partial large Content-Length body commits header and streams remaining bytes via from_io_vec
    const std::string_view part1 =
        "HTTP/1.1 200 OK\r\n"
        "Content-Length: 10\r\n"
        "\r\n"
        "0123";
    const std::string_view part2 = "456789";
    HttpResponse stream_out;
    auto [e4a, n4a] = parse_http1_response_fast(
        part1.data(), part1.size(), 1024, HttpMethod::GET, stream_out);
    if (!require(e4a == kNoError && n4a == part1.size() &&
                 stream_out.is_header_parsed() && !stream_out.is_complete(),
                 "partial body fast parse should commit header and partial body")) {
        return false;
    }
    std::vector<iovec> tail_iov{{const_cast<char*>(part2.data()), part2.size()}};
    auto [e4b, n4b] = stream_out.from_io_vec(tail_iov, 1024, HttpMethod::GET);
    if (!require(e4b == kNoError && static_cast<size_t>(n4b) == part2.size() &&
                 stream_out.is_complete() && stream_out.body_str() == "0123456789",
                 "incremental body continuation after fast header parse failed")) {
        return false;
    }

    // 5. Partial chunked body commits header and completes via incremental from_io_vec
    const std::string_view cpart1 =
        "HTTP/1.1 200 OK\r\n"
        "Transfer-Encoding: chunked\r\n"
        "\r\n"
        "5\r\nhel";
    const std::string_view cpart2 = "5\r\nhello\r\n0\r\n\r\n";
    HttpResponse cstream_out;
    auto [e5a, n5a] = parse_http1_response_fast(
        cpart1.data(), cpart1.size(), 1024, HttpMethod::GET, cstream_out);
    const size_t expected_hdr = cpart1.find("\r\n\r\n") + 4;
    if (!require(e5a == kNoError && n5a == expected_hdr &&
                 cstream_out.is_header_parsed() && !cstream_out.is_complete(),
                 "partial chunked fast parse should commit only header")) {
        return false;
    }
    std::vector<iovec> ctail_iov{{const_cast<char*>(cpart2.data()), cpart2.size()}};
    auto [e5b, n5b] = cstream_out.from_io_vec(ctail_iov, 1024, HttpMethod::GET);
    if (!require(e5b == kNoError && static_cast<size_t>(n5b) == cpart2.size() &&
                 cstream_out.is_complete() && cstream_out.body_str() == "hello",
                 "incremental chunked continuation after fast header parse failed")) {
        return false;
    }

    // 6. Incomplete header must not mutate `out`
    const std::string_view incomplete = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n";
    HttpResponse inc_out;
    auto [e6, n6] = parse_http1_response_fast(
        incomplete.data(), incomplete.size(), 1024, HttpMethod::GET, inc_out);
    if (!require(e6 == kIncomplete && n6 == 0 && !inc_out.is_header_parsed(),
                 "incomplete header must return kIncomplete without mutating out")) {
        return false;
    }

    // 7. Error cases: invalid version, invalid code, max_body_size overflow, duplicate CL
    const std::string_view bad_ver = "HTTP/9.9 200 OK\r\n\r\n";
    auto [e7, n7] = parse_http1_response_fast(bad_ver.data(), bad_ver.size(), 1024, HttpMethod::GET, inc_out);
    if (!require(e7 == kVersionNotSupport && n7 == 0, "invalid version mismatch")) {
        return false;
    }
    const std::string_view bad_code = "HTTP/1.1 abc OK\r\n\r\n";
    auto [e8, n8] = parse_http1_response_fast(bad_code.data(), bad_code.size(), 1024, HttpMethod::GET, inc_out);
    if (!require(e8 == kHttpCodeInvalid && n8 == 0, "invalid status code mismatch")) {
        return false;
    }
    const std::string_view too_big = "HTTP/1.1 200 OK\r\nContent-Length: 2048\r\n\r\n";
    auto [e9, n9] = parse_http1_response_fast(too_big.data(), too_big.size(), 1024, HttpMethod::GET, inc_out);
    if (!require(e9 == kRequestEntityTooLarge && n9 == 0, "max_body_size overflow mismatch")) {
        return false;
    }
    const std::string_view dup_cl = "HTTP/1.1 200 OK\r\nContent-Length: 3\r\nContent-Length: 3\r\n\r\nabc";
    auto [e10, n10] = parse_http1_response_fast(dup_cl.data(), dup_cl.size(), 1024, HttpMethod::GET, inc_out);
    if (!require(e10 == kBadRequest && n10 == 0, "duplicate Content-Length mismatch")) {
        return false;
    }

    // 8. 304 Not Modified and 204 No Content with non-zero Content-Length must suppress body (RFC 9112 §6.3)
    const std::string_view resp_304 =
        "HTTP/1.1 304 Not Modified\r\n"
        "ETag: \"v1\"\r\n"
        "Content-Length: 4096\r\n"
        "\r\n";
    HttpResponse out_304_fast;
    auto [e11, n11] = parse_http1_response_fast(
        resp_304.data(), resp_304.size(), 8192, HttpMethod::GET, out_304_fast);
    if (!require(e11 == kNoError && n11 == resp_304.size() &&
                 out_304_fast.is_complete() && out_304_fast.body_str().empty(),
                 "304 Not Modified with Content-Length: 4096 must complete immediately in fast parser")) {
        return false;
    }
    HttpResponse out_304_inc;
    std::vector<iovec> iov_304{{const_cast<char*>(resp_304.data()), resp_304.size()}};
    auto [e11b, n11b] = out_304_inc.from_io_vec(iov_304, 8192, HttpMethod::GET);
    if (!require(e11b == kNoError && static_cast<size_t>(n11b) == resp_304.size() &&
                 out_304_inc.is_complete() && out_304_inc.body_str().empty(),
                 "304 Not Modified with Content-Length: 4096 must complete immediately in from_io_vec")) {
        return false;
    }

    const std::string_view resp_204 =
        "HTTP/1.1 204 No Content\r\n"
        "Content-Length: 128\r\n"
        "\r\n";
    HttpResponse out_204;
    auto [e12, n12] = parse_http1_response_fast(
        resp_204.data(), resp_204.size(), 1024, HttpMethod::GET, out_204);
    if (!require(e12 == kNoError && n12 == resp_204.size() &&
                 out_204.is_complete() && out_204.body_str().empty(),
                 "204 No Content must suppress body")) {
        return false;
    }

    // 9. Interim 100 Continue skipped before final 200 OK, while 101 Switching Protocols returns immediately
    {
        galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> rb(4096);
        const std::string_view interim_and_final =
            "HTTP/1.1 100 Continue\r\n\r\n"
            "HTTP/1.1 200 OK\r\n"
            "Content-Length: 4\r\n"
            "\r\n"
            "done";
        if (!require(rb.try_write_batch(interim_and_final.data(), interim_and_final.size()) ==
                         interim_and_final.size(),
                     "ring buffer write for 100 Continue + 200 OK failed")) {
            return false;
        }
        HttpReaderSetting reader_setting;
        HttpResponse final_resp;
        galay::http::detail::HttpResponseReadState read_state(rb, reader_setting, final_resp);
        if (!require(read_state.parse_from_ring_buffer(), "100 Continue + 200 OK should complete in ring buffer")) {
            return false;
        }
        auto read_res = read_state.take_result();
        if (!require(read_res.has_value() && *read_res &&
                     final_resp.header().code() == HttpStatusCode::OK_200 &&
                     final_resp.body_str() == "done",
                     "HttpResponseReadState must skip 100 Continue and return final 200 OK")) {
            return false;
        }

        const std::string_view switching =
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "\r\n";
        if (!require(rb.try_write_batch(switching.data(), switching.size()) == switching.size(),
                     "ring buffer write for 101 Switching Protocols failed")) {
            return false;
        }
        HttpResponse ws_resp;
        galay::http::detail::HttpResponseReadState ws_state(rb, reader_setting, ws_resp);
        if (!require(ws_state.parse_from_ring_buffer(), "101 Switching Protocols must not wait for next response")) {
            return false;
        }
        auto ws_res = ws_state.take_result();
        if (!require(ws_res.has_value() && *ws_res &&
                     ws_resp.header().code() == HttpStatusCode::SwitchingProtocol_101,
                     "101 Switching Protocols must be returned directly")) {
            return false;
        }
    }

    // 10. Framing validation: reject empty Content-Length and reject Transfer-Encoding + Content-Length
    const std::string_view empty_cl = "HTTP/1.1 200 OK\r\nContent-Length: \r\n\r\n";
    HttpResponse bad_out;
    auto [e13, n13] = parse_http1_response_fast(
        empty_cl.data(), empty_cl.size(), 1024, HttpMethod::GET, bad_out);
    if (!require(e13 == kBadRequest && n13 == 0, "empty Content-Length must return kBadRequest")) {
        return false;
    }

    const std::string_view te_and_cl =
        "HTTP/1.1 200 OK\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Content-Length: 5\r\n"
        "\r\n"
        "5\r\nhello\r\n0\r\n\r\n";
    auto [e14, n14] = parse_http1_response_fast(
        te_and_cl.data(), te_and_cl.size(), 1024, HttpMethod::GET, bad_out);
    if (!require(e14 == kBadRequest && n14 == 0,
                 "response with both Transfer-Encoding and Content-Length must return kBadRequest")) {
        return false;
    }

    // 11. Multi-Cookie joining uses "; " and ETag/date handles st_mtime == 0
    {
        const std::string_view multi_cookie_req =
            "GET /profile HTTP/1.1\r\n"
            "Host: localhost\r\n"
            "Cookie: sid=alpha\r\n"
            "Cookie: theme=dark\r\n"
            "\r\n";
        HttpRequestLimits limits;
        HttpRequestView req_view;
        RouteParamsView route_params;
        std::string decode_scratch;
        std::string chunk_scratch;
        bool header_done = false;
        auto [ec, nc] = parse_http1_request_fast(
            multi_cookie_req.data(), multi_cookie_req.size(),
            limits, req_view, decode_scratch, chunk_scratch, header_done);
        if (!require(ec == kNoError && nc == multi_cookie_req.size(), "multi-cookie fast request parse failed")) {
            return false;
        }
        HttpRequest populated;
        populated.populate_from_view(req_view, route_params);
        if (!require(populated.header().header_pairs().get_value("cookie") == "sid=alpha; theme=dark",
                     "populate_from_view must join multiple Cookie headers with '; '")) {
            return false;
        }

        if (!require(ETagGenerator::format_http_date(0) == "Thu, 01 Jan 1970 00:00:00 GMT",
                     "format_http_date(0) must format Unix epoch cleanly")) {
            return false;
        }
        const auto epoch_file = std::filesystem::temp_directory_path() /
            ("galay-epoch-etag-" + std::to_string(static_cast<long long>(::getpid())) + ".txt");
        {
            std::ofstream ofs(epoch_file, std::ios::binary);
            ofs << "epoch-data";
        }
        timespec ts[2]{};
        ts[0].tv_sec = 0;
        ts[0].tv_nsec = 0;
        ts[1].tv_sec = 0;
        ts[1].tv_nsec = 0;
        const int utime_rc = ::utimensat(AT_FDCWD, epoch_file.c_str(), ts, 0);
        struct stat epoch_st{};
        const int stat_rc = ::stat(epoch_file.c_str(), &epoch_st);
        const std::string etag = ETagGenerator::generate(epoch_file.string());
        std::filesystem::remove(epoch_file);
        if (!require(utime_rc == 0 && stat_rc == 0 && epoch_st.st_mtime == 0 &&
                     !etag.empty() && etag != "\"\"" && etag.find("-0\"") != std::string::npos,
                     "st_mtime == 0 (SOURCE_DATE_EPOCH=0) must be treated as valid")) {
            return false;
        }

        // Report #9: chunked integer overflow when max_body_size == 0
        {
            const std::string_view huge_chunk = "fffffffffffffffe\r\n";
            std::string chunk_out;
            size_t chunk_consumed = 0;
            const HttpErrorCode chunk_err = fast_detail::decode_chunked_body_contiguous(
                huge_chunk.data(), huge_chunk.size(), 0, chunk_out, chunk_consumed);
            if (!require(chunk_err == kIncomplete,
                         "huge chunk size with max_body_size==0 must not overflow chunk_size+2")) {
                return false;
            }
        }

        // Report #11: request header name tchar validation & bare LF / NUL in value
        {
            const std::string_view bad_reqs[] = {
                "GET / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding : chunked\r\n\r\n",
                "GET / HTTP/1.1\r\nHost: localhost\r\n obs-fold: bad\r\n\r\n",
                "GET / HTTP/1.1\r\nHost: localhost\r\nX-Smuggle: a\nTransfer-Encoding: chunked\r\n\r\n",
            };
            for (const auto raw : bad_reqs) {
                HttpRequestLimits lim;
                HttpRequestView view;
                std::string d_scratch;
                std::string c_scratch;
                bool h_done = false;
                auto [err, consumed] = parse_http1_request_fast(
                    raw.data(), raw.size(), lim, view, d_scratch, c_scratch, h_done);
                if (!require(err == kBadRequest && consumed == 0,
                             "request fast parser must reject invalid header name / bare LF")) {
                    return false;
                }
            }
            std::string nul_req = "GET / HTTP/1.1\r\nHost: localhost\r\nX-Nul: a";
            nul_req.push_back('\0');
            nul_req.append("b\r\n\r\n");
            HttpRequestLimits lim;
            HttpRequestView view;
            std::string d_scratch;
            std::string c_scratch;
            bool h_done = false;
            auto [nul_err, nul_consumed] = parse_http1_request_fast(
                nul_req.data(), nul_req.size(), lim, view, d_scratch, c_scratch, h_done);
            if (!require(nul_err == kBadRequest && nul_consumed == 0,
                         "request fast parser must reject NUL in header value")) {
                return false;
            }
        }

        // Report #12: split target on '?' before percent-decoding (fast & slow paths)
        {
            const std::string_view req_str =
                "GET /a%3Fb?q=a%26b%3Dc&x=1 HTTP/1.1\r\n"
                "Host: localhost\r\n"
                "\r\n";
            HttpRequestLimits lim;
            HttpRequestView view;
            RouteParamsView rp;
            std::string d_scratch;
            std::string c_scratch;
            bool h_done = false;
            auto [err, consumed] = parse_http1_request_fast(
                req_str.data(), req_str.size(), lim, view, d_scratch, c_scratch, h_done);
            if (!require(err == kNoError && consumed == req_str.size(),
                         "encoded target fast parse failed")) {
                return false;
            }
            if (!require(view.path() == "/a?b" &&
                         view.raw_query() == "q=a%26b%3Dc&x=1" &&
                         view.query_param("q") == "a&b=c" &&
                         view.query_param("x") == "1" &&
                         !view.query().has("b"),
                         "fast path must not let %3F/%26/%3D corrupt path or inject query params")) {
                return false;
            }

            HttpRequestHeader slow_hdr;
            const HttpErrorCode slow_err = slow_hdr.set_request_target("/a%3Fb?q=a%26b%3Dc&x=1");
            if (!require(slow_err == kNoError &&
                         slow_hdr.uri() == "/a?b" &&
                         slow_hdr.args().size() == 2 &&
                         slow_hdr.args().get("q") == "a&b=c" &&
                         slow_hdr.args().get("x") == "1",
                         "slow path set_request_target must not inject query params via %26/%3D")) {
                return false;
            }
        }

        // Report #14: bodiless 1xx/204 response writer & buffer append strip Content-Length,
        // slow HttpResponse rejects duplicate Content-Length, ETag strong comparison & nsec
        {
            std::string out_100;
            HttpResponseWriter w100(out_100, true, false);
            w100.status(HttpStatusCode::Continue_100)
                .header("Content-Length", "99")
                .body("ignored");
            if (!require(out_100.find("Content-Length") == std::string::npos &&
                         out_100.find("ignored") == std::string::npos,
                         "1xx response writer must omit Content-Length and body")) {
                return false;
            }

            HttpResponse resp204;
            resp204.header().version() = HttpVersion::HttpVersion_1_1;
            resp204.header().code() = HttpStatusCode::NoContent_204;
            if (!require(resp204.header().header_pairs().add_header_pair("Content-Length", "42") == kNoError,
                         "setup Content-Length on 204 response failed")) {
                return false;
            }
            resp204.set_body_str("should-drop");
            std::string out_204;
            append_http_response_to_buffer(out_204, resp204, true, false);
            if (!require(out_204.find("Content-Length") == std::string::npos &&
                         out_204.find("content-length") == std::string::npos &&
                         out_204.find("should-drop") == std::string::npos,
                         "append_http_response_to_buffer must strip Content-Length and body on 204")) {
                return false;
            }

            // Slow HttpResponse::from_io_vec rejects duplicate Content-Length
            const std::string dup_cl_resp =
                "HTTP/1.1 200 OK\r\n"
                "Content-Length: 2\r\n"
                "Content-Length: 5\r\n"
                "\r\n"
                "ok";
            HttpResponse slow_resp;
            std::vector<iovec> iovs{{.iov_base = const_cast<char*>(dup_cl_resp.data()),
                                     .iov_len = dup_cl_resp.size()}};
            auto [dup_err, dup_consumed] = slow_resp.from_io_vec(iovs);
            if (!require(dup_err == kBadRequest && dup_consumed < 0,
                         "slow HttpResponse parser must reject duplicate Content-Length")) {
                return false;
            }

            // ETag strong comparison for If-Match / If-Range and nsec sensitivity
            if (!require(!ETagGenerator::match_if_match("\"abc\"", "W/\"abc\"") &&
                         ETagGenerator::match_if_match("\"abc\"", "\"abc\"") &&
                         ETagGenerator::match_if_none_match("\"abc\"", "W/\"abc\"") &&
                         !ETagGenerator::match_if_range("\"abc\"", "W/\"abc\"", 0) &&
                         ETagGenerator::match_if_range("\"abc\"", "\"abc\"", 0) &&
                         ETagGenerator::format_strong(1, 10, 100, 1) !=
                             ETagGenerator::format_strong(1, 10, 100, 2),
                         "ETag strong comparison and nsec precision checks failed")) {
                return false;
            }
        }

        // Report #10: wrapped partial response header (2 iovecs) followed by contiguous completion (1 iovec)
        {
            galay::async::AsyncTcpSocket dummy_sock(GHandle{-1});
            HttpSession session(dummy_sock, 64);
            // Advance read/write cursor near end of 64B ring so the first chunk wraps across 2 iovecs
            const std::string filler(56, 'z');
            const size_t wf = session.get_ring_buffer().try_write_batch(filler.data(), filler.size());
            session.get_ring_buffer().consume(wf);

            galay::http::detail::HttpSessionState<galay::async::AsyncTcpSocket> state(
                session, std::string("GET / HTTP/1.1\r\nHost: localhost\r\n\r\n"));

            const std::string_view part1 = "HTTP/1.1 200 OK\r\nX-Wrap: ";
            const size_t w1 = session.get_ring_buffer().try_write_batch(part1.data(), part1.size());
            state.m_total_received += w1;
            const bool done1 = state.parse_from_ring_buffer();
            if (!require(!done1 && !state.m_error.has_value(),
                         "wrapped partial response header should remain incomplete without error")) {
                return false;
            }

            const std::string_view part2 = "ok\r\nContent-Length: 2\r\n\r\nhi";
            const size_t w2 = session.get_ring_buffer().try_write_batch(part2.data(), part2.size());
            state.m_total_received += w2;
            const bool done2 = state.parse_from_ring_buffer();
            auto res = state.take_result();
            if (!require(done2 && res.has_value() && res->has_value() &&
                         (*res)->header().code() == HttpStatusCode::OK_200 &&
                         (*res)->body_str() == "hi",
                         "wrapped partial header followed by contiguous tail must not re-enter fast parser")) {
                return false;
            }
        }
    }

    return true;
}

bool test_r2_fast_slow_ows_and_status_code_parity()
{
    using namespace galay::http;

    // 1. Request trailing OWS trimming parity (fast path vs slow path)
    const std::string_view req_raw =
        "GET /items HTTP/1.1\r\n"
        "Host: example.com \t \r\n"
        "If-None-Match: \"etag-1\" \t\r\n"
        "X-Custom: value-with-spaces  \t \r\n"
        "Content-Length: 4 \t \r\n"
        "\r\n"
        "ping";

    HttpRequestLimits limits;
    HttpRequestView fast_view;
    std::string decode_scratch;
    std::string chunk_scratch;
    bool header_done = false;
    auto [fast_req_err, fast_req_consumed] = parse_http1_request_fast(
        req_raw.data(), req_raw.size(), limits, fast_view, decode_scratch, chunk_scratch, header_done);
    if (!require(fast_req_err == kNoError && fast_req_consumed == req_raw.size(),
                 "R2-07 fast request parse with trailing OWS failed")) {
        return false;
    }

    HttpRequest slow_req;
    std::vector<iovec> req_iov{{const_cast<char*>(req_raw.data()), req_raw.size()}};
    auto [slow_req_err, slow_req_consumed] = slow_req.from_io_vec(req_iov);
    if (!require(slow_req_err == kNoError && static_cast<size_t>(slow_req_consumed) == req_raw.size(),
                 "R2-07 slow request parse with trailing OWS failed")) {
        return false;
    }

    if (!require(fast_view.header("host") == "example.com" &&
                     fast_view.header("host") == slow_req.header().header_pairs().get_value("host"),
                 "R2-07 request Host trailing OWS parity mismatch") ||
        !require(fast_view.header("if-none-match") == "\"etag-1\"" &&
                     fast_view.header("if-none-match") == slow_req.header().header_pairs().get_value("if-none-match"),
                 "R2-07 request If-None-Match trailing OWS parity mismatch") ||
        !require(fast_view.header("x-custom") == "value-with-spaces" &&
                     fast_view.header("x-custom") == slow_req.header().header_pairs().get_value("x-custom"),
                 "R2-07 request custom header trailing OWS parity mismatch") ||
        !require(fast_view.body() == "ping" && fast_view.body() == slow_req.body_str(),
                 "R2-07 request Content-Length with trailing OWS body parity mismatch")) {
        return false;
    }

    // 2. Response trailing OWS trimming parity (fast path vs slow path)
    const std::string_view resp_raw =
        "HTTP/1.1 200 OK\r\n"
        "ETag: \"v42\" \t \r\n"
        "X-Custom: resp-val\t  \r\n"
        "Content-Length: 4 \t\r\n"
        "\r\n"
        "pong";

    HttpResponse fast_resp;
    auto [fast_resp_err, fast_resp_consumed] = parse_http1_response_fast(
        resp_raw.data(), resp_raw.size(), 1024, HttpMethod::GET, fast_resp);
    if (!require(fast_resp_err == kNoError && fast_resp_consumed == resp_raw.size() && fast_resp.is_complete(),
                 "R2-07 fast response parse with trailing OWS failed")) {
        return false;
    }

    HttpResponse slow_resp;
    std::vector<iovec> resp_iov{{const_cast<char*>(resp_raw.data()), resp_raw.size()}};
    auto [slow_resp_err, slow_resp_consumed] = slow_resp.from_io_vec(resp_iov, 1024, HttpMethod::GET);
    if (!require(slow_resp_err == kNoError && static_cast<size_t>(slow_resp_consumed) == resp_raw.size() &&
                     slow_resp.is_complete(),
                 "R2-07 slow response parse with trailing OWS failed")) {
        return false;
    }

    if (!require(fast_resp.header().header_pairs().get_value("etag") == "\"v42\"" &&
                     fast_resp.header().header_pairs().get_value("etag") ==
                         slow_resp.header().header_pairs().get_value("etag"),
                 "R2-07 response ETag trailing OWS parity mismatch") ||
        !require(fast_resp.header().header_pairs().get_value("x-custom") == "resp-val" &&
                     fast_resp.header().header_pairs().get_value("x-custom") ==
                         slow_resp.header().header_pairs().get_value("x-custom"),
                 "R2-07 response custom header trailing OWS parity mismatch") ||
        !require(fast_resp.body_str() == "pong" && fast_resp.body_str() == slow_resp.body_str(),
                 "R2-07 response Content-Length with trailing OWS body parity mismatch")) {
        return false;
    }

    // 3. Non-3-digit status code rejection parity (e.g. "0200")
    const std::string_view bad_status_cases[] = {
        "HTTP/1.1 0200 OK\r\n\r\n",
        "HTTP/1.1 2000 OK\r\n\r\n",
        "HTTP/1.1 20 OK\r\n\r\n",
    };
    for (const auto raw : bad_status_cases) {
        HttpResponse f_out;
        auto [fe, fn] = parse_http1_response_fast(raw.data(), raw.size(), 1024, HttpMethod::GET, f_out);
        HttpResponse s_out;
        std::vector<iovec> iov{{const_cast<char*>(raw.data()), raw.size()}};
        auto [se, sn] = s_out.from_io_vec(iov, 1024, HttpMethod::GET);
        (void)sn; // 仅校验错误码一致性
        if (!require(fe == kHttpCodeInvalid && fn == 0 && se == kHttpCodeInvalid,
                     "R2-07 non-3-digit status code must fail with kHttpCodeInvalid in both fast and slow parsers")) {
            return false;
        }
    }

    return true;
}

bool test_http_007_noexcept_and_http_008_populate_has_host()
{
    using namespace galay::http;

    // HTTP-007: compile-time noexcept checks & behavioral tests
    static_assert(noexcept(std::declval<const HeadersView&>().find(std::string_view{})),
                  "HeadersView::find must be noexcept");
    static_assert(noexcept(std::declval<const QueryView&>().get(std::string_view{})),
                  "QueryView::get must be noexcept");
    static_assert(noexcept(std::declval<server_detail::ConnectionBuffers&>().reset_for_pool()),
                  "ConnectionBuffers::reset_for_pool must be noexcept");
    static_assert(std::is_nothrow_destructible_v<server_detail::PooledConnectionBuffers>,
                  "PooledConnectionBuffers destructor must be noexcept");

    {
        QueryView qv;
        qv.reset("a=1&b=hello%20world&a=2");
        if (!require(qv.get("a") == "2" && qv.get("b") == "hello world",
                     "HTTP-007 QueryView::ensure_parsed behavioral check failed")) {
            return false;
        }
    }

    {
        HeadersView hv;
        hv.add("X-Multi", "v1");
        hv.add("X-Multi", "v2");
        const auto found = hv.find("x-multi");
        if (!require(found.has_value() && *found == "v1, v2",
                     "HTTP-007 HeadersView::find duplicate uncommon folding failed")) {
            return false;
        }
    }

    {
        server_detail::PooledConnectionBuffers pooled;
        auto& bufs = pooled.get();
        bufs.read_buf.resize(32768);
        bufs.write_buf.assign(32768, 'W');
        bufs.reset_for_pool();
        if (!require(bufs.read_buf.size() == server_detail::ConnectionBuffers::kInitialReadCapacity &&
                         bufs.write_buf.empty(),
                     "HTTP-007 ConnectionBuffers::reset_for_pool failed")) {
            return false;
        }
    }

    // HTTP-008: HttpRequest::populate_from_view must preserve has_host_header()
    {
        const std::string_view with_host =
            "GET /hello HTTP/1.1\r\nHost: example.com\r\nX-Test: 1\r\n\r\n";
        HttpRequestLimits limits;
        HttpRequestView view;
        std::string uri_scratch;
        std::string chunk_scratch;
        bool hdr_ok = false;
        auto [err, consumed] = parse_http1_request_fast(
            with_host.data(), with_host.size(), limits, view, uri_scratch, chunk_scratch, hdr_ok);
        if (!require(err == kNoError && consumed == with_host.size(),
                     "HTTP-008 parse request with Host failed")) {
            return false;
        }
        HttpRequest materialized;
        RouteParamsView params;
        materialized.populate_from_view(view, params);
        if (!require(materialized.header().has_host_header(),
                     "HTTP-008 populate_from_view must set has_host_header() == true when Host is present")) {
            return false;
        }
    }

    {
        const std::string_view without_host =
            "GET /hello HTTP/1.0\r\nX-Test: 1\r\n\r\n";
        HttpRequestLimits limits;
        HttpRequestView view;
        std::string uri_scratch;
        std::string chunk_scratch;
        bool hdr_ok = false;
        auto [err, consumed] = parse_http1_request_fast(
            without_host.data(), without_host.size(), limits, view, uri_scratch, chunk_scratch, hdr_ok);
        if (!require(err == kNoError && consumed == without_host.size(),
                     "HTTP-008 parse HTTP/1.0 request without Host failed")) {
            return false;
        }
        HttpRequest materialized;
        RouteParamsView params;
        materialized.populate_from_view(view, params);
        if (!require(!materialized.header().has_host_header(),
                     "HTTP-008 populate_from_view must set has_host_header() == false when Host is absent")) {
            return false;
        }
    }

    return true;
}

} // namespace

void* operator new(std::size_t size) { return tracked_alloc(size); }
void* operator new[](std::size_t size) { return tracked_alloc(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept { return tracked_alloc(size); }
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept { return tracked_alloc(size); }
void* operator new(std::size_t size, std::align_val_t alignment)
{
    if (g_count_allocations) {
        ++g_allocations;
    }
    const std::size_t align_val = static_cast<std::size_t>(alignment);
    const std::size_t effective_align = align_val < sizeof(void*) ? sizeof(void*) : align_val;
    const std::size_t rounded = ((size == 0 ? 1 : size) + effective_align - 1) & ~(effective_align - 1);
    if (void* ptr = std::aligned_alloc(effective_align, rounded)) {
        return ptr;
    }
    std::abort();
}
void* operator new[](std::size_t size, std::align_val_t alignment) { return ::operator new(size, alignment); }
void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept { return ::operator new(size, alignment); }
void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept { return ::operator new(size, alignment); }
void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, const std::nothrow_t&) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::align_val_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t, std::align_val_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::align_val_t, const std::nothrow_t&) noexcept { std::free(ptr); }
void operator delete[](void* ptr) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, const std::nothrow_t&) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::align_val_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t, std::align_val_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::align_val_t, const std::nothrow_t&) noexcept { std::free(ptr); }

int main()
{
    if (!test_zero_allocation_hot_path() ||
        !test_security_and_chunked_and_populate() ||
        !test_response_fast_parser() ||
        !test_r2_fast_slow_ows_and_status_code_parity() ||
        !test_http_007_noexcept_and_http_008_populate_has_host()) {
        return 1;
    }
    std::cout << "T90-HttpFastPath PASS\n";
    return 0;
}
