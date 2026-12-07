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

bool try_fail_waiter(const std::shared_ptr<detail::PostgresPoolWaiter>& waiter) noexcept
{
    using Phase = galay::utils::detail::PoolWaiterPhase;
    if (waiter == nullptr || !try_claim_waiter(*waiter)) {
        return false;
    }
    waiter->client.store(nullptr, std::memory_order_release);
    waiter->needs_reconnect.store(false, std::memory_order_release);
    auto expected = waiter->phase.load(std::memory_order_acquire);
    while (expected == Phase::kSuspending || expected == Phase::kWaiting) {
        if (waiter->phase.compare_exchange_weak(
                expected,
                Phase::kAssigned,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            if (expected == Phase::kWaiting) {
                (void)waiter->waker.request_wake(); // Caller may have cancelled concurrently
            }
            return true;
        }
    }
    return false;
}

galay::kernel::Task<void> destroy_postgres_clients_on_owner(
    std::vector<std::unique_ptr<AsyncPostgresClient<>>> clients)
{
    clients.clear();
    co_return;
}

galay::kernel::Task<void> run_postgres_pool_reconnect(
    std::shared_ptr<detail::PostgresPoolSharedState> state,
    std::shared_ptr<detail::PostgresPoolWaiter> waiter)
{
    using Phase = galay::utils::detail::PoolWaiterPhase;
    if (state == nullptr || waiter == nullptr) {
        co_return;
    }

    Phase expected = Phase::kReconnecting;
    if (!waiter->phase.compare_exchange_strong(
            expected,
            Phase::kExecutingReconnect,
            std::memory_order_acq_rel,
            std::memory_order_acquire)) {
        if (auto* orphan = waiter->client.exchange(nullptr, std::memory_order_acq_rel);
            orphan != nullptr) {
            detail::PostgresPoolAwaitableTraits::on_connect_failure(state, orphan);
        }
        co_return;
    }

    AsyncPostgresClient<>* slot = waiter->client.exchange(nullptr, std::memory_order_acq_rel);
    if (slot == nullptr) {
        waiter->connect_error =
            PostgresError(PostgresErrorType::kInternal, "Missing PostgreSQL pool slot");
        Phase fin = Phase::kExecutingReconnect;
        if (waiter->phase.compare_exchange_strong(
                fin, Phase::kAssigned, std::memory_order_acq_rel, std::memory_order_acquire)) {
            (void)waiter->waker.request_wake(); // Caller may have cancelled concurrently
        }
        co_return;
    }

    if (state->is_closed()) {
        state->recycle_disconnected(slot);
        waiter->connect_error = PostgresError(
            PostgresErrorType::kConnectionClosed, "PostgreSQL connection pool is closed");
        Phase fin = Phase::kExecutingReconnect;
        if (waiter->phase.compare_exchange_strong(
                fin, Phase::kAssigned, std::memory_order_acq_rel, std::memory_order_acquire)) {
            (void)waiter->waker.request_wake(); // Caller may have cancelled concurrently
        }
        co_return;
    }

    state->prepare_slot_for_connect_on_owner(slot);
    auto connected = co_await slot->connect(state->postgres_config());
    if (!connected || !connected->has_value()) {
        PostgresError err = !connected
            ? std::move(connected.error())
            : PostgresError(PostgresErrorType::kInternal,
                            "Connect awaitable resumed without a final value");
        detail::PostgresPoolAwaitableTraits::on_connect_failure(state, slot);
        waiter->connect_error = std::move(err);
        waiter->needs_reconnect.store(false, std::memory_order_release);
        Phase fin = Phase::kExecutingReconnect;
        if (waiter->phase.compare_exchange_strong(
                fin, Phase::kAssigned, std::memory_order_acq_rel, std::memory_order_acquire)) {
            (void)waiter->waker.request_wake(); // Caller may have cancelled concurrently
        }
        co_return;
    }

    if (state->is_closed()) {
        state->recycle_disconnected(slot);
        waiter->connect_error = PostgresError(
            PostgresErrorType::kConnectionClosed,
            "PostgreSQL connection pool closed during connect");
        waiter->needs_reconnect.store(false, std::memory_order_release);
        Phase fin = Phase::kExecutingReconnect;
        if (waiter->phase.compare_exchange_strong(
                fin, Phase::kAssigned, std::memory_order_acq_rel, std::memory_order_acquire)) {
            (void)waiter->waker.request_wake(); // Caller may have cancelled concurrently
        }
        co_return;
    }

    waiter->needs_reconnect.store(false, std::memory_order_release);
    waiter->client.store(slot, std::memory_order_release);
    Phase fin = Phase::kExecutingReconnect;
    if (waiter->phase.compare_exchange_strong(
            fin, Phase::kAssigned, std::memory_order_acq_rel, std::memory_order_acquire)) {
        (void)waiter->waker.request_wake(); // Caller may have cancelled concurrently
        co_return;
    }

    if (auto* orphan = waiter->client.exchange(nullptr, std::memory_order_acq_rel);
        orphan != nullptr) {
        state->release(orphan);
    }
}

} // namespace

