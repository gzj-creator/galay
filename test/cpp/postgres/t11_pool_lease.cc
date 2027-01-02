#include <galay/cpp/galay-postgres/async/conn_pool.h>
#include <galay/cpp/galay-kernel/async/async_waiter.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <coroutine>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <utility>

using namespace galay::postgres;
using namespace std::chrono_literals;

namespace
{

// Minimal loopback mock PostgreSQL responder (accepts 2 connections, sends AuthOk + ReadyForQuery('I'))
class MockPgHandshakeServer
{
public:
    MockPgHandshakeServer()
    {
        m_listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (m_listen_fd < 0) {
            return;
        }
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        socklen_t len = sizeof(addr);
        if (::bind(m_listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            ::listen(m_listen_fd, 4) != 0 ||
            ::getsockname(m_listen_fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
            ::close(m_listen_fd);
            m_listen_fd = -1;
            return;
        }
        m_port = ntohs(addr.sin_port);
        m_worker = std::thread([this]() { serve(); });
    }

    ~MockPgHandshakeServer()
    {
        if (m_listen_fd >= 0) {
            if (::shutdown(m_listen_fd, SHUT_RDWR) != 0 && errno != ENOTCONN) {
                m_healthy.store(false, std::memory_order_release);
            }
            if (::close(m_listen_fd) != 0) {
                m_healthy.store(false, std::memory_order_release);
            }
        }
        if (m_worker.joinable()) {
            m_worker.join();
        }
    }

    uint16_t port() const noexcept { return m_port; }
    bool healthy() const noexcept { return m_listen_fd >= 0 && m_healthy.load(std::memory_order_acquire); }

private:
    void serve()
    {
        while (true) {
            const int client = ::accept(m_listen_fd, nullptr, nullptr);
            if (client < 0) {
                break;
            }
            char startup[512];
            const ssize_t n = ::recv(client, startup, sizeof(startup), 0);
            if (n > 0) {
                // 'R' (AuthenticationOk: len=8, code=0) + 'Z' (ReadyForQuery: len=5, status='I')
                static constexpr unsigned char kHandshakeReply[] = {
                    'R', 0, 0, 0, 8, 0, 0, 0, 0,
                    'Z', 0, 0, 0, 5, 'I'
                };
                if (::send(client, kHandshakeReply, sizeof(kHandshakeReply), 0) !=
                    static_cast<ssize_t>(sizeof(kHandshakeReply))) {
                    m_healthy.store(false, std::memory_order_release);
                }
                // Drain until client closes
                char sink[64];
                while (::recv(client, sink, sizeof(sink), 0) > 0) {
                }
            }
            if (::close(client) != 0) {
                m_healthy.store(false, std::memory_order_release);
            }
        }
    }

    int m_listen_fd = -1;
    uint16_t m_port = 0;
    std::atomic<bool> m_healthy{true};
    std::thread m_worker;
};

galay::kernel::Task<void> waiter_reconnect_task(
    PostgresConnectionPool* pool,
    std::atomic<bool>* waiter_succeeded,
    std::shared_ptr<galay::kernel::AsyncWaiter<void>> done)
{
    auto leased = co_await pool->lease();
    if (leased && leased->has_value()) {
        auto close_res = co_await (*leased)->get()->close();
        if (close_res && (close_res->has_value() || (*leased)->get()->is_closed())) {
            waiter_succeeded->store(true, std::memory_order_release);
        }
    }
    done->notify();
}

galay::kernel::Task<bool> test_full_pool_disconnected_handoff(
    galay::kernel::IOScheduler* scheduler,
    uint16_t port)
{
    PostgresConnectionPoolConfig cfg;
    cfg.postgres_config = PostgresConfig::create("127.0.0.1", port, "postgres", "", "postgres");
    cfg.min_connections = 0;
    cfg.max_connections = 1;
    PostgresConnectionPool pool(scheduler, std::move(cfg));

    auto first = co_await pool.lease();
    if (!first || !first->has_value()) {
        co_return false;
    }

    auto waiter_ok = std::make_shared<std::atomic<bool>>(false);
    auto done = std::make_shared<galay::kernel::AsyncWaiter<void>>();
    if (!galay::kernel::schedule_task(scheduler, waiter_reconnect_task(&pool, waiter_ok.get(), done))) {
        co_return false;
    }

    // Ensure waiter enters m_waiters under full-pool load (max_connections=1, idle=0)
    co_await galay::kernel::sleep(20ms);

    // Close first connection before releasing lease so release() recycles a disconnected slot!
    auto closed = co_await (*first)->get()->close();
    if (!closed || (!closed->has_value() && !(*first)->get()->is_closed())) {
        co_return false;
    }
    first->value().release();

    auto waited = co_await done->wait().timeout(3s);
    co_return waited.has_value() && waiter_ok->load(std::memory_order_acquire);
}

galay::kernel::Task<bool> test_cross_scheduler_disconnected_handoff(
    galay::kernel::IOScheduler* release_scheduler,
    galay::kernel::IOScheduler* waiter_scheduler,
    uint16_t port)
{
    PostgresConnectionPoolConfig cfg;
    cfg.postgres_config = PostgresConfig::create("127.0.0.1", port, "postgres", "", "postgres");
    cfg.min_connections = 0;
    cfg.max_connections = 1;
    PostgresConnectionPool pool(release_scheduler, std::move(cfg));

    for (int iter = 0; iter < 4; ++iter) {
        auto first = co_await pool.lease();
        if (!first || !first->has_value()) {
            co_return false;
        }

        auto waiter_ok = std::make_shared<std::atomic<bool>>(false);
        auto done = std::make_shared<galay::kernel::AsyncWaiter<void>>();
        if (!galay::kernel::schedule_task(
                waiter_scheduler,
                waiter_reconnect_task(&pool, waiter_ok.get(), done))) {
            co_return false;
        }

        if (iter % 2 == 0) {
            co_await galay::kernel::sleep(10ms);
        }

        auto closed = co_await (*first)->get()->close();
        if (!closed || (!closed->has_value() && !(*first)->get()->is_closed())) {
            co_return false;
        }
        first->value().release();

        auto waited = co_await done->wait().timeout(3s);
        if (!waited.has_value() || !waiter_ok->load(std::memory_order_acquire)) {
            co_return false;
        }
    }
    co_return true;
}

struct MockTaskCoro
{
    struct promise_type
    {
        galay::kernel::TaskRef task_ref{};
        const galay::kernel::TaskRef& task_ref_view() const noexcept { return task_ref; }
        MockTaskCoro get_return_object() noexcept
        {
            return MockTaskCoro{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept { std::abort(); }
    };

    std::coroutine_handle<promise_type> handle{};
    MockTaskCoro() = default;
    explicit MockTaskCoro(std::coroutine_handle<promise_type> h) noexcept : handle(h) {}
    MockTaskCoro(const MockTaskCoro&) = delete;
    MockTaskCoro& operator=(const MockTaskCoro&) = delete;
    MockTaskCoro(MockTaskCoro&& other) noexcept : handle(std::exchange(other.handle, {})) {}
    ~MockTaskCoro()
    {
        if (handle) {
            handle.destroy();
        }
    }
};

struct CurrentTaskRefAwaitable
{
    galay::kernel::TaskRef ref{};
    bool await_ready() const noexcept { return false; }
    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> h) noexcept
    {
        ref = h.promise().task_ref_view();
        return false;
    }
    galay::kernel::TaskRef await_resume() noexcept { return std::move(ref); }
};

MockTaskCoro make_suspended_lease_coro(PostgresConnectionPool* pool)
{
    auto leased = co_await pool->lease();
    if (leased && leased->has_value()) {
        leased->value().release();
    }
}

MockTaskCoro make_suspended_query_coro(AsyncPostgresClient* client)
{
    auto res = co_await client->query("SELECT 1");
    (void)res;
}

MockTaskCoro make_suspended_prepare_coro(AsyncPostgresClient* client)
{
    auto res = co_await client->prepare("s1", "SELECT $1");
    (void)res;
}

MockTaskCoro make_suspended_execute_coro(AsyncPostgresClient* client)
{
    std::array<std::optional<std::string_view>, 0> params{};
    auto res = co_await client->execute("s1", params);
    (void)res;
}

MockTaskCoro make_suspended_pipeline_coro(AsyncPostgresClient* client)
{
    std::array<std::string_view, 1> sqls{"SELECT 1"};
    auto res = co_await client->pipeline(sqls);
    (void)res;
}

galay::kernel::Task<bool> test_mid_flight_awaitable_cancel_poisons_pool_lease(
    galay::kernel::IOScheduler* scheduler,
    uint16_t port)
{
    PostgresConnectionPoolConfig cfg;
    cfg.postgres_config = PostgresConfig::create("127.0.0.1", port, "postgres", "", "postgres");
    cfg.min_connections = 0;
    cfg.max_connections = 1;
    PostgresConnectionPool pool(scheduler, cfg);

    // 1) Dropping an unawaited command awaitable (outbound_ready == false) must keep the
    //    leased connection clean and return it to the idle pool.
    {
        auto leased = co_await pool.lease();
        if (!leased || !leased->has_value()) {
            co_return false;
        }
        auto* client = (*leased)->get();
        {
            auto q = client->query("SELECT 1");
            auto p = client->prepare("s0", "SELECT 1");
            std::array<std::optional<std::string_view>, 0> params{};
            auto e = client->execute("s0", params);
            std::array<std::string_view, 1> sqls{"SELECT 1"};
            auto pl = client->pipeline(sqls);
            (void)q;
            (void)p;
            (void)e;
            (void)pl;
        }
        if (client->is_closed()) {
            co_return false;
        }
    }
    if (pool.idle_count() != 1) {
        co_return false;
    }

    // 2) Destroying each command awaitable mid-flight (outbound_ready == true, phase != Done)
    //    must poison the connection so PostgresPoolLease retires it (idle_count() == 0)
    //    and the next lease() establishes a fresh connection.
    using CoroFactory = MockTaskCoro (*)(AsyncPostgresClient*);
    const std::array<CoroFactory, 4> factories = {
        &make_suspended_query_coro,
        &make_suspended_prepare_coro,
        &make_suspended_execute_coro,
        &make_suspended_pipeline_coro,
    };
    for (CoroFactory factory : factories) {
        auto leased = co_await pool.lease();
        if (!leased || !leased->has_value()) {
            co_return false;
        }
        auto* client = (*leased)->get();
        {
            auto current_ref = co_await CurrentTaskRefAwaitable{};
            MockTaskCoro in_flight = factory(client);
            in_flight.handle.promise().task_ref = std::move(current_ref);
            in_flight.handle.resume();
            if (in_flight.handle.done()) {
                co_return false;
            }
            // Destroy in_flight while suspended mid-flight!
        }
        if (!client->is_closed()) {
            co_return false;
        }
        leased->value().release();
        if (pool.idle_count() != 0) {
            co_return false;
        }
    }

    // Next lease must cleanly reconnect a fresh healthy connection.
    auto fresh = co_await pool.lease();
    if (!fresh || !fresh->has_value() || (*fresh)->get()->is_closed()) {
        co_return false;
    }
    auto cl = co_await (*fresh)->get()->close();
    co_return cl.has_value() && (cl->has_value() || (*fresh)->get()->is_closed());
}

galay::kernel::Task<bool> test_pool_awaitable_cancellation_and_stopped_waiter_skip(
    galay::kernel::IOScheduler* scheduler0,
    galay::kernel::IOScheduler* scheduler1,
    uint16_t port)
{
    PostgresConnectionPoolConfig cfg;
    cfg.postgres_config = PostgresConfig::create("127.0.0.1", port, "postgres", "", "postgres");
    cfg.min_connections = 0;
    cfg.max_connections = 1;
    PostgresConnectionPool pool(scheduler0, cfg);

    // 1) Destroy LeaseAwaitable while genuinely suspended in State::kCreating (before await_resume):
    //    must clean up m_connect_awaitable and call on_connect_failure so max_connections=1
    //    remains reusable by the next lease() on the same pool!
    {
        auto current_ref = co_await CurrentTaskRefAwaitable{};
        MockTaskCoro creating_coro = make_suspended_lease_coro(&pool);
        creating_coro.handle.promise().task_ref = std::move(current_ref);
        creating_coro.handle.resume();
        if (pool.size() != 1 || creating_coro.handle.done()) {
            co_return false;
        }
        // Destroy creating_coro while suspended in State::kCreating!
    }
    if (pool.size() != 1 || pool.idle_count() != 0) {
        co_return false;
    }

    // Connect and return one healthy idle connection to the pool (reusing that exact slot!)
    {
        auto warm = co_await pool.lease();
        if (!warm || !warm->has_value()) {
            co_return false;
        }
    }
    if (pool.size() != 1 || pool.idle_count() != 1) {
        co_return false;
    }

    // 2) Destroy LeaseAwaitable in State::kReady before await_resume:
    //    must return m_client to idle pool instead of leaking it!
    {
        auto unawaited_ready = pool.lease();
        if (!unawaited_ready.await_ready() || pool.idle_count() != 0) {
            co_return false;
        }
    }
    if (pool.idle_count() != 1) {
        co_return false;
    }

    // 3) Cancel/destroy LeaseAwaitable in State::kWaiting before idle slot release:
    //    wake_one_waiter() must skip cancelled waiter and return idle connection cleanly.
    {
        auto held = co_await pool.lease();
        if (!held || !held->has_value()) {
            co_return false;
        }
        {
            MockTaskCoro cancelled_waiter = make_suspended_lease_coro(&pool);
            cancelled_waiter.handle.resume();
            // Destroy cancelled_waiter while suspended in State::kWaiting!
        }
        held->value().release();
    }
    if (pool.idle_count() != 1) {
        co_return false;
    }
    {
        auto close_idle = co_await pool.lease();
        if (!close_idle || !close_idle->has_value()) {
            co_return false;
        }
        auto cl = co_await (*close_idle)->get()->close();
        if (!cl || (!cl->has_value() && !(*close_idle)->get()->is_closed())) {
            co_return false;
        }
    }

    // 4) Unschedulable (null-scheduler) waiter suspended ahead of a live waiter:
    //    when a disconnected slot is released, wake_one_waiter() must reclaim the slot on
    //    failed schedule_reconnect and continue to wake the live waiter behind it!
    {
        PostgresConnectionPool null_sched_pool(nullptr, cfg);
        auto held = co_await null_sched_pool.lease();
        if (!held || !held->has_value()) {
            co_return false;
        }

        // null task_ref + null pool default scheduler -> schedule_reconnect returns false
        MockTaskCoro unschedulable_waiter = make_suspended_lease_coro(&null_sched_pool);
        unschedulable_waiter.handle.resume();

        auto live_ok = std::make_shared<std::atomic<bool>>(false);
        auto live_done = std::make_shared<galay::kernel::AsyncWaiter<void>>();
        if (!galay::kernel::schedule_task(
                scheduler1, waiter_reconnect_task(&null_sched_pool, live_ok.get(), live_done))) {
            co_return false;
        }
        co_await galay::kernel::sleep(15ms);

        auto closed = co_await (*held)->get()->close();
        if (!closed || (!closed->has_value() && !(*held)->get()->is_closed())) {
            co_return false;
        }
        held->value().release();

        auto waited = co_await live_done->wait().timeout(3s);
        if (!waited.has_value() || !live_ok->load(std::memory_order_acquire)) {
            co_return false;
        }
    }

    // 5) Deterministic mid-handoff cancellation:
    //    wake_one_waiter() schedules reconnect_trampoline on scheduler0 (PoolWaiterPhase::kReconnecting),
    //    and LeaseAwaitable is destroyed BEFORE reconnect_trampoline executes!
    //    reconnect_trampoline must NOT dereference the destroyed awaitable and must recycle the slot!
    {
        auto held = co_await pool.lease();
        if (!held || !held->has_value()) {
            co_return false;
        }
        auto closed = co_await (*held)->get()->close();
        if (!closed || (!closed->has_value() && !(*held)->get()->is_closed())) {
            co_return false;
        }

        auto current_ref = co_await CurrentTaskRefAwaitable{};
        {
            MockTaskCoro handoff_waiter = make_suspended_lease_coro(&pool);
            handoff_waiter.handle.promise().task_ref = std::move(current_ref);
            handoff_waiter.handle.resume();

            // Schedules reconnect_trampoline onto scheduler0's queue while we are still running
            held->value().release();

            // Destroy handoff_waiter BEFORE reconnect_trampoline runs on scheduler0!
        }

        // Allow queued reconnect_trampoline to run and recycle the orphaned slot
        co_await galay::kernel::sleep(15ms);
    }

    auto final_lease = co_await pool.lease();
    if (!final_lease || !final_lease->has_value()) {
        co_return false;
    }
    auto final_close = co_await (*final_lease)->get()->close();
    co_return final_close.has_value() &&
              (final_close->has_value() || (*final_lease)->get()->is_closed());
}


galay::kernel::Task<void> off_owner_release_task(
    PostgresPoolLease lease,
    std::shared_ptr<galay::kernel::AsyncWaiter<void>> done)
{
    lease.release();
    done->notify();
    co_return;
}

galay::kernel::Task<bool> test_pool_release_boundaries(
    galay::kernel::IOScheduler* scheduler0,
    galay::kernel::IOScheduler* scheduler1,
    uint16_t port)
{
    PostgresConnectionPoolConfig cfg;
    cfg.postgres_config = PostgresConfig::create("127.0.0.1", port, "postgres", "", "postgres");
    cfg.min_connections = 0;
    cfg.max_connections = 2;

    // 1) Null, closed/disconnected lease explicit release() and destructor ~PostgresPoolLease()
    {
        PostgresConnectionPool pool(scheduler0, cfg);
        pool.release(nullptr);

        auto leased1 = co_await pool.lease();
        if (!leased1 || !leased1->has_value()) {
            co_return false;
        }
        auto cl1 = co_await (*leased1)->get()->close();
        if (!cl1 || (!cl1->has_value() && !(*leased1)->get()->is_closed())) {
            co_return false;
        }
        leased1->value().release();
        leased1->value().release(); // idempotent

        {
            auto leased2 = co_await pool.lease();
            if (!leased2 || !leased2->has_value()) {
                co_return false;
            }
            auto cl2 = co_await (*leased2)->get()->close();
            if (!cl2 || (!cl2->has_value() && !(*leased2)->get()->is_closed())) {
                co_return false;
            }
            // Destroy disconnected lease via ~PostgresPoolLease()
        }

        // 2) Off-owner scheduler release
        auto leased3 = co_await pool.lease();
        if (!leased3 || !leased3->has_value()) {
            co_return false;
        }
        auto done = std::make_shared<galay::kernel::AsyncWaiter<void>>();
        if (!galay::kernel::schedule_task(
                scheduler1,
                off_owner_release_task(std::move(leased3->value()), done))) {
            co_return false;
        }
        auto waited = co_await done->wait().timeout(3s);
        if (!waited.has_value()) {
            co_return false;
        }
    }

    // 3) Pool-outliving lease: destroy pool while lease is still held, then release cleanly
    {
        auto temp_pool = std::make_unique<PostgresConnectionPool>(scheduler0, cfg);
        auto outliving = co_await temp_pool->lease();
        if (!outliving || !outliving->has_value()) {
            co_return false;
        }
        temp_pool.reset();
        outliving->value().release();
    }
    co_return true;
}


} // namespace

static_assert(!std::is_copy_constructible_v<PostgresPoolLease>);
static_assert(!std::is_copy_assignable_v<PostgresPoolLease>);
static_assert(std::is_nothrow_move_constructible_v<PostgresPoolLease>);
static_assert(std::is_nothrow_move_assignable_v<PostgresPoolLease>);
static_assert(noexcept(std::declval<PostgresPoolLease&>().release()));

int main()
{
    PostgresPoolLease lease;
    if (lease || lease.get() != nullptr) {
        return 1;
    }
    lease.release();
    if (lease.dismiss() != nullptr) {
        return 2;
    }

    PostgresConnectionPoolConfig zero_config;
    zero_config.min_connections = 7;
    zero_config.max_connections = 0;
    PostgresConnectionPool zero_pool(nullptr, std::move(zero_config));
    if (zero_pool.size() != 0 || zero_pool.idle_count() != 0) {
        return 3;
    }
    zero_pool.release(nullptr);

    PostgresConnectionPoolConfig clamped_config;
    clamped_config.min_connections = 3;
    clamped_config.max_connections = 1;
    PostgresConnectionPool clamped_pool(nullptr, std::move(clamped_config));
    if (clamped_pool.size() != 1 || clamped_pool.idle_count() != 0) {
        return 4;
    }

    MockPgHandshakeServer mock_pg;
    if (!mock_pg.healthy()) {
        return 5;
    }
    galay::kernel::Runtime runtime =
        galay::kernel::RuntimeBuilder().io_scheduler_count(2).parallel_scheduler_count(0).build();
    if (!runtime.start()) {
        return 5;
    }
    auto* scheduler0 = runtime.get_io_scheduler(0);
    auto* scheduler1 = runtime.get_io_scheduler(1);
    auto handoff_ok = runtime.block_on_io(test_full_pool_disconnected_handoff(scheduler0, mock_pg.port()));
    if (!handoff_ok || !*handoff_ok) {
        runtime.stop();
        return 6;
    }
    auto cross_ok = runtime.block_on_io(
        test_cross_scheduler_disconnected_handoff(scheduler0, scheduler1, mock_pg.port()));
    if (!cross_ok || !*cross_ok) {
        runtime.stop();
        return 7;
    }
    auto cancel_ok = runtime.block_on_io(
        test_pool_awaitable_cancellation_and_stopped_waiter_skip(
            scheduler0, scheduler1, mock_pg.port()));
    if (!cancel_ok || !*cancel_ok) {
        runtime.stop();
        return 8;
    }
    auto poison_ok = runtime.block_on_io(
        test_mid_flight_awaitable_cancel_poisons_pool_lease(
            scheduler0, mock_pg.port()));
    auto release_ok = runtime.block_on_io(
        test_pool_release_boundaries(scheduler0, scheduler1, mock_pg.port()));
    runtime.stop();
    if (!poison_ok || !*poison_ok) {
        return 9;
    }
    if (!release_ok || !*release_ok) {
        return 10;
    }
    return 0;
}
