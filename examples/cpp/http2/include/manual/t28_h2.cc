/**
 * @file T28-H2Server.cc
 * @brief H2 (HTTP/2 over TLS) 服务器测试程序
 */

#include <galay/cpp/galay-http2/server/http2_server.h>
#include <iostream>
#include <atomic>
#include <csignal>
#include <thread>
#include <chrono>
#include <cstdlib>

using namespace galay::http2;
using namespace galay::kernel;

#ifdef GALAY_SSL_FEATURE_ENABLED

static std::atomic<bool> g_running{true};
static std::atomic<uint64_t> g_request_count{0};

void signal_handler(int) {
    g_running = false;
}

Task<void> handle_stream(Http2Stream::ptr stream) {
    g_request_count++;

    while (true) {
        auto frame_result = co_await stream->get_frame();
        if (!frame_result || !frame_result.value()) {
            co_return;
        }
        auto frame = std::move(frame_result.value());
        if ((frame->is_headers() || frame->is_data()) && frame->is_end_stream()) {
            break;
        }
    }


    std::string body = "Hello from H2 Test Server!\n";
    body += "Request #" + std::to_string(g_request_count.load()) + "\n";
    body += "Stream ID: " + std::to_string(stream->stream_id()) + "\n";

    auto header_sent = co_await stream->reply_header(
        Http2Headers()
            .status(200)
            .content_type("text/plain")
            .server("Galay-H2-Test/1.0")
            .content_length(body.size()),
        false);
    if (!header_sent) {
        co_return;
    }
    auto body_sent = co_await stream->reply_data(body, true);
    if (!body_sent) {
        co_return;
    }

    co_return;
}

int main(int argc, char* argv[]) {
    uint16_t port = 9443;
    std::string cert_path = "test/test.crt";
    std::string key_path = "test/test.key";

    if (argc > 1) port = static_cast<uint16_t>(std::atoi(argv[1]));
    if (argc > 2) cert_path = argv[2];
    if (argc > 3) key_path = argv[3];

    std::cout << "========================================\n";
    std::cout << "H2 (HTTP/2 over TLS) Server Test\n";
    std::cout << "========================================\n";
    std::cout << "Port: " << port << "\n";
    std::cout << "Cert: " << cert_path << "\n";
    std::cout << "Key:  " << key_path << "\n";
    std::cout << "Test command: ./test/T29-H2Client localhost " << port << "\n";
    std::cout << "Press Ctrl+C to stop\n";
    std::cout << "========================================\n\n";

    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    H2Server server(H2ServerBuilder<>()
        .host("0.0.0.0")
        .port(port)
        .cert_path(cert_path)
        .key_path(key_path)
        .io_scheduler_count(4)
        .parallel_scheduler_count(0)
        .max_concurrent_streams(100)
        .initial_window_size(65535)
        .enable_push(false)
        .build_config());

    if (const auto started = server.start(handle_stream); !started) {
        std::cerr << "Server startup failed: " << started.error().message << "\n";
        return 1;
    }

    while (g_running) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    std::cout << "\nTotal requests handled: " << g_request_count << "\n";
    server.stop();
    std::cout << "Server stopped.\n";

    return 0;
}

#else

int main() {
    std::cout << "SSL support is not enabled.\n";
    std::cout << "Add ssl to the mcpp feature list\n";
    return 0;
}

#endif
