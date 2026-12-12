#include "conn_pool.h"

#include <utility>

namespace galay::mysql
{

// ======================== MysqlPoolLease ========================

MysqlPoolLease::MysqlPoolLease() noexcept = default;

MysqlPoolLease::MysqlPoolLease(std::shared_ptr<detail::MysqlPoolSharedState> pool_state,
                               AsyncMysqlClient<>* client) noexcept
    : m_pool_state(std::move(pool_state))
    , m_client(client)
{
}

MysqlPoolLease::MysqlPoolLease(MysqlPoolLease&& other) noexcept
    : m_pool_state(std::move(other.m_pool_state))
    , m_client(std::exchange(other.m_client, nullptr))
{
}

MysqlPoolLease& MysqlPoolLease::operator=(MysqlPoolLease&& other) noexcept
{
    if (this != &other) {
        release();
        m_pool_state = std::move(other.m_pool_state);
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
    auto state = std::move(m_pool_state);
    auto* client = std::exchange(m_client, nullptr);
    if (state != nullptr && client != nullptr) {
        state->release(client);
    }
}

AsyncMysqlClient<>* MysqlPoolLease::dismiss() noexcept
{
    m_pool_state.reset();
    return std::exchange(m_client, nullptr);
}

// ======================== MysqlConnectionPool ========================

MysqlConnectionPool::MysqlConnectionPool(galay::kernel::IOScheduler* scheduler,
                                         MysqlConnectionPoolConfig config)
    : m_state(std::make_shared<detail::MysqlPoolSharedState>(scheduler, std::move(config)))
{
}

MysqlConnectionPool::~MysqlConnectionPool()
{
    if (m_state != nullptr) {
        m_state->shutdown();
    }
}

void MysqlConnectionPool::release(AsyncMysqlClient<>* client)
{
    if (m_state != nullptr) {
        m_state->release(client);
    }
}

size_t MysqlConnectionPool::idle_count() const
{
    return m_state != nullptr ? m_state->idle_count() : 0;
}

MysqlConnectionPool::AcquireAwaitable MysqlConnectionPool::acquire()
{
    return AcquireAwaitable(*this);
}

MysqlConnectionPool::LeaseAwaitable MysqlConnectionPool::acquire_lease()
{
    return LeaseAwaitable(*this);
}

} // namespace galay::mysql
