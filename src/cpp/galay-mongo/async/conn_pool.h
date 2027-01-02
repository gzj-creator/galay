/**
 * @file conn_pool.h
 * @brief 无锁异步 MongoDB 连接池（MongoConnectionPool / MongoConnectionLease）
 * @author galay-mongo
 * @version 1.0.0
 *
 * @details 基于无锁许可控制器（AsyncWaiter + ConcurrentQueue）实现：
 * - 零阻塞锁、零异常；
 * - 支持 wait_queue_timeout 排队超时与 max_idle_time 空闲连接淘汰；
 * - 跨调度器关闭自动投递回 m_scheduler，确保信号量许可与连接槽位零泄漏。
 */

#ifndef GALAY_MONGO_ASYNC_CONN_POOL_H
#define GALAY_MONGO_ASYNC_CONN_POOL_H

#include "client.h"
#include "../../galay-kernel/async/async_waiter.h"

#include <atomic>
#include <chrono>
#include <galay/thirdparty/concurrentqueue/moodycamel/concurrentqueue.h>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <memory>
#include <utility>
#include <vector>

namespace galay::mongo
{

namespace detail
{

enum class PoolPermitOutcome : uint8_t
{
    kGranted,
    kClosed,
    kOutOfMemory,
};

struct PoolPermitWaiterSlot
{
    static constexpr uint8_t kPending = 0;
    static constexpr uint8_t kGranted = 1;
    static constexpr uint8_t kCancelled = 2;
    static constexpr uint8_t kClosed = 3;
    static constexpr uint8_t kOutOfMemory = 4;

    galay::kernel::AsyncWaiter<PoolPermitOutcome> waiter;
    std::atomic<uint8_t> claim_state{kPending};
};

class PoolPermitController
{
public:
    explicit PoolPermitController(size_t initial_permits) noexcept
        : m_available(initial_permits == 0 ? 1 : initial_permits)
    {
    }

    PoolPermitController(const PoolPermitController&) = delete;
    PoolPermitController& operator=(const PoolPermitController&) = delete;

    [[nodiscard]] bool is_closed() const noexcept
    {
        return m_closed.load(std::memory_order_acquire);
    }