namespace detail
{

PostgresPoolWaiter::~PostgresPoolWaiter()
{
    waker.clear_waker();
    if (auto* orphan = client.exchange(nullptr, std::memory_order_acq_rel); orphan != nullptr) {
        if (pool_state != nullptr) {
            if (needs_reconnect.load(std::memory_order_acquire)) {
                pool_state->recycle_disconnected(orphan);
                if (pool_state->wake_one_waiter()) {
                    POSTGRES_LOG_TRACE("[pool]", "Reassigned orphaned PostgreSQL reconnect slot");
                }
            } else {
                pool_state->release(orphan);
            }
        }
    }
}

PostgresPoolSharedState::PostgresPoolSharedState(galay::kernel::IOScheduler* scheduler,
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
    , m_slot_dirty(m_max_connections > 0
                       ? std::make_unique<std::atomic<bool>[]>(m_max_connections)
                       : nullptr)
{
    for (size_t slot = 0; slot < m_max_connections; ++slot) {
        m_slot_ptrs[slot].store(nullptr, std::memory_order_relaxed);
        m_slot_dirty[slot].store(false, std::memory_order_relaxed);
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

PostgresPoolSharedState::~PostgresPoolSharedState()
{
    shutdown();
    bool has_live_clients = false;
    for (const auto& client : m_all_clients) {
        if (client != nullptr) {
            has_live_clients = true;
            break;
        }
    }
    if (has_live_clients &&
        m_scheduler != nullptr &&
        galay::kernel::detail::current_scheduler() != m_scheduler) {
        std::vector<std::unique_ptr<AsyncPostgresClient<>>> detached;
        detached.swap(m_all_clients);
        if (!galay::kernel::schedule_task(
                m_scheduler, destroy_postgres_clients_on_owner(std::move(detached)))) {
            // Scheduler is already stopped; safe to destroy inline on current thread.
        }
    }
}

void PostgresPoolSharedState::shutdown() noexcept
{
    m_closed.store(true, std::memory_order_release);

    std::shared_ptr<PostgresPoolWaiter> waiter;
    while (m_waiters.try_dequeue(waiter)) {
        m_waiter_count.fetch_sub(1, std::memory_order_seq_cst);
        if (try_fail_waiter(waiter)) {
            POSTGRES_LOG_TRACE("[pool]", "Cancelled queued PostgreSQL waiter on pool destruction");
        }
    }

    AsyncPostgresClient<>* client = nullptr;
    while (m_idle_clients.try_dequeue(client)) {
        m_idle_connections.fetch_sub(1, std::memory_order_seq_cst);
    }
    while (m_disconnected_clients.try_dequeue(client)) {
        m_disconnected_connections.fetch_sub(1, std::memory_order_seq_cst);
    }
}

bool PostgresPoolSharedState::is_on_owner_scheduler() const noexcept
{
    auto* cur = galay::kernel::detail::current_scheduler();
    return cur != nullptr && cur->type() == galay::kernel::kIOScheduler;
}

size_t PostgresPoolSharedState::find_slot_index(
    const AsyncPostgresClient<>* client) const noexcept
{
    if (client == nullptr || m_slot_ptrs == nullptr) {
        return m_max_connections;
    }
    for (size_t slot = 0; slot < m_max_connections; ++slot) {
        if (m_slot_ptrs[slot].load(std::memory_order_acquire) == client) {
            return slot;
        }
    }
    return m_max_connections;
}

void PostgresPoolSharedState::prepare_slot_for_connect_on_owner(AsyncPostgresClient<>* client)
{
    const size_t slot = find_slot_index(client);
    if (slot < m_max_connections &&
        m_slot_dirty[slot].exchange(false, std::memory_order_acq_rel)) {
        auto* cur = galay::kernel::detail::current_scheduler();
        auto* io_sched = (cur != nullptr && cur->type() == galay::kernel::kIOScheduler)
            ? static_cast<galay::kernel::IOScheduler*>(cur)
            : m_scheduler;
        *client = AsyncPostgresClient<>(io_sched, m_async_config);
    }
}

AsyncPostgresClient<>* PostgresPoolSharedState::try_acquire()
{
    if (is_closed()) {
        return nullptr;
    }
    AsyncPostgresClient<>* client = nullptr;
    while (m_idle_clients.try_dequeue(client)) {
        m_idle_connections.fetch_sub(1, std::memory_order_seq_cst);
        if (client == nullptr) {
            continue;
        }
        if (client->is_closed() ||
            client->transaction_status() != 'I' ||
            client->ring_buffer().readable() != 0 ||
            client->has_pending_large_frame()) {
            recycle_disconnected(client);
            continue;
        }
        return client;
    }
    return nullptr;
}

AsyncPostgresClient<>* PostgresPoolSharedState::create_client()
{
    if (is_closed()) {
        return nullptr;
    }
    AsyncPostgresClient<>* recycled = nullptr;
    if (m_disconnected_clients.try_dequeue(recycled)) {
        m_disconnected_connections.fetch_sub(1, std::memory_order_seq_cst);
        return recycled;
    }

    size_t count = m_total_connections.load(std::memory_order_acquire);
    while (count < m_max_connections) {
        if (m_total_connections.compare_exchange_weak(
                count, count + 1, std::memory_order_seq_cst, std::memory_order_acquire)) {
            auto client = std::make_unique<AsyncPostgresClient<>>(m_scheduler, m_async_config);
            auto* pointer = client.get();
            for (size_t slot = 0; slot < m_max_connections; ++slot) {
                AsyncPostgresClient<>* expected = nullptr;
                if (m_slot_ptrs[slot].compare_exchange_strong(
                        expected, pointer, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    m_slot_dirty[slot].store(false, std::memory_order_release);
                    m_all_clients[slot] = std::move(client);
                    return pointer;
                }
            }
            m_total_connections.fetch_sub(1, std::memory_order_seq_cst);
            return nullptr;
        }
    }
    return nullptr;
}

void PostgresPoolSharedState::return_disconnected_slot(AsyncPostgresClient<>* client)
{
    if (client == nullptr || is_closed()) {
        return;
    }
    m_disconnected_connections.fetch_add(1, std::memory_order_seq_cst);
    if (!m_disconnected_clients.enqueue(client)) {
        m_disconnected_connections.fetch_sub(1, std::memory_order_seq_cst);
        const size_t slot = find_slot_index(client);
        if (slot < m_max_connections) {
            if (is_on_owner_scheduler()) {
                m_all_clients[slot].reset();
                m_slot_dirty[slot].store(false, std::memory_order_release);
                m_slot_ptrs[slot].store(nullptr, std::memory_order_release);
                m_total_connections.fetch_sub(1, std::memory_order_seq_cst);
            } else {
                m_slot_dirty[slot].store(true, std::memory_order_release);
            }
        }
        if (!fail_one_waiter()) {
            POSTGRES_LOG_DEBUG(
                "[pool]", "Dropped unqueueable disconnected PostgreSQL slot with no active waiter");
        }
    }
}

void PostgresPoolSharedState::recycle_disconnected(AsyncPostgresClient<>* client)
{
    if (client == nullptr) {
        return;
    }
    const size_t slot = find_slot_index(client);
    if (is_on_owner_scheduler() && !client->has_in_flight_io()) {
        auto* cur = galay::kernel::detail::current_scheduler();
        auto* io_sched = (cur != nullptr && cur->type() == galay::kernel::kIOScheduler)
            ? static_cast<galay::kernel::IOScheduler*>(cur)
            : m_scheduler;
        *client = AsyncPostgresClient<>(io_sched, m_async_config);
        if (slot < m_max_connections) {
            m_slot_dirty[slot].store(false, std::memory_order_release);
        }
    } else {
        client->set_closed(true);
        if (slot < m_max_connections) {
            m_slot_dirty[slot].store(true, std::memory_order_release);
        }
    }
    if (!is_closed()) {
        return_disconnected_slot(client);
    }
}

bool PostgresPoolSharedState::has_available_slot() const noexcept
{
    if (is_closed()) {
        return false;
    }
    return m_idle_connections.load(std::memory_order_seq_cst) > 0 ||
           m_disconnected_connections.load(std::memory_order_seq_cst) > 0 ||
           m_disconnected_clients.size_approx() > 0 ||
           m_total_connections.load(std::memory_order_seq_cst) < m_max_connections;
}

bool PostgresPoolSharedState::enqueue_waiter(std::shared_ptr<PostgresPoolWaiter> waiter)
{
    if (waiter == nullptr || is_closed()) {
        return false;
    }
    m_waiter_count.fetch_add(1, std::memory_order_seq_cst);
    if (!m_waiters.enqueue(std::move(waiter))) {
        m_waiter_count.fetch_sub(1, std::memory_order_seq_cst);
        return false;
    }
    return true;
}

bool PostgresPoolSharedState::dispatch_waiter_reconnect(
    std::shared_ptr<PostgresPoolWaiter> waiter)
{
    if (waiter == nullptr || is_closed()) {
        return false;
    }
    galay::kernel::IOScheduler* target_sched =
        waiter->fallback_io_scheduler != nullptr ? waiter->fallback_io_scheduler : m_scheduler;
    if (target_sched == nullptr) {
        return false;
    }
    return galay::kernel::schedule_task(
        target_sched, run_postgres_pool_reconnect(shared_from_this(), std::move(waiter)));
}

bool PostgresPoolSharedState::wake_one_waiter()
{
    using Phase = galay::utils::detail::PoolWaiterPhase;
    if (is_closed()) {
        return false;
    }
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (m_waiter_count.load(std::memory_order_seq_cst) == 0) {
            return false;
        }

        bool needs_reconnect = false;
        AsyncPostgresClient<>* slot_client = try_acquire();
        if (slot_client == nullptr) {
            slot_client = create_client();
            if (slot_client == nullptr) {
                return false;
            }
            needs_reconnect = true;
        }

        std::shared_ptr<PostgresPoolWaiter> waiter;
        while (m_waiters.try_dequeue(waiter)) {
            m_waiter_count.fetch_sub(1, std::memory_order_seq_cst);
            if (waiter == nullptr || !try_claim_waiter(*waiter)) {
                continue;
            }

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
                (void)waiter->waker.request_wake(); // Caller may have cancelled concurrently
                return true;
            }

            if (dispatch_waiter_reconnect(waiter)) {
                return true;
            }

            if (auto* reclaimed = waiter->client.exchange(nullptr, std::memory_order_acq_rel);
                reclaimed != nullptr) {
                slot_client = reclaimed;
            }
            waiter->needs_reconnect.store(false, std::memory_order_release);
            waiter->connect_error = PostgresError(
                PostgresErrorType::kInternal, "Failed to schedule PostgreSQL pool reconnect");
            const auto prev = waiter->phase.exchange(Phase::kAssigned, std::memory_order_acq_rel);
            if (prev != Phase::kCancelled) {
                (void)waiter->waker.request_wake(); // Caller may have cancelled concurrently
            }
        }

        if (!needs_reconnect) {
            if (is_closed()) {
                recycle_disconnected(slot_client);
            } else {
                m_idle_connections.fetch_add(1, std::memory_order_seq_cst);
                if (!m_idle_clients.enqueue(slot_client)) {
                    m_idle_connections.fetch_sub(1, std::memory_order_seq_cst);
                    recycle_disconnected(slot_client);
                }
            }
        } else {
            return_disconnected_slot(slot_client);
        }
    }
    return false;
}

bool PostgresPoolSharedState::fail_one_waiter()
{
    std::shared_ptr<PostgresPoolWaiter> waiter;
    while (m_waiters.try_dequeue(waiter)) {
        m_waiter_count.fetch_sub(1, std::memory_order_seq_cst);
        if (try_fail_waiter(waiter)) {
            return true;
        }
    }
    return false;
}

void PostgresPoolSharedState::release(AsyncPostgresClient<>* client)
{
    if (client == nullptr) {
        return;
    }
    if (is_closed()) {
        recycle_disconnected(client);
        return;
    }
    auto recycle_and_wake = [this, client](const char* msg) {
        recycle_disconnected(client);
        if (wake_one_waiter()) {
            POSTGRES_LOG_TRACE("[pool]", "{}", msg);
        }
    };
    if (client->is_closed() ||
        client->transaction_status() != 'I' ||
        client->ring_buffer().readable() != 0 ||
        client->has_pending_large_frame() ||
        client->has_in_flight_io()) {
        recycle_and_wake("Assigned recycled PostgreSQL slot to queued waiter");
        return;
    }
    m_idle_connections.fetch_add(1, std::memory_order_seq_cst);
    if (!m_idle_clients.enqueue(client)) {
        m_idle_connections.fetch_sub(1, std::memory_order_seq_cst);
        recycle_and_wake("Assigned fallback recycled PostgreSQL slot to queued waiter");
        return;
    }
    if (wake_one_waiter()) {
        POSTGRES_LOG_TRACE("[pool]", "Woke queued PostgreSQL waiter with idle connection");
    }
}

} // namespace detail

PostgresPoolLease::PostgresPoolLease(
    std::shared_ptr<detail::PostgresPoolSharedState> pool_state,
    AsyncPostgresClient<>* client) noexcept
    : m_pool_state(std::move(pool_state))
    , m_client(client)
{
}

PostgresPoolLease::PostgresPoolLease(PostgresPoolLease&& other) noexcept
    : m_pool_state(std::move(other.m_pool_state))
    , m_client(std::exchange(other.m_client, nullptr))
{
}

PostgresPoolLease& PostgresPoolLease::operator=(PostgresPoolLease&& other) noexcept
{
    if (this != &other) {
        release();
        m_pool_state = std::move(other.m_pool_state);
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
    auto state = std::move(m_pool_state);
    auto* client = std::exchange(m_client, nullptr);
    if (state != nullptr && client != nullptr) {
        state->release(client);
    }
}

AsyncPostgresClient<>* PostgresPoolLease::dismiss() noexcept
{
    m_pool_state.reset();
    return std::exchange(m_client, nullptr);
}

PostgresConnectionPool::PostgresConnectionPool(galay::kernel::IOScheduler* scheduler,
                                               PostgresConnectionPoolConfig config)
    : m_state(std::make_shared<detail::PostgresPoolSharedState>(scheduler, std::move(config)))
{
}

PostgresConnectionPool::~PostgresConnectionPool()
{
    if (m_state != nullptr) {
        m_state->shutdown();
    }
}

void PostgresConnectionPool::release(AsyncPostgresClient<>* client)
{
    if (m_state != nullptr) {
        m_state->release(client);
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
