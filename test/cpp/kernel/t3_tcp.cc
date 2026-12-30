/**
 * @file t3_tcp.cc
 * @brief 用途：验证 TCP Echo Server 测试路径能够正确监听、收包并回显。
 * 关键覆盖点：监听与接受连接、请求回显闭环、回包内容与字节数一致性。
 * 通过条件：Echo 服务端完成一轮有效回显，相关断言成立并返回 0。
 */

#include <iostream>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <string_view>
#include <thread>
#include <galay/cpp/galay-kernel/async/async_tcp.h>
#include <galay/cpp/galay-kernel/core/task.h>
#include "test/cpp/common/port_cfg.h"
#include "test/cpp/common/stdout_log.h"
#include "result_writer.h"

#ifdef USE_KQUEUE
#include <galay/cpp/galay-kernel/core/kqueue_scheduler.h>
using IOSchedulerType = galay::kernel::KqueueScheduler;
#endif

#ifdef USE_EPOLL
#include <galay/cpp/galay-kernel/core/epoll_scheduler.h>
using IOSchedulerType = galay::kernel::EpollScheduler;
#endif

#ifdef USE_IOURING
#include <galay/cpp/galay-kernel/core/uring_scheduler.h>
using IOSchedulerType = galay::kernel::IOUringScheduler;
#endif

using namespace galay::async;
using namespace galay::kernel;
using namespace std::chrono_literals;

namespace {

uint16_t server_port = 0;

constexpr std::array<std::string_view, 3> kMessages{
    "Hello, Server!",
    "This is message 2",
    "Final message",
};

bool wait_for_flag(const std::atomic<bool>& flag, std::chrono::milliseconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (flag.load(std::memory_order_acquire)) {
            return true;
        }
        std::this_thread::sleep_for(5ms);
    }
    return flag.load(std::memory_order_acquire);
}

}

std::atomic<int> g_passed{0};
std::atomic<int> g_failed{0};
std::atomic<int> g_total{0};
std::atomic<bool> g_server_ready{false};
std::atomic<bool> g_test_done{false};

// Echo服务器协程
Task<void> echo_server() {
    g_total++;
    LogInfo("TCP Server starting...");
    AsyncTcpSocket listener;

    // 设置选项
    auto optResult = listener.option().handle_reuse_addr();
    if (!optResult) {
        LogError("Failed to set reuse addr: {}", optResult.error().message());
        g_failed++;
        g_test_done = true;
        co_return;
    }

    optResult = listener.option().handle_non_block();
    if (!optResult) {
        LogError("Failed to set non-block: {}", optResult.error().message());
        g_failed++;
        g_test_done = true;
        co_return;
    }

    // 绑定地址
    Host bindHost(IPType::IPV4, "127.0.0.1", galay::test::resolve_port_from_env("GALAY_TEST_TCP_PORT", 0));
    auto bindResult = listener.bind(bindHost);
    if (!bindResult) {
        LogError("Failed to bind: {}", bindResult.error().message());
        g_failed++;
        g_test_done = true;
        co_return;
    }
    LogDebug("Bind successful");

    // 监听
    auto listenResult = listener.listen(128);
    if (!listenResult) {
        LogError("Failed to listen: {}", listenResult.error().message());
        g_failed++;
        g_test_done = true;
        co_return;
    }

    const auto local = listener.local_addr();
    if (!local || local->port() == 0) {
        LogError("Failed to resolve bound TCP port");
        g_failed++;
        g_test_done = true;
        co_return;
    }
    server_port = local->port();
    LogInfo("TCP Server listening on 127.0.0.1:{}", server_port);
    g_server_ready = true;

    // 接受连接
    Host clientHost;
    LogDebug("Waiting for accept...");
    auto acceptResult = co_await listener.accept(&clientHost);
    if (!acceptResult) {
        LogError("Failed to accept: {}", acceptResult.error().message());
        g_failed++;
        g_test_done = true;
        co_return;
    }

    LogInfo("Client connected from {}:{}", clientHost.ip(), clientHost.port());

    // 创建客户端socket
    AsyncTcpSocket client(acceptResult.value());
    client.option().handle_non_block();

    // Echo循环 - 接收3条消息
    char buffer[1024];
    int message_count = 0;
    while (message_count < 3) {
        LogDebug("Waiting for recv...");
        auto recvResult = co_await client.recv(buffer, sizeof(buffer));
        if (!recvResult) {
            LogError("Recv error: {}", recvResult.error().message());
            g_failed++;
            break;
        }

        size_t bytes = recvResult.value();
        if (bytes == 0) {
            LogInfo("Client disconnected");
            break;
        }

        LogInfo("Received: {}", std::string_view(buffer, bytes));

        auto sendResult = co_await client.send(buffer, bytes);
        if (!sendResult) {
            LogError("Send error: {}", sendResult.error().message());
            g_failed++;
            break;
        }
        LogDebug("Sent {} bytes", sendResult.value());
        message_count++;
    }

    if (message_count == 3) {
        LogInfo("Test PASSED: Received and echoed 3 messages");
        g_passed++;
    } else {
        LogError("Test FAILED: Only received {} messages", message_count);
        g_failed++;
    }

    co_await client.close();
    co_await listener.close();
    LogInfo("TCP Server stopped");
    g_test_done = true;
    co_return;
}