    [[nodiscard]] size_t available_permits() const noexcept
    {
        if (m_closed.load(std::memory_order_acquire)) {
            return 0;
        }
        return m_available.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool try_acquire() noexcept
    {
        return m_waiter_count.load(std::memory_order_seq_cst) == 0 && take_permit();
    }

    void enqueue_waiter(const std::shared_ptr<PoolPermitWaiterSlot>& slot) noexcept
    {
        m_waiter_count.fetch_add(1, std::memory_order_seq_cst);
        bool enqueued = false;
        try {
            enqueued = m_incoming.enqueue(slot);
        } catch (...) {
            enqueued = false;
        }
        if (!enqueued) {
            m_waiter_count.fetch_sub(1, std::memory_order_seq_cst);
            const bool closed = is_closed();
            uint8_t expected = PoolPermitWaiterSlot::kPending;
            const uint8_t claim =
                closed ? PoolPermitWaiterSlot::kClosed : PoolPermitWaiterSlot::kOutOfMemory;
            if (slot->claim_state.compare_exchange_strong(
                    expected, claim, std::memory_order_acq_rel)) {
                const auto outcome =
                    closed ? PoolPermitOutcome::kClosed : PoolPermitOutcome::kOutOfMemory;
                if (!slot->waiter.notify(outcome)) {
                    MONGO_LOG_DEBUG("[pool]", "failed to notify rejected waiter");
                }
            }
            return;
        }
        request_pump();
    }

    void release_permit() noexcept
    {
        if (is_closed()) return;
        m_available.fetch_add(1, std::memory_order_seq_cst);
        if (m_waiter_count.load(std::memory_order_seq_cst) > 0) {
            request_pump();
        }
    }

    void cancel_waiter(PoolPermitWaiterSlot& slot) noexcept
    {
        uint8_t expected = PoolPermitWaiterSlot::kPending;
        if (slot.claim_state.compare_exchange_strong(
                expected, PoolPermitWaiterSlot::kCancelled, std::memory_order_acq_rel)) {
            m_cancelled.fetch_add(1, std::memory_order_release);
            request_pump();
        } else if (expected == PoolPermitWaiterSlot::kGranted) {
            release_permit();
        }
    }

    void close() noexcept
    {
        m_closed.store(true, std::memory_order_seq_cst);
        request_pump();
    }

private:
    [[nodiscard]] bool take_permit() noexcept
    {
        if (m_closed.load(std::memory_order_acquire)) {
            return false;
        }
        // Pair with release_permit's count check to avoid missing a concurrent release.
        size_t cur = m_available.load(std::memory_order_seq_cst);
        while (cur > 0) {
            if (m_available.compare_exchange_weak(
                    cur,
                    cur - 1,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                if (m_closed.load(std::memory_order_acquire)) {
                    m_available.fetch_add(1, std::memory_order_acq_rel);
                    return false;
                }
                return true;
            }
        }
        return false;
    }

    // Only the first requester touches the FIFO. Concurrent or inline notifications
    // publish another pass without waiting for the current owner to return.
    void request_pump() noexcept
    {
        if (m_work.fetch_add(1, std::memory_order_acq_rel) != 0) return;
        size_t work = 1;
        do {
            pump_waiters();
            const auto requested = m_work.fetch_sub(work, std::memory_order_acq_rel);
            work = requested - work;
        } while (work != 0);
    }

    void pump_waiters() noexcept
    {
        const size_t cancelled = m_cancelled.load(std::memory_order_acquire);
        std::shared_ptr<PoolPermitWaiterSlot> slot;
        // Give existing waiters a turn even while producers continuously enqueue.
        constexpr size_t kIncomingBatch = 64;
        size_t received = 0;
        while (received < kIncomingBatch && m_incoming.try_dequeue(slot)) {
            ++received;
            // A previous pass may already have counted this cancellation during compaction.
            if (slot->claim_state.load(std::memory_order_acquire) == PoolPermitWaiterSlot::kCancelled) {
                m_waiter_count.fetch_sub(1, std::memory_order_seq_cst);
            } else {
                try {
                    m_pending.push_back(slot);
                    slot.reset();
                } catch (...) {
                    m_waiter_count.fetch_sub(1, std::memory_order_seq_cst);
                    const bool closed = is_closed();
                    uint8_t expected = PoolPermitWaiterSlot::kPending;
                    const uint8_t claim =
                        closed ? PoolPermitWaiterSlot::kClosed : PoolPermitWaiterSlot::kOutOfMemory;
                    if (slot->claim_state.compare_exchange_strong(
                            expected, claim, std::memory_order_acq_rel)) {
                        const auto outcome =
                            closed ? PoolPermitOutcome::kClosed : PoolPermitOutcome::kOutOfMemory;
                        if (!slot->waiter.notify(outcome)) {
                            MONGO_LOG_DEBUG("[pool]", "failed to notify OOM waiter");
                        }
                    }
                    slot.reset();
                }
            }
        }
        if (received == kIncomingBatch) {
            // Enqueue notifications may have been coalesced into the current pass.
            m_work.fetch_add(1, std::memory_order_relaxed);
        }

        // Amortize compaction behind long-lived waiters, even without a release.
        if (cancelled > 0 && cancelled >= (m_pending.size() + 1) / 2) {
            m_cancelled.fetch_sub(cancelled, std::memory_order_relaxed);
            const auto removed = std::erase_if(m_pending, [](const auto& waiter) {
                return waiter->claim_state.load(std::memory_order_acquire) == PoolPermitWaiterSlot::kCancelled;
            });
            m_waiter_count.fetch_sub(removed, std::memory_order_seq_cst);
        }

        while (!m_pending.empty()) {
            auto& front = m_pending.front();
            if (front->claim_state.load(std::memory_order_acquire) == PoolPermitWaiterSlot::kCancelled) {
                m_pending.pop_front();
                m_waiter_count.fetch_sub(1, std::memory_order_seq_cst);
                continue;
            }
            const bool granted = take_permit();
            if (!granted && !is_closed()) break;
            slot = std::move(front);
            m_pending.pop_front();
            m_waiter_count.fetch_sub(1, std::memory_order_seq_cst);
            uint8_t expected = PoolPermitWaiterSlot::kPending;
            const auto claim = granted ? PoolPermitWaiterSlot::kGranted : PoolPermitWaiterSlot::kClosed;
            if (!slot->claim_state.compare_exchange_strong(expected, claim, std::memory_order_acq_rel)) {
                if (granted) m_available.fetch_add(1, std::memory_order_seq_cst);
                continue;
            }
            const auto outcome = granted ? PoolPermitOutcome::kGranted : PoolPermitOutcome::kClosed;
            if (!slot->waiter.notify(outcome)) {
                MONGO_LOG_DEBUG("[pool]", "failed to notify claimed waiter");
            }
        }
    }

    std::atomic<size_t> m_available{1};
    std::atomic<size_t> m_waiter_count{0};
    std::atomic<size_t> m_cancelled{0};
    std::atomic<size_t> m_work{0};
    std::atomic<bool> m_closed{false};
    moodycamel::ConcurrentQueue<std::shared_ptr<PoolPermitWaiterSlot>> m_incoming;
    std::deque<std::shared_ptr<PoolPermitWaiterSlot>> m_pending;
};

class MongoPoolPermitGuard
{
public:
    MongoPoolPermitGuard() noexcept = default;
    explicit MongoPoolPermitGuard(std::shared_ptr<PoolPermitController> controller) noexcept
        : m_controller(std::move(controller))
    {
    }

    MongoPoolPermitGuard(const MongoPoolPermitGuard&) = delete;
    MongoPoolPermitGuard& operator=(const MongoPoolPermitGuard&) = delete;

    MongoPoolPermitGuard(MongoPoolPermitGuard&& other) noexcept
        : m_controller(std::move(other.m_controller))
    {
    }

    MongoPoolPermitGuard& operator=(MongoPoolPermitGuard&& other) noexcept
    {
        if (this != &other) {
            release();
            m_controller = std::move(other.m_controller);
        }
        return *this;
    }

    ~MongoPoolPermitGuard() noexcept
    {
        release();
    }

    void release() noexcept
    {
        if (m_controller != nullptr) {
            auto controller = std::move(m_controller);
            controller->release_permit();
        }
    }

    [[nodiscard]] bool owns_permit() const noexcept { return m_controller != nullptr; }
    explicit operator bool() const noexcept { return owns_permit(); }

private:
    std::shared_ptr<PoolPermitController> m_controller;
};

struct WaiterSlotClaimCleanup
{
    std::shared_ptr<PoolPermitController> controller;
    std::shared_ptr<PoolPermitWaiterSlot> slot;
    bool transferred = false;

    ~WaiterSlotClaimCleanup() noexcept
    {
        if (!transferred && controller && slot) {
            controller->cancel_waiter(*slot);
        }
    }
};

} // namespace detail

struct MongoConnectionPoolConfig
{
    static constexpr size_t kDefaultMaxConnections = 16;

