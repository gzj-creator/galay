#include "conn_pool.h"
#include "../base/postgres_log.h"

#include <algorithm>
#include <utility>

namespace galay::postgres
{

namespace
{

bool try_claim_waiter(detail::PostgresPoolWaiter& waiter) noexcept
{
    bool expected = false;
    return waiter.claimed.compare_exchange_strong(
        expected, true, std::memory_order_acq_rel, std::memory_order_acquire);
}

void assign_and_wake_waiter(detail::PostgresPoolWaiter& waiter,
                            AsyncPostgresClient<>* client,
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

bool try_fail_waiter(const std::shared_ptr<detail::PostgresPoolWaiter>& waiter) noexcept
{
    if (waiter == nullptr || !try_claim_waiter(*waiter)) {
        return false;
    }
    assign_and_wake_waiter(*waiter, nullptr, false);
    return true;
}

} // namespace

PostgresPoolLease::PostgresPoolLease(PostgresConnectionPool* pool,
                                     AsyncPostgresClient<>* client) noexcept
    : m_pool(pool)
    , m_client(client)
{
}

PostgresPoolLease::PostgresPoolLease(PostgresPoolLease&& other) noexcept
    : m_pool(std::exchange(other.m_pool, nullptr))
    , m_client(std::exchange(other.m_client, nullptr))
{
}

PostgresPoolLease& PostgresPoolLease::operator=(PostgresPoolLease&& other) noexcept
{
    if (this != &other) {
        release();
        m_pool = std::exchange(other.m_pool, nullptr);
        m_client = std::exchange(other.m_client, nullptr);
    }
    return *this;
}

PostgresPoolLease::~PostgresPoolLease()
{
    release();
}

void PostgresPoolLease::release() noexcept
{
    auto* pool = std::exchange(m_pool, nullptr);
    auto* client = std::exchange(m_client, nullptr);
    if (pool != nullptr && client != nullptr) {
        pool->release(client);
    }
}

AsyncPostgresClient<>* PostgresPoolLease::dismiss() noexcept
{
    m_pool = nullptr;
    return std::exchange(m_client, nullptr);
}

PostgresConnectionPool::PostgresConnectionPool(galay::kernel::IOScheduler* scheduler,
                                               PostgresConnectionPoolConfig config)
    : m_scheduler(scheduler)
    , m_postgres_config(std::move(config.postgres_config))
    , m_async_config(std::move(config.async_config))
    , m_min_connections(std::min(config.min_connections, config.max_connections))
    , m_max_connections(config.max_connections)
    , m_idle_clients(m_max_connections == 0 ? 1 : m_max_connections)
    , m_disconnected_clients(m_max_connections == 0 ? 1 : m_max_connections)
    , m_waiters(m_max_connections == 0 ? 1 : m_max_connections)
    , m_all_clients(m_max_connections)
    , m_slot_ptrs(m_max_connections > 0
                      ? std::make_unique<std::atomic<AsyncPostgresClient<>*>[]>(m_max_connections)
                      : nullptr)
{
    for (size_t slot = 0; slot < m_max_connections; ++slot) {
        m_slot_ptrs[slot].store(nullptr, std::memory_order_relaxed);
    }
    for (size_t slot = 0; slot < m_min_connections; ++slot) {
        auto client = std::make_unique<AsyncPostgresClient<>>(m_scheduler, m_async_config);
        auto* pointer = client.get();
        m_all_clients[slot] = std::move(client);
        m_slot_ptrs[slot].store(pointer, std::memory_order_relaxed);
        m_disconnected_connections.fetch_add(1, std::memory_order_relaxed);
        if (!m_disconnected_clients.enqueue(pointer)) {
            m_disconnected_connections.fetch_sub(1, std::memory_order_relaxed);
            m_slot_ptrs[slot].store(nullptr, std::memory_order_relaxed);
            m_all_clients[slot].reset();
            break;
        }
        m_total_connections.fetch_add(1, std::memory_order_release);
    }
}

PostgresConnectionPool::~PostgresConnectionPool()
{
    std::shared_ptr<detail::PostgresPoolWaiter> waiter;
    while (m_waiters.try_dequeue(waiter)) {
        if (try_fail_waiter(waiter)) {
            POSTGRES_LOG_TRACE("[pool]", "Cancelled queued PostgreSQL waiter on pool destruction");
        }
    }
    AsyncPostgresClient<>* ignored = nullptr;
    while (m_idle_clients.try_dequeue(ignored)) {}
    while (m_disconnected_clients.try_dequeue(ignored)) {}
}

AsyncPostgresClient<>* PostgresConnectionPool::try_acquire()
{
    AsyncPostgresClient<>* client = nullptr;
    if (!m_idle_clients.try_dequeue(client)) {
        return nullptr;
    }
    m_idle_connections.fetch_sub(1, std::memory_order_acq_rel);
    return client;
}

AsyncPostgresClient<>* PostgresConnectionPool::create_client()
{
    AsyncPostgresClient<>* recycled = nullptr;
    if (m_disconnected_clients.try_dequeue(recycled)) {
        m_disconnected_connections.fetch_sub(1, std::memory_order_acq_rel);
        return recycled;
    }

    size_t count = m_total_connections.load(std::memory_order_acquire);
    while (count < m_max_connections) {
        if (m_total_connections.compare_exchange_weak(
                count, count + 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
            auto client = std::make_unique<AsyncPostgresClient<>>(m_scheduler, m_async_config);
            auto* pointer = client.get();
            for (size_t slot = 0; slot < m_max_connections; ++slot) {
                AsyncPostgresClient<>* expected = nullptr;
                if (m_slot_ptrs[slot].compare_exchange_strong(
                        expected, pointer, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    m_all_clients[slot] = std::move(client);
                    return pointer;
                }
            }
            m_total_connections.fetch_sub(1, std::memory_order_acq_rel);
            return nullptr;
        }
    }
    return nullptr;
}

void PostgresConnectionPool::recycle_disconnected(AsyncPostgresClient<>* client)
{
    if (client == nullptr) {
        return;
    }
    *client = AsyncPostgresClient<>(m_scheduler, m_async_config);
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
            POSTGRES_LOG_DEBUG("[pool]", "Dropped unqueueable disconnected PostgreSQL slot with no active waiter");
        }
    }
}

bool PostgresConnectionPool::has_available_slot() const noexcept
{
    return m_idle_connections.load(std::memory_order_acquire) > 0 ||
           m_disconnected_connections.load(std::memory_order_acquire) > 0 ||
           m_disconnected_clients.size_approx() > 0 ||
           m_total_connections.load(std::memory_order_acquire) < m_max_connections;
}

bool PostgresConnectionPool::enqueue_waiter(std::shared_ptr<detail::PostgresPoolWaiter> waiter)
{
    return waiter != nullptr && m_waiters.enqueue(std::move(waiter));
}

bool PostgresConnectionPool::wake_one_waiter()
{
    constexpr size_t kMaxRequeueAttempts = 8;
    size_t requeue_attempts = 0;
    std::shared_ptr<detail::PostgresPoolWaiter> waiter;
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
                POSTGRES_LOG_DEBUG("[pool]", "Failed PostgreSQL waiter after requeue failure");
            }
            return false;
        }

