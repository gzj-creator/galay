
#include <coroutine>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

import galay.kernel;
import galay.http2;

using namespace galay::http2;
using namespace galay::kernel;

Task<void> run_client(const std::string& host, uint16_t port) {
    auto client = H2cClientBuilder().build();

    auto connect_result = co_await client.connect(host, port);
    if (!connect_result) {
        std::cerr << "Connect failed: " << connect_result.error().message() << "\n";
        co_return;
    }
    if (!*connect_result) {
        std::cerr << "Connect failed: " << connect_result->error().message() << "\n";
        co_return;
    }

    auto upgrade_result = co_await client.upgrade("/");
    if (!upgrade_result) {
        std::cerr << "Upgrade failed: " << upgrade_result.error().to_string() << "\n";
        co_return;
    }

    auto* manager = client.get_conn()->stream_manager();
    auto stream = manager->allocate_stream();
    if (!stream) {
        std::cerr << "Failed to allocate stream\n";
        if (const auto closed = co_await client.shutdown(); !closed || !*closed) {
            std::cerr << "Shutdown failed\n";
        }
        co_return;
    }

    std::string body = "Hello from import h2c client!";
    std::vector<Http2HeaderField> headers;
    headers.reserve(6);
    headers.emplace_back(":method", "POST");
    headers.emplace_back(":scheme", "http");
    headers.emplace_back(":authority", host + ":" + std::to_string(port));
    headers.emplace_back(":path", "/echo");
    headers.emplace_back("content-type", "text/plain");
    headers.emplace_back("content-length", std::to_string(body.size()));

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

    const auto& response = stream->response();
    std::cout << "Status: " << response.status << "\n";
    std::cout << "Body: " << response.body << "\n";
    if (const auto closed = co_await client.shutdown(); !closed || !*closed) {
        std::cerr << "Shutdown failed\n";
    }
    co_return;
}

int main(int argc, char* argv[]) {
    std::string host = "127.0.0.1";
    uint16_t port = 9080;
    if (argc > 1) {
        host = argv[1];
    }
    if (argc > 2) {
        port = static_cast<uint16_t>(std::atoi(argv[2]));
    }

    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (const auto started = runtime.start(); !started) {
        std::cerr << "Client error: " << started.error().message() << "\n";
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
