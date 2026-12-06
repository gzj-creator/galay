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

bool try_fail_waiter(const std::shared_ptr<detail::MysqlPoolWaiter>& waiter) noexcept
{
    if (waiter == nullptr || !try_claim_waiter(*waiter)) {
        return false;
    }
    auto waker_copy = waiter->waker;
    waiter->client.store(nullptr, std::memory_order_release);
    waiter->needs_reconnect.store(false, std::memory_order_release);
    auto expected = waiter->phase.load(std::memory_order_acquire);
    while (expected == galay::utils::detail::PoolWaiterPhase::kSuspending ||
           expected == galay::utils::detail::PoolWaiterPhase::kWaiting) {
        if (waiter->phase.compare_exchange_weak(
                expected,
                galay::utils::detail::PoolWaiterPhase::kAssigned,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            if (expected == galay::utils::detail::PoolWaiterPhase::kWaiting) {
                waker_copy.wake_up();
            }
            return true;
        }
    }
    return false;
}

} // namespace

namespace detail
{

MysqlPoolWaiter::~MysqlPoolWaiter()
{
    if (auto* orphan = client.exchange(nullptr, std::memory_order_acq_rel); orphan != nullptr) {
        if (pool_token != nullptr) {
            if (auto* pool = pool_token->load(std::memory_order_acquire); pool != nullptr) {
                if (needs_reconnect.load(std::memory_order_acquire)) {
                    pool->recycle_disconnected(orphan);
                    if (pool->wake_one_waiter()) {
                        MYSQL_LOG_TRACE("[pool]", "Reassigned orphaned MySQL reconnect slot");
                    }
                } else {
                    pool->release(orphan);
                }
            }
        }
    }
}

} // namespace detail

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
    , m_alive_token(std::make_shared<std::atomic<MysqlConnectionPool*>>(this))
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
    if (m_alive_token != nullptr) {
        m_alive_token->store(nullptr, std::memory_order_release);
    }
    std::shared_ptr<detail::MysqlPoolWaiter> waiter;
    while (m_waiters.try_dequeue(waiter)) {
        m_waiter_count.fetch_sub(1, std::memory_order_seq_cst);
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
        m_idle_connections.fetch_sub(1, std::memory_order_seq_cst);
        return client;
    }
    return nullptr;
}

AsyncMysqlClient<>* MysqlConnectionPool::create_client()
{
    AsyncMysqlClient<>* recycled = nullptr;
    if (m_disconnected_clients.try_dequeue(recycled)) {
        m_disconnected_connections.fetch_sub(1, std::memory_order_seq_cst);
        return recycled;
    }

    size_t count = m_total_connections.load(std::memory_order_acquire);
    while (count < m_max_connections) {
        if (m_total_connections.compare_exchange_weak(
                count, count + 1, std::memory_order_seq_cst, std::memory_order_acquire)) {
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
            m_total_connections.fetch_sub(1, std::memory_order_seq_cst);
            return nullptr;
        }
    }
    return nullptr;
}

void MysqlConnectionPool::return_disconnected_slot(AsyncMysqlClient<>* client)
{
    if (client == nullptr) {
        return;
    }
    m_disconnected_connections.fetch_add(1, std::memory_order_seq_cst);
    if (!m_disconnected_clients.enqueue(client)) {
        m_disconnected_connections.fetch_sub(1, std::memory_order_seq_cst);
        for (size_t slot = 0; slot < m_max_connections; ++slot) {
            if (m_slot_ptrs[slot].load(std::memory_order_acquire) == client) {
                m_all_clients[slot].reset();
                m_slot_ptrs[slot].store(nullptr, std::memory_order_release);
                m_total_connections.fetch_sub(1, std::memory_order_seq_cst);
                break;
            }
        }
        if (!fail_one_waiter()) {
            MYSQL_LOG_DEBUG("[pool]", "Dropped unqueueable disconnected MySQL slot with no active waiter");
        }
    }
}

void MysqlConnectionPool::recycle_disconnected(AsyncMysqlClient<>* client)
{
    if (client == nullptr) {
        return;
    }
    *client = AsyncMysqlClient<>(m_scheduler, m_async_config);
    return_disconnected_slot(client);
}

