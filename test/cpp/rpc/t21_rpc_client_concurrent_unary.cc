#include <galay/cpp/galay-rpc/kernel/rpc_client.h>
#include <galay/cpp/galay-rpc/kernel/rpc_server.h>
#include <galay/cpp/galay-rpc/kernel/rpc_service.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <atomic>
#include <chrono>
#include <iostream>
#include <string>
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

    runtime.stop();
    server.stop();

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
