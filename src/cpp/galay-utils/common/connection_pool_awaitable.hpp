/**
 * @file connection_pool_awaitable.hpp
 * @brief 数据库连接池共用的协程获取与租约等待体状态机。
 */

#ifndef GALAY_UTILS_COMMON_CONNECTION_POOL_AWAITABLE_HPP
#define GALAY_UTILS_COMMON_CONNECTION_POOL_AWAITABLE_HPP

#include <atomic>
#include <concepts>
#include <coroutine>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <utility>

namespace galay::utils::detail
{

/** @brief 连接池等待节点在挂起与跨线程唤醒之间的原子阶段。 */
enum class PoolWaiterPhase : uint8_t
{
    kSuspending,   ///< await_suspend 正在入队并复检槽位，尚未完成挂起发布。
    kWaiting,      ///< await_suspend 已发布挂起状态，由唤醒方接管恢复或重连调度。
    kReconnecting, ///< 连接池已分配待重连槽位并正在投递或等待重连跳板执行。
    kAssigned,     ///< 连接池已向等待节点写入连接槽位或失败结果。
    kCancelled,    ///< 获取等待体已销毁取消，禁止再解引用等待体或恢复已销毁协程。
};

/** @brief 连接池等待体在公共状态机中的错误分类。 */
enum class ConnectionPoolAwaitableErrorCode : uint8_t
{
    kMissingConnectAwaitable, ///< 创建状态缺少底层建连等待体。
    kConnectWithoutValue,     ///< 建连等待体成功恢复但没有返回值。
    kWaitingWithoutClient,    ///< waiter 恢复后没有取得连接。
    kEnqueueFailed,           ///< waiter 无法进入连接池等待队列。
    kInvalidState,            ///< await_resume 观察到非法状态。
};

/**
 * @brief 校验协程 promise 能提供连接池等待体要求的任务引用视图。
 * @tparam Traits 协议侧的连接池 awaitable traits。
 * @tparam Promise 协程 promise 类型。
 */
template <typename Traits, typename Promise>
concept ConnectionPoolAwaitablePromise = requires(const Promise& promise) {
    { promise.task_ref_view() } ->
        std::same_as<const typename Traits::TaskRef&>;
};

/**
 * @brief 连接池获取连接的公共协程状态机。
 * @tparam Traits 提供协议类型、错误转换和连接池访问入口的 traits。
 * @note 挂起时只注册唤醒器或等待异步建连，不阻塞调用线程。
 */
template <typename Traits>
class ConnectionPoolAcquireAwaitable
{
public:
    using Pool = typename Traits::Pool;            ///< 连接池类型。
    using Client = typename Traits::Client;        ///< 连接客户端类型。
    using Waiter = typename Traits::Waiter;        ///< 等待队列节点类型。
    using ConnectAwaitable = typename Traits::ConnectAwaitable; ///< 异步建连等待体类型。
    using Error = typename Traits::Error;          ///< 协议错误类型。
    using Result = std::expected<std::optional<Client*>, Error>; ///< 获取结果类型。

    /**
     * @brief 创建绑定指定连接池的获取等待体。
     * @param pool 连接池引用。
     */
    explicit ConnectionPoolAcquireAwaitable(Pool& pool) noexcept
        : m_pool(&pool)
    {
    }

    ConnectionPoolAcquireAwaitable(const ConnectionPoolAcquireAwaitable&) = delete;
    ConnectionPoolAcquireAwaitable& operator=(const ConnectionPoolAcquireAwaitable&) = delete;

    ConnectionPoolAcquireAwaitable(ConnectionPoolAcquireAwaitable&& other) noexcept
        : m_pool(std::exchange(other.m_pool, nullptr))
        , m_client(std::exchange(other.m_client, nullptr))
        , m_saved_handle_addr(std::exchange(other.m_saved_handle_addr, nullptr))
        , m_waiter(std::move(other.m_waiter))
        , m_connect_awaitable(std::move(other.m_connect_awaitable))
        , m_state(std::exchange(other.m_state, State::kInvalid))
    {
        if (m_waiter != nullptr) {
            Traits::set_waiter_awaitable(*m_waiter, this);
        }
    }