    MongoConfig mongo;
    AsyncMongoConfig async_config;
    size_t max_connections = 0;
};

namespace detail { class MongoPoolSharedState; }

class MongoConnectionLease
{
public:
    MongoConnectionLease() noexcept = default;
    MongoConnectionLease(std::shared_ptr<detail::MongoPoolSharedState> pool,
                         std::shared_ptr<AsyncMongoClient> client,
                         detail::MongoPoolPermitGuard permit) noexcept
        : m_pool(std::move(pool))
        , m_client(std::move(client))
        , m_permit(std::move(permit))
    {
    }

    MongoConnectionLease(const MongoConnectionLease&) = delete;
    MongoConnectionLease& operator=(const MongoConnectionLease&) = delete;

    MongoConnectionLease(MongoConnectionLease&& other) noexcept
        : m_pool(std::exchange(other.m_pool, nullptr))
        , m_client(std::move(other.m_client))
        , m_permit(std::move(other.m_permit))
        , m_broken(std::exchange(other.m_broken, false))
    {
    }

    MongoConnectionLease& operator=(MongoConnectionLease&& other) noexcept
    {
        if (this != &other) {
            release();
            m_pool = std::exchange(other.m_pool, nullptr);
            m_client = std::move(other.m_client);
            m_permit = std::move(other.m_permit);
            m_broken = std::exchange(other.m_broken, false);
        }
        return *this;
    }

