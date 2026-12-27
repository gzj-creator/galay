/**
 * @file t89_h2static_file.cc
 * @brief HTTP/2 static file metadata/cache tests
 */

#include <galay/cpp/galay-http2/server/h2_static_file.h>
#include <galay/cpp/galay-http2/client/h2c_client.h>
#include <galay/cpp/galay-http2/server/http2_server.h>
#include <galay/cpp/galay-http/server/http_router.h>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <arpa/inet.h>
#include <atomic>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace galay::http2;
using namespace galay::kernel;

namespace {

std::string header_value(const H2StaticFileLookup& lookup, const std::string& name)
{
    for (const auto& header : lookup.headers) {
        if (header.name == name) {
            return header.value;
        }
    }
    return "";
}

std::string response_header(const Http2Stream::ptr& stream, const std::string& name)
{
    if (!stream) {
        return "";
    }
    for (const auto& header : stream->response().headers) {
        if (header.name == name) {
            return header.value;
        }
    }
    return "";
}

std::atomic<bool> g_done{false};
std::atomic<bool> g_ok{false};
std::atomic<int> g_fallback_requests{0};

Task<void> fallback_active_handler(Http2ConnContext& ctx)
{
    while (true) {
        auto streams = co_await ctx.get_active_streams(16);
        if (!streams) {
            break;
        }
        for (auto& stream : *streams) {
            auto events = stream->take_events();
            if (!has_http2_stream_event(events, Http2StreamEvent::RequestComplete)) {
                continue;
            }
            g_fallback_requests.fetch_add(1, std::memory_order_relaxed);
            stream->send_headers(
                Http2Headers().status(500).content_type("text/plain").content_length(0),
                true,
                true);
        }
    }
    co_return;
}

Http2Stream::ptr send_request(H2cClient& client,
                             uint16_t port,
                             const std::string& method,
                             const std::string& path,
                             std::vector<Http2HeaderField> extra = {})
{
    auto* conn = client.get_conn();
    if (conn == nullptr || conn->stream_manager() == nullptr) {
        return nullptr;
    }

    auto stream = conn->stream_manager()->allocate_stream();
    if (!stream) {
        return nullptr;
    }
    const std::string authority = "127.0.0.1:" + std::to_string(port);
    std::vector<Http2HeaderField> headers{
        {":method", method},
        {":scheme", "http"},
        {":authority", authority},
        {":path", path},
    };
    headers.insert(headers.end(),
                   std::make_move_iterator(extra.begin()),
                   std::make_move_iterator(extra.end()));
    stream->send_headers(headers, true, true);
    return stream;
}

Task<void> run_integration_client(uint16_t port)
{
    H2cClient client(H2cClientBuilder().build());
    auto connect_result = co_await client.connect("127.0.0.1", port);
    if (!connect_result) {
        std::cerr << "[T89] connect failed: " << connect_result.error().message() << "\n";
        g_done = true;
        co_return;
    }
    auto upgrade_result = co_await client.upgrade("/files/small.txt");
    if (!upgrade_result) {
        std::cerr << "[T89] upgrade failed: " << upgrade_result.error().to_string() << "\n";
        g_done = true;
        co_return;
    }

    auto small = client.get("/files/small.txt");
    auto small_done = co_await small->wait_response_complete();
    if (!small_done || small->response().status != 200 ||
        small->response().body != std::string(1024, 'a') ||
        response_header(small, "content-length") != "1024" ||
        response_header(small, "content-type") != "text/plain") {
        std::cerr << "[T89] GET 1KB file failed status=" << small->response().status
                  << " size=" << small->response().body.size() << "\n";
        g_done = true;
        co_return;
    }

    auto small_query = client.get("/files/small.txt?fast=1");
    auto small_query_done = co_await small_query->wait_response_complete();
    if (!small_query_done || small_query->response().status != 200 ||
        small_query->response().body != std::string(1024, 'a') ||
        response_header(small_query, "content-length") != "1024") {
        std::cerr << "[T89] GET query file failed status=" << small_query->response().status
                  << " size=" << small_query->response().body.size() << "\n";
        g_done = true;
        co_return;
    }

    auto medium = client.get("/files/medium.bin");
    auto medium_done = co_await medium->wait_response_complete();
    if (!medium_done || medium->response().status != 200 ||
        medium->response().body != std::string(16 * 1024, 'm') ||
        response_header(medium, "content-length") != std::to_string(16 * 1024)) {
        std::cerr << "[T89] GET 16KB file failed status=" << medium->response().status
                  << " size=" << medium->response().body.size() << "\n";
        g_done = true;
        co_return;
    }

    // R1-28: Static files exceeding initial 65,535 B send window (both uncached >64KB and concurrent >conn window)
    auto large1 = client.get("/files/large.bin");
    auto large2 = client.get("/files/large_cached.bin");
    if (!large1 || !large2) {
        std::cerr << "[T89] failed to allocate streams for >65KB static files\n";
        g_done = true;
        co_return;
    }
    auto large1_done = co_await large1->wait_response_complete();
    auto large2_done = co_await large2->wait_response_complete();
    const std::string expected_large(200 * 1024, 'L');
    const std::string expected_large_cached(96 * 1024, 'C');
    if (!large1_done || large1->response().status != 200 ||
        large1->response().body != expected_large ||
        response_header(large1, "content-length") != std::to_string(expected_large.size())) {
        std::cerr << "[T89] R1-28 GET 200KB uncached file failed status=" << large1->response().status
                  << " size=" << large1->response().body.size() << "\n";
        g_done = true;
        co_return;
    }
    if (!large2_done || large2->response().status != 200 ||
        large2->response().body != expected_large_cached ||
        response_header(large2, "content-length") != std::to_string(expected_large_cached.size())) {
        std::cerr << "[T89] R1-28 GET 96KB cached file failed status=" << large2->response().status
                  << " size=" << large2->response().body.size() << "\n";
        g_done = true;
        co_return;
    }

    // Second hit on 96KB cached file (> 65,535 B initial stream window, body != nullptr in cache!)
    auto large2_hit = client.get("/files/large_cached.bin");
    if (!large2_hit) {
        std::cerr << "[T89] R1-28 second GET 96KB cached file stream alloc failed\n";
        g_done = true;
        co_return;
    }
    auto large2_hit_done = co_await large2_hit->wait_response_complete();
    if (!large2_hit_done || large2_hit->response().status != 200 ||
        large2_hit->response().body != expected_large_cached) {
        std::cerr << "[T89] R1-28 second GET 96KB cached file failed status=" << large2_hit->response().status
                  << " size=" << large2_hit->response().body.size() << "\n";
        g_done = true;
        co_return;
    }

    auto head = send_request(client, port, "HEAD", "/files/small.txt");
    auto head_done = co_await head->wait_response_complete();
    if (!head_done || head->response().status != 200 ||
        !head->response().body.empty() ||
        response_header(head, "content-length") != "1024") {
        std::cerr << "[T89] HEAD file failed status=" << head->response().status
                  << " size=" << head->response().body.size() << "\n";
        g_done = true;
        co_return;
    }

    auto range = send_request(
        client, port, "GET", "/files/medium.bin", {{"range", "bytes=0-99"}});
    auto range_done = co_await range->wait_response_complete();
    if (!range_done || range->response().status != 206 ||
        range->response().body != std::string(100, 'm') ||
        response_header(range, "content-range") !=
            ("bytes 0-99/" + std::to_string(16 * 1024))) {
        std::cerr << "[T89] Range file failed status=" << range->response().status
                  << " size=" << range->response().body.size()
                  << " content-range=" << response_header(range, "content-range") << "\n";
        g_done = true;
        co_return;
    }

    auto invalid_range = send_request(
        client, port, "GET", "/files/medium.bin", {{"range", "bytes=999999-1000000"}});
    auto invalid_done = co_await invalid_range->wait_response_complete();
    if (!invalid_done || invalid_range->response().status != 416 ||
        response_header(invalid_range, "content-range") !=
            ("bytes */" + std::to_string(16 * 1024))) {
        std::cerr << "[T89] invalid Range failed status=" << invalid_range->response().status
                  << " content-range=" << response_header(invalid_range, "content-range") << "\n";
        g_done = true;
        co_return;
    }

    // Forbidden HTTP/2 connection-specific / non-trailers TE headers must be rejected with RST_STREAM
    // on both literal (first send) and dynamic-table-indexed (second send) static-file requests.
    for (int attempt = 0; attempt < 2; ++attempt) {
        auto bad_te = send_request(client, port, "GET", "/files/small.txt", {{"te", "gzip"}});
        auto bad_te_done = co_await bad_te->wait_response_complete();
        if (!bad_te_done ||
            bad_te->is_end_headers_received() ||
            bad_te->state() != Http2StreamState::Closed ||
            !bad_te->response().headers.empty() ||
            !bad_te->response().body.empty()) {
            std::cerr << "[T89] forbidden te: gzip static request must be reset on attempt "
                      << attempt << "\n";
            g_done = true;
            co_return;
        }
    }
    auto bad_conn = send_request(
        client, port, "GET", "/files/small.txt", {{"connection", "keep-alive"}});
    auto bad_conn_done = co_await bad_conn->wait_response_complete();
    if (!bad_conn_done ||
        bad_conn->is_end_headers_received() ||
        bad_conn->state() != Http2StreamState::Closed ||
        !bad_conn->response().headers.empty() ||
        !bad_conn->response().body.empty()) {
        std::cerr << "[T89] forbidden connection header static request must be reset\n";
        g_done = true;
        co_return;
    }

    co_await client.shutdown();
    g_ok = true;
    g_done = true;
    co_return;
}

uint16_t pick_free_port()
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return 0;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    if (::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) != 1) {
        ::close(fd);
        return 0;
    }
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return 0;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        ::close(fd);
        return 0;
    }
    const auto p = static_cast<uint16_t>(ntohs(addr.sin_port));
    ::close(fd);
    return p;
}