        if (++requeue_attempts >= kMaxRequeueAttempts || !has_available_slot()) {
            return false;
        }
    }
    return false;
}

bool PostgresConnectionPool::fail_one_waiter()
{
    std::shared_ptr<detail::PostgresPoolWaiter> waiter;
    while (m_waiters.try_dequeue(waiter)) {
        if (try_fail_waiter(waiter)) {
            return true;
        }
    }
    return false;
}

void PostgresConnectionPool::release(AsyncPostgresClient<>* client)
{
    if (client == nullptr) {
        return;
    }
    auto recycle_and_wake = [this, client](const char* msg) {
        recycle_disconnected(client);
        if (wake_one_waiter()) {
            POSTGRES_LOG_TRACE("[pool]", "{}", msg);
        }
    };
    if (client->is_closed() || client->transaction_status() != 'I') {
        recycle_and_wake("Assigned recycled PostgreSQL slot to queued waiter");
        return;
    }
    if (!m_idle_clients.enqueue(client)) {
        recycle_and_wake("Assigned fallback recycled PostgreSQL slot to queued waiter");
        return;
    }
    m_idle_connections.fetch_add(1, std::memory_order_acq_rel);
    if (wake_one_waiter()) {
        POSTGRES_LOG_TRACE("[pool]", "Woke queued PostgreSQL waiter with idle connection");
    }
}

PostgresConnectionPool::AcquireAwaitable PostgresConnectionPool::acquire()
{
    return AcquireAwaitable(*this);
}

PostgresConnectionPool::LeaseAwaitable PostgresConnectionPool::lease()
{
    return LeaseAwaitable(*this);
}

} // namespace galay::postgres
