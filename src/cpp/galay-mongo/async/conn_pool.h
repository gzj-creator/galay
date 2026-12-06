/**
 * @file conn_pool.h
 * @brief 无锁异步 MongoDB 连接池（MongoConnectionPool / MongoConnectionLease）
 * @author galay-mongo
 * @version 1.0.0
 *
 * @details 基于 AsyncSemaphore 与无锁 ConcurrentQueue 实现：
 * - 零阻塞锁、零异常；
 * - 租约 RAII 自动归还健康连接或淘汰断连连接，确保信号量许可与连接槽位零泄漏。
 */

#ifndef GALAY_MONGO_ASYNC_CONN_POOL_H
#define GALAY_MONGO_ASYNC_CONN_POOL_H

#include "client.h"
#include "../../galay-kernel/async/async_semaphore.h"

#include <atomic>
#include <galay/thirdparty/concurrentqueue/moodycamel/concurrentqueue.h>
#include <cstddef>
#include <expected>
#include <memory>
#include <utility>

namespace galay::mongo
{

struct MongoConnectionPoolConfig
{
    MongoConfig mongo;
    AsyncMongoConfig async_config;
    size_t max_connections = 16;
};

class MongoConnectionPool;

class MongoConnectionLease
{
public:
    MongoConnectionLease() noexcept = default;
    MongoConnectionLease(MongoConnectionPool* pool,
                         std::shared_ptr<AsyncMongoClient> client,
                         galay::kernel::AsyncSemaphoreGuard permit) noexcept
        : m_pool(pool)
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
    MongoConnectionPool* m_pool = nullptr;
    std::shared_ptr<AsyncMongoClient> m_client;
    galay::kernel::AsyncSemaphoreGuard m_permit;
    bool m_broken = false;
};

class MongoConnectionPool
{
public:
    MongoConnectionPool(IOScheduler* scheduler, MongoConnectionPoolConfig config)
        : m_scheduler(scheduler)
        , m_config(std::move(config))
        , m_semaphore(m_config.max_connections == 0 ? 1 : m_config.max_connections)
    {
    }

    MongoConnectionPool(const MongoConnectionPool&) = delete;
    MongoConnectionPool& operator=(const MongoConnectionPool&) = delete;

    Task<std::expected<MongoConnectionLease, MongoError>> acquire()
    {
        if (m_closed.load(std::memory_order_acquire)) {
            co_return std::unexpected(MongoError(MongoErrorType::kConnectionClosed,
                                                 "MongoConnectionPool is closed"));
        }
        if (m_scheduler == nullptr) {
            co_return std::unexpected(MongoError(MongoErrorType::kInvalidParam,
                                                 "MongoConnectionPool requires a valid IOScheduler"));
        }

        auto permit = co_await m_semaphore.acquire_guard();
        if (!permit || m_closed.load(std::memory_order_acquire)) {
            co_return std::unexpected(MongoError(MongoErrorType::kConnectionClosed,
                                                 "MongoConnectionPool is closed"));
        }

        std::shared_ptr<AsyncMongoClient> client;
        while (m_idle.try_dequeue(client)) {
            m_idle_count.fetch_sub(1, std::memory_order_acq_rel);
            if (m_closed.load(std::memory_order_acquire)) {
                if (client && !client->is_closed()) {
                    auto close_res = co_await client->close();
                    if (!close_res) {
                        MONGO_LOG_DEBUG("[pool]", "close idle client on closed pool failed");
                    }
                }
                co_return std::unexpected(MongoError(MongoErrorType::kConnectionClosed,
                                                     "MongoConnectionPool is closed"));
            }
            if (client && !client->is_closed()) {
                co_return MongoConnectionLease(this, std::move(client), std::move(permit));
            }
            client.reset();
        }

        auto fresh = std::make_shared<AsyncMongoClient>(m_scheduler, m_config.async_config);
        auto conn_res = co_await fresh->connect(m_config.mongo);
        if (!conn_res) {
            co_return std::unexpected(MongoError(MongoErrorType::kConnection,
                                                 std::string(conn_res.error().message())));
        }
        if (!conn_res.value()) {
            co_return std::unexpected(conn_res.value().error());
        }
        if (m_closed.load(std::memory_order_acquire)) {
            auto close_res = co_await fresh->close();
            if (!close_res) {
                MONGO_LOG_DEBUG("[pool]", "close fresh client after pool close failed");
            }
            co_return std::unexpected(MongoError(MongoErrorType::kConnectionClosed,
                                                 "MongoConnectionPool is closed"));
        }
        co_return MongoConnectionLease(this, std::move(fresh), std::move(permit));
    }