std::atomic<bool> g_fast_route_done{false};
std::atomic<bool> g_fast_route_ok{false};

Task<void> run_fast_router_query_client(uint16_t port)
{
    H2cClient client(H2cClientBuilder().build());
    auto connect_result = co_await client.connect("127.0.0.1", port);
    if (!connect_result) {
        std::cerr << "[T89] fast router connect failed: " << connect_result.error().message() << "\n";
        g_fast_route_done = true;
        co_return;
    }
    auto upgrade_result = co_await client.upgrade("/fast/init");
    if (!upgrade_result) {
        std::cerr << "[T89] fast router upgrade failed: " << upgrade_result.error().to_string() << "\n";
        g_fast_route_done = true;
        co_return;
    }

    auto s1 = client.get("/fast/42?q=galay&page=3");
    auto s1_done = co_await s1->wait_response_complete();
    if (!s1_done || s1->response().status != 200 || s1->response().body != "42:galay:3") {
        std::cerr << "[T89] H2 fast handler query params failed status=" << s1->response().status
                  << " body=" << s1->response().body << "\n";
        g_fast_route_done = true;
        co_return;
    }

    auto s2 = client.get("/fast/hello%20world?q=zh&page=9");
    auto s2_done = co_await s2->wait_response_complete();
    if (!s2_done || s2->response().status != 200 || s2->response().body != "hello world:zh:9") {
        std::cerr << "[T89] H2 fast handler percent-decoded path + query failed status="
                  << s2->response().status << " body=" << s2->response().body << "\n";
        g_fast_route_done = true;
        co_return;
    }

    auto s3 = client.get("/fast/a%3Fb?q=x&page=7");
    auto s3_done = co_await s3->wait_response_complete();
    if (!s3_done || s3->response().status != 200 || s3->response().body != "a?b:x:7:/fast/a?b") {
        std::cerr << "[T89] H2 fast handler encoded '?' in path failed status="
                  << s3->response().status << " body=" << s3->response().body << "\n";
        g_fast_route_done = true;
        co_return;
    }

    co_await client.shutdown();
    g_fast_route_ok = true;
    g_fast_route_done = true;
    co_return;
}

} // namespace

