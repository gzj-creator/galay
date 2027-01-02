#include <galay/cpp/galay-rpc/kernel/rpc_connection_pool.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <atomic>
#include <chrono>
#include <iostream>
#include <string>
#include <thread>

using namespace galay::kernel;
using namespace galay::rpc;

namespace {

struct TestState {
    std::atomic<bool> done{false};
    std::atomic<bool> waiter_done{false};
    bool ok = true;
    std::string error;
    uint64_t waiter_connection_id = 0;
};

void fail(TestState* state, std::string message)
{
    state->ok = false;
    state->error = std::move(message);
}

Task<void> run_pool_waiter(RpcConnectionPool* pool_ptr,
                           RpcEndpoint waiter_endpoint,
                           TestState* waiter_state)
{
    auto waited = co_await pool_ptr->acquire(waiter_endpoint);
    if (waited.has_value() && waited->has_value()) {
        waiter_state->waiter_connection_id = waited->value().id();
        auto release_result = pool_ptr->release(std::move(waited->value()));
        if (!release_result.has_value()) {
            fail(waiter_state, "waiter release failed");
        }
    } else {
        fail(waiter_state, "waiter acquire failed");
    }
    waiter_state->waiter_done.store(true, std::memory_order_release);
    co_return;
}

Task<void> run_pool_checks(TestState* state)
{
    RpcEndpoint endpoint{"127.0.0.1", 41000};

    RpcConnectionPoolConfig config;
    config.min_connections_per_endpoint = 1;
    config.max_connections_per_endpoint = 1;
    config.max_waiters_per_endpoint = 1;

    RpcConnectionPool pool(config);
    auto ensure_result = pool.ensure_endpoint(endpoint);
    if (!ensure_result.has_value()) {
        fail(state, "ensureEndpoint rejected a valid endpoint");
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    auto first = co_await pool.acquire(endpoint);
    if (!first.has_value() || !first->has_value()) {
        fail(state, "first acquire failed");
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    RpcPooledConnection first_connection = std::move(first->value());
    const uint64_t first_id = first_connection.id();
    if (pool.available_count(endpoint) != 0 || pool.in_use_count(endpoint) != 1) {
        fail(state, "pool did not track checked-out connection");
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    auto runtime = RuntimeHandle::current();
    if (!runtime.has_value()) {
        fail(state, "runtime handle unavailable");
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    auto waiter_task = runtime->spawn_io(run_pool_waiter(&pool, endpoint, state));
    if (!waiter_task.has_value()) {
        fail(state, "failed to schedule pool waiter");
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    while (pool.waiter_count(endpoint) == 0) {
        co_await sleep(std::chrono::milliseconds(1));
    }

    auto pressure = co_await pool.acquire(endpoint);
    if (!pressure.has_value() || pressure->has_value() ||
        pressure->error().code() != RpcErrorCode::kResourceExhausted) {
        fail(state, "pool pressure did not return RESOURCE_EXHAUSTED");
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    auto release_result = pool.release(std::move(first_connection));
    if (!release_result.has_value()) {
        fail(state, "release failed");
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    while (!state->waiter_done.load(std::memory_order_acquire)) {
        co_await sleep(std::chrono::milliseconds(1));
    }
    if (!state->ok || state->waiter_connection_id != first_id) {
        fail(state, "waiter did not receive the released connection");
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    auto replacement = co_await pool.acquire(endpoint);
    if (!replacement.has_value() || !replacement->has_value()) {
        fail(state, "replacement acquire failed");
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    RpcPooledConnection replacement_connection = std::move(replacement->value());
    replacement_connection.mark_broken();
    auto broken_release = pool.release(std::move(replacement_connection));
    if (!broken_release.has_value()) {
        fail(state, "broken release failed");
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    auto after_broken = co_await pool.acquire(endpoint);
    if (!after_broken.has_value() || !after_broken->has_value()) {
        fail(state, "replacement acquire failed after broken release");
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    RpcPooledConnection after_broken_connection = std::move(after_broken->value());
    if (after_broken_connection.id() == first_id) {
        fail(state, "broken connection was reused instead of replaced");
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    auto blocked = pool.acquire(endpoint);
    auto shutdown_result = pool.shutdown();
    if (!shutdown_result.has_value()) {
        fail(state, "shutdown failed");
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    auto blocked_result = co_await blocked;
    if (!blocked_result.has_value() || blocked_result->has_value() ||
        blocked_result->error().code() != RpcErrorCode::kConnectionClosed) {
        fail(state, "shutdown did not wake waiter with CONNECTION_CLOSED");
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    if (pool.total_tracked_connections(endpoint) != 0) {
        fail(state, "shutdown did not clear tracked connections");
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    // RPC-R2-004 regression: WaiterCancelGuard / cancel_abandoned_waiter for both
    // unclaimed queued waiter cancellation and claimed-but-unconsumed waiter abandonment.
    {
        RpcEndpoint cancel_ep{"127.0.0.1", 41001};
        RpcConnectionPoolConfig cancel_cfg;
        cancel_cfg.min_connections_per_endpoint = 1;
        cancel_cfg.max_connections_per_endpoint = 1;
        cancel_cfg.max_in_flight_per_connection = 1;
        cancel_cfg.max_waiters_per_endpoint = 4;
        RpcConnectionPool cancel_pool(cancel_cfg);

        auto base_acq = co_await cancel_pool.acquire(cancel_ep);
        if (!base_acq.has_value() || !base_acq->has_value()) {
            fail(state, "cancel_abandoned_waiter test base acquire failed");
            state->done.store(true, std::memory_order_release);
            co_return;
        }
        RpcPooledConnection base_lease = std::move(base_acq->value());
        const uint64_t base_id = base_lease.id();

        // Case A: cancel an unclaimed queued waiter via early coroutine destruction.
        {
            auto unclaimed = cancel_pool.acquire(cancel_ep);
            TaskRef ref = galay::kernel::detail::TaskAccess::detach_task(std::move(unclaimed));
            ref.state()->m_handle.resume();
            if (cancel_pool.waiter_count(cancel_ep) != 1) {
                galay::kernel::detail::destroy_task_frame(ref.state());
                (void)cancel_pool.release(std::move(base_lease));
                fail(state, "unclaimed waiter did not enqueue");
                state->done.store(true, std::memory_order_release);
                co_return;
            }
            galay::kernel::detail::destroy_task_frame(ref.state());
        }
        if (cancel_pool.waiter_count(cancel_ep) != 0 ||
            cancel_pool.in_use_count(cancel_ep) != 1 ||
            cancel_pool.available_count(cancel_ep) != 0) {
            (void)cancel_pool.release(std::move(base_lease));
            fail(state, "unclaimed waiter cancellation left inconsistent pool counters");
            state->done.store(true, std::memory_order_release);
            co_return;
        }

        // Case B: abandon a claimed-but-unconsumed waiter while a second waiter is queued.
        TestState rebound_state;
        {
            auto abandoned = cancel_pool.acquire(cancel_ep);
            TaskRef abandoned_ref =
                galay::kernel::detail::TaskAccess::detach_task(std::move(abandoned));
            abandoned_ref.state()->m_handle.resume();
            if (cancel_pool.waiter_count(cancel_ep) != 1) {
                galay::kernel::detail::destroy_task_frame(abandoned_ref.state());
                (void)cancel_pool.release(std::move(base_lease));
                fail(state, "first waiter did not enqueue for abandonment test");
                state->done.store(true, std::memory_order_release);
                co_return;
            }

            auto second_waiter = runtime->spawn_io(
                run_pool_waiter(&cancel_pool, cancel_ep, &rebound_state));
            if (!second_waiter.has_value()) {
                galay::kernel::detail::destroy_task_frame(abandoned_ref.state());
                (void)cancel_pool.release(std::move(base_lease));
                fail(state, "failed to spawn second waiter for abandonment test");
                state->done.store(true, std::memory_order_release);
                co_return;
            }
            while (cancel_pool.waiter_count(cancel_ep) < 2) {
                co_await sleep(std::chrono::milliseconds(1));
            }

            // Releases base_lease to waiter #1 (claimed=true, consumed=false).
            auto rel = cancel_pool.release(std::move(base_lease));
            if (!rel.has_value()) {
                galay::kernel::detail::destroy_task_frame(abandoned_ref.state());
                fail(state, "release failed during abandonment test");
                state->done.store(true, std::memory_order_release);
                co_return;
            }

            // Destroy waiter #1 before it consumes its delivered lease; must reclaim and wake waiter #2.
            galay::kernel::detail::destroy_task_frame(abandoned_ref.state());
        }

        while (!rebound_state.waiter_done.load(std::memory_order_acquire)) {
            co_await sleep(std::chrono::milliseconds(1));
        }
        if (!rebound_state.ok || rebound_state.waiter_connection_id != base_id) {
            fail(state, "abandoned lease was not reclaimed and rebound to second waiter");
            state->done.store(true, std::memory_order_release);
            co_return;
        }
        if (cancel_pool.in_use_count(cancel_ep) != 0 ||
            cancel_pool.available_count(cancel_ep) != 1 ||
            cancel_pool.waiter_count(cancel_ep) != 0) {
            fail(state, "pool atomics inconsistent after abandoned waiter rebind");
            state->done.store(true, std::memory_order_release);
            co_return;
        }
        auto cancel_sd = cancel_pool.shutdown();
        if (!cancel_sd.has_value() || cancel_pool.total_tracked_connections(cancel_ep) != 0) {
            fail(state, "cancel_pool shutdown failed");
            state->done.store(true, std::memory_order_release);
            co_return;
        }
    }

    state->done.store(true, std::memory_order_release);
    co_return;
}

} // namespace

int main()
{
    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    runtime.start();

    TestState state;
    auto scheduled = runtime.spawn_io(run_pool_checks(&state));
    if (!scheduled.has_value()) {
        runtime.stop();
        std::cerr << "failed to schedule pool checks\n";
        return 1;
    }

    for (int i = 0; i < 300 && !state.done.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    runtime.stop();

    if (!state.done.load(std::memory_order_acquire)) {
        std::cerr << "connection pool test timed out\n";
        return 1;
    }
    if (!state.ok) {
        std::cerr << state.error << "\n";
        return 1;
    }

    std::cout << "RPC connection pool PASS\n";
    return 0;
}
