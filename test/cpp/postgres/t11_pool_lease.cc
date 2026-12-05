#include <galay/cpp/galay-postgres/async/conn_pool.h>
#include <galay/cpp/galay-kernel/async/async_waiter.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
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

} // namespace

static_assert(!std::is_copy_constructible_v<PostgresPoolLease>);
static_assert(!std::is_copy_assignable_v<PostgresPoolLease>);
static_assert(std::is_nothrow_move_constructible_v<PostgresPoolLease>);
static_assert(std::is_nothrow_move_assignable_v<PostgresPoolLease>);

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
    runtime.stop();
    if (!cross_ok || !*cross_ok) {
        return 7;
    }
    return 0;
}
