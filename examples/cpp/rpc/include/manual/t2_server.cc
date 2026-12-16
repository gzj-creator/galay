/**
 * @file t2_server.cpp
 * @brief RPC服务端测试
 */

#include "../../../../../test/cpp/rpc/result_writer.h"
#include <galay/cpp/galay-rpc/kernel/rpc_server.h>
#include <galay/cpp/galay-rpc/kernel/rpc_service.h>
#include <iostream>
#include <thread>
#include <chrono>
#include <csignal>

using namespace galay::rpc;
using namespace galay::kernel;

/**
 * @brief Echo服务实现
 */
class EchoService : public RpcService {
public:
    EchoService() : RpcService("EchoService") {
        register_method("echo", &EchoService::echo);
        register_method("uppercase", &EchoService::uppercase);
    }

    Task<void> echo(RpcContext& ctx) {
        auto& req = ctx.request();
        ctx.set_payload(req.payload_view());
        co_return;
    }

    Task<void> uppercase(RpcContext& ctx) {
        auto& req = ctx.request();
        std::string data(req.payload().begin(), req.payload().end());
        for (auto& c : data) {
            c = std::toupper(c);
        }
        ctx.set_payload(data);
        co_return;
    }
};

/**
 * @brief 计算服务实现
 */
class CalcService : public RpcService {
public:
    CalcService() : RpcService("CalcService") {
        register_method("add", &CalcService::add);
    }

    Task<void> add(RpcContext& ctx) {
        auto& payload = ctx.request().payload();
        if (payload.size() >= 8) {
            int32_t a, b;
            std::memcpy(&a, payload.data(), 4);
            std::memcpy(&b, payload.data() + 4, 4);
            int32_t result = a + b;
            ctx.set_payload(reinterpret_cast<char*>(&result), sizeof(result));
        } else {
            ctx.set_error(RpcErrorCode::kInvalidRequest);
        }
        co_return;
    }
};

std::atomic<bool> g_running{true};

void signal_handler(int) {
    g_running.store(false);
}

int main(int argc, char* argv[]) {
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);
#if defined(SIGPIPE)
    std::signal(SIGPIPE, SIG_IGN);
#endif

    uint16_t port = 9000;
    if (argc > 1) {
        port = static_cast<uint16_t>(std::atoi(argv[1]));
    }

    std::cout << "Starting RPC Server on port " << port << "...\n";

    // 创建服务
    EchoService echoService;
    CalcService calcService;

    // 启动服务器
    auto server = RpcServerBuilder()
        .host("0.0.0.0")
        .port(port)
        .io_scheduler_count(2)
        .parallel_scheduler_count(1)
        .build();
    auto echo_registered = server.register_service(echoService);
    if (!echo_registered.has_value()) {
        std::cerr << "Failed to register EchoService: " << echo_registered.error().message() << "\n";
        return 1;
    }
    auto calc_registered = server.register_service(calcService);
    if (!calc_registered.has_value()) {
        std::cerr << "Failed to register CalcService: " << calc_registered.error().message() << "\n";
        return 1;
    }
    auto started = server.start();
    if (!started.has_value()) {
        std::cerr << "Failed to start RPC server: " << started.error().message() << "\n";
        return 1;
    }

    std::cout << "RPC Server started. Press Ctrl+C to stop.\n";
    std::cout << "Registered services:\n";
    std::cout << "  - EchoService: echo, uppercase\n";
    std::cout << "  - CalcService: add\n";

    // 等待停止信号
    while (g_running.load() && server.is_running()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    std::cout << "Stopping server...\n";
    server.stop();
    std::cout << "Server stopped.\n";

    return 0;
}
