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

Task<void> acquire_and_shutdown_on_foreign_task(
    RedisConnectionPool* pool,
    std::shared_ptr<PooledConnection>* out_lease,
    std::shared_ptr<AsyncWaiter<bool>> waiter)
{
    auto acq = co_await pool->acquire().timeout(1s);
    if (!acq) {
        (void)waiter->notify(false);
        co_return;
    }
    *out_lease = std::move(*acq);
    pool->shutdown();
    (void)waiter->notify(true);
    co_return;
}

Task<void> notify_yield_task(std::shared_ptr<AsyncWaiter<void>> waiter)
{
    (void)waiter->notify();
    co_return;
}

Task<void> release_on_foreign_task(
    RedisConnectionPool* pool,
    std::shared_ptr<PooledConnection> lease,
    std::shared_ptr<AsyncWaiter<void>> waiter)
{
    pool->release(std::move(lease));
    (void)waiter->notify();
    co_return;
}

Task<void> foreign_acquire_expect_no_invalid_task(
    RedisConnectionPool* pool,
    std::shared_ptr<AsyncWaiter<bool>> waiter)
{
    auto acq = co_await pool->acquire().timeout(1s);
    if (acq.has_value()) {
        pool->release(std::move(*acq));
        (void)waiter->notify(false);
        co_return;
    }
    (void)waiter->notify(true);
    co_return;
}

Task<void> owner_wait_inspect_task(
    RedisConnectionPool* pool,
    PoolAcquireAwaitable** out_awaitable,
    std::shared_ptr<AsyncWaiter<bool>> done)
{
    auto acq = pool->acquire().timeout(500ms);
    *out_awaitable = &acq;
    auto res = co_await acq;
    *out_awaitable = nullptr;
    if (!res.has_value()) {
        (void)done->notify(false);
        co_return;
    }
    pool->release(std::move(*res));
    (void)done->notify(true);
    co_return;
}

Task<void> owner_wait_timeout_race_task(
    RedisConnectionPool* pool,
    std::shared_ptr<std::atomic<int>> resume_count,
    std::shared_ptr<AsyncWaiter<bool>> done)
{
    auto res = co_await pool->acquire().timeout(1ms);
    resume_count->fetch_add(1, std::memory_order_acq_rel);
    if (res.has_value()) {
        pool->release(std::move(*res));
        (void)done->notify(true);
        co_return;
    }
    const auto err_type = res.error().type();
    (void)done->notify(err_type == RedisErrorType::kTimeout ||
                       err_type == RedisErrorType::kConnectionClosed ||
                       err_type == RedisErrorType::kInternal);
    co_return;
}