    ~MongoConnectionLease()
    {
        release();
    }

    AsyncMongoClient* get() noexcept { return m_client.get(); }
    const AsyncMongoClient* get() const noexcept { return m_client.get(); }
    AsyncMongoClient* operator->() noexcept { return m_client.get(); }
    const AsyncMongoClient* operator->() const noexcept { return m_client.get(); }
    AsyncMongoClient& operator*() noexcept { return *m_client; }

    void mark_broken() noexcept { m_broken = true; }
    [[nodiscard]] bool valid() const noexcept { return m_client != nullptr; }

    void release() noexcept;

private:
    std::shared_ptr<detail::MongoPoolSharedState> m_pool;
    std::shared_ptr<AsyncMongoClient> m_client;
    detail::MongoPoolPermitGuard m_permit;
    bool m_broken = false;
};

namespace detail {

class MongoPoolSharedState
{
public:
    MongoPoolSharedState(IOScheduler* scheduler, MongoConnectionPoolConfig config)
        : m_scheduler(scheduler)
        , m_config(std::move(config))
        , m_permits(std::make_shared<detail::PoolPermitController>(
              resolve_max_connections(m_config)))
    {
    }

    static Task<std::expected<MongoConnectionLease, MongoError>> acquire(
        std::shared_ptr<MongoPoolSharedState> pool)
    {
        if (pool == nullptr) {
            co_return std::unexpected(MongoError(MongoErrorType::kInternal,
                                                 "pool uninitialized"));
        }
        if (pool->m_closed.load(std::memory_order_acquire)) {
            co_return std::unexpected(MongoError(MongoErrorType::kConnectionClosed,
                                                 "MongoConnectionPool is closed"));
        }
        if (pool->m_scheduler == nullptr) {
            co_return std::unexpected(MongoError(MongoErrorType::kInvalidParam,
                                                 "MongoConnectionPool requires a valid IOScheduler"));
        }

        detail::MongoPoolPermitGuard permit;
        if (pool->m_permits->try_acquire()) {
            permit = detail::MongoPoolPermitGuard(pool->m_permits);
        } else {
            if (pool->m_closed.load(std::memory_order_acquire) || pool->m_permits->is_closed()) {
                co_return std::unexpected(MongoError(MongoErrorType::kConnectionClosed,
                                                     "MongoConnectionPool is closed"));
            }
            const auto wait_timeout = pool->m_config.mongo.pool.wait_queue_timeout;
            if (wait_timeout == std::chrono::milliseconds(0)) {
                co_return std::unexpected(MongoError(
                    MongoErrorType::kTimeout,
                    "Timed out waiting for MongoDB connection from pool"));
            }

            std::shared_ptr<detail::PoolPermitWaiterSlot> slot;
            try {
                slot = std::make_shared<detail::PoolPermitWaiterSlot>();
            } catch (...) {
                co_return std::unexpected(MongoError(MongoErrorType::kInternal, "out of memory"));
            }
            detail::WaiterSlotClaimCleanup slot_cleanup{pool->m_permits, slot, false};
            pool->m_permits->enqueue_waiter(slot);

            std::expected<detail::PoolPermitOutcome, IOError> wait_res =
                (wait_timeout > std::chrono::milliseconds(0))
                    ? co_await slot->waiter.wait().timeout(wait_timeout)
                    : co_await slot->waiter.wait();

            if (pool->m_closed.load(std::memory_order_acquire) ||
                (wait_res && *wait_res == detail::PoolPermitOutcome::kClosed)) {
                co_return std::unexpected(MongoError(MongoErrorType::kConnectionClosed,
                                                     "MongoConnectionPool is closed"));
            }
            if (wait_res && *wait_res == detail::PoolPermitOutcome::kOutOfMemory) {
                co_return std::unexpected(MongoError(MongoErrorType::kInternal, "out of memory"));
            }
            if (!wait_res) {
                const auto err_code = wait_res.error().code();
                if (IOError::contains(err_code, galay::kernel::kTimeout)) {
                    co_return std::unexpected(MongoError(
                        MongoErrorType::kTimeout,
                        "Timed out waiting for MongoDB connection from pool"));
                }
                if (IOError::contains(err_code, galay::kernel::kDisconnectError) ||
                    IOError::contains(err_code, galay::kernel::kClosed)) {
                    co_return std::unexpected(MongoError(
                        MongoErrorType::kConnectionClosed,
                        "MongoConnectionPool is closed"));
                }
                try {
                    co_return std::unexpected(MongoError(
                        MongoErrorType::kInternal, wait_res.error().message()));
                } catch (...) {
                    co_return std::unexpected(MongoError(
                        MongoErrorType::kInternal, "internal error"));
                }
            }
            slot_cleanup.transferred = true;
            permit = detail::MongoPoolPermitGuard(pool->m_permits);
        }

        if (!permit || pool->m_closed.load(std::memory_order_acquire)) {
            co_return std::unexpected(MongoError(MongoErrorType::kConnectionClosed,
                                                 "MongoConnectionPool is closed"));
        }

        const auto now = std::chrono::steady_clock::now();
        IdleEntry entry;
        while (pool->m_idle.try_dequeue(entry)) {
            pool->m_idle_count.fetch_sub(1, std::memory_order_acq_rel);
            auto client = std::move(entry.client);
            if (pool->m_closed.load(std::memory_order_acquire)) {
                if (client && !client->is_closed()) {
                    auto close_res = co_await client->close();
                    if (!close_res) {
                        MONGO_LOG_DEBUG("[pool]", "close idle client on closed pool failed");
                    }
                }
                co_return std::unexpected(MongoError(MongoErrorType::kConnectionClosed,
                                                     "MongoConnectionPool is closed"));
            }
            if (!client || client->is_closed()) {
                continue;
            }
            if (is_client_dirty(*client) || pool->is_idle_expired(entry.idle_since, now)) {
                auto close_res = co_await client->close();
                if (!close_res) {
                    MONGO_LOG_DEBUG("[pool]", "close expired or dirty idle client failed");
                }
                continue;
            }
            co_return MongoConnectionLease(std::move(pool), std::move(client), std::move(permit));
        }

        std::shared_ptr<AsyncMongoClient> fresh;
        try {
            fresh = std::make_shared<AsyncMongoClient>(
                pool->m_scheduler, pool->m_config.async_config);
        } catch (...) {
            co_return std::unexpected(MongoError(MongoErrorType::kInternal, "out of memory"));
        }
        auto conn_res = co_await fresh->connect(pool->m_config.mongo);
        if (!conn_res) {
            co_return std::unexpected(MongoError(MongoErrorType::kConnection,
                                                 std::string(conn_res.error().message())));
        }
        if (!conn_res.value()) {
            co_return std::unexpected(conn_res.value().error());
        }
        if (pool->m_closed.load(std::memory_order_acquire)) {
            auto close_res = co_await fresh->close();
            if (!close_res) {
                MONGO_LOG_DEBUG("[pool]", "close fresh client after pool close failed");
            }
            co_return std::unexpected(MongoError(MongoErrorType::kConnectionClosed,
                                                 "MongoConnectionPool is closed"));
        }
        co_return MongoConnectionLease(std::move(pool), std::move(fresh), std::move(permit));
    }

