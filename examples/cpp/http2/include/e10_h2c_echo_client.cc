/**
 * @file E10-H2cEchoClient.cc
 * @brief h2c (HTTP/2 over cleartext) Echo 客户端示例
 * @details 通过 HTTP/1.1 Upgrade 升级后，使用 StreamManager 发送 Echo 请求
 *
 * 测试方法:
 *   # 先启动 Echo Server
 *   ./E9-H2cEchoServer 8080
 *
 *   # 然后运行客户端
 *   ./E10-H2cEchoClient localhost 8080
 */

#include <galay/cpp/galay-http2/client/h2c_client.h>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <iostream>
#include <vector>

using namespace galay::http2;
using namespace galay::kernel;

Task<void> run_client(const std::string& host, uint16_t port) {
    auto client = H2cClientBuilder().build();

    std::cout << "Connecting to " << host << ":" << port << "...\n";

    // 连接
    auto connect_result = co_await client.connect(host, port);
    if (!connect_result) {
        std::cerr << "Connect failed: " << connect_result.error().message() << "\n";
        co_return;
    }
    if (!*connect_result) {
        std::cerr << "Connect failed: " << connect_result->error().message() << "\n";
        co_return;
    }
    std::cout << "Connected!\n";

    // 升级到 HTTP/2（内部启动 StreamManager）
    std::cout << "Upgrading to HTTP/2...\n";
    auto upgrade_result = co_await client.upgrade("/");
    if (!upgrade_result) {
        std::cerr << "Upgrade failed: " << upgrade_result.error().to_string() << "\n";
        co_return;
    }
    std::cout << "Upgraded to HTTP/2!\n\n";

    auto* mgr = client.get_conn()->stream_manager();

    // 发送 POST /echo
    std::string body = "Hello from H2cEchoClient!";
    const std::string authority = host + ":" + std::to_string(port);
    const std::string content_length = std::to_string(body.size());
    std::vector<Http2HeaderField> headers;
    headers.reserve(6);
    headers.emplace_back(":method", "POST");
    headers.emplace_back(":scheme", "http");
    headers.emplace_back(":authority", authority);
    headers.emplace_back(":path", "/echo");
    headers.emplace_back("content-type", "text/plain");
    headers.emplace_back("content-length", content_length);

    auto stream = mgr->allocate_stream();
    if (!stream) {
        std::cerr << "Failed to allocate stream\n";
        if (const auto closed = co_await client.shutdown(); !closed || !*closed) {
            std::cerr << "Shutdown failed\n";
        }
        co_return;
    }

    std::cout << "=== POST /echo ===\n";
    stream->send_headers(headers, false, true);
    stream->send_data(body, true);

    bool finished = false;
    while (!finished) {
        auto batch_result = co_await stream->get_frames(16);
        if (!batch_result) {
            std::cerr << "Response stream closed unexpectedly\n";
            if (const auto closed = co_await client.shutdown(); !closed || !*closed) {
                std::cerr << "Shutdown failed\n";
            }
            co_return;
        }
        auto frames = std::move(batch_result.value());
        for (auto& frame : frames) {
            if (!frame) {
                std::cerr << "Response stream closed unexpectedly\n";
                if (const auto closed = co_await client.shutdown(); !closed || !*closed) {
                    std::cerr << "Shutdown failed\n";
                }
                co_return;
            }
            if ((frame->is_headers() || frame->is_data()) && frame->is_end_stream()) {
                finished = true;
                break;
            }
        }
    }
    auto& response = stream->response();

    std::cout << "Status: " << response.status << "\n";
    std::cout << "Body: " << response.body << "\n\n";

    // 优雅关闭
    if (const auto closed = co_await client.shutdown(); !closed || !*closed) {
        std::cerr << "Shutdown failed\n";
        co_return;
    }
    std::cout << "Connection closed.\n";

    co_return;
}

int main(int argc, char* argv[]) {
    std::string host = "localhost";
    uint16_t port = 8080;

    if (argc > 1) host = argv[1];
    if (argc > 2) port = std::atoi(argv[2]);

    std::cout << "========================================\n";
    std::cout << "H2c (HTTP/2 Cleartext) Echo Client Example\n";
    std::cout << "========================================\n";

    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (const auto started = runtime.start(); !started) {
        std::cerr << "Runtime start failed: " << started.error().message() << "\n";
        return 1;
    }

    auto join = runtime.spawn_io(run_client(host, port));
    if (!join) {
        runtime.stop();
        return 1;
    }
    auto result = join->join();
    if (!result) {
        runtime.stop();
        return 1;
    }

    runtime.stop();
    return 0;
}
