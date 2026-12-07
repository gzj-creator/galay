/**
 * @file b1_echo_server_throughput.cc
 * @brief HTTP 服务器压测程序（零拷贝快速路由路径）
 * @details 启动一个基于 HttpRouter 零拷贝快速路由（HttpFastHandler）的 HTTP/1.1 压测服务器
 *
 * 使用方法:
 *   ./benchmark/b1_http [port] [io_threads]
 *   默认端口: 8080
 *   默认线程数: 4
 *
 * 压测命令:
 *   wrk -t4 -c100 -d30s --latency http://127.0.0.1:8080/
 *   wrk -t8 -c500 -d30s --latency http://127.0.0.1:8080/
 */

#include "../common/benchmark_environment.h"

#include <galay/cpp/galay-http/server/http_router.h>
#include <galay/cpp/galay-http/server/http_server.h>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <thread>

using namespace galay::http;
using namespace galay::kernel;

static volatile std::sig_atomic_t g_running = 1;

void signal_handler(int)
{
    g_running = 0;
}

int main(int argc, char* argv[])
{
    if (!galay::benchmark::initialize_benchmark_environment()) {
        return 1;
    }

    uint16_t port = 8080;
    int io_threads = 4;

    if (argc > 1) {
        port = static_cast<uint16_t>(std::atoi(argv[1]));
    }
    if (argc > 2) {
        io_threads = std::atoi(argv[2]);
    }

    std::cout << "========================================\n";
    std::cout << "HTTP Server Benchmark\n";
    std::cout << "========================================\n";
    std::cout << "Port: " << port << "\n";
    std::cout << "IO Threads: " << io_threads << "\n";
    std::cout << "Endpoint: http://127.0.0.1:" << port << "/\n";
    std::cout << "\nBenchmark commands:\n";
    std::cout << "  wrk -t4 -c100 -d30s --latency http://127.0.0.1:" << port << "/\n";
    std::cout << "  wrk -t8 -c500 -d30s --latency http://127.0.0.1:" << port << "/\n";
    std::cout << "\nPress Ctrl+C to stop\n";
    std::cout << "========================================\n\n";

    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    HttpServer server(HttpServerBuilder<>()
        .host("0.0.0.0")
        .port(port)
        .io_scheduler_count(static_cast<size_t>(io_threads))
        .parallel_scheduler_count(0)
        .build_config());

    HttpRouter router;
    auto fast_ok = [](const HttpRequestView&, HttpResponseWriter& writer) {
        writer.write_text(HttpStatusCode::OK_200, "OK");
    };
    router.add_fast_handler<HttpMethod::GET, HttpMethod::POST>("/", fast_ok);
    router.add_fast_handler<HttpMethod::GET, HttpMethod::POST>("/**", fast_ok);

    server.start(std::move(router));
    if (!server.is_running()) {
        std::cerr << "Error: " << server.start_error() << "\n";
        return 1;
    }

    std::cout << "Server started successfully!\n";
    std::cout << "Waiting for requests...\n\n";

    while (g_running != 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    std::cout << "\nShutting down...\n";
    server.stop();
    std::cout << "Server stopped.\n";
    return 0;
}