    void return_connection(std::shared_ptr<AsyncMongoClient> client, bool broken) noexcept
    {
        if (!client) {
            return;
        }
        if (broken ||
            client->is_closed() ||
            is_client_dirty(*client) ||
            m_closed.load(std::memory_order_acquire) ||
            m_config.mongo.pool.max_idle_time == std::chrono::milliseconds(0)) {
            retire_client_safely(std::move(client));
            return;
        }

        const auto now = std::chrono::steady_clock::now();
        m_idle_count.fetch_add(1, std::memory_order_acq_rel);
        bool enqueued = false;
        try {
            enqueued = m_idle.enqueue(IdleEntry{client, now});
        } catch (...) {
            enqueued = false;
        }
        if (!enqueued) {
            m_idle_count.fetch_sub(1, std::memory_order_acq_rel);
            retire_client_safely(std::move(client));
            return;
        }
        client.reset();

        if (m_closed.load(std::memory_order_seq_cst)) {
            IdleEntry drained;
            while (m_idle.try_dequeue(drained)) {
                m_idle_count.fetch_sub(1, std::memory_order_acq_rel);
                if (drained.client) {
                    retire_client_safely(std::move(drained.client));
                }
            }
        }
    }

    static Task<size_t> evict_expired_idle(std::shared_ptr<MongoPoolSharedState> pool)
    {
        if (pool == nullptr) {
            co_return 0;
        }
        const auto now = std::chrono::steady_clock::now();
        const size_t scan_budget = pool->m_idle_count.load(std::memory_order_acquire);
        std::vector<std::shared_ptr<AsyncMongoClient>> expired;
        size_t evicted_count = 0;

        for (size_t scanned = 0; scanned < scan_budget; ++scanned) {
            IdleEntry entry;
            if (!pool->m_idle.try_dequeue(entry)) {
                break;
            }
            pool->m_idle_count.fetch_sub(1, std::memory_order_acq_rel);
            if (!entry.client) {
                continue;
            }
            if (entry.client->is_closed()) {
                retire_client_safely(std::move(entry.client));
                continue;
            }
            if (pool->m_closed.load(std::memory_order_acquire) ||
                is_client_dirty(*entry.client) ||
                pool->is_idle_expired(entry.idle_since, now)) {
                auto client_ptr = std::move(entry.client);
                try {
                    expired.push_back(client_ptr);
                    client_ptr.reset();
                } catch (...) {
                    retire_client_safely(std::move(client_ptr));
                    ++evicted_count;
                }
                continue;
            }

            pool->m_idle_count.fetch_add(1, std::memory_order_acq_rel);
            bool reenqueued = false;
            try {
                reenqueued = pool->m_idle.enqueue(entry);
            } catch (...) {
                reenqueued = false;
            }
            if (!reenqueued) {
                pool->m_idle_count.fetch_sub(1, std::memory_order_acq_rel);
                retire_client_safely(std::move(entry.client));
                continue;
            }
            entry.client.reset();

            if (pool->m_closed.load(std::memory_order_seq_cst)) {
                IdleEntry drained;
                while (pool->m_idle.try_dequeue(drained)) {
                    pool->m_idle_count.fetch_sub(1, std::memory_order_acq_rel);
                    if (drained.client) {
                        auto client_ptr = std::move(drained.client);
                        try {
                            expired.push_back(client_ptr);
                            client_ptr.reset();
                        } catch (...) {
                            retire_client_safely(std::move(client_ptr));
                            ++evicted_count;
                        }
                    }
                }
                break;
            }
        }

        for (auto& dead : expired) {
            if (dead && !dead->is_closed()) {
                auto close_res = co_await dead->close();
                if (!close_res) {
                    MONGO_LOG_DEBUG("[pool]", "close evicted idle client failed");
                }
            }
            ++evicted_count;
        }
        co_return evicted_count;
    }

