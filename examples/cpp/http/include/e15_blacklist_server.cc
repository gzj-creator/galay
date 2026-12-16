#include "../common/example_common.h"
#include <galay/cpp/galay-http/builder/http_builder.h>
#include <galay/cpp/galay-http/plugin/blacklist/blacklist.hpp>
#include <galay/cpp/galay-http/protoc/http_request.h>
#include <galay/cpp/galay-http/server/http_router.h>
#include <galay/cpp/galay-http/server/http_server.h>

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

using namespace galay::http;
using namespace galay::http::plugin;
using namespace galay::kernel;
using namespace std::chrono_literals;

Task<void> index_handler(HttpConn& conn, HttpRequest req) {
    (void)req;
    auto response = Http1_1ResponseBuilder::ok()
        .header("Server", "Galay-Blacklist-Example/1.0")
        .text("blacklist demo ok\n")
        .build();

    auto writer = conn.get_writer();
    auto result = co_await writer.send_response(response);
    if (!result) {
        std::cerr << "Failed to send response: " << result.error().message() << "\n";
    }
    co_return;
}

int main(int argc, char* argv[]) {
    uint16_t port = example::kDefaultBlacklistPort;
    if (argc > 1) {
        port = static_cast<uint16_t>(std::atoi(argv[1]));
    }

    BlackListConfig config;
    BlackListConfig::IntervalBlockPolicy policy;
    policy.max_attempts_per_interval = 2;
    policy.interval = 10s;
    policy.block_duration = 5s;
    policy.reset_counter_after_unblock = true;
    config.policy = policy;

    HttpRouter router;
    router.add_handler<HttpMethod::GET>("/", index_handler);

    HttpServer server(HttpServerBuilder<>()
        .host("0.0.0.0")
        .port(port)
        .io_scheduler_count(2)
        .parallel_scheduler_count(1)
        .build_config());

    if (!server.add_accept_plugin(
            std::make_unique<BlackList<galay::async::AsyncTcpSocket>>(config))) {
        std::cerr << "Failed to register blacklist accept plugin\n";
        return 1;
    }

    std::cout << "Blacklist demo server: http://127.0.0.1:" << port << "/\n";
    std::cout << "Policy: allow 2 connections per 10s, then block for 5s\n";
    std::cout << "Try:\n";
    std::cout << "  curl -v http://127.0.0.1:" << port << "/\n";
    std::cout << "  curl -v http://127.0.0.1:" << port << "/\n";
    std::cout << "  curl -v http://127.0.0.1:" << port << "/  # blocked\n";
    std::cout << "  sleep 6 && curl -v http://127.0.0.1:" << port << "/  # allowed again\n";

    server.start(std::move(router));

    while (server.is_running()) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }

    return 0;
}
