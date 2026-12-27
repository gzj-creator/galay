#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <type_traits>

#define private public
#include <galay/cpp/galay-redis/async/conn_pool.h>
#undef private

#include <galay/cpp/galay-kernel/async/async_waiter.h>
#include <galay/cpp/galay-kernel/core/runtime.h>

using namespace galay::kernel;
using namespace galay::redis;
using namespace std::chrono_literals;

namespace {

static_assert(!std::is_pointer_v<decltype(std::declval<PoolAcquireAwaitable>().m_pool)>);
static_assert(!std::is_pointer_v<decltype(std::declval<ScopedConnection>().m_pool)>);

constexpr int kSchedulerCount = 4;
constexpr int kWorkerCount = 16;
constexpr int kIterationsPerWorker = 250;
constexpr size_t kSeedConnections = 32;

template <typename T>
void add_counter(std::atomic<T>& counter, T delta = T{1}) noexcept
requires std::is_integral_v<T>
{
    const T previous = counter.fetch_add(delta, std::memory_order_acq_rel);
    if (previous > std::numeric_limits<T>::max() - delta) {
        counter.store(std::numeric_limits<T>::max(), std::memory_order_release);
    }
}

struct SharedState {
    std::atomic<int> acquire_failures{0};
    std::atomic<int> invalid_connections{0};
    std::atomic<int> completed_ops{0};
    std::atomic<int> notify_failures{0};
};

Task<void> pool_worker(RedisConnectionPool* pool,
                      SharedState* state,
                      std::shared_ptr<std::atomic<int>> remaining,
                      std::shared_ptr<AsyncWaiter<void>> done_waiter)
{
    int local_acquire_failures = 0;
    int local_invalid_connections = 0;
    int local_completed_ops = 0;

    for (int i = 0; i < kIterationsPerWorker; ++i) {
        auto result = co_await pool->acquire().timeout(1s);
        if (!result) {
            ++local_acquire_failures;
            continue;
        }

        auto conn = result.value();
        if (!conn || conn->is_closed() || !conn->is_healthy()) {
            ++local_invalid_connections;
        } else {
            ++local_completed_ops;
        }
        pool->release(conn);
    }

    add_counter(state->acquire_failures, local_acquire_failures);
    add_counter(state->invalid_connections, local_invalid_connections);
    add_counter(state->completed_ops, local_completed_ops);

    const int previous = remaining->fetch_sub(1, std::memory_order_acq_rel);
    if (previous == 1) {
        const bool notified = done_waiter->notify();
        if (!notified) {
            add_counter(state->notify_failures);
        }
    }
    co_return;
}

Task<void> run_pool_threaded_state(IOScheduler** schedulers, std::promise<int>* exit_code)
{
    ConnectionPoolConfig config = ConnectionPoolConfig::create("127.0.0.1", 6379, 0, kSeedConnections);
    config.initial_connections = 0;
    config.enable_health_check = false;

    auto temporary = std::make_unique<RedisConnectionPool>(schedulers[0], config);
    if (!(co_await temporary->initialize())) {
        exit_code->set_value(1);
        co_return;
    }
    auto delayed = temporary->acquire();
    temporary.reset();
    if (co_await std::move(delayed)) {
        std::cerr << "acquire succeeded after pool destruction\n";
        exit_code->set_value(1);
        co_return;
    }

    RedisConnectionPool pool(schedulers[0], config);
    auto init = co_await pool.initialize().timeout(1s);
    if (!init) {
        std::cerr << "pool init failed: " << init.error().message() << "\n";
        exit_code->set_value(1);
        co_return;
    }

    for (size_t i = 0; i < kSeedConnections; ++i) {
        auto conn = pool.m_state->create_connection_slot();
        if (!conn) {
            std::cerr << "failed to create seeded pool connection\n";
            exit_code->set_value(1);
            co_return;
        }
        conn->set_healthy(true);
        const bool returned = pool.m_state->return_to_available(conn);
        if (!returned) {
            std::cerr << "failed to seed pool idle queue\n";
            exit_code->set_value(1);
            co_return;
        }
    }

    SharedState state;
    auto remaining = std::make_shared<std::atomic<int>>(kWorkerCount);
    auto done_waiter = std::make_shared<AsyncWaiter<void>>();

    for (int worker = 0; worker < kWorkerCount; ++worker) {
        auto* scheduler = schedulers[worker % kSchedulerCount];
        if (scheduler == nullptr) {
            std::cerr << "missing scheduler for worker\n";
            exit_code->set_value(1);
            co_return;
        }
        const bool scheduled = schedule_task(
            scheduler,
            pool_worker(&pool, &state, remaining, done_waiter));
        if (!scheduled) {
            std::cerr << "failed to schedule pool worker\n";
            exit_code->set_value(1);
            co_return;
        }
    }

    auto done = co_await done_waiter->wait().timeout(10s);
    if (!done) {
        std::cerr << "workers timed out: " << done.error().message() << "\n";
        exit_code->set_value(1);
        co_return;
    }

    const auto stats = pool.get_stats();
    const int expected_ops = kWorkerCount * kIterationsPerWorker;
    const int failures = state.acquire_failures.load(std::memory_order_acquire);
    const int invalid = state.invalid_connections.load(std::memory_order_acquire);
    const int completed = state.completed_ops.load(std::memory_order_acquire);
    const int notify_failures = state.notify_failures.load(std::memory_order_acquire);

    pool.shutdown();

    if (failures != 0 || invalid != 0 || notify_failures != 0 || completed != expected_ops) {
        std::cerr << "pool threaded state mismatch: completed=" << completed
                  << " expected=" << expected_ops
                  << " acquire_failures=" << failures
                  << " invalid=" << invalid
                  << " notify_failures=" << notify_failures << "\n";
        exit_code->set_value(1);
        co_return;
    }
    if (stats.active_connections != 0 ||
        stats.waiting_requests != 0 ||
        stats.total_acquired != static_cast<uint64_t>(expected_ops) ||
        stats.total_released != static_cast<uint64_t>(expected_ops)) {
        std::cerr << "pool stats mismatch after threaded acquire/release: active="
                  << stats.active_connections
                  << " waiting=" << stats.waiting_requests
                  << " acquired=" << stats.total_acquired
                  << " released=" << stats.total_released << "\n";
        exit_code->set_value(1);
        co_return;
    }

    // R1-48: Off-owner shutdown() while leases remain checked out across owner & foreign schedulers
    {
        ConnectionPoolConfig active_cfg = ConnectionPoolConfig::create("127.0.0.1", 6379, 0, 4);
        active_cfg.initial_connections = 0;
        active_cfg.enable_health_check = false;
        RedisConnectionPool active_pool(schedulers[0], active_cfg);
        if (!(co_await active_pool.initialize())) {
            std::cerr << "R1-48 active_pool initialize failed\n";
            exit_code->set_value(1);
            co_return;
        }
        // Seed 4 healthy connections: 2 in owner LIFO (via acquire+release on schedulers[0]) and 2 in shared shards
        std::vector<std::shared_ptr<PooledConnection>> seeded;
        for (int i = 0; i < 4; ++i) {
            auto c = active_pool.m_state->create_connection_slot();
            if (!c) {
                exit_code->set_value(1);
                co_return;
            }
            c->set_healthy(true);
            seeded.push_back(std::move(c));
        }
        active_pool.m_state->push_owner_lifo(std::move(seeded[0]));
        active_pool.m_state->push_owner_lifo(std::move(seeded[1]));
        if (!active_pool.m_state->return_to_available(std::move(seeded[2])) ||
            !active_pool.m_state->return_to_available(std::move(seeded[3]))) {
            exit_code->set_value(1);
            co_return;
        }

        // Acquire 1 on owner scheduler (schedulers[0])
        auto owner_lease_res = co_await active_pool.acquire().timeout(1s);
        if (!owner_lease_res) {
            std::cerr << "R1-48 owner acquire failed\n";
            exit_code->set_value(1);
            co_return;
        }
        auto owner_lease = std::move(*owner_lease_res);

        // Acquire 1 on foreign scheduler (schedulers[1]), then call shutdown() from schedulers[1] while both leases remain checked out!
        std::shared_ptr<PooledConnection> foreign_lease;
        auto shutdown_waiter = std::make_shared<AsyncWaiter<bool>>();
        const bool foreign_scheduled = schedule_task(
            schedulers[1],
            [](RedisConnectionPool* p,
               std::shared_ptr<PooledConnection>* out_lease,
               std::shared_ptr<AsyncWaiter<bool>> waiter) -> Task<void> {
                auto acq = co_await p->acquire().timeout(1s);
                if (!acq) {
                    (void)waiter->notify(false);
                    co_return;
                }
                *out_lease = std::move(*acq);
                p->shutdown();
                (void)waiter->notify(true);
            }(&active_pool, &foreign_lease, shutdown_waiter));
        if (!foreign_scheduled) {
            exit_code->set_value(1);
            co_return;
        }
        auto shutdown_res = co_await shutdown_waiter->wait().timeout(2s);
        if (!shutdown_res || !*shutdown_res) {
            std::cerr << "R1-48 foreign acquire + shutdown failed\n";
            exit_code->set_value(1);
            co_return;
        }

        // Yield once on owner scheduler so shutdown_owner_lifo_on_owner_task drains owner LIFO on-owner
        auto yield_waiter = std::make_shared<AsyncWaiter<void>>();
        (void)schedule_task(schedulers[0], [](std::shared_ptr<AsyncWaiter<void>> w) -> Task<void> {
            (void)w->notify();
            co_return;
        }(yield_waiter));
        (void)co_await yield_waiter->wait().timeout(1s);

        const auto during_shutdown = active_pool.get_stats();
        if (during_shutdown.available_connections != 0 ||
            during_shutdown.active_connections != 2 ||
            during_shutdown.total_connections != 2) {
            std::cerr << "R1-48 stats during active-lease shutdown mismatch: total="
                      << during_shutdown.total_connections
                      << " avail=" << during_shutdown.available_connections
                      << " active=" << during_shutdown.active_connections << "\n";
            exit_code->set_value(1);
            co_return;
        }

        // Release owner lease on owner scheduler, and foreign lease on schedulers[2]
        active_pool.release(std::move(owner_lease));
        auto release_waiter = std::make_shared<AsyncWaiter<void>>();
        (void)schedule_task(
            schedulers[2],
            [](RedisConnectionPool* p,
               std::shared_ptr<PooledConnection> lease,
               std::shared_ptr<AsyncWaiter<void>> waiter) -> Task<void> {
                p->release(std::move(lease));
                (void)waiter->notify();
                co_return;
            }(&active_pool, std::move(foreign_lease), release_waiter));
        (void)co_await release_waiter->wait().timeout(2s);

        const auto after_release = active_pool.get_stats();
        if (after_release.total_connections != 0 ||
            after_release.available_connections != 0 ||
            after_release.active_connections != 0 ||
            after_release.total_destroyed != 4 ||
            active_pool.m_state->m_owner_active_delta.load(std::memory_order_relaxed) +
                active_pool.m_state->m_shared_active_delta.load(std::memory_order_acquire) != 0) {
            std::cerr << "R1-48 stats after active-lease release mismatch: total="
                      << after_release.total_connections
                      << " avail=" << after_release.available_connections
                      << " active=" << after_release.active_connections
                      << " destroyed=" << after_release.total_destroyed << "\n";
            exit_code->set_value(1);
            co_return;
        }
    }

    std::cout << "T28-RedisPoolThreadedState PASS ops=" << expected_ops << "\n";
    exit_code->set_value(0);
    co_return;
}

} // namespace