    void stop_admission() noexcept
    {
        m_closed.store(true, std::memory_order_seq_cst);
        m_permits->close();
    }

    void shutdown_detached() noexcept
    {
        stop_admission();
        IdleEntry entry;
        while (m_idle.try_dequeue(entry)) {
            m_idle_count.fetch_sub(1, std::memory_order_acq_rel);
            if (entry.client) {
                retire_client_safely(std::move(entry.client));
            }
        }
    }

    static Task<void> close(std::shared_ptr<MongoPoolSharedState> pool)
    {
        if (pool == nullptr) {
            co_return;
        }
        pool->stop_admission();
        IdleEntry entry;
        while (pool->m_idle.try_dequeue(entry)) {
            pool->m_idle_count.fetch_sub(1, std::memory_order_acq_rel);
            if (entry.client && !entry.client->is_closed()) {
                auto close_res = co_await entry.client->close();
                if (!close_res) {
                    MONGO_LOG_DEBUG("[pool]", "close idle client failed");
                }
            }
        }
        co_return;
    }

    [[nodiscard]] size_t idle_count() const noexcept
    {
        return m_idle_count.load(std::memory_order_acquire);
    }

    [[nodiscard]] size_t available_permits() const noexcept
    {
        return m_permits->available_permits();
    }

private:
    struct IdleEntry
    {
        std::shared_ptr<AsyncMongoClient> client;
        std::chrono::steady_clock::time_point idle_since{};
    };