    void return_connection(std::shared_ptr<AsyncMongoClient> client, bool broken) noexcept
    {
        if (!client) {
            return;
        }
        if (broken || client->is_closed() || m_closed.load(std::memory_order_acquire)) {
            if (!client->is_closed()) {
                close_client_sync(*client);
            }
            return;
        }

        m_idle_count.fetch_add(1, std::memory_order_acq_rel);
        if (!m_idle.enqueue(client)) {
            m_idle_count.fetch_sub(1, std::memory_order_acq_rel);
            if (!client->is_closed()) {
                close_client_sync(*client);
            }
            return;
        }
        client.reset();

        if (m_closed.load(std::memory_order_seq_cst)) {
            std::shared_ptr<AsyncMongoClient> drained;
            while (m_idle.try_dequeue(drained)) {
                m_idle_count.fetch_sub(1, std::memory_order_acq_rel);
                if (drained && !drained->is_closed()) {
                    close_client_sync(*drained);
                }
                drained.reset();
            }
        }
    }

    Task<void> close()
    {
        m_closed.store(true, std::memory_order_seq_cst);
        m_semaphore.close();
        std::shared_ptr<AsyncMongoClient> client;
        while (m_idle.try_dequeue(client)) {
            m_idle_count.fetch_sub(1, std::memory_order_acq_rel);
            if (client && !client->is_closed()) {
                auto close_res = co_await client->close();
                if (!close_res) {
                    MONGO_LOG_DEBUG("[pool]", "close idle client failed");
                }
            }
            client.reset();
        }
        co_return;
    }

    [[nodiscard]] size_t idle_count() const noexcept
    {
        return m_idle_count.load(std::memory_order_acquire);
    }

    [[nodiscard]] size_t available_permits() const noexcept
    {
        return m_semaphore.available_permits();
    }

private:
    static void close_client_sync(AsyncMongoClient& client) noexcept
    {
        if (const int fd = client.socket().handle().fd; fd >= 0) {
            if (::shutdown(fd, SHUT_RDWR) != 0 && errno != ENOTCONN && errno != EBADF) {
                MONGO_LOG_DEBUG("[pool]", "shutdown client socket failed");
            }
        }
        auto close_op = client.close();
        if (close_op.m_controller == nullptr) {
            return;
        }
    }
    IOScheduler* m_scheduler = nullptr;
    MongoConnectionPoolConfig m_config;
    galay::kernel::AsyncSemaphore m_semaphore;
    moodycamel::ConcurrentQueue<std::shared_ptr<AsyncMongoClient>> m_idle;
    std::atomic<size_t> m_idle_count{0};
    std::atomic<bool> m_closed{false};
};

inline void MongoConnectionLease::release() noexcept
{
    if (m_pool != nullptr && m_client != nullptr) {
        auto* pool = std::exchange(m_pool, nullptr);
        auto client = std::move(m_client);
        const bool broken = std::exchange(m_broken, false);
        pool->return_connection(std::move(client), broken);
    }
    m_permit.release();
}

} // namespace galay::mongo

#endif // GALAY_MONGO_ASYNC_CONN_POOL_H
