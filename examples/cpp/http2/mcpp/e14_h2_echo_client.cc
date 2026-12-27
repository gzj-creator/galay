#include <coroutine>
#include "../common/example_common.h"

#include <cstdlib>
#include <iostream>
#include <string>

import galay.kernel;
import galay.http2;

#ifdef GALAY_SSL_FEATURE_ENABLED

using namespace galay::http2;
using namespace galay::kernel;

Task<void> run_client(const std::string& host, uint16_t port) {
    H2Client client(H2ClientBuilder()
        .verify_peer(false)
        .build());

    auto connect_task_result = co_await client.connect(host, port);
    if (!connect_task_result) {
        std::cerr << "Connect failed: " << connect_task_result.error().message() << "\n";
        co_return;
    }

    auto connect_result = std::move(connect_task_result.value());
    if (!connect_result || !connect_result.value()) {
        if (!connect_result) {
            std::cerr << "Connect failed: " << static_cast<int>(connect_result.error()) << "\n";
        } else {
            std::cerr << "Connect failed: false\n";
        }
        co_return;
    }

    const std::string alpn = client.get_alpn_protocol();
    std::cout << "ALPN: " << (alpn.empty() ? "(empty)" : alpn) << "\n";
    if (alpn != "h2") {
        std::cerr << "ALPN is not h2\n";
        if (const auto closed = co_await client.close(); !closed || !*closed) {
            std::cerr << "Close failed\n";
        }
        co_return;
    }

    auto stream = client.post("/echo", "Hello from import H2 client!", "text/plain");
    if (!stream) {
        std::cerr << "Request failed: stream create error\n";
        if (const auto closed = co_await client.close(); !closed || !*closed) {
            std::cerr << "Close failed\n";
        }
        co_return;
    }

    bool finished = false;
    while (!finished) {
        auto batch_result = co_await stream->get_frames(16);
        if (!batch_result) {
            break;
        }
        auto frames = std::move(batch_result.value());
        bool stream_closed = false;
        for (auto& frame : frames) {
            if (!frame) {
                stream_closed = true;
                break;
            }
            if ((frame->is_headers() || frame->is_data()) && frame->is_end_stream()) {
                finished = true;
                break;
            }
        }
        if (stream_closed) {
            break;
        }
    }

    if (!finished) {
        std::cerr << "No response\n";
        if (const auto closed = co_await client.close(); !closed || !*closed) {
            std::cerr << "Close failed\n";
        }
        co_return;
    }

    const auto& response = stream->response();
    std::cout << "Status: " << response.status << "\n";
    std::cout << "Body: " << response.body << "\n";
    if (const auto closed = co_await client.close(); !closed || !*closed) {
        std::cerr << "Close failed\n";
    }
    co_return;
}

int main(int argc, char* argv[]) {
    std::string host = "127.0.0.1";
    uint16_t port = galay::http::example::kDefaultH2EchoPort;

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

#else

int main() {
    std::cout << "SSL support is not enabled.\n";
    std::cout << "Add ssl to the mcpp feature list\n";
    return 0;
}

#endif
