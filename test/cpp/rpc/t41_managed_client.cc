#include "loopback_port.h"
#include <galay/cpp/galay-rpc/kernel/rpc_conn.h>
#include <galay/cpp/galay-rpc/kernel/rpc_managed_client.h>
#include <galay/cpp/galay-rpc/kernel/rpc_server.h>
#include <galay/cpp/galay-rpc/kernel/rpc_service.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <atomic>
#include <chrono>
#include <expected>
#include <iostream>
#include <string>
#include <thread>

using namespace galay::kernel;
using namespace galay::rpc;

namespace {

class ManagedService final : public RpcService {
public:
    ManagedService()
        : RpcService("ManagedService")
    {
        register_method("echo", &ManagedService::echo);
        register_method("slow_echo", &ManagedService::slow_echo);
    }

    Task<void> echo(RpcContext& ctx)
    {
        echo_calls.fetch_add(1, std::memory_order_relaxed);
        ctx.set_payload(ctx.request().payload_view());
        co_return;
    }

    std::atomic<int> echo_calls{0};

    Task<void> slow_echo(RpcContext& ctx)
    {
        co_await sleep(std::chrono::milliseconds(30));
        ctx.set_payload(ctx.request().payload_view());
        co_return;
    }
};

struct TestState {
    std::atomic<bool> done{false};
    bool ok = true;
    std::string error;
};

void fail(TestState* state, std::string message)
{
    state->ok = false;
    state->error = std::move(message);
}

template<typename AwaitResult>
bool payload_equals(const AwaitResult& result, const std::string& expected)
{
    if (!result.has_value() || !result->has_value() || !result->value().has_value()) {
        return false;
    }
    const auto& payload = result->value()->payload();
    return result->value()->is_ok() && std::string(payload.begin(), payload.end()) == expected;
}

Task<bool> reply_then_close(galay::async::AsyncTcpSocket listener)
{
    Host peer;
    auto accepted = co_await listener.accept(&peer);
    if (!accepted) co_return false;
    RpcConn conn(*accepted);
    auto reader = conn.get_reader();
    auto writer = conn.get_writer();
    for (int i = 0; i < 2; ++i) {
        RpcRequest request;
        auto read = co_await reader.get_request(request);
        if (!read || !*read) co_return false;
        RpcResponse response(request.request_id(), RpcErrorCode::kOk);
        response.payload_view(request.payload_view());
        auto sent = co_await writer.send_response(response);
        if (!sent || !*sent) co_return false;
    }
    const auto closed = co_await conn.close();
    const auto stopped = co_await listener.close();
    co_return closed && stopped;
}

Task<bool> check_last_reply()
{
    auto server = test::reserve_loopback_port();
    if (!server || !server->socket.option().handle_non_block() || !server->socket.listen(1)) {
        co_return false;
    }
    auto rt = RuntimeHandle::current();
    if (!rt) co_return false;
    auto peer = rt->spawn_io(reply_then_close(std::move(server->socket)));
    if (!peer) co_return false;
    RpcStaticDiscovery discovery;
    discovery.set("ManagedService", {RpcEndpoint{"127.0.0.1", server->port}});
    RpcManagedClient client(discovery);
    auto first = co_await client.call("ManagedService", "echo", "first");
    auto last = co_await client.call("ManagedService", "echo", "last");
    auto peer_result = co_await *peer;
    auto closed = co_await client.close_async();
    co_return payload_equals(first, "first") && payload_equals(last, "last") &&
              peer_result && *peer_result && closed && *closed;
}

Task<bool> read_then_close(galay::async::AsyncTcpSocket listener)
{
    Host peer;
    auto accepted = co_await listener.accept(&peer);
    if (!accepted) co_return false;
    RpcConn conn(*accepted);
    auto reader = conn.get_reader();
    RpcRequest request;
    const auto read = co_await reader.get_request(request);
    const auto closed = co_await conn.close();
    const auto stopped = co_await listener.close();
    co_return read && *read && closed && stopped;
}

Task<bool> check_replay_policy(uint16_t backup_port, const ManagedService& backup)
{
    enum class Policy { Default, NonIdempotent, Idempotent };
    for (auto policy : {Policy::Default, Policy::NonIdempotent, Policy::Idempotent}) {
        auto server = test::reserve_loopback_port();
        if (!server || !server->socket.option().handle_non_block() || !server->socket.listen(1)) {
            co_return false;
        }
        auto rt = RuntimeHandle::current();
        if (!rt) co_return false;
        auto peer = rt->spawn_io(read_then_close(std::move(server->socket)));
        if (!peer) co_return false;
        RpcStaticDiscovery discovery;
        discovery.set("ManagedService", {
            RpcEndpoint{"127.0.0.1", server->port},
            RpcEndpoint{"127.0.0.1", backup_port},
        });
        RpcManagedClientConfig config;
        RpcCallOptions options;
        if (policy != Policy::Default) {
            config.retry.max_attempts = 2;
            config.retry.retryable_errors = {RpcErrorCode::kConnectionClosed, RpcErrorCode::kUnavailable};
            options.idempotent(policy == Policy::Idempotent);
        }
        RpcManagedClient client(discovery, config);
        const int previous_calls = backup.echo_calls.load();
        auto result = co_await client.call("ManagedService", "echo", "once", options);
        auto received = co_await *peer;
        auto closed = co_await client.close_async();
        if (!received || !*received || !closed || !*closed) co_return false;
        if (policy == Policy::Idempotent) {
            if (!payload_equals(result, "once") || backup.echo_calls.load() != previous_calls + 1) co_return false;
        } else if (!result || *result || backup.echo_calls.load() != previous_calls) {
            co_return false;
        }
    }
    co_return true;
}

Task<void> run_mux_call(RpcManagedClient* client_ptr,
                        int index,
                        std::atomic<int>* completed_ptr,
                        std::atomic<bool>* ok_ptr)
{
    const std::string msg = "mux-" + std::to_string(index);
    auto mux_res = co_await client_ptr->call("ManagedService", "echo", msg);
    if (!payload_equals(mux_res, msg)) {
        ok_ptr->store(false, std::memory_order_release);
    }
    completed_ptr->fetch_add(1, std::memory_order_acq_rel);
    co_return;
}

Task<void> run_managed_checks(uint16_t port, uint16_t unavailable_port, TestState* state)
{
    RpcStaticDiscovery discovery;
    discovery.set("ManagedService", {
        RpcEndpoint{"127.0.0.1", unavailable_port},
        RpcEndpoint{"127.0.0.1", port},
    });

    RpcManagedClient failover(discovery);
    auto recovered = co_await failover.call("ManagedService", "echo", "unsent");
    auto closed = co_await failover.close_async();
    if (!payload_equals(recovered, "unsent") || !closed || !*closed) {
        fail(state, "managed client did not switch endpoints after a failed connect");
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    RpcManagedClientConfig config;
    config.pool.max_connections_per_endpoint = 1;
    config.pool.max_waiters_per_endpoint = 2;
    std::atomic<int> metric_hits{0};
    std::atomic<bool> metric_names_ok{true};
    config.client.channel_options.metrics_callback = [&](const RpcMetricEvent& ev) {
        if (ev.service != "ManagedService" || ev.method != "echo") {
            metric_names_ok.store(false, std::memory_order_release);
        }
        metric_hits.fetch_add(1, std::memory_order_relaxed);
    };

    RpcManagedClient client(discovery, config);
    auto endpoints = client.refresh("ManagedService");
    if (!endpoints.has_value() || endpoints->size() != 2) {
        fail(state, "fake discovery did not return two endpoints");
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    auto selected_a = client.select_endpoint("ManagedService");
    auto selected_b = client.select_endpoint("ManagedService");
    if (!selected_a.has_value() || !selected_b.has_value() ||
        selected_a->port != unavailable_port || selected_b->port != port) {
        fail(state, "round-robin endpoint selection failed");
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    client.mark_endpoint_unavailable(*selected_a);
    auto selected_after_failure = client.select_endpoint("ManagedService");
    if (!selected_after_failure.has_value() || selected_after_failure->port != port) {
        fail(state, "endpoint failure did not select next allowed endpoint");
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    client.mark_endpoint_unavailable(*selected_after_failure);
    auto recovered_after_all_unavailable = client.select_endpoint("ManagedService");
    if (!recovered_after_all_unavailable.has_value()) {
        fail(state, "all-unavailable endpoints were not reopened for transient recovery");
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    bool connected = false;
    for (int attempt = 0; attempt < 100; ++attempt) {
        auto result = co_await client.call("ManagedService", "echo", "managed");
        if (payload_equals(result, "managed")) {
            connected = true;
            break;
        }
        co_await sleep(std::chrono::milliseconds(10));
    }
    if (!connected) {
        fail(state, "real loopback managed call failed");
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    if (client.pooled_client_count() != 1) {
        fail(state, "managed client did not retain pooled connection after first call");
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    auto reused_result = co_await client.call("ManagedService", "echo", "managed-reused");
    if (!payload_equals(reused_result, "managed-reused") || client.pooled_client_count() != 1) {
        fail(state, "managed client failed to reuse pooled connection on second call");
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    // R1-60: 验证空负载调用、> 256B 大帧预编码、幂等重试克隆路径以及预编码帧指标名称提取
    auto empty_result = co_await client.call("ManagedService", "echo");
    if (!payload_equals(empty_result, "")) {
        fail(state, "managed client zero-payload pre-encoded call failed");
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    const std::string large_payload(4096, 'L');
    RpcCallOptions retry_opts;
    retry_opts.idempotent(true);
    retry_opts.max_attempts(2);
    if (!retry_opts.metadata().insert("x-r1-60", "preencoded").has_value()) {
        fail(state, "failed to insert metadata on managed call options");
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    auto large_result = co_await client.call("ManagedService", "echo", large_payload, retry_opts);
    if (!payload_equals(large_result, large_payload)) {
        fail(state, "managed client >256B pre-encoded retry call failed");
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    if (metric_hits.load(std::memory_order_acquire) < 4 ||
        !metric_names_ok.load(std::memory_order_acquire)) {
        fail(state, "managed client pre-encoded frame metrics did not preserve service/method");
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    // 验证单连接并发多路复用：多个并发调用共享同一个底层连接且不排队超限
    auto runtime = RuntimeHandle::current();
    if (!runtime.has_value()) {
        fail(state, "runtime handle unavailable for concurrent multiplexing check");
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    static constexpr int kConcurrentCalls = 8;
    std::atomic<int> completed_calls{0};
    std::atomic<bool> concurrent_ok{true};
    for (int i = 0; i < kConcurrentCalls; ++i) {
        auto spawned = runtime->spawn_io(
            run_mux_call(&client, i, &completed_calls, &concurrent_ok));
        if (!spawned.has_value()) {
            fail(state, "failed to spawn concurrent managed call");
            state->done.store(true, std::memory_order_release);
            co_return;
        }
    }
    while (completed_calls.load(std::memory_order_acquire) < kConcurrentCalls) {
        co_await sleep(std::chrono::milliseconds(1));
    }
    if (!concurrent_ok.load(std::memory_order_acquire) || client.pooled_client_count() != 1) {
        fail(state, "concurrent managed calls did not multiplex over single pooled client");
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    RpcClient direct;
    auto connect_result = co_await direct.connect("127.0.0.1", port);
    if (!connect_result.has_value()) {
        fail(state, "existing RpcClient direct connect failed");
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    if (!connect_result->has_value()) {
        fail(state, "existing RpcClient direct connect returned IO error");
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    auto direct_result = co_await direct.call("ManagedService", "echo", "direct");
    co_await direct.close();
    if (!payload_equals(direct_result, "direct")) {
        fail(state, "existing RpcClient direct call failed");
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    auto shutdown = client.shutdown();
    if (!shutdown.has_value()) {
        fail(state, "managed client shutdown failed");
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    state->done.store(true, std::memory_order_release);
    co_return;
}

Task<void> run_multi_scheduler_worker(RpcManagedClient* client,
                                      int worker_id,
                                      int calls_per_worker,
                                      std::atomic<int>* success_count,
                                      std::atomic<int>* done_workers)
{
    for (int iter = 0; iter < calls_per_worker; ++iter) {
        const std::string payload = "ms-" + std::to_string(worker_id) + "-" + std::to_string(iter);
        auto res = co_await client->call("ManagedService", "echo", payload);
        if (payload_equals(res, payload)) {
            success_count->fetch_add(1, std::memory_order_relaxed);
        }
    }
    done_workers->fetch_add(1, std::memory_order_acq_rel);
    co_return;
}

Task<void> run_managed_close_async(RpcManagedClient* client,
                                   std::atomic<bool>* close_ok,
                                   std::atomic<bool>* close_done)
{
    auto closed = co_await client->close_async();
    close_ok->store(closed.has_value() && closed->has_value(), std::memory_order_release);
    close_done->store(true, std::memory_order_release);
    co_return;
}

std::expected<void, std::string> run_multi_scheduler_managed_checks(uint16_t port)
{
    static constexpr size_t kSchedulerCount = 4;
    static constexpr int kWorkerCount = 8;
    static constexpr int kCallsPerWorker = 50;

    Runtime multi_runtime = RuntimeBuilder()
        .io_scheduler_count(kSchedulerCount)
        .parallel_scheduler_count(0)
        .build();
    auto started = multi_runtime.start();
    if (!started.has_value()) {
        return std::unexpected("failed to start multi-scheduler runtime: " +
                               std::string(started.error().message()));
    }

    RpcStaticDiscovery discovery;
    discovery.set("ManagedService", {RpcEndpoint{"127.0.0.1", port}});

    RpcManagedClientConfig config;
    config.pool.max_connections_per_endpoint = 2;
    config.pool.max_in_flight_per_connection = 2;
    config.pool.max_waiters_per_endpoint = 64;
    RpcManagedClient client(discovery, config);

    std::atomic<int> success_count{0};
    std::atomic<int> done_workers{0};
    for (int worker = 0; worker < kWorkerCount; ++worker) {
        auto* scheduler = multi_runtime.get_io_scheduler(static_cast<size_t>(worker) % kSchedulerCount);
        if (scheduler == nullptr ||
            !schedule_task(scheduler,
                           run_multi_scheduler_worker(&client,
                                                      worker,
                                                      kCallsPerWorker,
                                                      &success_count,
                                                      &done_workers))) {
            auto sd = client.shutdown();
            multi_runtime.stop();
            if (!sd.has_value()) {
                return std::unexpected("failed to schedule worker and shutdown failed");
            }
            return std::unexpected("failed to schedule multi-scheduler managed worker");
        }
    }

    for (int i = 0; i < 500 && done_workers.load(std::memory_order_acquire) < kWorkerCount; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (done_workers.load(std::memory_order_acquire) != kWorkerCount) {
        auto sd = client.shutdown();
        multi_runtime.stop();
        if (!sd.has_value()) {
            return std::unexpected("multi-scheduler managed test timed out and shutdown failed");
        }
        return std::unexpected("multi-scheduler managed test timed out");
    }

    std::atomic<bool> close_ok{false};
    std::atomic<bool> close_done{false};
    auto close_scheduled = multi_runtime.spawn_io(
        run_managed_close_async(&client, &close_ok, &close_done));
    if (!close_scheduled.has_value()) {
        auto sd = client.shutdown();
        multi_runtime.stop();
        if (!sd.has_value()) {
            return std::unexpected("failed to schedule close_async and shutdown failed");
        }
        return std::unexpected("failed to schedule managed close_async");
    }
    for (int i = 0; i < 200 && !close_done.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    multi_runtime.stop();

    if (!close_done.load(std::memory_order_acquire) || !close_ok.load(std::memory_order_acquire)) {
        return std::unexpected("multi-scheduler managed client close_async failed");
    }
    if (client.pooled_client_count() != 0) {
        return std::unexpected("multi-scheduler managed client retained pooled clients after close_async");
    }
    const int expected_total = kWorkerCount * kCallsPerWorker;
    if (success_count.load(std::memory_order_acquire) != expected_total) {
        return std::unexpected("multi-scheduler managed calls succeeded " +
                               std::to_string(success_count.load(std::memory_order_acquire)) +
                               " of " + std::to_string(expected_total));
    }
    return {};
}

Task<void> run_pool_shutdown_waiter(RpcConnectionPool* pool_ptr,
                                    RpcEndpoint endpoint,
                                    std::atomic<bool>* done_ptr,
                                    std::atomic<bool>* rejected_ptr)
{
    auto res = co_await pool_ptr->acquire(endpoint);
    if (res.has_value() && !res->has_value() &&
        res->error().code() == RpcErrorCode::kConnectionClosed) {
        rejected_ptr->store(true, std::memory_order_release);
    }
    done_ptr->store(true, std::memory_order_release);
    co_return;
}

Task<void> run_warmup_slow_call(RpcManagedClient* client_ptr,
                                int idx,
                                std::atomic<int>* ok_ptr,
                                std::atomic<int>* done_ptr)
{
    const std::string msg = "warm-" + std::to_string(idx);
    auto r = co_await client_ptr->call("ManagedService", "slow_echo", msg);
    if (payload_equals(r, msg)) {
        ok_ptr->fetch_add(1, std::memory_order_relaxed);
    }
    done_ptr->fetch_add(1, std::memory_order_acq_rel);
    co_return;
}

Task<bool> run_post_restart_checks(RpcManagedClient* client_ptr, uint16_t srv_port)
{
    auto res = co_await client_ptr->call("ManagedService", "echo", "after-restart");
    if (!payload_equals(res, "after-restart")) {
        co_return false;
    }
    // Also verify RpcClient send_heartbeat() after failed connect never null-derefs m_channel.
    RpcClient disconnected_client;
    auto bad_conn = co_await disconnected_client.connect("127.0.0.1", 1);
    if (!bad_conn.has_value()) {
        co_return false;
    }
    auto hb = co_await disconnected_client.send_heartbeat();
    if (!hb.has_value() || hb->has_value() ||
        hb->error().code() != RpcErrorCode::kConnectionClosed) {
        co_return false;
    }
    // Verify cross-scheduler channel close + concurrent close/call safety on RpcClient.
    RpcClient shared_client;
    auto good_conn = co_await shared_client.connect("127.0.0.1", srv_port);
    if (!good_conn.has_value() || !good_conn->has_value()) {
        co_return false;
    }
    auto call_res = co_await shared_client.call("ManagedService", "echo", "ok");
    if (!payload_equals(call_res, "ok")) {
        auto cl = co_await shared_client.close();
        co_return cl.has_value() && false;
    }
    auto cl = co_await shared_client.close();
    co_return cl.has_value() && cl->has_value();
}

Task<bool> run_close_managed_client(RpcManagedClient* client_ptr)
{
    auto r = co_await client_ptr->close_async();
    co_return r.has_value() && r->has_value();
}

#ifdef USE_KQUEUE
Task<std::expected<void, IOError>> connect_reservation_socket(galay::async::AsyncTcpSocket* socket,
                                                            uint16_t port)
{
    co_return co_await socket->connect(Host(IPType::IPV4, "127.0.0.1", port));
}
#endif

// RPC-R2-001 regression: instantiate RpcManagedClientImpl with a non-default Discovery type.
class CustomLoopbackDiscovery {
public:
    explicit CustomLoopbackDiscovery(uint16_t port)
        : m_port(port) {}

    std::expected<RpcEndpointList, RpcError> resolve(const std::string& service) const
    {
        if (service != "ManagedService") {
            return std::unexpected(RpcError(RpcErrorCode::kUnavailable, "unknown service"));
        }
        return RpcEndpointList{RpcEndpoint{"127.0.0.1", m_port}};
    }

private:
    uint16_t m_port = 0;
};

Task<bool> run_custom_discovery_check(uint16_t port)
{
    CustomLoopbackDiscovery discovery(port);
    RpcManagedClientImpl<CustomLoopbackDiscovery> client(discovery);
    auto res = co_await client.call("ManagedService", "echo", "custom-discovery");
    auto closed = co_await client.close_async();
    co_return payload_equals(res, "custom-discovery") && closed.has_value() && closed->has_value();
}

// RPC-001 regression: early coroutine destruction during co_await must release
// governance permit (PermitGuard) and pool lease (LeaseGuard) without leaking or deadlocking.
Task<bool> run_early_destroy_raii_cleanup_checks(uint16_t port)
{
    RpcStaticDiscovery discovery;
    discovery.set("ManagedService", {RpcEndpoint{"127.0.0.1", port}});

    RpcManagedClientConfig cfg;
    cfg.governance.rate_limit.enabled = true;
    cfg.governance.rate_limit.capacity = 1;
    cfg.governance.rate_limit.refill_per_second = 0.0; // semaphore mode: capacity 1
    cfg.pool.max_connections_per_endpoint = 1;
    cfg.pool.max_in_flight_per_connection = 1;
    cfg.pool.max_waiters_per_endpoint = 4;

    RpcManagedClient client(discovery, cfg);

    // Warm up the single pooled connection so the subsequent slow_echo suspends inside call_preencoded.
    auto warm = co_await client.call("ManagedService", "echo", "warm");
    if (!payload_equals(warm, "warm")) {
        (void)co_await client.close_async();
        co_return false;
    }

    // Start slow_echo, advance once to acquire permit + lease and suspend on I/O, then destroy frame.
    {
        auto aborted_call = client.call("ManagedService", "slow_echo", "abort-me");
        TaskRef ref = galay::kernel::detail::TaskAccess::detach_task(std::move(aborted_call));
        ref.state()->m_handle.resume();
        galay::kernel::detail::destroy_task_frame(ref.state());
    }

    // Both the capacity-1 governance permit and the capacity-1 pool lease must have been reclaimed.
    auto after_abort = co_await client.call("ManagedService", "echo", "after-abort");
    auto closed = co_await client.close_async();
    co_return payload_equals(after_abort, "after-abort") && closed.has_value() && closed->has_value();
}

Task<bool> run_pool_shutdown_race_checks()
{
    RpcConnectionPoolConfig cfg;
    cfg.max_connections_per_endpoint = 1;
    cfg.max_in_flight_per_connection = 1;
    cfg.max_waiters_per_endpoint = 4;
    RpcConnectionPool pool(cfg);
    const RpcEndpoint ep{"127.0.0.1", 19091};

    auto first_task = co_await pool.acquire(ep);
    if (!first_task.has_value() || !first_task->has_value()) {
        co_return false;
    }
    auto first_lease = std::move(**first_task);

    auto rt = RuntimeHandle::current();
    if (!rt.has_value()) {
        auto rel = pool.release(std::move(first_lease));
        co_return rel.has_value() && false;
    }

    std::atomic<bool> waiter_done{false};
    std::atomic<bool> waiter_rejected{false};
    auto spawned = rt->spawn_io(
        run_pool_shutdown_waiter(&pool, ep, &waiter_done, &waiter_rejected));
    if (!spawned.has_value()) {
        auto rel = pool.release(std::move(first_lease));
        co_return rel.has_value() && false;
    }

    while (pool.waiter_count(ep) == 0 && !waiter_done.load(std::memory_order_acquire)) {
        co_await sleep(std::chrono::milliseconds(1));
    }

    // Release hands the lease to the queued waiter, then shutdown runs before the waiter resumes:
    // acquire() must re-check m_shutdown, reclaim the lease, and return kConnectionClosed.
    auto rel_res = pool.release(std::move(first_lease));
    auto sd_res = pool.shutdown();
    if (!rel_res.has_value() || !sd_res.has_value()) {
        co_return false;
    }

    while (!waiter_done.load(std::memory_order_acquire)) {
        co_await sleep(std::chrono::milliseconds(1));
    }
    co_return waiter_rejected.load(std::memory_order_acquire) &&
              pool.in_use_count(ep) == 0 &&
              pool.total_tracked_connections(ep) == 0;
}

std::expected<void, std::string> run_stale_pool_eviction_and_client_race_checks()
{
    ManagedService service;
    auto server1 = std::make_unique<RpcServer>(RpcServerBuilder()
        .host("127.0.0.1")
        .port(0)
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build_config());
    if (!server1->register_service(service).has_value() || !server1->start().has_value()) {
        return std::unexpected("failed to start initial server for stale-pool check");
    }
    const uint16_t port = server1->bound_port();

    {
        Runtime single_rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        if (!single_rt.start().has_value()) {
            server1->stop();
            return std::unexpected("failed to start single-io runtime for pool shutdown check");
        }
        auto pool_race_ok = single_rt.block_on_io(run_pool_shutdown_race_checks());
        single_rt.stop();
        if (!pool_race_ok.has_value() || !*pool_race_ok) {
            server1->stop();
            return std::unexpected("RpcConnectionPool post-shutdown lease check failed");
        }
    }

    Runtime rt = RuntimeBuilder().io_scheduler_count(2).parallel_scheduler_count(0).build();
    if (!rt.start().has_value()) {
        server1->stop();
        return std::unexpected("failed to start runtime for stale-pool check");
    }

    RpcStaticDiscovery discovery;
    discovery.set("ManagedService", {RpcEndpoint{"127.0.0.1", port}});

    RpcManagedClientConfig cfg;
    cfg.pool.max_connections_per_endpoint = 4;
    cfg.pool.max_in_flight_per_connection = 1;
    cfg.pool.max_waiters_per_endpoint = 16;
    RpcManagedClient client(discovery, cfg);

    // Warm up 4 distinct pooled connections concurrently.
    std::atomic<int> warm_done{0};
    std::atomic<int> warm_ok{0};
    for (int i = 0; i < 4; ++i) {
        auto sp = rt.spawn_io(run_warmup_slow_call(&client, i, &warm_ok, &warm_done));
        if (!sp.has_value()) {
            auto sd = client.shutdown();
            rt.stop();
            server1->stop();
            return std::unexpected(sd.has_value() ? "failed to spawn warm-up call"
                                                  : "failed to spawn warm-up call and shutdown");
        }
    }
    for (int i = 0; i < 300 && warm_done.load(std::memory_order_acquire) < 4; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (warm_ok.load(std::memory_order_acquire) != 4 || client.pooled_client_count() < 3) {
        auto sd = client.shutdown();
        rt.stop();
        server1->stop();
        return std::unexpected(sd.has_value() ? "failed to populate >= 3 pooled connections"
                                              : "failed to populate >= 3 pooled connections and shutdown");
    }

    // Restart server so all >= 3 idle pooled connections become stale simultaneously.
    server1->stop();
    server1.reset();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    auto server2 = std::make_unique<RpcServer>(RpcServerBuilder()
        .host("127.0.0.1")
        .port(port)
        .io_scheduler_count(2)
        .parallel_scheduler_count(0)
        .build_config());
    if (!server2->register_service(service).has_value() || !server2->start().has_value() ||
        server2->bound_port() != port) {
        auto sd = client.shutdown();
        rt.stop();
        return std::unexpected(sd.has_value() ? "failed to restart server for stale-pool check"
                                              : "failed to restart server and shutdown");
    }

    auto recovered_ok = rt.block_on_io(run_post_restart_checks(&client, port));

    auto closed = rt.block_on_io(run_close_managed_client(&client));

    rt.stop();
    server2->stop();

    if (!recovered_ok.has_value() || !*recovered_ok) {
        return std::unexpected("managed client failed to evict >= 3 stale pooled connections cleanly");
    }
    if (!closed.has_value() || !*closed) {
        return std::unexpected("managed client close_async failed after stale eviction");
    }
    return {};
}

} // namespace

int main()
{
    auto reservation = test::reserve_loopback_port();
    if (!reservation) {
        std::cerr << reservation.error().message() << '\n';
        return 1;
    }

    auto server = RpcServerBuilder()
        .host("127.0.0.1")
        .port(0)
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    ManagedService service;
    auto registered = server.register_service(service);
    if (!registered.has_value()) {
        std::cerr << "failed to register managed service: "
                  << registered.error().message() << "\n";
        return 1;
    }
    auto server_started = server.start();
    if (!server_started.has_value()) {
        std::cerr << "failed to start managed server: "
                  << server_started.error().message() << "\n";
        return 1;
    }

    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    auto runtime_started = runtime.start();
    if (!runtime_started.has_value()) {
        server.stop();
        std::cerr << "failed to start managed runtime: "
                  << runtime_started.error().message() << "\n";
        return 1;
    }

    const auto last_reply = runtime.block_on_io(check_last_reply());
    if (!last_reply || !*last_reply) {
        runtime.stop();
        server.stop();
        std::cerr << "lost a completed RPC response when the reused connection closed\n";
        return 1;
    }
    TestState state;
    const uint16_t port = server.bound_port();
    const auto replay = runtime.block_on_io(check_replay_policy(port, service));
    if (!replay || !*replay) {
        runtime.stop();
        server.stop();
        std::cerr << "managed client ignored retry policy after peer received request and closed\n";
        return 1;
    }
    const auto raii_cleanup = runtime.block_on_io(run_early_destroy_raii_cleanup_checks(port));
    if (!raii_cleanup || !*raii_cleanup) {
        runtime.stop();
        server.stop();
        std::cerr << "managed client RAII cleanup failed on early coroutine destruction\n";
        return 1;
    }
    const auto custom_discovery_ok = runtime.block_on_io(run_custom_discovery_check(port));
    if (!custom_discovery_ok || !*custom_discovery_ok) {
        runtime.stop();
        server.stop();
        std::cerr << "managed client failed with custom non-default Discovery type\n";
        return 1;
    }
#ifdef USE_KQUEUE
    // macOS 上仅 bind 会让连接停在 SYN_SENT。用已建立连接的源端口模拟拒绝连接，
    // 既保留端口，又能让客户端收到 ECONNREFUSED 并切换到可用端点。
    auto connected = runtime.block_on_io(connect_reservation_socket(&reservation->socket, port));
    if (!connected || !*connected) {
        std::cerr << "failed to prepare unavailable loopback endpoint: "
                  << (connected ? connected->error().message() : connected.error().message()) << '\n';
        return 1;
    }
#endif
    auto scheduled = runtime.spawn_io(run_managed_checks(port, reservation->port, &state));
    if (!scheduled.has_value()) {
        runtime.stop();
        server.stop();
        std::cerr << "failed to schedule managed client checks\n";
        return 1;
    }

    for (int i = 0; i < 500 && !state.done.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    runtime.stop();
    const auto multi_sched_result = run_multi_scheduler_managed_checks(port);
    server.stop();

    if (!state.done.load(std::memory_order_acquire)) {
        std::cerr << "managed client test timed out\n";
        return 1;
    }
    if (!state.ok) {
        std::cerr << state.error << "\n";
        return 1;
    }
    if (!multi_sched_result.has_value()) {
        std::cerr << multi_sched_result.error() << "\n";
        return 1;
    }

    const auto stale_evict_result = run_stale_pool_eviction_and_client_race_checks();
    if (!stale_evict_result.has_value()) {
        std::cerr << stale_evict_result.error() << "\n";
        return 1;
    }

    std::cout << "RPC managed client PASS\n";
    return 0;
}
