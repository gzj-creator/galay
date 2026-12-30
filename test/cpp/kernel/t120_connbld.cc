/**
 * @file t120_connbld.cc
 * @brief 用途：在同一 IO scheduler 下并发压测 `AsyncTcpSocket::connect` 与 `AwaitableBuilder::connect` 的混合路径。
 * 关键覆盖点：高并发 paired client/server 建连、传统 connect awaitable 与 sequence/state-machine connect 桥接并发共存。
 * 通过条件：所有建连成功、服务端 accept 计数完整、无 connect 超时/失败。
 */

#include <galay/cpp/galay-kernel/async/async_tcp.h>
#include <galay/cpp/galay-kernel/common/host.hpp>
#include <galay/cpp/galay-kernel/core/awaitable.h>
#include <galay/cpp/galay-kernel/core/task.h>

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <expected>
#include <iostream>
#include <mutex>
#include <netinet/in.h>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <utility>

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
using namespace std::chrono_literals;

namespace {

constexpr int kClients = 128;
constexpr int kRoundsPerClient = 4;
constexpr int kTotalConnections = kClients * kRoundsPerClient;
constexpr auto kConnectTimeout = 4s;
constexpr auto kAcceptTimeout = 4s;

using BuilderResult = std::expected<uint8_t, IOError>;

struct TestState {
    std::atomic<bool> server_ready{false};
    std::atomic<bool> failed{false};
    std::atomic<int> accepted{0};
    std::atomic<int> client_done{0};
    std::atomic<int> plain_success{0};
    std::atomic<int> builder_success{0};
    std::atomic<int> connect_fail{0};
    std::atomic<int> timeout_fail{0};
    std::atomic<int> port{0};
    std::mutex failure_mu;
    std::string failure;
};

void fail(TestState* state, std::string message) {
    state->failed.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> lock(state->failure_mu);
    if (state->failure.empty()) {
        state->failure = std::move(message);
    }
}

void record_connect_failure(TestState* state,
                          const char* mode,
                          int round,
                          const IOError& error) {
    if (IOError::contains(error.code(), kTimeout)) {
        state->timeout_fail.fetch_add(1, std::memory_order_relaxed);
    } else {
        state->connect_fail.fetch_add(1, std::memory_order_relaxed);
    }
    fail(state,
         std::string(mode) + " connect round=" + std::to_string(round) +
             " failed: " + error.message());
}

void record_open_failure(TestState* state,
                       const char* mode,
                       int round,
                       const IOError& error) {
    state->connect_fail.fetch_add(1, std::memory_order_relaxed);
    fail(state,
         std::string(mode) + " socket create round=" + std::to_string(round) +
             " failed: " + error.message());
}

struct BuilderConnectFlow {
    void on_connect(SequenceOps<BuilderResult, 4>& ops, ConnectIOContext& connect_ctx) {
        if (connect_ctx.m_result.has_value()) {
            ops.complete(static_cast<uint8_t>(1));
            return;
        }
        ops.complete(std::unexpected(connect_ctx.m_result.error()));
    }
};

std::expected<uint16_t, IOError> local_port(const AsyncTcpSocket& socket) {
    sockaddr_storage storage{};
    socklen_t length = sizeof(storage);
    if (::getsockname(socket.handle().fd, reinterpret_cast<sockaddr*>(&storage), &length) != 0) {
        return std::unexpected(IOError(kOpenFailed, static_cast<uint32_t>(errno)));
    }
    if (storage.ss_family != AF_INET) {
        return std::unexpected(IOError(kParamInvalid, 0));
    }
    const auto* addr = reinterpret_cast<const sockaddr_in*>(&storage);
    return ntohs(addr->sin_port);
}

Task<void> run_server(TestState* state) {
    auto listener_result = AsyncTcpSocket::create(IPType::IPV4);
    if (!listener_result) {
        fail(state, "listener socket create failed: " + listener_result.error().message());
        co_return;
    }
    AsyncTcpSocket listener = std::move(*listener_result);
    if (auto reuse = listener.option().handle_reuse_addr(); !reuse) {
        fail(state, "listener reuse_addr failed: " + reuse.error().message());
        co_return;
    }
    if (auto non_block = listener.option().handle_non_block(); !non_block) {
        fail(state, "listener non_block failed: " + non_block.error().message());
        co_return;
    }

    auto bind_result = listener.bind(Host(IPType::IPV4, "127.0.0.1", 0));
    if (!bind_result) {
        fail(state, "bind failed: " + bind_result.error().message());
        co_return;
    }
    auto listen_result = listener.listen(1024);
    if (!listen_result) {
        fail(state, "listen failed: " + listen_result.error().message());
        co_return;
    }
    auto port = local_port(listener);
    if (!port) {
        fail(state, "getsockname failed: " + port.error().message());
        co_return;
    }

    state->port.store(static_cast<int>(*port), std::memory_order_release);
    state->server_ready.store(true, std::memory_order_release);

    for (int i = 0; i < kTotalConnections; ++i) {
        Host client_host;
        auto accepted = co_await listener.accept(&client_host).timeout(kAcceptTimeout);
        if (!accepted) {
            fail(state, "accept failed at index=" + std::to_string(i) +
                            ": " + accepted.error().message());
            break;
        }
        AsyncTcpSocket peer(std::move(accepted.value()));
        // 等客户端实际观察到 connect 完成，避免提前关闭与 kqueue 的连接通知竞争。
        char marker = 0;
        auto received = co_await peer.recv(&marker, 1).timeout(kAcceptTimeout);
        if (!received || *received != 1 || marker != 'C') {
            fail(state, received ? "missing connect marker" : "marker recv failed: " + received.error().message());
            break;
        }
        if (auto closed = co_await peer.close(); !closed) {
            fail(state, "peer close failed: " + closed.error().message());
            break;
        }
        state->accepted.fetch_add(1, std::memory_order_relaxed);
    }

    if (auto closed = co_await listener.close(); !closed) {
        fail(state, "listener close failed: " + closed.error().message());
    }
}

Task<void> run_client(TestState* state, bool use_builder) {
    const char* mode = use_builder ? "builder" : "plain";
    const Host target(IPType::IPV4,
                      "127.0.0.1",
                      static_cast<uint16_t>(state->port.load(std::memory_order_acquire)));
    for (int round = 0; round < kRoundsPerClient; ++round) {
        auto socket_result = AsyncTcpSocket::create(IPType::IPV4);
        if (!socket_result) {
            record_open_failure(state, mode, round, socket_result.error());
            break;
        }
        AsyncTcpSocket socket = std::move(*socket_result);
        auto non_block = socket.option().handle_non_block();
        if (!non_block) {
            record_connect_failure(state, mode, round, non_block.error());
            break;
        }

        if (use_builder) {
            BuilderConnectFlow flow;
            auto awaitable = AwaitableBuilder<BuilderResult, 4, BuilderConnectFlow>(socket.controller(), flow)
                                 .connect<&BuilderConnectFlow::on_connect>(target)
                                 .build()
                                 .timeout(kConnectTimeout);
            auto connected = co_await awaitable;
            if (!connected) {
                record_connect_failure(state, mode, round, connected.error());
                break;
            }
            if (*connected != 1) {
                fail(state, "builder connect returned unexpected value");
                break;
            }
            state->builder_success.fetch_add(1, std::memory_order_relaxed);
        } else {
            auto connected = co_await socket.connect(target).timeout(kConnectTimeout);
            if (!connected) {
                record_connect_failure(state, mode, round, connected.error());
                break;
            }
            state->plain_success.fetch_add(1, std::memory_order_relaxed);
        }

        auto sent = co_await socket.send("C", 1).timeout(kConnectTimeout);
        if (!sent || *sent != 1) {
            fail(state, sent ? "short connect marker" : "marker send failed: " + sent.error().message());
            break;
        }
        // 由服务端先发 FIN，连续执行时客户端临时端口可立即释放。
        char byte = 0;
        auto eof = co_await socket.recv(&byte, 1).timeout(kConnectTimeout);
        if (!eof || *eof != 0) {
            fail(state, eof ? "unexpected server data" : "recv EOF failed: " + eof.error().message());
            break;
        }
        if (auto closed = co_await socket.close(); !closed) {
            fail(state, "client close failed: " + closed.error().message());
            break;
        }
    }

    state->client_done.fetch_add(1, std::memory_order_relaxed);
}

void wait_for_server_ready(TestState& state) {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!state.server_ready.load(std::memory_order_acquire)) {
        if (state.failed.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lock(state.failure_mu);
            throw std::runtime_error(state.failure.empty() ? "server setup failed" : state.failure);
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            throw std::runtime_error("server did not become ready");
        }
        std::this_thread::sleep_for(5ms);
    }
}