Task<void> peer_echo_client() {
    AsyncTcpSocket client;
    client.option().handle_non_block();

    Host serverHost(IPType::IPV4, "127.0.0.1", server_port);
    auto connectResult = co_await client.connect(serverHost);
    if (!connectResult) {
        LogError("Peer client failed to connect: {}", connectResult.error().message());
        g_failed++;
        g_test_done = true;
        co_return;
    }

    char buffer[1024];
    for (const auto message : kMessages) {
        auto sendResult = co_await client.send(message.data(), message.size());
        if (!sendResult) {
            LogError("Peer client send failed: {}", sendResult.error().message());
            g_failed++;
            g_test_done = true;
            co_return;
        }

        auto recvResult = co_await client.recv(buffer, sizeof(buffer));
        if (!recvResult || std::string_view(buffer, recvResult.value()) != message) {
            LogError("Peer client echo verification failed");
            g_failed++;
            g_test_done = true;
            co_return;
        }
    }

    co_await client.close();
    co_return;
}

int main() {
    LogInfo("========================================");
    LogInfo("TCP Echo Server Test");
    LogInfo("========================================\n");

    galay::test::TestResultWriter writer("test_tcp_server");

#if defined(USE_KQUEUE) || defined(USE_EPOLL) || defined(USE_IOURING)
    IOSchedulerType scheduler;
    scheduler.start();
    LogDebug("Scheduler started");

    // 启动服务器
    schedule_task(scheduler, echo_server());
    LogDebug("Server task submitted");

    if (!wait_for_flag(g_server_ready, 5s) && !g_test_done.load()) {
        LogError("Server did not become ready in time");
        g_failed++;
        g_test_done = true;
    }

    if (!g_test_done.load()) {
        LogInfo("Server is ready, scheduling async peer client...");
        if (!schedule_task(scheduler, peer_echo_client())) {
            LogError("Failed to schedule async peer client");
            g_failed++;
            g_test_done = true;
        }
    }

    if (!wait_for_flag(g_test_done, 5s)) {
        LogError("TCP server test timed out waiting for completion");
        g_failed++;
    }

    scheduler.stop();
    LogInfo("Test finished");
#else
    LogWarn("This test requires kqueue (macOS), epoll or io_uring (Linux)");
    g_failed++;
#endif

    // 写入测试结果
    writer.add_test();
    if (g_passed > 0) {
        writer.add_passed();
    }
    if (g_failed > 0) {
        writer.add_failed();
    }
    writer.write_result();

    LogInfo("========================================");
    LogInfo("Test Results: Total={}, Passed={}, Failed={}", g_total.load(), g_passed.load(), g_failed.load());
    LogInfo("========================================");

    return g_failed > 0 ? 1 : 0;
}
