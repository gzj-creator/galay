/**
 * @file t117_accfan.cc
 * @brief 用途：锁定同一 IO scheduler 内 accept 与并发 connect 共存时，所有 connect 都必须恢复完成。
 * 关键覆盖点：`AcceptAwaitable` 与 `ConnectAwaitable` 共享同一后端事件循环时的 fanout 调度。
 * 通过条件：服务端 accept 全部完成，客户端 connect 也全部完成且无超时。
 */

#include <galay/cpp/galay-kernel/common/host.hpp>
#include <galay/cpp/galay-kernel/core/task.h>
#include <galay/cpp/galay-kernel/async/async_tcp.h>

#include <atomic>
#include <chrono>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>

#ifdef USE_IOURING
#include <galay/cpp/galay-kernel/core/uring_scheduler.h>
using TestScheduler = galay::kernel::IOUringScheduler;
#elif defined(USE_EPOLL)
#include <galay/cpp/galay-kernel/core/epoll_scheduler.h>
using TestScheduler = galay::kernel::EpollScheduler;
#elif defined(USE_KQUEUE)
#include <galay/cpp/galay-kernel/core/kqueue_scheduler.h>
using TestScheduler = galay::kernel::KqueueScheduler;
#endif

using namespace galay::kernel;
using galay::async::AsyncTcpSocket;

namespace {

constexpr int kConnections = 16;

struct TestState {
    std::atomic<bool> server_ready{false};
    std::atomic<uint16_t> server_port{0};
    std::atomic<int> accepted{0};
    std::atomic<int> connected{0};
    std::atomic<int> client_done{0};
    std::atomic<bool> failed{false};
    std::mutex failure_mu;
    std::string failure;
};

void fail(TestState* state, std::string message)
{
    state->failed.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> lock(state->failure_mu);
    if (state->failure.empty()) {
        state->failure = std::move(message);
    }
}

void expect(bool condition, const char* message)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

Task<void> run_server(TestState* state)
{
    AsyncTcpSocket listener(IPType::IPV4);
    listener.option().handle_reuse_addr();
    listener.option().handle_non_block();

    if (!listener.bind(Host(IPType::IPV4, "127.0.0.1", 0))) {
        fail(state, "bind failed");
        co_return;
    }
    if (!listener.listen(64)) {
        fail(state, "listen failed");
        co_return;
    }

    const auto local_addr = listener.local_addr();
    if (!local_addr || local_addr->port() == 0) {
        fail(state, "local_addr failed");
        (void)co_await listener.close();
        co_return;
    }
    state->server_port.store(local_addr->port(), std::memory_order_release);
    state->server_ready.store(true, std::memory_order_release);

    for (int i = 0; i < kConnections; ++i) {
        Host client_host;
        auto accepted = co_await listener.accept(&client_host);
        if (!accepted) {
            fail(state, "accept failed");
            break;
        }
        state->accepted.fetch_add(1, std::memory_order_relaxed);

        AsyncTcpSocket peer(std::move(accepted.value()));
        (void)co_await peer.close();
    }

    (void)co_await listener.close();
}

Task<void> run_client(TestState* state)
{
    AsyncTcpSocket socket(IPType::IPV4);
    socket.option().handle_non_block();

    const uint16_t port = state->server_port.load(std::memory_order_acquire);
    auto connected = co_await socket.connect(Host(IPType::IPV4, "127.0.0.1", port));
    if (!connected) {
        fail(state, "connect failed");
    } else {
        state->connected.fetch_add(1, std::memory_order_relaxed);
    }

    (void)co_await socket.close();
    state->client_done.fetch_add(1, std::memory_order_relaxed);
}

void wait_for(std::atomic<bool>& flag, const char* message)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!flag.load(std::memory_order_acquire)) {
        if (std::chrono::steady_clock::now() >= deadline) {
            throw std::runtime_error(message);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

void wait_for_clients(TestState& state)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (state.client_done.load(std::memory_order_relaxed) < kConnections) {
        if (state.failed.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lock(state.failure_mu);
            throw std::runtime_error(state.failure.empty() ? "same-scheduler connect failed" : state.failure);
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            throw std::runtime_error(
                "same-scheduler connect timed out [client_done=" +
                std::to_string(state.client_done.load(std::memory_order_relaxed)) +
                ", connected=" + std::to_string(state.connected.load(std::memory_order_relaxed)) +
                ", accepted=" + std::to_string(state.accepted.load(std::memory_order_relaxed)) + "]"
            );
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

} // namespace

int main()
{
    TestScheduler scheduler;
    scheduler.start();

    TestState state;
    expect(schedule_task(scheduler, run_server(&state)), "schedule server failed");
    wait_for(state.server_ready, "server did not become ready");

    for (int i = 0; i < kConnections; ++i) {
        expect(schedule_task(scheduler, run_client(&state)), "schedule client failed");
    }

    int rc = 0;
    try {
        wait_for_clients(state);
    } catch (const std::exception& ex) {
        std::cerr << "[T117] " << ex.what() << "\n";
        rc = 1;
    }

    scheduler.stop();

    if (rc != 0) {
        return rc;
    }
    if (state.connected.load(std::memory_order_relaxed) != kConnections ||
        state.accepted.load(std::memory_order_relaxed) != kConnections) {
        std::cerr << "[T117] count mismatch [connected="
                  << state.connected.load(std::memory_order_relaxed)
                  << ", accepted=" << state.accepted.load(std::memory_order_relaxed) << "]\n";
        return 1;
    }

    std::cout << "T117-SameSchedulerConnectAcceptFanout PASS\n";
    return 0;
}