bool MysqlConnectionPool::has_available_slot() const noexcept
{
    return m_idle_connections.load(std::memory_order_seq_cst) > 0 ||
           m_disconnected_connections.load(std::memory_order_seq_cst) > 0 ||
           m_disconnected_clients.size_approx() > 0 ||
           m_total_connections.load(std::memory_order_seq_cst) < m_max_connections;
}

bool MysqlConnectionPool::enqueue_waiter(std::shared_ptr<detail::MysqlPoolWaiter> waiter)
{
    if (waiter == nullptr) {
        return false;
    }
    m_waiter_count.fetch_add(1, std::memory_order_seq_cst);
    if (!m_waiters.enqueue(std::move(waiter))) {
        m_waiter_count.fetch_sub(1, std::memory_order_seq_cst);
        return false;
    }
    return true;
}

bool MysqlConnectionPool::wake_one_waiter()
{
    using Phase = galay::utils::detail::PoolWaiterPhase;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (m_waiter_count.load(std::memory_order_seq_cst) == 0) {
            return false;
        }

        bool needs_reconnect = false;
        AsyncMysqlClient<>* slot_client = try_acquire();
        if (slot_client == nullptr) {
            slot_client = create_client();
            if (slot_client == nullptr) {
                return false;
            }
            needs_reconnect = true;
        }

        std::shared_ptr<detail::MysqlPoolWaiter> waiter;
        while (m_waiters.try_dequeue(waiter)) {
            m_waiter_count.fetch_sub(1, std::memory_order_seq_cst);
            if (waiter == nullptr || !try_claim_waiter(*waiter)) {
                continue;
            }
            if (needs_reconnect &&
                (waiter->run_reconnect == nullptr || waiter->schedule_reconnect == nullptr)) {
                auto waker_copy = waiter->waker;
                waiter->client.store(nullptr, std::memory_order_release);
                waiter->needs_reconnect.store(false, std::memory_order_release);
                const auto prev = waiter->phase.exchange(Phase::kAssigned, std::memory_order_acq_rel);
                if (prev == Phase::kWaiting) {
                    waker_copy.wake_up();
                }
                continue;
            }

            auto waker_copy = waiter->waker;
            waiter->client.store(slot_client, std::memory_order_release);
            waiter->needs_reconnect.store(needs_reconnect, std::memory_order_release);

            auto expected = waiter->phase.load(std::memory_order_acquire);
            bool transitioned = false;
            while (expected == Phase::kSuspending || expected == Phase::kWaiting) {
                const Phase desired =
                    (expected == Phase::kWaiting && needs_reconnect)
                        ? Phase::kReconnecting
                        : Phase::kAssigned;
                if (waiter->phase.compare_exchange_weak(
                        expected,
                        desired,
                        std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    transitioned = true;
                    break;
                }
            }

            if (!transitioned) {
                waiter->client.store(nullptr, std::memory_order_release);
                waiter->needs_reconnect.store(false, std::memory_order_release);
                continue;
            }

            if (expected == Phase::kSuspending) {
                return true;
            }

            if (!needs_reconnect) {
                waker_copy.wake_up();
                return true;
            }

            if (waiter->schedule_reconnect(waiter->scheduler, waiter)) {
                return true;
            }

            waiter->client.store(nullptr, std::memory_order_release);
            waiter->needs_reconnect.store(false, std::memory_order_release);
            const auto prev = waiter->phase.exchange(Phase::kAssigned, std::memory_order_acq_rel);
            if (prev != Phase::kCancelled) {
                waker_copy.wake_up();
            }
        }

        if (!needs_reconnect) {
            m_idle_connections.fetch_add(1, std::memory_order_seq_cst);
            if (!m_idle_clients.enqueue(slot_client)) {
                m_idle_connections.fetch_sub(1, std::memory_order_seq_cst);
                recycle_disconnected(slot_client);
            }
        } else {
            return_disconnected_slot(slot_client);
        }
    }
    return false;
}

bool MysqlConnectionPool::fail_one_waiter()
{
    std::shared_ptr<detail::MysqlPoolWaiter> waiter;
    while (m_waiters.try_dequeue(waiter)) {
        m_waiter_count.fetch_sub(1, std::memory_order_seq_cst);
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
    m_idle_connections.fetch_add(1, std::memory_order_seq_cst);
    if (!m_idle_clients.enqueue(client)) {
        m_idle_connections.fetch_sub(1, std::memory_order_seq_cst);
        recycle_and_wake("Assigned fallback recycled MySQL slot to queued waiter");
        return;
    }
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