int main()
{
    namespace fs = std::filesystem;

    const auto base = fs::temp_directory_path() /
        ("galay-h2-static-file-" + std::to_string(::getpid()));
    const auto root = base / "public";
    fs::create_directories(root);

    {
        std::ofstream(root / "hello.txt") << "hello";
        std::ofstream(base / "secret.txt") << "secret";
    }

    H2StaticFileCache cache(H2StaticFileConfig{
        .root = root,
        .small_file_threshold = 64 * 1024,
    });

    auto hit = cache.lookup(H2StaticFileRequest{.path = "/hello.txt"});
    if (hit.status != 200 ||
        hit.file_size != 5 ||
        hit.content_type != "text/plain" ||
        hit.body_cached ||
        hit.body != nullptr ||
        !hit.body_cacheable ||
        !hit.body_cache_slot ||
        hit.etag.empty()) {
        std::cerr << "[T89] initial H2 static cache lookup must cache metadata without synchronous body read\n";
        return 1;
    }
    auto published_body = std::make_shared<const std::string>("hello");
    const bool published = hit.body_cache_slot->store_if_empty(published_body);
    if (!published) {
        std::cerr << "[T89] initial H2 static body cache publish failed\n";
        return 1;
    }
    auto hit_again = cache.lookup(H2StaticFileRequest{.path = "/hello.txt"});
    if (!hit.encoded_headers ||
        hit_again.encoded_headers != hit.encoded_headers ||
        !hit_again.body_cached ||
        !hit_again.body ||
        *hit_again.body != "hello" ||
        hit_again.body_cache_slot != hit.body_cache_slot) {
        std::cerr << "[T89] H2 static body cache must be reused after async publish\n";
        return 1;
    }
    auto hit_query_a = cache.lookup(H2StaticFileRequest{.path = "/hello.txt?x=1"});
    auto hit_query_b = cache.lookup(H2StaticFileRequest{.path = "/hello.txt?x=2"});
    if (hit_query_a.status != 200 ||
        hit_query_b.status != 200 ||
        hit_query_a.encoded_headers != hit.encoded_headers ||
        hit_query_b.encoded_headers != hit.encoded_headers ||
        hit_query_a.body != hit_again.body ||
        hit_query_b.body != hit_again.body) {
        std::cerr << "[T89] H2 static query aliases must share cached metadata and body\n";
        return 1;
    }
    auto fast_hit = cache.lookup_fast200("/hello.txt?fast=1");
    if (!fast_hit.has_value() ||
        fast_hit->content_length != 5 ||
        fast_hit->encoded_headers != hit.encoded_headers ||
        fast_hit->body != hit_again.body ||
        header_value(hit, "content-length") != "5" ||
        header_value(hit, "content-type") != "text/plain" ||
        header_value(hit, "etag") != hit.etag) {
        std::cerr << "[T89] H2 static fast lookup must reuse encoded headers and async body cache\n";
        return 1;
    }

    auto not_modified = cache.lookup(H2StaticFileRequest{
        .path = "/hello.txt",
        .if_none_match = hit.etag,
    });
    assert(not_modified.status == 304);
    assert(not_modified.file_size == 5);
    assert(not_modified.body == nullptr);
    assert(header_value(not_modified, "etag") == hit.etag);

    auto missing = cache.lookup(H2StaticFileRequest{.path = "/missing.txt"});
    assert(missing.status == 404);
    assert(missing.body == nullptr);

    auto escaped = cache.lookup(H2StaticFileRequest{.path = "/../secret.txt"});
    assert(escaped.status == 404);
    assert(escaped.body == nullptr);

    // Distinct H2StaticFileCache instances on the same thread must not collide on identical paths
    const auto other_root = base / "other_public";
    fs::create_directories(other_root);
    std::ofstream(other_root / "hello.txt") << "world-from-other-root";
    H2StaticFileCache other_cache(H2StaticFileConfig{
        .root = other_root,
        .small_file_threshold = 64 * 1024,
    });
    auto other_hit = other_cache.lookup(H2StaticFileRequest{.path = "/hello.txt"});
    if (other_hit.status != 200 || other_hit.file_size != 21) {
        std::cerr << "[T89] distinct H2StaticFileCache instances collided in thread_local cache\n";
        return 1;
    }

    // Negative cache must evict oldest entries when max_negative_entries is reached rather than freezing
    H2StaticFileCache neg_cache(H2StaticFileConfig{
        .root = root,
        .max_negative_entries = 2,
    });
    assert(neg_cache.lookup(H2StaticFileRequest{.path = "/neg1.txt"}).status == 404);
    assert(neg_cache.lookup(H2StaticFileRequest{.path = "/neg2.txt"}).status == 404);
    assert(neg_cache.lookup(H2StaticFileRequest{.path = "/neg3.txt"}).status == 404);
    std::ofstream(root / "neg1.txt") << "created1";
    std::ofstream(root / "neg3.txt") << "created3";
    if (neg_cache.lookup(H2StaticFileRequest{.path = "/neg3.txt"}).status != 404 ||
        neg_cache.lookup(H2StaticFileRequest{.path = "/neg1.txt"}).status != 200) {
        std::cerr << "[T89] H2StaticFileCache negative cache eviction failed\n";
        return 1;
    }

    // Cross-thread lookups must share canonical Entry/encoded_headers/body_cache_slot (no per-thread body duplication),
    // and destroying an H2StaticFileCache on thread A must let thread B purge its dead L1 bucket & cached body.
    {
        std::shared_ptr<const std::string> other_thread_headers;
        std::shared_ptr<H2StaticFileBodyCacheSlot> other_thread_slot;
        std::thread worker([&]() {
            auto worker_hit = cache.lookup(H2StaticFileRequest{.path = "/hello.txt"});
            other_thread_headers = worker_hit.encoded_headers;
            other_thread_slot = worker_hit.body_cache_slot;
        });
        worker.join();
        if (other_thread_headers != hit.encoded_headers || other_thread_slot != hit.body_cache_slot) {
            std::cerr << "[T89] H2StaticFileCache must share Entry and body_cache_slot across IO threads\n";
            return 1;
        }

        auto transient_cache = std::make_unique<H2StaticFileCache>(H2StaticFileConfig{
            .root = root,
            .small_file_threshold = 64 * 1024,
        });
        std::weak_ptr<const std::string> cached_body_weak;
        std::atomic<int> phase{0};
        std::thread cross_thread([&]() {
            auto local_hit = transient_cache->lookup(H2StaticFileRequest{.path = "/hello.txt"});
            assert(local_hit.status == 200 && local_hit.body_cache_slot != nullptr);
            auto body_ptr = std::make_shared<const std::string>("hello");
            cached_body_weak = body_ptr;
            const bool stored = local_hit.body_cache_slot->store_if_empty(std::move(body_ptr));
            assert(stored);
            // Populate thread-local L1 request_path_cache and drop local strong refs
            const auto fast = transient_cache->lookup_fast200("/hello.txt");
            assert(fast.has_value() && fast->body_cached);
            phase.store(1, std::memory_order_release);
            while (phase.load(std::memory_order_acquire) < 2) {
                std::this_thread::yield();
            }
            // Touch another live cache on this worker thread -> dead bucket for transient_cache must be swept
            const auto other_fast = other_cache.lookup_fast200("/hello.txt");
            assert(other_fast.has_value());
            phase.store(3, std::memory_order_release);
        });
        while (phase.load(std::memory_order_acquire) < 1) {
            std::this_thread::yield();
        }
        // Destroy H2StaticFileCache on main thread while worker thread still holds L1 bucket
        transient_cache.reset();
        phase.store(2, std::memory_order_release);
        cross_thread.join();
        if (!cached_body_weak.expired()) {
            std::cerr << "[T89] dead thread-local bucket leaked Entry/body after cross-thread ~H2StaticFileCache\n";
            return 1;
        }
    }

    // Revalidation: file modification, deletion, negative TTL expiration, and If-Range
    {
        const auto reval_file = root / "mutable.txt";
        std::ofstream(reval_file) << "v1-data";
        H2StaticFileCache reval_cache(H2StaticFileConfig{
            .root = root,
            .small_file_threshold = 64 * 1024,
            .revalidate_interval = std::chrono::milliseconds(15),
            .negative_ttl = std::chrono::milliseconds(15),
        });
        auto first = reval_cache.lookup(H2StaticFileRequest{.path = "/mutable.txt"});
        assert(first.status == 200 && first.file_size == 7);

        // If-Range matching strong ETag -> 206; weak/mismatched ETag -> full 200
        auto range_match = reval_cache.lookup(H2StaticFileRequest{
            .path = "/mutable.txt",
            .range = "bytes=0-1",
            .if_range = first.etag,
        });
        assert(range_match.status == 206);
        auto range_weak = reval_cache.lookup(H2StaticFileRequest{
            .path = "/mutable.txt",
            .range = "bytes=0-1",
            .if_range = "W/" + first.etag,
        });
        assert(range_weak.status == 200);
        auto range_mismatch = reval_cache.lookup(H2StaticFileRequest{
            .path = "/mutable.txt",
            .range = "bytes=0-1",
            .if_range = "\"stale-etag\"",
        });
        assert(range_mismatch.status == 200);

        // Modify file and wait past revalidate_interval -> updated size & ETag
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        std::ofstream(reval_file, std::ios::trunc) << "version-2-longer";
        auto second = reval_cache.lookup(H2StaticFileRequest{.path = "/mutable.txt"});
        if (second.status != 200 || second.file_size != 16 || second.etag == first.etag) {
            std::cerr << "[T89] H2StaticFileCache failed to revalidate modified file\n";
            return 1;
        }

        // Delete file and wait past revalidate_interval -> 404
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        fs::remove(reval_file);
        auto deleted = reval_cache.lookup(H2StaticFileRequest{.path = "/mutable.txt"});
        if (deleted.status != 404) {
            std::cerr << "[T89] H2StaticFileCache failed to invalidate deleted file\n";
            return 1;
        }

        // Recreate file and wait past negative_ttl -> 200 again
        std::ofstream(reval_file) << "reborn";
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        auto reborn = reval_cache.lookup(H2StaticFileRequest{.path = "/mutable.txt"});
        if (reborn.status != 200 || reborn.file_size != 6) {
            std::cerr << "[T89] H2StaticFileCache failed to expire negative entry after negative_ttl\n";
            return 1;
        }
    }

    H2cServerConfig static_config;
    static_assert(std::is_base_of_v<Http2ServerConfigBase, H2cServerConfig>);
    assert(static_config.port == 8080);
    static_config.static_file_mounts.push_back(
        make_h2_static_file_mount("/files", H2StaticFileConfig{.root = root}));
    Http2RuntimeConfig runtime_a;
    Http2RuntimeConfig runtime_b;
    runtime_a.from(static_config);
    runtime_b.from(static_config);
    assert(runtime_a.static_file_mounts.size() == 1);
    assert(runtime_b.static_file_mounts.size() == 1);
    assert(static_config.static_file_mounts[0].cache != nullptr);
    assert(runtime_a.static_file_mounts[0].cache != nullptr);
    assert(runtime_b.static_file_mounts[0].cache != nullptr);
    if (runtime_a.static_file_mounts[0].cache != static_config.static_file_mounts[0].cache ||
        runtime_b.static_file_mounts[0].cache != static_config.static_file_mounts[0].cache ||
        runtime_a.static_file_mounts[0].cache != runtime_b.static_file_mounts[0].cache) {
        std::cerr << "[T89] H2C runtime configs must share server-level static file cache\n";
        return 1;
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    H2ServerConfig tls_static_config;
    static_assert(std::is_base_of_v<Http2ServerConfigBase, H2ServerConfig>);
    assert(tls_static_config.port == 9443);
    tls_static_config.static_file_mounts.push_back(
        make_h2_static_file_mount("/files", H2StaticFileConfig{.root = root}));
    Http2RuntimeConfig tls_runtime_a;
    Http2RuntimeConfig tls_runtime_b;
    tls_runtime_a.from(tls_static_config);
    tls_runtime_b.from(tls_static_config);
    assert(tls_runtime_a.static_file_mounts.size() == 1);
    assert(tls_runtime_b.static_file_mounts.size() == 1);
    assert(tls_static_config.static_file_mounts[0].cache != nullptr);
    assert(tls_runtime_a.static_file_mounts[0].cache != nullptr);
    assert(tls_runtime_b.static_file_mounts[0].cache != nullptr);
    if (tls_runtime_a.static_file_mounts[0].cache != tls_static_config.static_file_mounts[0].cache ||
        tls_runtime_b.static_file_mounts[0].cache != tls_static_config.static_file_mounts[0].cache ||
        tls_runtime_a.static_file_mounts[0].cache != tls_runtime_b.static_file_mounts[0].cache) {
        std::cerr << "[T89] H2 TLS runtime configs must share server-level static file cache\n";
        return 1;
    }
#endif

    std::ofstream(root / "small.txt") << std::string(1024, 'a');
    std::ofstream(root / "medium.bin") << std::string(16 * 1024, 'm');
    std::ofstream(root / "large.bin") << std::string(200 * 1024, 'L');
    std::ofstream(root / "large_cached.bin") << std::string(96 * 1024, 'C');

    const uint16_t port = static_cast<uint16_t>(23000 + (::getpid() % 10000));
    H2cServer server(H2cServerBuilder<>()
        .host("127.0.0.1")
        .port(port)
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .static_files("/files", H2StaticFileConfig{
            .root = root,
            .small_file_threshold = 128 * 1024,
        })
        .active_conn_handler(fallback_active_handler)
        .build_config());
    if (const auto started = server.start(); !started) {
        std::cerr << "Server startup failed: " << started.error().message << '\n';
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    runtime.start();
    auto* scheduler = runtime.get_next_io_scheduler();
    assert(scheduler != nullptr);
    schedule_task(scheduler, run_integration_client(port));
    for (int i = 0; i < 100; ++i) {
        if (g_done.load(std::memory_order_acquire)) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    runtime.stop();
    server.stop();

    assert(g_done.load(std::memory_order_acquire));
    assert(g_ok.load(std::memory_order_acquire));
    assert(g_fallback_requests.load(std::memory_order_acquire) == 0);

    // Verify HTTP/2 HttpFastHandler receives query parameters (including percent-decoded path targets)
    const uint16_t router_port = pick_free_port();
    assert(router_port != 0);
    galay::http::HttpRouter fast_router;
    fast_router.add_fast_handler<galay::http::HttpMethod::GET>(
        "/fast/:id",
        [](const galay::http::HttpRequestView& req, galay::http::HttpResponseWriter& w) {
            std::string out(req.route_param("id"));
            out.push_back(':');
            out.append(req.query_param("q"));
            out.push_back(':');
            out.append(req.query_param("page"));
            if (req.route_param("id").find('?') != std::string_view::npos) {
                out.push_back(':');
                out.append(req.path());
            }
            w.write_text(galay::http::HttpStatusCode::OK_200, out);
        });
    H2cServer router_server(
        H2cServerBuilder<>()
            .host("127.0.0.1")
            .port(router_port)
            .io_scheduler_count(1)
            .parallel_scheduler_count(0)
            .build_config(),
        std::move(fast_router));
    if (const auto started = router_server.start(); !started) {
        std::cerr << "Router server startup failed: " << started.error().message << '\n';
        return 1;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(80));

    Runtime router_rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    const auto router_rt_started = router_rt.start();
    assert(router_rt_started.has_value());
    auto* router_sched = router_rt.get_next_io_scheduler();
    assert(router_sched != nullptr);
    const bool router_scheduled = schedule_task(router_sched, run_fast_router_query_client(router_port));
    assert(router_scheduled);
    for (int i = 0; i < 100; ++i) {
        if (g_fast_route_done.load(std::memory_order_acquire)) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    router_rt.stop();
    router_server.stop();
    assert(g_fast_route_done.load(std::memory_order_acquire));
    assert(g_fast_route_ok.load(std::memory_order_acquire));

    fs::remove_all(base);
    std::cout << "t89_h2static_file PASS\n";
    return 0;
}