    ConnectionPoolAcquireAwaitable& operator=(ConnectionPoolAcquireAwaitable&& other) noexcept
    {
        if (this != &other) {
            cleanup_unfinished();
            m_pool = std::exchange(other.m_pool, nullptr);
            m_client = std::exchange(other.m_client, nullptr);
            m_saved_handle_addr = std::exchange(other.m_saved_handle_addr, nullptr);
            m_waiter = std::move(other.m_waiter);
            m_connect_awaitable = std::move(other.m_connect_awaitable);
            m_state = std::exchange(other.m_state, State::kInvalid);
            if (m_waiter != nullptr) {
                Traits::set_waiter_awaitable(*m_waiter, this);
            }
        }
        return *this;
    }

    ~ConnectionPoolAcquireAwaitable()
    {
        cleanup_unfinished();
    }

    /**
     * @brief 检查获取操作能否同步完成（命中空闲连接时直接完成，免除协程挂起开销）。
     * @return 已同步取得空闲连接时返回 true；需要异步建连或排队等待时返回 false。
     */
    bool await_ready() noexcept
    {
        if (m_state != State::kInvalid) {
            return m_state == State::kReady;
        }
        if (m_pool == nullptr) {
            return false;
        }
        m_client = Traits::try_acquire(*m_pool);
        if (m_client != nullptr) {
            m_state = State::kReady;
            m_connect_awaitable.reset();
            return true;
        }
        return false;
    }

