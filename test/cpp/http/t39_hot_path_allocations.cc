/**
 * @file t39_hot_path_allocations.cc
 * @brief Lock allocation-free HTTP hot paths.
 */

#include <galay/cpp/galay-http/builder/http_builder.h>
#include <galay/cpp/galay-http/protoc/http_chunk.h>
#include <galay/cpp/galay-http/protoc/http_header.h>
#include <galay/cpp/galay-http/server/http_etag.h>

#include <array>
#include <cstdlib>
#include <iostream>
#include <new>
#include <string>
#include <string_view>

namespace {

bool g_count_allocations = false;
std::size_t g_allocations = 0;

void* allocate(std::size_t size)
{
    if (g_count_allocations) {
        ++g_allocations;
    }
    if (void* pointer = std::malloc(size == 0 ? 1 : size)) {
        return pointer;
    }
    std::abort();
}

bool require(bool condition, const char* message)
{
    if (!condition) {
        std::cerr << message << '\n';
        return false;
    }
    return true;
}

std::size_t count_allocations(auto&& operation)
{
    g_allocations = 0;
    g_count_allocations = true;
    operation();
    g_count_allocations = false;
    return g_allocations;
}

bool check_chunk_allocations()
{
    constexpr std::size_t payload_size = 65536;
    const std::string payload(payload_size, 'x');
    const std::string expected_prefix = "10000\r\n";

    std::string from_string;
    const std::size_t from_string_allocations = count_allocations([&] {
        from_string = galay::http::Chunk::to_chunk(payload, false);
    });
    if (!require(from_string_allocations == 1, "Chunk::to_chunk(string) allocation count changed")) {
        return false;
    }
    if (!require(from_string.size() == payload_size + expected_prefix.size() + 2,
                 "Chunk::to_chunk(string) produced an unexpected size")) {
        return false;
    }
    if (!require(std::string_view(from_string).substr(0, expected_prefix.size()) == expected_prefix,
                 "Chunk::to_chunk(string) produced an unexpected prefix")) {
        return false;
    }
    if (!require(std::string_view(from_string).substr(expected_prefix.size(), payload_size) == payload,
                 "Chunk::to_chunk(string) changed the payload")) {
        return false;
    }
    if (!require(std::string_view(from_string).substr(from_string.size() - 2) == "\r\n",
                 "Chunk::to_chunk(string) omitted the final CRLF")) {
        return false;
    }

    std::string from_buffer;
    const std::size_t from_buffer_allocations = count_allocations([&] {
        from_buffer = galay::http::Chunk::to_chunk(payload.data(), payload.size(), false);
    });
    if (!require(from_buffer_allocations == 1, "Chunk::to_chunk(buffer) allocation count changed")) {
        return false;
    }
    return require(from_buffer == from_string, "Chunk::to_chunk overloads disagree");
}

bool check_no_allocation_lookup(const galay::http::HeaderPair& headers,
                                const std::string& key, const std::string* expected)
{
    const std::string* value = nullptr;
    const std::size_t allocations = count_allocations([&] {
        value = headers.get_value_ptr(key);
    });
    if (allocations != 0) {
        std::cerr << "lowercase header lookup allocated: " << key
                  << ", allocations=" << allocations << '\n';
        return false;
    }
    return require(expected == nullptr ? value == nullptr : value != nullptr && *value == *expected,
                   "lowercase header lookup returned an unexpected value");
}

bool check_server_header_allocations()
{
    galay::http::HeaderPair headers(galay::http::HeaderPair::Mode::ServerSide);
    const galay::http::HeaderPair empty_headers(galay::http::HeaderPair::Mode::ServerSide);
    // The longest common key exceeds libstdc++'s short-string capacity.
    const std::string common_key = "if-modified-since";
    const std::string common_value = "Wed, 21 Oct 2015 07:28:00 GMT";
    const std::string uncommon_key = "x-uncommon-header-name-for-allocation-test";
    const std::string uncommon_value = "uncommon-value";
    const std::string missing_uncommon_key = "x-missing-header-name-for-allocation-test";
    if (!require(headers.add_header_pair(common_key, common_value) == galay::http::kNoError,
                 "failed to add common header") ||
        !require(headers.add_header_pair(uncommon_key, uncommon_value) == galay::http::kNoError,
                 "failed to add uncommon header")) {
        return false;
    }

    if (!check_no_allocation_lookup(headers, common_key, &common_value) ||
        !check_no_allocation_lookup(empty_headers, common_key, nullptr) ||
        !check_no_allocation_lookup(headers, uncommon_key, &uncommon_value) ||
        !check_no_allocation_lookup(headers, missing_uncommon_key, nullptr)) {
        return false;
    }

    const std::string mixed_common_key = "If-MoDiFiEd-SiNcE";
    const std::string mixed_uncommon_key = "X-Uncommon-Header-Name-For-Allocation-Test";
    const auto* mixed_common_value = headers.get_value_ptr(mixed_common_key);
    const auto* mixed_uncommon_value = headers.get_value_ptr(mixed_uncommon_key);
    return require(mixed_common_value != nullptr && *mixed_common_value == common_value,
                   "mixed-case common header lookup failed") &&
           require(mixed_uncommon_value != nullptr && *mixed_uncommon_value == uncommon_value,
                   "mixed-case uncommon header lookup failed");
}

bool check_client_header_semantics()
{
    galay::http::HeaderPair headers(galay::http::HeaderPair::Mode::ClientSide);
    const std::string key = "x-client-header-name";
    const std::string value = "client-value";
    if (!require(headers.add_header_pair(key, value) == galay::http::kNoError,
                 "failed to add client header")) {
        return false;
    }

    const std::string title_case_key = "X-Client-Header-Name";
    const std::string upper_case_key = "X-CLIENT-HEADER-NAME";
    const std::string missing_key = "X-Missing-Client-Header";
    const auto* lowercase_value = headers.get_value_ptr(key);
    const auto* title_case_value = headers.get_value_ptr(title_case_key);
    const auto* upper_case_value = headers.get_value_ptr(upper_case_key);
    return require(lowercase_value != nullptr && *lowercase_value == value,
                   "client lowercase lookup failed") &&
           require(title_case_value != nullptr && *title_case_value == value,
                   "client title-case lookup failed") &&
           require(upper_case_value != nullptr && *upper_case_value == value,
                   "client uppercase lookup failed") &&
           require(headers.get_value_ptr(missing_key) == nullptr,
                   "client missing header lookup returned a value");
}

bool check_for_each_header_zero_allocation_with_large_capture()
{
    galay::http::HeaderPair headers(galay::http::HeaderPair::Mode::ServerSide);
    if (!require(headers.add_header_pair("Host", "example.com") == galay::http::kNoError,
                 "failed to add Host header") ||
        !require(headers.add_header_pair("X-Custom", "value") == galay::http::kNoError,
                 "failed to add X-Custom header")) {
        return false;
    }

    // Exceeds std::function small-buffer optimization (> 64 bytes), so type-erasing into
    // std::function would heap-allocate on every call.
    std::array<std::size_t, 16> heavy_capture{};
    heavy_capture.fill(1);
    std::size_t visited = 0;
    const std::size_t allocations = count_allocations([&] {
        headers.for_each_header(
            [heavy_capture, &visited](std::string_view key, std::string_view value) {
                visited += heavy_capture[0] + (key.empty() ? 0 : 0) + (value.empty() ? 0 : 0);
            });
    });
    return require(allocations == 0, "HeaderPair::for_each_header heap-allocated for large lambda") &&
           require(visited == 2, "HeaderPair::for_each_header visited an unexpected count");
}

bool check_builder_zero_copy_rvalue_and_string_view_allocations()
{
    std::string large_body(4096, 'b');
    const char* body_ptr = large_body.data();
    auto body_builder = galay::http::Http1_1RequestBuilder::post("/v1/raw");
    const std::size_t body_move_allocs = count_allocations([&] {
        body_builder.body(std::move(large_body));
    });
    galay::http::HttpRequest body_req = body_builder.build_move();
    if (!require(body_move_allocs == 0, "Http1_1RequestBuilder::body(std::string&&) allocated") ||
        !require(body_req.body_str().data() == body_ptr,
                 "Http1_1RequestBuilder::body(std::string&&) did not move body buffer")) {
        return false;
    }

    std::string large_json(4096, 'j');
    const char* json_ptr = large_json.data();
    auto req_builder = galay::http::Http1_1RequestBuilder::post("/v1/items");
    req_builder.host("example.com");
    // Only the 31-byte Content-Type header value may allocate once; the 4 KiB JSON body must move zero-copy.
    const std::size_t req_json_allocs = count_allocations([&] {
        req_builder.json(std::move(large_json));
    });
    galay::http::HttpRequest req = req_builder.build_move();
    if (!require(req_json_allocs <= 1, "Http1_1RequestBuilder::json(std::string&&) copied body") ||
        !require(req.body_str().data() == json_ptr,
                 "Http1_1RequestBuilder::json(std::string&&) did not move body buffer")) {
        return false;
    }

    std::string large_html(4096, 'h');
    const char* html_ptr = large_html.data();
    auto resp_builder = galay::http::Http1_1ResponseBuilder::ok();
    const std::size_t resp_html_allocs = count_allocations([&] {
        resp_builder.html(std::move(large_html));
    });
    galay::http::HttpResponse resp = resp_builder.build_move();
    if (!require(resp_html_allocs <= 1, "Http1_1ResponseBuilder::html(std::string&&) copied body") ||
        !require(resp.body_str().data() == html_ptr,
                 "Http1_1ResponseBuilder::html(std::string&&) did not move body buffer")) {
        return false;
    }

    std::string large_text(4096, 't');
    const char* text_ptr = large_text.data();
    auto text_builder = galay::http::Http1_1ResponseBuilder::ok();
    const std::size_t resp_text_allocs = count_allocations([&] {
        text_builder.text(std::move(large_text));
    });
    galay::http::HttpResponse text_resp = text_builder.build_move();
    if (!require(resp_text_allocs <= 1, "Http1_1ResponseBuilder::text(std::string&&) copied body") ||
        !require(text_resp.body_str().data() == text_ptr,
                 "Http1_1ResponseBuilder::text(std::string&&) did not move body buffer")) {
        return false;
    }

    // ServerSide common header via string_view avoids constructing a temporary key std::string.
    const std::string long_common_key = "if-modified-since";
    const std::string_view key_view(long_common_key);
    auto sv_builder = galay::http::Http1_1RequestBuilder::get(
        "/cache", galay::http::HeaderPair::Mode::ServerSide);
    const std::size_t sv_header_allocs = count_allocations([&] {
        sv_builder.header(key_view, std::string_view("0"));
    });
    return require(sv_header_allocs == 0,
                   "Http1_1RequestBuilder::header(string_view, string_view) allocated key temporary");
}

bool check_etag_matching_zero_allocation()
{
    // Use non-SSO >64-byte entity tags and multi-item conditional headers to ensure zero std::string temporaries.
    const std::string strong_tag = "\"" + std::string(80, 'a') + "\"";
    const std::string weak_tag = "W/" + strong_tag;
    const std::string other_tag = "\"" + std::string(80, 'b') + "\"";
    const std::string list_header = "  " + other_tag + ", \"comma,in,tag\", " + weak_tag + "  ";
    const std::string strong_list_header = other_tag + ", " + strong_tag;

    bool weak_eq = false;
    bool strong_eq = false;
    bool strong_reject_weak = true;
    bool inm_hit = false;
    bool im_weak_hit = true;
    bool im_strong_hit = false;
    bool ir_strong_hit = false;
    bool ir_weak_hit = true;

    const std::size_t allocs = count_allocations([&] {
        weak_eq = galay::http::ETagGenerator::match(
            std::string_view(strong_tag), std::string_view(weak_tag));
        strong_eq = galay::http::ETagGenerator::match_strong(
            std::string_view(strong_tag), std::string_view(strong_tag));
        strong_reject_weak = galay::http::ETagGenerator::match_strong(
            std::string_view(strong_tag), std::string_view(weak_tag));
        inm_hit = galay::http::ETagGenerator::match_if_none_match(
            std::string_view(strong_tag), std::string_view(list_header));
        im_weak_hit = galay::http::ETagGenerator::match_if_match(
            std::string_view(strong_tag), std::string_view(list_header));
        im_strong_hit = galay::http::ETagGenerator::match_if_match(
            std::string_view(strong_tag), std::string_view(strong_list_header));
        ir_strong_hit = galay::http::ETagGenerator::match_if_range(
            std::string_view(strong_tag), std::string_view(strong_tag), 0);
        ir_weak_hit = galay::http::ETagGenerator::match_if_range(
            std::string_view(strong_tag), std::string_view(weak_tag), 0);
    });

    return require(allocs == 0, "ETagGenerator::match* heap-allocated on string_view hot path") &&
           require(weak_eq && strong_eq && !strong_reject_weak && inm_hit &&
                   !im_weak_hit && im_strong_hit && ir_strong_hit && !ir_weak_hit,
                   "ETagGenerator::match* returned unexpected result");
}

} // namespace

void* operator new(std::size_t size)
{
    return allocate(size);
}

void* operator new[](std::size_t size)
{
    return allocate(size);
}

void operator delete(void* pointer) noexcept
{
    std::free(pointer);
}

void operator delete(void* pointer, std::size_t) noexcept
{
    std::free(pointer);
}

void operator delete[](void* pointer) noexcept
{
    std::free(pointer);
}

void operator delete[](void* pointer, std::size_t) noexcept
{
    std::free(pointer);
}

int main()
{
    if (!check_chunk_allocations() || !check_server_header_allocations() ||
        !check_client_header_semantics() ||
        !check_for_each_header_zero_allocation_with_large_capture() ||
        !check_builder_zero_copy_rvalue_and_string_view_allocations() ||
        !check_etag_matching_zero_allocation()) {
        return 1;
    }
    std::cout << "T39-HotPathAllocations PASS\n";
    return 0;
}
