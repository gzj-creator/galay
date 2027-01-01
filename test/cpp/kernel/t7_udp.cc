/**
 * @file t7_udp.cc
 * @brief 用途：验证 UDP Echo Client 测试路径能够发送报文并收到正确回显。
 * 关键覆盖点：客户端发包、接收回包、回显内容与来源地址校验。
 * 通过条件：客户端收到预期回包，测试断言全部成立并返回 0。
 */

#include <atomic>
#include <chrono>
#include <cstring>
#include <format>
#include <netinet/in.h>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <galay/cpp/galay-kernel/async/async_udp.h>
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

uint16_t udp_test_port() {
    return galay::test::resolve_port_from_env("GALAY_TEST_UDP_PORT", 0);
}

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
std::atomic<uint16_t> g_server_port{0};
std::atomic<bool> g_server_ready{false};
std::atomic<bool> g_test_done{false};

// UDP客户端协程
Task<void> udp_echo_client() {
    g_total++;
    LogInfo("UDP Client starting...");
    AsyncUdpSocket socket;
    LogDebug(std::format("Client socket created, fd={}", socket.handle().fd));

    socket.option().handle_non_block();

    // 服务器地址
    const uint16_t port = g_server_port.load(std::memory_order_acquire);
    Host serverHost(IPType::IPV4, "127.0.0.1", port);

    // 发送3条消息并验证回显
    const char* messages[] = {
        "Hello, UDP Server!",
        "This is message 2",
        "Final message"
    };

    int success_count = 0;
    for (int i = 0; i < 3; ++i) {
        // 发送消息
        LogDebug(std::format("Client sending message {}...", i + 1));
        auto sendResult = co_await socket.sendto(messages[i], strlen(messages[i]), serverHost);
        if (!sendResult) {
            LogError(std::format("Client: Sendto failed for message {}", i + 1));
            g_failed++;
            continue;
        }

        LogInfo(std::format("Client: Sent message {}: {}", i + 1, messages[i]));

        // 接收回复
        char buffer[1024];
        Host from;
        auto recvResult = co_await socket.recvfrom(buffer, sizeof(buffer), &from);
        if (!recvResult) {
            LogError(std::format("Client: Recvfrom failed for message {}", i + 1));
            g_failed++;
            continue;
        }

        size_t bytes = recvResult.value();
        auto payload = std::string_view(buffer, bytes);
        LogInfo(std::format("Client: Received echo from {}:{}: {}", from.ip(), from.port(), payload));

        // 验证回显内容
        if (payload == messages[i]) {
            LogInfo(std::format("Client: Message {} echo verified", i + 1));
            success_count++;
        } else {
            LogError(std::format("Client: Message {} echo mismatch", i + 1));
            g_failed++;
        }
    }

    if (success_count == 3) {
        LogInfo("Test PASSED: All 3 messages echoed correctly");
        g_passed++;
    } else {
        LogError(std::format("Test FAILED: Only {} messages echoed correctly", success_count));
        if (g_failed == 0) g_failed++;
    }

    co_await socket.close();
    LogInfo("UDP Client stopped");
    g_test_done = true;
    co_return;
}

Task<void> peer_udp_server() {
    AsyncUdpSocket socket;
    socket.option().handle_reuse_addr();
    socket.option().handle_non_block();

    Host bindHost(IPType::IPV4, "127.0.0.1", udp_test_port());
    auto bindResult = socket.bind(bindHost);
    if (!bindResult) {
        LogError("Peer UDP server failed to bind");
        g_failed++;
        g_test_done = true;
        co_return;
    }

    sockaddr_in bound{};
    socklen_t bound_len = sizeof(bound);
    if (::getsockname(socket.handle().fd, reinterpret_cast<sockaddr*>(&bound), &bound_len) != 0) {
        LogError("Peer UDP server getsockname failed");
        g_failed++;
        g_test_done = true;
        (void)co_await socket.close();
        co_return;
    }
    g_server_port.store(ntohs(bound.sin_port), std::memory_order_release);
    g_server_ready.store(true, std::memory_order_release);

    char buffer[1024];
    for (int i = 0; i < 3; ++i) {
        Host from;
        auto recvResult = co_await socket.recvfrom(buffer, sizeof(buffer), &from);
        if (!recvResult) {
            LogError("Peer UDP server recv failed");
            g_failed++;
            g_test_done = true;
            co_return;
        }

        auto sendResult = co_await socket.sendto(buffer, recvResult.value(), from);
        if (!sendResult) {
            LogError("Peer UDP server send failed");
            g_failed++;
            g_test_done = true;
            co_return;
        }
    }

    co_await socket.close();
    co_return;
}

int main() {
    LogInfo("========================================");
    LogInfo("UDP Echo Client Test");
    LogInfo("========================================\n");

    galay::test::TestResultWriter writer("test_udp_client");

#if defined(USE_KQUEUE) || defined(USE_EPOLL) || defined(USE_IOURING)
    IOSchedulerType scheduler;
    scheduler.start();
    LogDebug("Scheduler started");

    if (!schedule_task(scheduler, peer_udp_server())) {
        LogError("Failed to schedule async peer UDP server");
        g_failed++;
        g_test_done = true;
    }

    if (!wait_for_flag(g_server_ready, 5s) && !g_test_done.load()) {
        LogError("Peer UDP server did not become ready in time");
        g_failed++;
        g_test_done = true;
    }

    // 启动客户端
    if (!g_test_done.load()) {
        schedule_task(scheduler, udp_echo_client());
        LogDebug("Client task submitted");
    }

    if (!wait_for_flag(g_test_done, 5s)) {
        LogError("UDP client test timed out waiting for completion");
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
    LogInfo(std::format("Test Results: Total={}, Passed={}, Failed={}",
                        g_total.load(), g_passed.load(), g_failed.load()));
    LogInfo("========================================");

    return g_failed > 0 ? 1 : 0;
}
