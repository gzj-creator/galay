#include <galay/cpp/galay-rpc/kernel/rpc_client.h>
#include <galay/cpp/galay-rpc/kernel/rpc_server.h>
#include <galay/cpp/galay-rpc/kernel/rpc_service.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <atomic>
#include <chrono>
#include <iostream>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace galay::kernel;
using namespace galay::rpc;

namespace {

class ConcurrentUnaryService final : public RpcService {
public:
    ConcurrentUnaryService()
        : RpcService("ConcurrentUnaryService")
    {
        register_method("echo", &ConcurrentUnaryService::echo);
        register_method("slow", &ConcurrentUnaryService::slow);
        register_method("fast", &ConcurrentUnaryService::fast);
    }

    Task<void> echo(RpcContext& ctx)
    {
        const auto& payload = ctx.request().payload();
        if (!payload.empty()) {
            const unsigned char tail = static_cast<unsigned char>(payload.back());
            co_await sleep(std::chrono::milliseconds(tail % 5));
        }
        ctx.set_payload(ctx.request().payload_view());
        co_return;
    }

    Task<void> slow(RpcContext& ctx)
    {
        co_await sleep(std::chrono::milliseconds(120));
        ctx.set_payload(ctx.request().payload_view());
        co_return;
    }

    Task<void> fast(RpcContext& ctx)
    {
        ctx.set_payload(ctx.request().payload_view());
        co_return;
    }
};

struct SharedState {
    std::atomic<int> completed{0};
    std::atomic<int> failed{0};
    std::atomic<int> completion_seq{0};
    std::atomic<int> slow_order{0};
    std::atomic<int> fast_order{0};
};

uint16_t loopback_port()
{
    return static_cast<uint16_t>(26000 + (::getpid() % 16000));
}

bool payload_equals(const RpcResponse& response, const std::string& expected)
{
    const auto& payload = response.payload();
    return std::string(payload.begin(), payload.end()) == expected;
}

template<typename AwaitResult>
const RpcResponse* response_ptr(const AwaitResult& result)
{
    if (!result.has_value()) {
        return nullptr;
    }
    const auto& call_result = result.value();
    if (!call_result.has_value() || !call_result->has_value()) {
        return nullptr;
    }
    return &call_result->value();
}

Task<void> run_one_call(RpcClient* client, int index, SharedState* state)
{
    const std::string payload = "payload-" + std::to_string(index);
    auto result = co_await client->call("ConcurrentUnaryService", "echo", payload);
    const RpcResponse* response = response_ptr(result);
    if (response == nullptr || !response->is_ok() || !payload_equals(*response, payload)) {
        state->failed.fetch_add(1, std::memory_order_relaxed);
    }
    state->completed.fetch_add(1, std::memory_order_release);
    co_return;
}

Task<void> run_named_call(RpcClient* client,
                          const char* method,
                          std::string payload,
                          std::atomic<int>* order_out,
                          SharedState* state)
{
    auto result = co_await client->call("ConcurrentUnaryService", method, payload);
    const RpcResponse* response = response_ptr(result);
    if (response == nullptr || !response->is_ok() || !payload_equals(*response, payload)) {
        state->failed.fetch_add(1, std::memory_order_relaxed);
    }
    order_out->store(state->completion_seq.fetch_add(1, std::memory_order_acq_rel) + 1,
                     std::memory_order_release);
    co_return;
}

Task<void> run_concurrent_client(uint16_t port, SharedState* state)
{
    RpcClient client;
    bool connected = false;
    for (int attempt = 0; attempt < 100; ++attempt) {
        auto connect_result = co_await client.connect("127.0.0.1", port);
        if (connect_result.has_value()) {
            connected = true;
            break;
        }
        co_await sleep(std::chrono::milliseconds(10));
    }
    if (!connected) {
        state->failed.fetch_add(64, std::memory_order_relaxed);
        state->completed.fetch_add(64, std::memory_order_release);
        co_return;
    }

    auto runtime = RuntimeHandle::current();
    if (!runtime.has_value()) {
        state->failed.fetch_add(64, std::memory_order_relaxed);
        state->completed.fetch_add(64, std::memory_order_release);
        co_await client.close();
        co_return;
    }

    // Verify single-connection out-of-order execution: fast call overtakes slow call
    auto slow_spawned = runtime->spawn_io(run_named_call(&client, "slow", "slow-req", &state->slow_order, state));
    if (!slow_spawned.has_value()) {
        state->failed.fetch_add(1, std::memory_order_relaxed);
    }
    co_await sleep(std::chrono::milliseconds(5));
    auto fast_spawned = runtime->spawn_io(run_named_call(&client, "fast", "fast-req", &state->fast_order, state));
    if (!fast_spawned.has_value()) {
        state->failed.fetch_add(1, std::memory_order_relaxed);
    }
    while (state->slow_order.load(std::memory_order_acquire) == 0 ||
           state->fast_order.load(std::memory_order_acquire) == 0) {
        co_await sleep(std::chrono::milliseconds(1));
    }
    if (state->fast_order.load(std::memory_order_acquire) >=
        state->slow_order.load(std::memory_order_acquire)) {
        state->failed.fetch_add(1, std::memory_order_relaxed);
    }

    for (int i = 0; i < 64; ++i) {
        auto spawned = runtime->spawn_io(run_one_call(&client, i, state));
        if (!spawned.has_value()) {
            state->failed.fetch_add(1, std::memory_order_relaxed);
            state->completed.fetch_add(1, std::memory_order_release);
        }
    }

    while (state->completed.load(std::memory_order_acquire) < 64) {
        co_await sleep(std::chrono::milliseconds(1));
    }

    co_await client.close();
    co_return;
}

struct PeerEofState {
    std::atomic<int> completed{0};
    std::atomic<int> unexpected_result{0};
    std::atomic<bool> done{false};
};

Task<void> accept_and_close_immediately(galay::async::AsyncTcpSocket listener,
                                        PeerEofState* state)
{
    Host peer_host;
    auto acc = co_await listener.accept(&peer_host);
    if (acc.has_value()) {
        galay::async::AsyncTcpSocket accepted(*acc);
        if (!accepted.option().handle_non_block().has_value()) {
            state->unexpected_result.fetch_add(1, std::memory_order_relaxed);
        }
        char buf[64]{};
        // 等待客户端首个请求字节到达后立即关闭对端，制造 CLOSE_WAIT / EOF 竞态
        auto peek_res = co_await accepted.recv(buf, sizeof(buf));
        if (!peek_res.has_value() || *peek_res == 0) {
            state->unexpected_result.fetch_add(1, std::memory_order_relaxed);
        }
        if (!co_await accepted.close()) {
            state->unexpected_result.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (!co_await listener.close()) {
        state->unexpected_result.fetch_add(1, std::memory_order_relaxed);
    }
    co_return;
}

Task<void> run_eof_call(RpcChannel* channel, int index, PeerEofState* state)
{
    const std::string body = "eof-" + std::to_string(index);
    auto res = co_await channel->call_with_mode(
        "ConcurrentUnaryService",
        "slow",
        RpcCallMode::UNARY,
        true,
        body.data(),
        body.size());
    const auto is_expected_disconnect_code = [](RpcErrorCode code) noexcept {
        return code == RpcErrorCode::kConnectionClosed ||
               code == RpcErrorCode::kUnavailable ||
               code == RpcErrorCode::kInternalError;
    };
    if (!res.has_value() || res->has_value() ||
        !is_expected_disconnect_code(res->error().code())) {
        state->unexpected_result.fetch_add(1, std::memory_order_relaxed);
    }
    state->completed.fetch_add(1, std::memory_order_release);
    co_return;
}

Task<void> run_peer_eof_scenario(uint16_t port, PeerEofState* state)
{
    static constexpr int kTotalCalls = 32;
    RpcChannel channel;
    auto conn_res = co_await channel.connect("127.0.0.1", port);
    if (!conn_res.has_value() || !conn_res->has_value()) {
        state->unexpected_result.fetch_add(1, std::memory_order_relaxed);
        state->completed.store(kTotalCalls, std::memory_order_release);
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    auto rt = RuntimeHandle::current();
    if (!rt.has_value()) {
        auto early_close = co_await channel.close();
        if (!early_close.has_value()) {
            state->unexpected_result.fetch_add(1, std::memory_order_relaxed);
        }
        state->unexpected_result.fetch_add(1, std::memory_order_relaxed);
        state->completed.store(kTotalCalls, std::memory_order_release);
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    for (int i = 0; i < 24; ++i) {
        auto h = rt->spawn_io(run_eof_call(&channel, i, state));
        if (!h.has_value()) {
            state->unexpected_result.fetch_add(1, std::memory_order_relaxed);
            state->completed.fetch_add(1, std::memory_order_release);
        }
    }
    co_await sleep(std::chrono::milliseconds(2));
    for (int i = 24; i < kTotalCalls; ++i) {
        auto h = rt->spawn_io(run_eof_call(&channel, i, state));
        if (!h.has_value()) {
            state->unexpected_result.fetch_add(1, std::memory_order_relaxed);
            state->completed.fetch_add(1, std::memory_order_release);
        }
    }

    for (int tick = 0; tick < 500 && state->completed.load(std::memory_order_acquire) < kTotalCalls; ++tick) {
        co_await sleep(std::chrono::milliseconds(2));
    }
    auto closed = co_await channel.close();
    if (!closed.has_value() || !closed->has_value()) {
        state->unexpected_result.fetch_add(1, std::memory_order_relaxed);
    }
    state->done.store(true, std::memory_order_release);
    co_return;
}

bool verify_peer_close_does_not_strand_callers(Runtime& runtime)
{
    auto listener_res = galay::async::AsyncTcpSocket::create(IPType::IPV4);
    if (!listener_res.has_value()) {
        std::cerr << "failed to create peer-eof listener\n";
        return false;
    }
    auto listener = std::move(*listener_res);
    if (!listener.option().handle_reuse_addr().has_value() ||
        !listener.option().handle_non_block().has_value() ||
        !listener.bind(Host(IPType::IPV4, "127.0.0.1", 0)).has_value() ||
        !listener.listen(16).has_value()) {
        std::cerr << "failed to bind/listen peer-eof listener\n";
        return false;
    }

    sockaddr_in addr{};
    socklen_t addr_len = sizeof(addr);
    if (::getsockname(listener.handle().fd, reinterpret_cast<sockaddr*>(&addr), &addr_len) != 0) {
        std::cerr << "getsockname failed for peer-eof listener\n";
        return false;
    }
    const uint16_t eof_port = ntohs(addr.sin_port);

    PeerEofState eof_state;
    auto server_task = runtime.spawn_io(accept_and_close_immediately(std::move(listener), &eof_state));
    if (!server_task.has_value()) {
        std::cerr << "failed to spawn peer-eof server\n";
        return false;
    }

    auto client_task = runtime.spawn_io(run_peer_eof_scenario(eof_port, &eof_state));
    if (!client_task.has_value()) {
        std::cerr << "failed to spawn peer-eof client\n";
        return false;
    }

    for (int i = 0; i < 300 && !eof_state.done.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!eof_state.done.load(std::memory_order_acquire) ||
        eof_state.completed.load(std::memory_order_acquire) != 32 ||
        eof_state.unexpected_result.load(std::memory_order_acquire) != 0) {
        std::cerr << "peer-eof stranded or unexpected result: completed="
                  << eof_state.completed.load()
                  << " unexpected_result=" << eof_state.unexpected_result.load() << "\n";
        return false;
    }
    return true;
}

} // namespace

int main()
{
    const uint16_t port = loopback_port();

    auto server = RpcServerBuilder()
        .host("127.0.0.1")
        .port(port)
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    ConcurrentUnaryService service;
    auto registered = server.register_service(service);
    if (!registered.has_value()) {
        std::cerr << "failed to register concurrent unary service: "
                  << registered.error().message() << "\n";
        return 1;
    }
    auto server_started = server.start();
    if (!server_started.has_value()) {
        std::cerr << "failed to start concurrent unary server: "
                  << server_started.error().message() << "\n";
        return 1;
    }

    Runtime runtime = RuntimeBuilder().io_scheduler_count(2).parallel_scheduler_count(0).build();
    auto runtime_started = runtime.start();
    if (!runtime_started.has_value()) {
        server.stop();
        std::cerr << "failed to start concurrent unary runtime: "
                  << runtime_started.error().message() << "\n";
        return 1;
    }

    SharedState state;
    auto root = runtime.spawn_io(run_concurrent_client(port, &state));
    if (!root.has_value()) {
        runtime.stop();
        server.stop();
        std::cerr << "failed to schedule concurrent client\n";
        return 1;
    }

    for (int i = 0; i < 500 && state.completed.load(std::memory_order_acquire) < 64; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    const bool peer_eof_ok = verify_peer_close_does_not_strand_callers(runtime);

    runtime.stop();
    server.stop();

    if (!peer_eof_ok) {
        return 1;
    }

    const int completed = state.completed.load(std::memory_order_acquire);
    const int failed = state.failed.load(std::memory_order_acquire);
    if (completed != 64) {
        std::cerr << "concurrent unary timed out: completed=" << completed << " failed=" << failed << "\n";
        return 1;
    }
    if (failed != 0) {
        std::cerr << "concurrent unary failed: failed=" << failed << "\n";
        return 1;
    }

    std::cout << "RPC client concurrent unary PASS\n";
    return 0;
}