    static size_t resolve_max_connections(const MongoConnectionPoolConfig& config) noexcept
    {
        if (config.max_connections > 0) {
            return config.max_connections;
        }
        if (config.mongo.pool.max_size > 0) {
            return config.mongo.pool.max_size;
        }
        return MongoConnectionPoolConfig::kDefaultMaxConnections;
    }

    [[nodiscard]] bool is_idle_expired(
        std::chrono::steady_clock::time_point idle_since,
        std::chrono::steady_clock::time_point now) const noexcept
    {
        const auto max_idle = m_config.mongo.pool.max_idle_time;
        if (max_idle < std::chrono::milliseconds(0)) {
            return false;
        }
        return (now - idle_since) >= max_idle;
    }

    static bool is_client_dirty(const AsyncMongoClient& client) noexcept
    {
        const auto& session = client.m_session;
        if (session == nullptr) {
            return true;
        }
        if (session->protocol_dirty.load(std::memory_order_acquire)) {
            return true;
        }
        auto* owner = session->scheduler.load(std::memory_order_acquire);
        if (owner != nullptr && owner == galay::kernel::detail::current_scheduler()) {
            return session->ring_buffer.readable() > 0;
        }
        return false;
    }

    static void retire_client_safely(std::shared_ptr<AsyncMongoClient> client) noexcept
    {
        if (client && !client->is_closed()) {
            client->close_detached();
        }
    }

    IOScheduler* m_scheduler = nullptr;
    MongoConnectionPoolConfig m_config;
    std::shared_ptr<detail::PoolPermitController> m_permits;
    moodycamel::ConcurrentQueue<IdleEntry> m_idle;
    std::atomic<size_t> m_idle_count{0};
    std::atomic<bool> m_closed{false};
};

} // namespace detail

class MongoConnectionPool
{
public:
    MongoConnectionPool(IOScheduler* scheduler, MongoConnectionPoolConfig config)
        : m_state(nullptr)
    {
        try {
            m_state = std::make_shared<detail::MongoPoolSharedState>(scheduler, std::move(config));
        } catch (...) {
            m_state.reset();
        }
    }

    MongoConnectionPool(const MongoConnectionPool&) = delete;
    MongoConnectionPool& operator=(const MongoConnectionPool&) = delete;
    ~MongoConnectionPool()
    {
        if (m_state) {
            m_state->shutdown_detached();
        }
    }

    // Copy the state before initial_suspend. A queued operation may outlive the handle.
    Task<std::expected<MongoConnectionLease, MongoError>> acquire()
    {
        return detail::MongoPoolSharedState::acquire(m_state);
    }

    Task<size_t> evict_expired_idle() { return detail::MongoPoolSharedState::evict_expired_idle(m_state); }
    Task<void> close() { return detail::MongoPoolSharedState::close(m_state); }
    [[nodiscard]] size_t idle_count() const noexcept { return m_state ? m_state->idle_count() : 0; }
    [[nodiscard]] size_t available_permits() const noexcept
    {
        return m_state ? m_state->available_permits() : 0;
    }

private:
    std::shared_ptr<detail::MongoPoolSharedState> m_state;
};

inline void MongoConnectionLease::release() noexcept
{
    if (m_pool != nullptr && m_client != nullptr) {
        auto pool = std::move(m_pool);
        auto client = std::move(m_client);
        const bool broken = std::exchange(m_broken, false);
        pool->return_connection(std::move(client), broken);
    }
    m_permit.release();
}

} // namespace galay::mongo

#endif // GALAY_MONGO_ASYNC_CONN_POOL_H
