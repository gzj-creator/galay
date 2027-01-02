#include <galay/cpp/galay-rpc/kernel/rpc_client.h>
#include <galay/cpp/galay-rpc/kernel/rpc_server.h>
#include <galay/cpp/galay-rpc/kernel/rpc_service.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>

using namespace galay::kernel;
using namespace galay::rpc;

namespace {

class HeartbeatService final : public RpcService {
public:
    explicit HeartbeatService(std::atomic<int>* calls)
        : RpcService("HeartbeatService")
        , m_calls(calls)
    {
        register_method("echo", &HeartbeatService::echo);
    }

    Task<void> echo(RpcContext& ctx)
    {
        m_calls->fetch_add(1, std::memory_order_relaxed);
        ctx.set_payload(ctx.request().payload_view());
        co_return;
    }

private:
    std::atomic<int>* m_calls;
};

struct TestState {
    std::atomic<bool> done{false};
    bool ok = true;
    std::string error;
};

template<typename AwaitResult>
bool ok_result(const AwaitResult& result)
{
    if (!result.has_value()) {
        return false;
    }
    const auto& call_result = result.value();
    return call_result.has_value();
}

Task<void> run_heartbeat_client(uint16_t port, TestState* state, std::atomic<int>* route_calls)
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
        state->ok = false;
        state->error = "client connect retry exhausted";
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    auto heartbeat = co_await client.send_heartbeat();
    if (!ok_result(heartbeat)) {
        state->ok = false;
        state->error = "heartbeat did not receive pong";
        co_await client.close();
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    if (route_calls->load(std::memory_order_acquire) != 0) {
        state->ok = false;
        state->error = "heartbeat reached service route";
        co_await client.close();
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    auto echo = co_await client.call("HeartbeatService", "echo", "ok");
    if (!ok_result(echo) || route_calls->load(std::memory_order_acquire) != 1) {
        state->ok = false;
        state->error = "normal call failed after heartbeat";
        co_await client.close();
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    co_await client.close();

    // RPC-012: pre-cancelled heartbeat must short-circuit before enqueueing and release backpressure.
    RpcClientConfig tight_cfg;
    tight_cfg.channel_options.max_outbound_bytes = RPC_HEADER_SIZE;
    RpcClient tight_client(tight_cfg);
    auto tight_conn = co_await tight_client.connect("127.0.0.1", port);
    if (!tight_conn.has_value() || !tight_conn->has_value()) {
        state->ok = false;
        state->error = "RPC-012 tight client connect failed";
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    RpcCancellationSource cancel_src;
    cancel_src.cancel();
    RpcCallOptions cancelled_opts;
    cancelled_opts.cancellation_token(cancel_src.token());
    auto cancelled_hb = co_await tight_client.send_heartbeat(cancelled_opts);
    if (!cancelled_hb.has_value() || cancelled_hb->has_value() ||
        cancelled_hb->error().code() != RpcErrorCode::kCancelled) {
        state->ok = false;
        state->error = "RPC-012 pre-cancelled heartbeat did not return kCancelled";
        (void)co_await tight_client.close();
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    auto follow_up_hb = co_await tight_client.send_heartbeat();
    if (!ok_result(follow_up_hb)) {
        state->ok = false;
        state->error = "RPC-012 follow-up heartbeat failed (backpressure leaked)";
        (void)co_await tight_client.close();
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    (void)co_await tight_client.close();

    state->done.store(true, std::memory_order_release);
    co_return;
}

} // namespace

int main()
{
    std::atomic<int> route_calls{0};

    auto server = RpcServerBuilder()
        .host("127.0.0.1")
        .port(0)
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    HeartbeatService service(&route_calls);
    auto registered = server.register_service(service);
    if (!registered.has_value()) {
        std::cerr << "failed to register heartbeat service: "
                  << registered.error().message() << "\n";
        return 1;
    }
    auto server_started = server.start();
    if (!server_started.has_value()) {
        std::cerr << "failed to start heartbeat server: "
                  << server_started.error().message() << "\n";
        return 1;
    }

    Runtime runtime = RuntimeBuilder().io_scheduler_count(2).parallel_scheduler_count(0).build();
    auto runtime_started = runtime.start();
    if (!runtime_started.has_value()) {
        server.stop();
        std::cerr << "failed to start heartbeat runtime: "
                  << runtime_started.error().message() << "\n";
        return 1;
    }

    TestState state;
    auto root = runtime.spawn_io(run_heartbeat_client(server.bound_port(), &state, &route_calls));
    if (!root.has_value()) {
        runtime.stop();
        server.stop();
        std::cerr << "failed to schedule heartbeat client\n";
        return 1;
    }

    for (int i = 0; i < 300 && !state.done.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    runtime.stop();
    server.stop();

    if (server.bound_port() != 0) {
        std::cerr << "stopped heartbeat server still reports a bound port\n";
        return 1;
    }
    if (!state.done.load(std::memory_order_acquire)) {
        std::cerr << "heartbeat test timed out\n";
        return 1;
    }
    if (!state.ok) {
        std::cerr << state.error << "\n";
        return 1;
    }

    std::cout << "RPC heartbeat PASS\n";
    return 0;
}
