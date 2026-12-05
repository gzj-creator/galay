#include "conn_pool.h"
#include "../base/mysql_log.h"

#include <algorithm>
#include <utility>

namespace galay::mysql
{

namespace
{

bool try_claim_waiter(detail::MysqlPoolWaiter& waiter) noexcept
{
    bool expected = false;
    return waiter.claimed.compare_exchange_strong(
        expected, true, std::memory_order_acq_rel, std::memory_order_acquire);
}

void assign_and_wake_waiter(detail::MysqlPoolWaiter& waiter,
                            AsyncMysqlClient<>* client,
                            bool needs_reconnect = false) noexcept
{
    waiter.client.store(client, std::memory_order_release);
    waiter.needs_reconnect.store(needs_reconnect, std::memory_order_release);
    const auto prev = waiter.phase.exchange(
        galay::utils::detail::PoolWaiterPhase::kAssigned, std::memory_order_acq_rel);
    if (prev == galay::utils::detail::PoolWaiterPhase::kWaiting) {
        waiter.waker.wake_up();
    }
}

bool try_fail_waiter(const std::shared_ptr<detail::MysqlPoolWaiter>& waiter) noexcept
{
    if (waiter == nullptr || !try_claim_waiter(*waiter)) {
        return false;
    }
    assign_and_wake_waiter(*waiter, nullptr, false);
    return true;
}

} // namespace

// ======================== MysqlPoolLease ========================

MysqlPoolLease::MysqlPoolLease() noexcept = default;

MysqlPoolLease::MysqlPoolLease(MysqlConnectionPool* pool, AsyncMysqlClient<>* client) noexcept
    : m_pool(pool)
    , m_client(client)
{
}

MysqlPoolLease::MysqlPoolLease(MysqlPoolLease&& other) noexcept
    : m_pool(std::exchange(other.m_pool, nullptr))
    , m_client(std::exchange(other.m_client, nullptr))
{
}

MysqlPoolLease& MysqlPoolLease::operator=(MysqlPoolLease&& other) noexcept
{
    if (this != &other) {
        release();
        m_pool = std::exchange(other.m_pool, nullptr);
        m_client = std::exchange(other.m_client, nullptr);
    }
    return *this;
}

MysqlPoolLease::~MysqlPoolLease()
{
    release();
}

AsyncMysqlClient<>* MysqlPoolLease::get() const noexcept { return m_client; }
AsyncMysqlClient<>& MysqlPoolLease::operator*() const noexcept { return *m_client; }
AsyncMysqlClient<>* MysqlPoolLease::operator->() const noexcept { return m_client; }
MysqlPoolLease::operator bool() const noexcept { return m_client != nullptr; }

void MysqlPoolLease::release() noexcept
{
    auto* pool = std::exchange(m_pool, nullptr);
    auto* client = std::exchange(m_client, nullptr);
    if (pool != nullptr && client != nullptr) {
        pool->release(client);
    }
}

AsyncMysqlClient<>* MysqlPoolLease::dismiss() noexcept
{
    m_pool = nullptr;
    return std::exchange(m_client, nullptr);
}

// ======================== MysqlConnectionPool ========================

MysqlConnectionPool::MysqlConnectionPool(galay::kernel::IOScheduler* scheduler,
                                         MysqlConnectionPoolConfig config)
    : m_scheduler(scheduler)
    , m_mysql_config(std::move(config.mysql_config))
    , m_async_config(std::move(config.async_config))
    , m_min_connections(std::min(config.min_connections, config.max_connections))
    , m_max_connections(config.max_connections)
    , m_idle_clients(m_max_connections == 0 ? 1 : m_max_connections)
    , m_disconnected_clients(m_max_connections == 0 ? 1 : m_max_connections)
    , m_waiters(m_max_connections == 0 ? 1 : m_max_connections)
    , m_all_clients(m_max_connections)
    , m_slot_ptrs(m_max_connections > 0
                      ? std::make_unique<std::atomic<AsyncMysqlClient<>*>[]>(m_max_connections)
                      : nullptr)
{
    for (size_t slot = 0; slot < m_max_connections; ++slot) {
        m_slot_ptrs[slot].store(nullptr, std::memory_order_relaxed);
    }
    if (m_min_connections > m_max_connections) {
        m_min_connections = m_max_connections;
    }
}

MysqlConnectionPool::~MysqlConnectionPool()
{
    std::shared_ptr<detail::MysqlPoolWaiter> waiter;
    while (m_waiters.try_dequeue(waiter)) {
        if (try_fail_waiter(waiter)) {
            MYSQL_LOG_TRACE("[pool]", "Cancelled queued MySQL waiter on pool destruction");
        }
    }
    AsyncMysqlClient<>* client = nullptr;
    while (m_idle_clients.try_dequeue(client)) {}
    while (m_disconnected_clients.try_dequeue(client)) {}
}

AsyncMysqlClient<>* MysqlConnectionPool::try_acquire()
{
    AsyncMysqlClient<>* client = nullptr;
    if (m_idle_clients.try_dequeue(client)) {
        m_idle_connections.fetch_sub(1, std::memory_order_acq_rel);
        return client;
    }
    return nullptr;
}

AsyncMysqlClient<>* MysqlConnectionPool::create_client()
{
    AsyncMysqlClient<>* recycled = nullptr;
    if (m_disconnected_clients.try_dequeue(recycled)) {
        m_disconnected_connections.fetch_sub(1, std::memory_order_acq_rel);
        return recycled;
    }

    size_t count = m_total_connections.load(std::memory_order_acquire);
    while (count < m_max_connections) {
        if (m_total_connections.compare_exchange_weak(
                count, count + 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
            auto client = std::make_unique<AsyncMysqlClient<>>(m_scheduler, m_async_config);
            auto* ptr = client.get();
            for (size_t slot = 0; slot < m_max_connections; ++slot) {
                AsyncMysqlClient<>* expected = nullptr;
                if (m_slot_ptrs[slot].compare_exchange_strong(
                        expected, ptr, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    m_all_clients[slot] = std::move(client);
                    return ptr;
                }
            }
            m_total_connections.fetch_sub(1, std::memory_order_acq_rel);
            return nullptr;
        }
    }
    return nullptr;
}

void MysqlConnectionPool::recycle_disconnected(AsyncMysqlClient<>* client)
{
    if (client == nullptr) {
        return;
    }
    *client = AsyncMysqlClient<>(m_scheduler, m_async_config);
    m_disconnected_connections.fetch_add(1, std::memory_order_acq_rel);
    if (!m_disconnected_clients.enqueue(client)) {
        m_disconnected_connections.fetch_sub(1, std::memory_order_acq_rel);
        for (size_t slot = 0; slot < m_max_connections; ++slot) {
            if (m_slot_ptrs[slot].load(std::memory_order_acquire) == client) {
                m_all_clients[slot].reset();
                m_slot_ptrs[slot].store(nullptr, std::memory_order_release);
                m_total_connections.fetch_sub(1, std::memory_order_acq_rel);
                break;
            }
        }
        if (!fail_one_waiter()) {
            MYSQL_LOG_DEBUG("[pool]", "Dropped unqueueable disconnected MySQL slot with no active waiter");
        }
    }
}

bool MysqlConnectionPool::has_available_slot() const noexcept
{
    return m_idle_connections.load(std::memory_order_acquire) > 0 ||
           m_disconnected_connections.load(std::memory_order_acquire) > 0 ||
           m_disconnected_clients.size_approx() > 0 ||
           m_total_connections.load(std::memory_order_acquire) < m_max_connections;
}

bool MysqlConnectionPool::enqueue_waiter(std::shared_ptr<detail::MysqlPoolWaiter> waiter)
{
    return waiter != nullptr && m_waiters.enqueue(std::move(waiter));
}

bool MysqlConnectionPool::wake_one_waiter()
{
    constexpr size_t kMaxRequeueAttempts = 8;
    size_t requeue_attempts = 0;
    std::shared_ptr<detail::MysqlPoolWaiter> waiter;
    while (has_available_slot() && m_waiters.try_dequeue(waiter)) {
        if (waiter == nullptr || !try_claim_waiter(*waiter)) {
            continue;
        }

        if (auto* client = try_acquire(); client != nullptr) {
            assign_and_wake_waiter(*waiter, client, false);
            return true;
        }

        if (waiter->run_reconnect != nullptr &&
            waiter->schedule_reconnect != nullptr &&
            waiter->awaitable != nullptr) {
            if (auto* recycled = create_client(); recycled != nullptr) {
                waiter->client.store(recycled, std::memory_order_release);
                waiter->needs_reconnect.store(true, std::memory_order_release);
                const auto prev = waiter->phase.exchange(
                    galay::utils::detail::PoolWaiterPhase::kAssigned, std::memory_order_acq_rel);
                if (prev == galay::utils::detail::PoolWaiterPhase::kWaiting &&
                    !waiter->schedule_reconnect(waiter->scheduler, waiter)) {
                    waiter->client.store(nullptr, std::memory_order_release);
                    waiter->needs_reconnect.store(false, std::memory_order_release);
                    recycle_disconnected(recycled);
                    waiter->waker.wake_up();
                }
                return true;
            }
        }

        waiter->claimed.store(false, std::memory_order_release);
        auto requeued_waiter = waiter;
        if (!enqueue_waiter(std::move(waiter))) {
            if (try_fail_waiter(requeued_waiter)) {
                MYSQL_LOG_DEBUG("[pool]", "Failed MySQL waiter after requeue failure");
            }
            return false;
        }

        if (++requeue_attempts >= kMaxRequeueAttempts || !has_available_slot()) {
            return false;
        }
    }
    return false;
}

bool MysqlConnectionPool::fail_one_waiter()
{
    std::shared_ptr<detail::MysqlPoolWaiter> waiter;
    while (m_waiters.try_dequeue(waiter)) {
        if (try_fail_waiter(waiter)) {
            return true;
        }
    }
    return false;
}

void MysqlConnectionPool::release(AsyncMysqlClient<>* client)
{
    if (!client) {
        return;
    }
    auto recycle_and_wake = [this, client](const char* msg) {
        recycle_disconnected(client);
        if (wake_one_waiter()) {
            MYSQL_LOG_TRACE("[pool]", "{}", msg);
        }
    };
    if (client->is_closed() || client->in_transaction()) {
        recycle_and_wake("Assigned recycled MySQL slot to queued waiter");
        return;
    }
    if (!m_idle_clients.enqueue(client)) {
        recycle_and_wake("Assigned fallback recycled MySQL slot to queued waiter");
        return;
    }
    m_idle_connections.fetch_add(1, std::memory_order_acq_rel);
    if (wake_one_waiter()) {
        MYSQL_LOG_TRACE("[pool]", "Woke queued MySQL waiter with idle connection");
    }
}

size_t MysqlConnectionPool::idle_count() const
{
    return m_idle_connections.load(std::memory_order_acquire);
}

MysqlConnectionPool::AcquireAwaitable MysqlConnectionPool::acquire() { return AcquireAwaitable(*this); }

MysqlConnectionPool::LeaseAwaitable MysqlConnectionPool::acquire_lease() { return LeaseAwaitable(*this); }

} // namespace galay::mysql
