/**
 * @file t91_h2static_tls.cc
 * @brief HTTP/2 over TLS static file GET regression test
 */

#include <galay/cpp/galay-http2/client/h2_client.h>
#include <galay/cpp/galay-http2/server/http2_server.h>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace galay::http2;
using namespace galay::kernel;

#ifdef GALAY_SSL_FEATURE_ENABLED

namespace {

std::atomic<bool> g_done{false};
std::atomic<bool> g_ok{false};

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

uint16_t reserve_free_port()
{
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return 0;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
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

Task<void> run_client(uint16_t port)
{
    H2Client client(H2ClientBuilder().verify_peer(false).build());
    auto connect_result = co_await client.connect("127.0.0.1", port);
    if (!connect_result || !connect_result.value()) {
        std::cerr << "[T91] connect failed has_value="
                  << connect_result.has_value()
                  << " alpn=" << client.get_alpn_protocol() << "\n";
        g_done = true;
        co_return;
    }

    auto stream = client.get("/files/hello.txt");
    if (!stream) {
        std::cerr << "[T91] GET stream allocation failed\n";
        g_done = true;
        co_return;
    }

    std::cout << "[T91] issued GET\n";
    auto complete = co_await stream->wait_response_complete();
    if (!complete) {
        std::cerr << "[T91] GET waitResponseComplete failed\n";
        g_done = true;
        co_return;
    }

    if (stream->response().status != 200 ||
        stream->response().body != "hello tls" ||
        response_header(stream, "content-type") != "text/plain" ||
        response_header(stream, "content-length") != "9") {
        std::cerr << "[T91] GET /files/hello.txt failed status="
                  << stream->response().status
                  << " body_size=" << stream->response().body.size()
                  << " content-length=" << response_header(stream, "content-length")
                  << "\n";
        g_done = true;
        co_return;
    }

    std::cout << "[T91] GET completed\n";

    // R1-28: TLS HTTP/2 static file > 65,535 B initial window must stream cleanly with flow control
    auto large_stream = client.get("/files/large_tls.bin");
    if (!large_stream) {
        std::cerr << "[T91] R1-28 large TLS GET stream allocation failed\n";
        g_done = true;
        co_return;
    }
    auto large_complete = co_await large_stream->wait_response_complete();
    const std::string expected_large_tls(160 * 1024, 'T');
    if (!large_complete ||
        large_stream->response().status != 200 ||
        large_stream->response().body != expected_large_tls ||
        response_header(large_stream, "content-length") != std::to_string(expected_large_tls.size())) {
        std::cerr << "[T91] R1-28 GET /files/large_tls.bin failed status="
                  << large_stream->response().status
                  << " body_size=" << large_stream->response().body.size() << "\n";
        g_done = true;
        co_return;
    }

    co_await client.close();
    g_ok = true;
    g_done = true;
    co_return;
}

} // namespace

int main()
{
    namespace fs = std::filesystem;
    const auto base = fs::temp_directory_path() /
        ("galay-h2-static-tls-" + std::to_string(::getpid()));
    const auto root = base / "public";
    fs::create_directories(root);
    {
        std::ofstream(root / "hello.txt") << "hello tls";
        std::ofstream(root / "large_tls.bin") << std::string(160 * 1024, 'T');
    }

    const uint16_t port = reserve_free_port();
    if (port == 0) {
        std::cerr << "[T91] failed to reserve free port\n";
        fs::remove_all(base);
        return 1;
    }

    H2Server server(H2ServerBuilder<>()
        .host("127.0.0.1")
        .port(port)
        .cert_path("test/cpp/http2/test.crt")
        .key_path("test/cpp/http2/test.key")
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .static_files("/files", H2StaticFileConfig{.root = root})
        .active_conn_handler([](Http2ConnContext& ctx) -> Task<void> {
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
                    stream->send_headers(
                        Http2Headers().status(500).content_type("text/plain").content_length(0),
                        true,
                        true);
                }
            }
            co_return;
        })
        .build_config());

    if (const auto started = server.start(); !started) {

        std::cerr << "Server startup failed: " << started.error().message << '\n';

    }
    if (!server.is_running()) {
        std::cerr << "[T91] server failed to start\n";
        fs::remove_all(base);
        return 1;
    }
    std::cout << "[T91] server started\n";
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    runtime.start();
    auto* scheduler = runtime.get_next_io_scheduler();
    if (!scheduler) {
        std::cerr << "[T91] missing IO scheduler\n";
        server.stop();
        return 1;
    }

    schedule_task(scheduler, run_client(port));

    for (int i = 0; i < 200; ++i) {
        if (g_done.load(std::memory_order_acquire)) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }

    runtime.stop();
    server.stop();
    fs::remove_all(base);

    if (!g_done.load(std::memory_order_acquire)) {
        std::cerr << "[T91] client timed out\n";
        return 1;
    }
    if (!g_ok.load(std::memory_order_acquire)) {
        return 1;
    }

    std::cout << "t91_h2static_tls PASS\n";
    return 0;
}

#else

int main()
{
    std::cout << "T91-H2StaticTls SKIP (SSL disabled)\n";
    return 0;
}

#endif
