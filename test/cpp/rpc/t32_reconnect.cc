#include "loopback_port.h"
#include <galay/cpp/galay-rpc/kernel/rpc_client.h>
#include <galay/cpp/galay-rpc/kernel/rpc_reconnect.h>
#include <galay/cpp/galay-rpc/kernel/rpc_server.h>
#include <galay/cpp/galay-rpc/kernel/rpc_service.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <thread>

using namespace galay::kernel;
using namespace galay::rpc;

namespace {

class ReconnectService final : public RpcService {
public:
    ReconnectService()
        : RpcService("ReconnectService")
    {
        register_method("echo", &ReconnectService::echo);
    }

    Task<void> echo(RpcContext& ctx)
    {
        ctx.set_payload(ctx.request().payload_view());
        co_return;
    }
};

struct TestState {
    std::atomic<bool> done{false};
    bool ok = true;
    std::string error;
};

template<typename AwaitResult>
bool call_payload_equals(const AwaitResult& result, const std::string& expected)
{
    if (!result.has_value() || !result->has_value() || !result->value().has_value()) {
        return false;
    }
    const auto& payload = result->value()->payload();
    return result->value()->is_ok() && std::string(payload.begin(), payload.end()) == expected;
}

Task<void> start_server_later(std::optional<test::LoopbackPort> reservation,
                            std::shared_ptr<RpcServer>* server_slot,
                            ReconnectService* service,
                            TestState* state)
{
    co_await sleep(std::chrono::milliseconds(60));
    auto server = std::make_shared<RpcServer>(RpcServerBuilder()
        .host("127.0.0.1")
        .port(reservation->port)
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build_config());
    auto registered = server->register_service(*service);
    if (!registered.has_value()) {
        state->ok = false;
        state->error = registered.error().message();
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    reservation.reset();
    auto started = server->start();
    if (!started.has_value()) {
        state->ok = false;
        state->error = started.error().message();
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    *server_slot = std::move(server);
    co_return;
}

Task<void> run_reconnect_client(uint16_t port, TestState* state)
{
    RpcReconnectPolicy policy;
    policy.max_attempts = 20;
    policy.backoff = std::chrono::milliseconds(10);

    RpcClient client;
    client.reconnect_policy(policy);
    auto connect_result = co_await client.connect("127.0.0.1", port);
    if (!connect_result.has_value()) {
        state->ok = false;
        state->error = "connect retry did not succeed after delayed server start";
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    auto first = co_await client.call("ReconnectService", "echo", "first");
    if (!call_payload_equals(first, "first")) {
        state->ok = false;
        state->error = "first call failed after reconnect connect";
        co_await client.close();
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    co_await client.close();
    auto second = co_await client.call("ReconnectService", "echo", "second");
    if (!call_payload_equals(second, "second")) {
        state->ok = false;
        state->error = "next call did not reconnect after local close";
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    // RPC-003(1): reconnect failure must keep m_channel non-null so close()/call()/reconnect stay safe.
    auto dead_port = test::reserve_loopback_port();
    if (!dead_port) {
        state->ok = false;
        state->error = "failed to reserve unused port for RPC-003 check";
        (void)co_await client.close();
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    const uint16_t unused_port = dead_port->port;
    RpcReconnectPolicy fail_policy;
    fail_policy.max_attempts = 2;
    fail_policy.backoff = std::chrono::milliseconds(1);
    client.reconnect_policy(fail_policy);
    auto failed_conn = co_await client.connect("127.0.0.1", unused_port);
    if (!failed_conn.has_value() || failed_conn->has_value() || client.is_connected()) {
        state->ok = false;
        state->error = "expected reconnect to unused port to fail and mark disconnected";
        (void)co_await client.close();
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    auto disconnected_call = co_await client.call("ReconnectService", "echo", "should-fail");
    if (!disconnected_call.has_value() || disconnected_call->has_value()) {
        state->ok = false;
        state->error = "call after failed reconnect must return explicit error";
        (void)co_await client.close();
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    auto safe_close = co_await client.close();
    if (!safe_close.has_value() || !safe_close->has_value()) {
        state->ok = false;
        state->error = "close after failed reconnect must succeed safely";
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    // RPC-003(2): concurrent connect with ephemeral std::string host destroyed while parked on m_connect_mutex.
    auto rt = RuntimeHandle::current();
    if (!rt.has_value()) {
        state->ok = false;
        state->error = "runtime handle unavailable for RPC-003 host lifetime check";
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    RpcReconnectPolicy slow_fail;
    slow_fail.max_attempts = 3;
    slow_fail.backoff = std::chrono::milliseconds(20);
    client.reconnect_policy(slow_fail);
    auto first_holder = rt->spawn_io(client.connect("127.0.0.1", unused_port));
    if (!first_holder.has_value()) {
        state->ok = false;
        state->error = "failed to spawn connect mutex holder";
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    co_await sleep(std::chrono::milliseconds(10));

    std::optional<std::string> ephemeral_host("127.0.0.1");
    auto queued_connect = rt->spawn_io(client.connect(*ephemeral_host, port));
    if (!queued_connect.has_value()) {
        (void)co_await *first_holder;
        state->ok = false;
        state->error = "failed to spawn queued connect with ephemeral host";
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    co_await sleep(std::chrono::milliseconds(10));
    ephemeral_host.reset();

    (void)co_await *first_holder;
    auto recovered_conn = co_await *queued_connect;
    if (!recovered_conn.has_value() || !recovered_conn->has_value() || !client.is_connected()) {
        state->ok = false;
        state->error = "queued connect with ephemeral host failed to recover";
        (void)co_await client.close();
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    auto recovered_call = co_await client.call("ReconnectService", "echo", "recovered");
    if (!call_payload_equals(recovered_call, "recovered")) {
        state->ok = false;
        state->error = "call after RPC-003 recovery failed";
        (void)co_await client.close();
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    (void)co_await client.close();
    state->done.store(true, std::memory_order_release);
    co_return;
}

} // namespace

int main()
{
    auto reservation = test::reserve_loopback_port();
    if (!reservation) {
        std::cerr << reservation.error().message() << '\n';
        return 1;
    }
    const auto port = reservation->port;
    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    auto runtime_started = runtime.start();
    if (!runtime_started.has_value()) {
        std::cerr << "failed to start reconnect runtime: "
                  << runtime_started.error().message() << "\n";
        return 1;
    }

    std::shared_ptr<RpcServer> server;
    ReconnectService service;
    TestState state;
    auto starter = runtime.spawn_io(start_server_later(std::move(*reservation), &server, &service, &state));
    auto client = runtime.spawn_io(run_reconnect_client(port, &state));
    if (!starter.has_value() || !client.has_value()) {
        runtime.stop();
        std::cerr << "failed to schedule reconnect tasks\n";
        return 1;
    }

    for (int i = 0; i < 500 && !state.done.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    runtime.stop();
    if (server) {
        server->stop();
    }

    if (!state.done.load(std::memory_order_acquire)) {
        std::cerr << "reconnect test timed out\n";
        return 1;
    }
    if (!state.ok) {
        std::cerr << state.error << "\n";
        return 1;
    }

    std::cout << "RPC reconnect PASS\n";
    return 0;
}