int main()
{
    Runtime runtime = RuntimeBuilder()
        .io_scheduler_count(kSchedulerCount)
        .parallel_scheduler_count(0)
        .build();
    auto started = runtime.start();
    if (!started) {
        std::cerr << "runtime start failed: " << started.error().message() << "\n";
        return 1;
    }

    IOScheduler* schedulers[kSchedulerCount] = {};
    for (int i = 0; i < kSchedulerCount; ++i) {
        schedulers[i] = runtime.get_next_io_scheduler();
        if (schedulers[i] == nullptr) {
            runtime.stop();
            std::cerr << "failed to get IO scheduler\n";
            return 1;
        }
    }

    std::promise<int> exit_code_promise;
    auto exit_code_future = exit_code_promise.get_future();
    const bool scheduled = schedule_task(
        schedulers[0],
        run_pool_threaded_state(schedulers, &exit_code_promise));
    if (!scheduled) {
        runtime.stop();
        std::cerr << "failed to schedule threaded state test\n";
        return 1;
    }

    if (exit_code_future.wait_for(15s) != std::future_status::ready) {
        runtime.stop();
        std::cerr << "threaded state test timed out\n";
        return 1;
    }

    const int exit_code = exit_code_future.get();
    runtime.stop();
    return exit_code;
}
