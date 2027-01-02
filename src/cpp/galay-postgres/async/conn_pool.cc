#include "conn_pool.h"

#include <utility>

namespace galay::postgres
{

PostgresPoolLease::PostgresPoolLease(
    std::shared_ptr<detail::PostgresPoolSharedState> pool_state,
    AsyncPostgresClient* client) noexcept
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
        try {
            state->release(client);
        } catch (...) {
        }
    }
}

AsyncPostgresClient* PostgresPoolLease::dismiss() noexcept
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

void PostgresConnectionPool::release(AsyncPostgresClient* client)
{
    if (m_state != nullptr) {
        try {
            m_state->release(client);
        } catch (...) {
        }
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