    /**
     * @brief 尝试复用、创建或排队等待连接。
     * @tparam Promise 协程 promise 类型。
     * @param handle 当前协程句柄。
     * @return 需要挂起当前协程时返回 true。
     */
    template <typename Promise>
    requires ConnectionPoolAwaitablePromise<Traits, Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle)
    {
        if (m_state != State::kInvalid || m_pool == nullptr) {
            return false;
        }

        m_client = Traits::try_acquire(*m_pool);
        if (m_client != nullptr) {
            m_state = State::kReady;
            m_connect_awaitable.reset();
            return false;
        }

        m_client = Traits::create_client(*m_pool);
        if (m_client != nullptr) {
            m_state = State::kCreating;
            m_connect_awaitable.emplace(
                *m_client, Traits::connect_config(*m_pool));
            if (m_connect_awaitable->await_ready()) {
                return false;
            }
            return m_connect_awaitable->await_suspend(handle);
        }

        m_state = State::kWaiting;
        m_connect_awaitable.reset();
        m_saved_handle_addr = handle.address();
        m_waiter = Traits::template make_waiter<Promise>(
            *m_pool,
            handle,
            this,
            &ConnectionPoolAcquireAwaitable::start_reconnect_on_owner_scheduler<Promise>);
        if (!Traits::enqueue_waiter(*m_pool, m_waiter)) {
            m_waiter.reset();
            m_saved_handle_addr = nullptr;
            m_state = State::kEnqueueFailed;
            return false;
        }
        while (Traits::has_idle_connection(*m_pool) &&
               Traits::waiter_phase(*m_waiter).load(std::memory_order_acquire) ==
                   PoolWaiterPhase::kSuspending) {
            if (!Traits::wake_one_waiter(*m_pool)) {
                break;
            }
        }

        auto local_waiter = m_waiter;
        auto expected = PoolWaiterPhase::kSuspending;
        if (Traits::waiter_phase(*local_waiter).compare_exchange_strong(
                expected,
                PoolWaiterPhase::kWaiting,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            return true;
        }

        Client* assigned = Traits::take_waiter_client(*local_waiter);
        const bool needs_reconnect = Traits::waiter_needs_reconnect(*local_waiter);
        if (assigned == nullptr) {
            return false;
        }
        m_waiter.reset();
        m_saved_handle_addr = nullptr;
        m_client = assigned;
        if (!needs_reconnect) {
            m_state = State::kReady;
            return false;
        }
        m_state = State::kCreating;
        m_connect_awaitable.emplace(
            *m_client, Traits::connect_config(*m_pool));
        if (m_connect_awaitable->await_ready()) {
            return false;
        }
        return m_connect_awaitable->await_suspend(handle);
    }

    /**
     * @brief 取得连接、建连错误或排队等待结果。
     * @return 成功时持有连接指针，失败时返回协议错误。
     */
    Result await_resume()
    {
        if (m_pool == nullptr) {
            reset_operation();
            return std::unexpected(Traits::make_error(
                ConnectionPoolAwaitableErrorCode::kInvalidState));
        }

        if (m_state == State::kReady) {
            Client* client = finish_operation();
            return std::optional<Client*>{client};
        }

        if (m_state == State::kCreating) {
            if (!m_connect_awaitable.has_value()) {
                Client* client = finish_operation();
                Traits::on_connect_failure(*m_pool, client);
                return std::unexpected(Traits::make_error(
                    ConnectionPoolAwaitableErrorCode::kMissingConnectAwaitable));
            }

            auto connected = m_connect_awaitable->await_resume();
            m_connect_awaitable.reset();
            if (!connected) {
                Client* client = finish_operation();
                Traits::on_connect_failure(*m_pool, client);
                return std::unexpected(connected.error());
            }
            if (!connected->has_value()) {
                Client* client = finish_operation();
                Traits::on_connect_failure(*m_pool, client);
                return std::unexpected(Traits::make_error(
                    ConnectionPoolAwaitableErrorCode::kConnectWithoutValue));
            }

            Client* client = finish_operation();
            return std::optional<Client*>{client};
        }

        if (m_state == State::kWaiting) {
            auto waiter = m_waiter;
            m_client = waiter == nullptr
                ? nullptr
                : Traits::take_waiter_client(*waiter);
            Client* client = finish_operation();
            if (client != nullptr) {
                return std::optional<Client*>{client};
            }
            return std::unexpected(Traits::make_error(
                ConnectionPoolAwaitableErrorCode::kWaitingWithoutClient));
        }

        if (m_state == State::kEnqueueFailed) {
            reset_operation();
            return std::unexpected(Traits::make_error(
                ConnectionPoolAwaitableErrorCode::kEnqueueFailed));
        }

        reset_operation();
        return std::unexpected(Traits::make_error(
            ConnectionPoolAwaitableErrorCode::kInvalidState));
    }

private:
    enum class State : uint8_t
    {
        kInvalid,
        kReady,
        kWaiting,
        kCreating,
        kEnqueueFailed,
    };

    template <typename Promise>
    static void start_reconnect_on_owner_scheduler(Waiter& waiter)
    {
        auto expected = PoolWaiterPhase::kReconnecting;
        if (!Traits::waiter_phase(waiter).compare_exchange_strong(
                expected,
                PoolWaiterPhase::kAssigned,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            if (Client* orphan = Traits::take_waiter_client(waiter); orphan != nullptr) {
                Traits::recycle_waiter_orphan(waiter, orphan);
            }
            return;
        }

        auto* self = static_cast<ConnectionPoolAcquireAwaitable*>(
            Traits::waiter_awaitable(waiter));
        Client* recycled_client = Traits::take_waiter_client(waiter);
        if (self == nullptr || self->m_pool == nullptr || recycled_client == nullptr) {
            if (recycled_client != nullptr) {
                Traits::recycle_waiter_orphan(waiter, recycled_client);
            }
            Traits::wake_waiter(waiter);
            return;
        }
        auto handle = std::coroutine_handle<Promise>::from_address(self->m_saved_handle_addr);
        self->m_client = recycled_client;
        self->m_state = State::kCreating;
        self->m_saved_handle_addr = nullptr;
        self->m_waiter.reset();
        self->m_connect_awaitable.emplace(
            *recycled_client, Traits::connect_config(*self->m_pool));
        if (self->m_connect_awaitable->await_ready() ||
            !self->m_connect_awaitable->await_suspend(handle)) {
            Traits::wake_waiter(waiter);
        }
    }

    /** @brief 在等待体提前销毁时安全释放或回收所持有的槽位并隔离异步唤醒器。 */
    void cleanup_unfinished() noexcept
    {
        if (m_state == State::kReady) {
            Client* client = finish_operation();
            if (client != nullptr && m_pool != nullptr) {
                Traits::release_client(*m_pool, client);
            }
            return;
        }

        if (m_state == State::kCreating) {
            m_connect_awaitable.reset();
            Client* client = finish_operation();
            if (client != nullptr && m_pool != nullptr) {
                Traits::on_connect_failure(*m_pool, client);
            }
            return;
        }

        if (m_state == State::kWaiting) {
            auto waiter = std::move(m_waiter);
            finish_operation();
            if (waiter != nullptr) {
                Traits::clear_waiter_awaitable(*waiter);
                const auto prev = Traits::waiter_phase(*waiter).exchange(
                    PoolWaiterPhase::kCancelled, std::memory_order_acq_rel);
                if (prev == PoolWaiterPhase::kAssigned) {
                    Client* assigned = Traits::take_waiter_client(*waiter);
                    if (assigned != nullptr && m_pool != nullptr) {
                        if (Traits::waiter_needs_reconnect(*waiter)) {
                            Traits::on_connect_failure(*m_pool, assigned);
                        } else {
                            Traits::release_client(*m_pool, assigned);
                        }
                    }
                }
            }
            return;
        }

        reset_operation();
    }

    /**
     * @brief 结束当前操作并交还连接所有权。
     * @return 当前操作持有的连接，没有连接时返回 nullptr。
     */
    Client* finish_operation() noexcept
    {
        m_state = State::kInvalid;
        m_saved_handle_addr = nullptr;
        m_waiter.reset();
        m_connect_awaitable.reset();
        return std::exchange(m_client, nullptr);
    }

    /** @brief 清除当前操作的全部中间状态。 */
    void reset_operation() noexcept
    {
        m_state = State::kInvalid;
        m_client = nullptr;
        m_saved_handle_addr = nullptr;
        m_waiter.reset();
        m_connect_awaitable.reset();
    }

    Pool* m_pool = nullptr; ///< 目标连接池。
    Client* m_client = nullptr; ///< 当前连接或正在建立连接的客户端。
    void* m_saved_handle_addr = nullptr; ///< 挂起协程句柄地址（供回收槽位就地转建连使用）。
    std::shared_ptr<Waiter> m_waiter; ///< 排队等待节点。
    std::optional<ConnectAwaitable> m_connect_awaitable; ///< 异步建连等待体。
    State m_state = State::kInvalid; ///< 当前获取阶段。
};

/**
 * @brief 把成功获取的裸连接包装为协议 RAII 租约。
 * @tparam Traits 提供协议类型和租约构造入口的 traits。
 */
template <typename Traits>
class ConnectionPoolLeaseAwaitable
{
public:
    using Pool = typename Traits::Pool;   ///< 连接池类型。
    using Lease = typename Traits::Lease; ///< 协议租约类型。
    using Error = typename Traits::Error; ///< 协议错误类型。
    using Result = std::expected<std::optional<Lease>, Error>; ///< 租约获取结果。

    /**
     * @brief 创建绑定指定连接池的租约等待体。
     * @param pool 连接池引用。
     */
    explicit ConnectionPoolLeaseAwaitable(Pool& pool) noexcept
        : m_pool(&pool)
        , m_acquire(pool)
    {
    }

    ConnectionPoolLeaseAwaitable(const ConnectionPoolLeaseAwaitable&) = delete;
    ConnectionPoolLeaseAwaitable& operator=(const ConnectionPoolLeaseAwaitable&) = delete;
    ConnectionPoolLeaseAwaitable(ConnectionPoolLeaseAwaitable&&) noexcept = default;
    ConnectionPoolLeaseAwaitable& operator=(ConnectionPoolLeaseAwaitable&&) noexcept = default;

    /**
     * @brief 检查租约获取能否同步完成。
     * @return 底层获取等待体的检查结果。
     */
    bool await_ready() noexcept { return m_acquire.await_ready(); }

    /**
     * @brief 把协程挂起委托给底层连接获取状态机。
     * @tparam Promise 协程 promise 类型。
     * @param handle 当前协程句柄。
     * @return 需要挂起当前协程时返回 true。
     */
    template <typename Promise>
    requires ConnectionPoolAwaitablePromise<Traits, Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle)
    {
        return m_acquire.await_suspend(handle);
    }

    /**
     * @brief 将底层连接结果转换为 RAII 租约。
     * @return 成功时持有协议租约，失败时返回协议错误。
     */
    Result await_resume()
    {
        if (m_pool == nullptr) {
            return std::unexpected(Traits::make_error(
                ConnectionPoolAwaitableErrorCode::kInvalidState));
        }
        auto acquired = m_acquire.await_resume();
        if (!acquired) {
            return std::unexpected(acquired.error());
        }
        if (!acquired->has_value()) {
            return std::optional<Lease>{};
        }
        std::optional<Lease> lease;
        lease.emplace(Traits::make_lease(*m_pool, acquired->value()));
        return lease;
    }

private:
    Pool* m_pool = nullptr; ///< 生成租约的连接池。
    ConnectionPoolAcquireAwaitable<Traits> m_acquire; ///< 底层连接获取等待体。
};

} // namespace galay::utils::detail

#endif // GALAY_UTILS_COMMON_CONNECTION_POOL_AWAITABLE_HPP