Task<void> shutdown_on_foreign_task(
    RedisConnectionPool* pool,
    std::shared_ptr<AsyncWaiter<void>> waiter)
{
    pool->shutdown();
    (void)waiter->notify();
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
            acquire_and_shutdown_on_foreign_task(&active_pool, &foreign_lease, shutdown_waiter));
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

        // Wait briefly on owner scheduler so shutdown_owner_lifo_on_owner_task drains owner LIFO on-owner
        for (int spin = 0; spin < 50 && active_pool.get_stats().available_connections != 0; ++spin) {
            AsyncWaiter<void> pause_waiter;
            (void)co_await pause_waiter.wait().timeout(5ms);
        }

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
            release_on_foreign_task(&active_pool, std::move(foreign_lease), release_waiter));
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

    // REDIS-R1-01 & REDIS-R1-09: invalid-config and shut-down pool must not spin or create slots
    {
        ConnectionPoolConfig invalid_cfg = ConnectionPoolConfig::create("127.0.0.1", 6379, 4, 2);
        invalid_cfg.initial_connections = 2;
        invalid_cfg.enable_health_check = true;
        RedisConnectionPool invalid_pool(schedulers[0], invalid_cfg);
        invalid_pool.warmup();
        invalid_pool.trigger_health_check();
        const size_t invalid_expanded = invalid_pool.expand_pool(4);
        const auto invalid_stats = invalid_pool.get_stats();
        if (invalid_expanded != 0 ||
            invalid_stats.total_connections != 0 ||
            invalid_stats.total_created != 0) {
            std::cerr << "invalid-config RedisConnectionPool created slots unexpectedly\n";
            exit_code->set_value(1);
            co_return;
        }

        ConnectionPoolConfig shut_cfg = ConnectionPoolConfig::create("127.0.0.1", 6379, 2, 4);
        shut_cfg.initial_connections = 2;
        shut_cfg.enable_health_check = true;
        RedisConnectionPool shut_pool(schedulers[0], shut_cfg);
        shut_pool.shutdown();
        shut_pool.warmup();
        shut_pool.trigger_health_check();
        const size_t shut_expanded = shut_pool.expand_pool(4);
        const auto shut_stats = shut_pool.get_stats();
        if (shut_expanded != 0 ||
            shut_stats.total_connections != 0 ||
            shut_stats.total_created != 0) {
            std::cerr << "shut-down RedisConnectionPool created slots unexpectedly\n";
            exit_code->set_value(1);
            co_return;
        }

#ifdef GALAY_SSL_FEATURE_ENABLED
        RedissConnectionPoolConfig invalid_tls_cfg =
            RedissConnectionPoolConfig::create("127.0.0.1", 6380, 4, 2);
        invalid_tls_cfg.initial_connections = 2;
        invalid_tls_cfg.enable_health_check = true;
        invalid_tls_cfg.tls_config.verify_peer = false;
        RedissConnectionPool invalid_tls_pool(schedulers[0], invalid_tls_cfg);
        invalid_tls_pool.warmup();
        invalid_tls_pool.trigger_health_check();
        const size_t invalid_tls_expanded = invalid_tls_pool.expand_pool(4);
        const auto invalid_tls_stats = invalid_tls_pool.get_stats();
        if (invalid_tls_expanded != 0 ||
            invalid_tls_stats.total_connections != 0 ||
            invalid_tls_stats.total_created != 0) {
            std::cerr << "invalid-config RedissConnectionPool created slots unexpectedly\n";
            exit_code->set_value(1);
            co_return;
        }

        RedissConnectionPoolConfig shut_tls_cfg =
            RedissConnectionPoolConfig::create("127.0.0.1", 6380, 2, 4);
        shut_tls_cfg.initial_connections = 2;
        shut_tls_cfg.enable_health_check = true;
        shut_tls_cfg.tls_config.verify_peer = false;
        RedissConnectionPool shut_tls_pool(schedulers[0], shut_tls_cfg);
        shut_tls_pool.shutdown();
        shut_tls_pool.warmup();
        shut_tls_pool.trigger_health_check();
        const size_t shut_tls_expanded = shut_tls_pool.expand_pool(4);
        const auto shut_tls_stats = shut_tls_pool.get_stats();
        if (shut_tls_expanded != 0 ||
            shut_tls_stats.total_connections != 0 ||
            shut_tls_stats.total_created != 0) {
            std::cerr << "shut-down RedissConnectionPool created slots unexpectedly\n";
            exit_code->set_value(1);
            co_return;
        }
#endif
    }

    // REDIS-R3-04: flush_owner_lifo_on_owner must destroy invalid/closed/unhealthy connections
    // instead of handing them to waiters or requeuing them into shared shards.
    {
        // Case A: direct flush without waiters must destroy invalid connections and not requeue them
        ConnectionPoolConfig lifo_cfg = ConnectionPoolConfig::create("127.0.0.1", 1, 0, 2);
        lifo_cfg.initial_connections = 0;
        lifo_cfg.enable_health_check = false;
        RedisConnectionPool lifo_pool(schedulers[0], lifo_cfg);
        if (!(co_await lifo_pool.initialize())) {
            std::cerr << "REDIS-R3-04 lifo_pool initialize failed\n";
            exit_code->set_value(1);
            co_return;
        }

        auto c_closed = lifo_pool.m_state->create_connection_slot();
        auto c_unhealthy = lifo_pool.m_state->create_connection_slot();
        if (!c_closed || !c_unhealthy) {
            std::cerr << "REDIS-R3-04 failed to create test connection slots\n";
            exit_code->set_value(1);
            co_return;
        }
        c_closed->set_healthy(true);
        c_closed->get()->set_closed(true);
        c_unhealthy->set_healthy(false);

        lifo_pool.m_state->push_owner_lifo(std::move(c_closed));
        lifo_pool.m_state->push_owner_lifo(std::move(c_unhealthy));

        lifo_pool.m_state->enable_multi_scheduler_mode();
        lifo_pool.m_state->schedule_owner_lifo_flush();

        for (int spin = 0; spin < 50 && lifo_pool.get_stats().total_connections != 0; ++spin) {
            AsyncWaiter<void> pause_waiter;
            (void)co_await pause_waiter.wait().timeout(5ms);
        }

        const auto after_flush = lifo_pool.get_stats();
        if (after_flush.total_connections != 0 ||
            after_flush.available_connections != 0 ||
            after_flush.total_destroyed != 2) {
            std::cerr << "REDIS-R3-04 Case A failed: total=" << after_flush.total_connections
                      << " avail=" << after_flush.available_connections
                      << " destroyed=" << after_flush.total_destroyed << "\n";
            exit_code->set_value(1);
            co_return;
        }
        lifo_pool.shutdown();

        // Case B: foreign-scheduler waiter triggers flush_owner_lifo_on_owner; invalid LIFO connections
        // must be destroyed (freeing capacity for refill) and never delivered to the waiter.
        RedisConnectionPool waiter_pool(schedulers[0], lifo_cfg);
        if (!(co_await waiter_pool.initialize())) {
            std::cerr << "REDIS-R3-04 waiter_pool initialize failed\n";
            exit_code->set_value(1);
            co_return;
        }

        auto w_closed = waiter_pool.m_state->create_connection_slot();
        auto w_unhealthy = waiter_pool.m_state->create_connection_slot();
        if (!w_closed || !w_unhealthy) {
            std::cerr << "REDIS-R3-04 Case B failed to create slots\n";
            exit_code->set_value(1);
            co_return;
        }
        w_closed->set_healthy(true);
        w_closed->get()->set_closed(true);
        w_unhealthy->set_healthy(false);

        waiter_pool.m_state->push_owner_lifo(std::move(w_closed));
        waiter_pool.m_state->push_owner_lifo(std::move(w_unhealthy));

        auto foreign_waiter = std::make_shared<AsyncWaiter<bool>>();
        if (!schedule_task(schedulers[1],
                           foreign_acquire_expect_no_invalid_task(&waiter_pool, foreign_waiter))) {
            std::cerr << "REDIS-R3-04 Case B failed to schedule foreign acquire\n";
            exit_code->set_value(1);
            co_return;
        }

        auto foreign_res = co_await foreign_waiter->wait().timeout(2s);
        if (!foreign_res || !*foreign_res) {
            std::cerr << "REDIS-R3-04 Case B failed: foreign waiter received invalid LIFO connection\n";
            exit_code->set_value(1);
            co_return;
        }

        auto yield_waiter2 = std::make_shared<AsyncWaiter<void>>();
        (void)schedule_task(schedulers[0], notify_yield_task(yield_waiter2));
        (void)co_await yield_waiter2->wait().timeout(1s);

        const auto after_waiter = waiter_pool.get_stats();
        if (after_waiter.available_connections != 0 ||
            after_waiter.total_destroyed < 2) {
            std::cerr << "REDIS-R3-04 Case B stats mismatch: avail=" << after_waiter.available_connections
                      << " destroyed=" << after_waiter.total_destroyed << "\n";
            exit_code->set_value(1);
            co_return;
        }
        waiter_pool.shutdown();
    }

    // REDIS-R4-01: State::Waiting on owner IOScheduler must use PoolWaitTimeoutTimer
    // (m_wait_fallback_timer != nullptr, m_using_config_inline_timer == false) and race
    // cleanly against cross-scheduler release() and shutdown().
    {
        ConnectionPoolConfig r4_cfg = ConnectionPoolConfig::create("127.0.0.1", 6379, 0, 1);
        r4_cfg.initial_connections = 0;
        r4_cfg.enable_health_check = false;

        // Part A: deterministic same-scheduler inspection of armed timer fields while suspended in State::Waiting
        {
            RedisConnectionPool inspect_pool(schedulers[0], r4_cfg);
            if (!(co_await inspect_pool.initialize())) {
                std::cerr << "REDIS-R4-01 inspect_pool initialize failed\n";
                exit_code->set_value(1);
                co_return;
            }
            auto slot = inspect_pool.m_state->create_connection_slot();
            if (!slot) {
                std::cerr << "REDIS-R4-01 failed to create slot\n";
                exit_code->set_value(1);
                co_return;
            }
            slot->set_healthy(true);
            if (!inspect_pool.m_state->return_to_available(std::move(slot))) {
                std::cerr << "REDIS-R4-01 failed to seed slot\n";
                exit_code->set_value(1);
                co_return;
            }
            auto held = co_await inspect_pool.acquire().timeout(1s);
            if (!held) {
                std::cerr << "REDIS-R4-01 failed to acquire held lease\n";
                exit_code->set_value(1);
                co_return;
            }

            PoolAcquireAwaitable* active_acq = nullptr;
            auto inspect_done = std::make_shared<AsyncWaiter<bool>>();
            if (!schedule_task(schedulers[0],
                               owner_wait_inspect_task(&inspect_pool, &active_acq, inspect_done))) {
                std::cerr << "REDIS-R4-01 failed to schedule owner_wait_inspect_task\n";
                exit_code->set_value(1);
                co_return;
            }

            auto yield_w = std::make_shared<AsyncWaiter<void>>();
            for (int spin = 0; spin < 50 && (active_acq == nullptr || active_acq->m_wait_fallback_timer == nullptr); ++spin) {
                AsyncWaiter<void> pause_waiter;
                (void)co_await pause_waiter.wait().timeout(5ms);
            }

            if (active_acq == nullptr ||
                active_acq->m_wait_fallback_timer == nullptr ||
                active_acq->m_using_config_inline_timer) {
                std::cerr << "REDIS-R4-01 owner IOScheduler State::Waiting must arm m_wait_fallback_timer, not InlineIoTimeoutTimer\n";
                inspect_pool.release(std::move(*held));
                inspect_pool.shutdown();
                exit_code->set_value(1);
                co_return;
            }

            inspect_pool.release(std::move(*held));
            auto inspect_res = co_await inspect_done->wait().timeout(2s);
            if (!inspect_res || !*inspect_res) {
                std::cerr << "REDIS-R4-01 owner_wait_inspect_task did not complete cleanly\n";
                inspect_pool.shutdown();
                exit_code->set_value(1);
                co_return;
            }
            inspect_pool.shutdown();
        }

        // Part B: repeated race between owner-scheduler acquire().timeout(1ms) and foreign release()/shutdown()
        for (int iter = 0; iter < 30; ++iter) {
            RedisConnectionPool race_pool(schedulers[0], r4_cfg);
            if (!(co_await race_pool.initialize())) {
                std::cerr << "REDIS-R4-01 race_pool initialize failed\n";
                exit_code->set_value(1);
                co_return;
            }
            auto slot = race_pool.m_state->create_connection_slot();
            if (!slot) {
                std::cerr << "REDIS-R4-01 race_pool create_connection_slot failed\n";
                exit_code->set_value(1);
                co_return;
            }
            slot->set_healthy(true);
            if (!race_pool.m_state->return_to_available(std::move(slot))) {
                std::cerr << "REDIS-R4-01 race_pool seed failed\n";
                exit_code->set_value(1);
                co_return;
            }
            auto held = co_await race_pool.acquire().timeout(1s);
            if (!held) {
                std::cerr << "REDIS-R4-01 race_pool held acquire failed\n";
                exit_code->set_value(1);
                co_return;
            }

            auto resume_count = std::make_shared<std::atomic<int>>(0);
            auto waiter_done = std::make_shared<AsyncWaiter<bool>>();
            auto foreign_done = std::make_shared<AsyncWaiter<void>>();
            if (!schedule_task(schedulers[0],
                               owner_wait_timeout_race_task(&race_pool, resume_count, waiter_done))) {
                std::cerr << "REDIS-R4-01 failed to schedule owner waiter\n";
                exit_code->set_value(1);
                co_return;
            }

            const bool test_shutdown = (iter % 5 == 4);
            if (test_shutdown) {
                if (!schedule_task(schedulers[1],
                                   shutdown_on_foreign_task(&race_pool, foreign_done))) {
                    std::cerr << "REDIS-R4-01 failed to schedule foreign shutdown\n";
                    exit_code->set_value(1);
                    co_return;
                }
            } else {
                if (!schedule_task(schedulers[1],
                                   release_on_foreign_task(&race_pool, std::move(*held), foreign_done))) {
                    std::cerr << "REDIS-R4-01 failed to schedule foreign release\n";
                    exit_code->set_value(1);
                    co_return;
                }
            }

            auto w_res = co_await waiter_done->wait().timeout(2s);
            auto f_res = co_await foreign_done->wait().timeout(2s);
            if (test_shutdown) {
                race_pool.release(std::move(*held));
            }
            if (!w_res || !*w_res || !f_res ||
                resume_count->load(std::memory_order_acquire) != 1) {
                std::cerr << "REDIS-R4-01 race failed at iter=" << iter
                          << " resumes=" << resume_count->load(std::memory_order_acquire) << "\n";
                race_pool.shutdown();
                exit_code->set_value(1);
                co_return;
            }
            const auto stats = race_pool.get_stats();
            if (stats.waiting_requests != 0 || stats.active_connections != 0) {
                std::cerr << "REDIS-R4-01 stats leaked at iter=" << iter
                          << " waiting=" << stats.waiting_requests
                          << " active=" << stats.active_connections << "\n";
                race_pool.shutdown();
                exit_code->set_value(1);
                co_return;
            }
            race_pool.shutdown();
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
