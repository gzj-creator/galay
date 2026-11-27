/**
 * @file t90_http_fast_path.cc
 * @brief 验证零拷贝 HTTP/1.1 快速解析器、零分配路由视图与直写响应器
 */

#include <galay/cpp/galay-http/protoc/http_fast.h>
#include <galay/cpp/galay-http/protoc/http_request.h>
#include <galay/cpp/galay-http/server/http_router.h>

#include <cassert>
#include <cstdlib>
#include <iostream>
#include <new>
#include <string>
#include <string_view>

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
        "Content-Length: 10\r\n"
        "\r\n1234";
    auto [err5, c5] = parse_http1_request_fast(
        partial_body.data(), partial_body.size(), limits, view, decode_scratch, chunk_scratch, header_done);
    if (!require(err5 == kIncomplete && header_done, "partial body must report kIncomplete + header_done")) {
        return false;
    }

    return true;
}

} // namespace

void* operator new(std::size_t size) { return tracked_alloc(size); }
void* operator new[](std::size_t size) { return tracked_alloc(size); }
void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { std::free(ptr); }

int main()
{
    if (!test_zero_allocation_hot_path() || !test_security_and_chunked_and_populate()) {
        return 1;
    }
    std::cout << "T90-HttpFastPath PASS\n";
    return 0;
}