void wait_for_clients(TestState& state) {
    const auto deadline = std::chrono::steady_clock::now() + 20s;
    while (state.client_done.load(std::memory_order_relaxed) < kClients ||
           state.accepted.load(std::memory_order_relaxed) < kTotalConnections) {
        if (state.failed.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lock(state.failure_mu);
            throw std::runtime_error(state.failure.empty() ? "connect stress failed" : state.failure);
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            throw std::runtime_error(
                "connect stress timed out [client_done=" +
                std::to_string(state.client_done.load(std::memory_order_relaxed)) +
                ", accepted=" + std::to_string(state.accepted.load(std::memory_order_relaxed)) +
                ", plain_success=" + std::to_string(state.plain_success.load(std::memory_order_relaxed)) +
                ", builder_success=" + std::to_string(state.builder_success.load(std::memory_order_relaxed)) +
                ", connect_fail=" + std::to_string(state.connect_fail.load(std::memory_order_relaxed)) +
                ", timeout_fail=" + std::to_string(state.timeout_fail.load(std::memory_order_relaxed)) + "]");
        }
        std::this_thread::sleep_for(10ms);
    }
}

}  // namespace

int main() {
    TestScheduler scheduler;
    scheduler.start();

    TestState state;
    if (!schedule_task(scheduler, run_server(&state))) {
        scheduler.stop();
        std::cerr << "[T120] schedule server failed\n";
        return 1;
    }

    int rc = 0;
    try {
        wait_for_server_ready(state);
        for (int i = 0; i < kClients; ++i) {
            const bool scheduled = schedule_task(scheduler, run_client(&state, i % 2 != 0));
            if (!scheduled) {
                throw std::runtime_error("schedule client failed");
            }
        }
        wait_for_clients(state);
    } catch (const std::exception& ex) {
        std::cerr << "[T120] " << ex.what() << "\n";
        rc = 1;
    }

    scheduler.stop();

    if (rc != 0) {
        return rc;
    }
    if (state.failed.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(state.failure_mu);
        std::cerr << "[T120] failure: "
                  << (state.failure.empty() ? "connect stress failed" : state.failure)
                  << "\n";
        return 1;
    }

    const int plain_clients = (kClients + 1) / 2;
    const int builder_clients = kClients / 2;
    const int expected_plain_success = plain_clients * kRoundsPerClient;
    const int expected_builder_success = builder_clients * kRoundsPerClient;

    if (state.plain_success.load(std::memory_order_relaxed) != expected_plain_success ||
        state.builder_success.load(std::memory_order_relaxed) != expected_builder_success ||
        state.accepted.load(std::memory_order_relaxed) != kTotalConnections ||
        state.connect_fail.load(std::memory_order_relaxed) != 0 ||
        state.timeout_fail.load(std::memory_order_relaxed) != 0) {
        std::cerr << "[T120] count mismatch [accepted="
                  << state.accepted.load(std::memory_order_relaxed)
                  << ", plain_success=" << state.plain_success.load(std::memory_order_relaxed)
                  << ", builder_success=" << state.builder_success.load(std::memory_order_relaxed)
                  << ", connect_fail=" << state.connect_fail.load(std::memory_order_relaxed)
                  << ", timeout_fail=" << state.timeout_fail.load(std::memory_order_relaxed)
                  << "]\n";
        return 1;
    }

    std::cout << "T120-MixedConnectBuilderStress PASS"
              << " [accepted=" << state.accepted.load(std::memory_order_relaxed)
              << ", plain_success=" << state.plain_success.load(std::memory_order_relaxed)
              << ", builder_success=" << state.builder_success.load(std::memory_order_relaxed)
              << "]\n";
    return 0;
}
