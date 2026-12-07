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
    kSuspending,         ///< await_suspend 正在入队并复检槽位，尚未完成挂起发布。
    kWaiting,            ///< await_suspend 已发布挂起状态，由唤醒方接管恢复或重连调度。
    kReconnecting,       ///< 连接池已分配待重连槽位并正在投递或等待重连跳板执行。
    kExecutingReconnect, ///< 重连跳板已在连接池所属 IO 调度器上执行异步建连。
    kAssigned,           ///< 连接池已向等待节点写入连接槽位或失败结果。
    kCancelled,          ///< 获取等待体已销毁取消，禁止再恢复已取消等待者。
};

/** @brief 连接池等待体在公共状态机中的错误分类。 */
enum class ConnectionPoolAwaitableErrorCode : uint8_t
{
    kMissingConnectAwaitable, ///< 创建状态缺少底层建连等待体。
    kConnectWithoutValue,     ///< 建连等待体成功恢复但没有返回值。
    kWaitingWithoutClient,    ///< waiter 恢复后没有取得连接。
    kEnqueueFailed,           ///< waiter 无法进入连接池等待队列或调度重连。
    kInvalidState,            ///< await_resume 观察到非法状态。
    kInvalidParam,            ///< 连接池参数非法（如 max_connections == 0）。
    kTimeout,                 ///< 等待或建连超时。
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
 * @tparam Traits 提供协议类型、错误转换和连接池共享状态访问入口的 traits。
 * @note 挂起时只注册唤醒器或等待异步建连，不阻塞调用线程。
 */
template <typename Traits>
class ConnectionPoolAcquireAwaitable
{
public:
    using Pool = typename Traits::Pool;                        ///< 连接池类型。
    using PoolState = typename Traits::PoolState;              ///< 连接池内部共享状态类型。
    using PoolStatePtr = typename Traits::PoolStatePtr;        ///< 连接池共享状态智能指针。
    using Client = typename Traits::Client;                    ///< 连接客户端类型。
    using Waiter = typename Traits::Waiter;                    ///< 等待队列节点类型。
    using ConnectAwaitable = typename Traits::ConnectAwaitable;///< 异步建连等待体类型。
    using Error = typename Traits::Error;                      ///< 协议错误类型。
    using Result = std::expected<std::optional<Client*>, Error>; ///< 获取结果类型。

    /**
     * @brief 创建绑定指定连接池的获取等待体。
     * @param pool 连接池引用。
     */
    explicit ConnectionPoolAcquireAwaitable(Pool& pool) noexcept
        : m_pool_state(Traits::pool_state(pool))
    {
        if (m_pool_state == nullptr || Traits::max_connections(*m_pool_state) == 0) {
            m_state = State::kInvalidParam;
        }
    }

    ConnectionPoolAcquireAwaitable(const ConnectionPoolAcquireAwaitable&) = delete;
    ConnectionPoolAcquireAwaitable& operator=(const ConnectionPoolAcquireAwaitable&) = delete;

    ConnectionPoolAcquireAwaitable(ConnectionPoolAcquireAwaitable&& other) noexcept
        : m_pool_state(std::move(other.m_pool_state))
        , m_client(std::exchange(other.m_client, nullptr))
        , m_waiter(std::move(other.m_waiter))
        , m_connect_awaitable(std::move(other.m_connect_awaitable))
        , m_state(std::exchange(other.m_state, State::kInvalid))
    {
    }

    ConnectionPoolAcquireAwaitable& operator=(ConnectionPoolAcquireAwaitable&& other) noexcept
    {
        if (this != &other) {
            cleanup_unfinished();
            m_pool_state = std::move(other.m_pool_state);
            m_client = std::exchange(other.m_client, nullptr);
            m_waiter = std::move(other.m_waiter);
            m_connect_awaitable = std::move(other.m_connect_awaitable);
            m_state = std::exchange(other.m_state, State::kInvalid);
        }
        return *this;
    }

    ~ConnectionPoolAcquireAwaitable()
    {
        cleanup_unfinished();
    }

    /**
     * @brief 检查获取操作能否同步完成（命中空闲连接或参数非法时直接完成，免除协程挂起开销）。
     * @return 已同步取得空闲连接或立即失败时返回 true；需要异步建连或排队等待时返回 false。
     */
    bool await_ready() noexcept
    {
        if (m_state == State::kInvalidParam || m_state == State::kTimedOut) {
            return true;
        }
        if (m_state != State::kInvalid) {
            return m_state == State::kReady;
        }
        if (m_pool_state == nullptr || Traits::max_connections(*m_pool_state) == 0) {
            m_state = State::kInvalidParam;
            return true;
        }
        if (Traits::is_pool_closed(*m_pool_state)) {
            return false;
        }
        m_client = Traits::try_acquire(*m_pool_state);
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
        if (m_state != State::kInvalid) {
            return false;
        }
        if (m_pool_state == nullptr || Traits::max_connections(*m_pool_state) == 0) {
            m_state = State::kInvalidParam;
            return false;
        }
        if (Traits::is_pool_closed(*m_pool_state)) {
            m_state = State::kEnqueueFailed;
            return false;
        }

        m_client = Traits::try_acquire(*m_pool_state);
        if (m_client != nullptr) {
            m_state = State::kReady;
            m_connect_awaitable.reset();
            return false;
        }

        if (Client* created = Traits::create_client(*m_pool_state); created != nullptr) {
            return start_connect_for_slot(created, handle);
        }

        m_state = State::kWaiting;
        m_connect_awaitable.reset();
        auto local_waiter = Traits::template make_waiter<Promise>(m_pool_state, handle);
        m_waiter = local_waiter;
        if (local_waiter == nullptr || !Traits::enqueue_waiter(*m_pool_state, local_waiter)) {
            m_waiter.reset();
            m_state = State::kEnqueueFailed;
            return false;
        }
        while (Traits::has_idle_connection(*m_pool_state) &&
               Traits::waiter_phase(*local_waiter).load(std::memory_order_acquire) ==
                   PoolWaiterPhase::kSuspending) {
            if (!Traits::wake_one_waiter(*m_pool_state)) {
                break;
            }
        }

        if (Traits::arm_waiter(*local_waiter, PoolWaiterPhase::kWaiting)) {
            return true;
        }

        if (!Traits::waiter_needs_reconnect(*local_waiter)) {
            return false;
        }

        Client* assigned = Traits::take_waiter_client(*local_waiter);
        if (assigned == nullptr) {
            return false;
        }
        m_waiter.reset();
        return start_connect_for_slot(assigned, handle);
    }

    /**
     * @brief 取得连接、建连错误或排队等待结果。
     * @return 成功时持有连接指针，失败时返回协议错误。
     */
    Result await_resume()
    {
        if (m_state == State::kTimedOut) {
            cleanup_unfinished();
            return std::unexpected(Traits::make_error(
                ConnectionPoolAwaitableErrorCode::kTimeout));
        }
        if (m_state == State::kInvalidParam) {
            reset_operation();
            return std::unexpected(Traits::make_error(
                ConnectionPoolAwaitableErrorCode::kInvalidParam));
        }
        if (m_pool_state == nullptr) {
            reset_operation();
            return std::unexpected(Traits::make_error(
                ConnectionPoolAwaitableErrorCode::kInvalidState));
        }

        if (m_state == State::kReady) {
            Client* client = finish_operation();
            return std::optional<Client*>{client};
        }

        if (m_state == State::kCreating) {
            auto pool_state = m_pool_state;
            if (!m_connect_awaitable.has_value()) {
                Client* client = finish_operation();
                Traits::on_connect_failure(pool_state, client);
                return std::unexpected(Traits::make_error(
                    ConnectionPoolAwaitableErrorCode::kMissingConnectAwaitable));
            }

            auto connected = m_connect_awaitable->await_resume();
            m_connect_awaitable.reset();
            if (!connected) {
                Client* client = finish_operation();
                Traits::on_connect_failure(pool_state, client);
                return std::unexpected(connected.error());
            }
            if (!connected->has_value()) {
                Client* client = finish_operation();
                Traits::on_connect_failure(pool_state, client);
                return std::unexpected(Traits::make_error(
                    ConnectionPoolAwaitableErrorCode::kConnectWithoutValue));
            }

            Client* client = finish_operation();
            return std::optional<Client*>{client};
        }

        if (m_state == State::kWaiting) {
            auto waiter = m_waiter;
            std::optional<Error> connect_err = waiter == nullptr
                ? std::nullopt
                : Traits::take_waiter_error(*waiter);
            m_client = waiter == nullptr
                ? nullptr
                : Traits::take_waiter_client(*waiter);
            Client* client = finish_operation();
            if (client != nullptr) {
                return std::optional<Client*>{client};
            }
            if (connect_err.has_value()) {
                return std::unexpected(std::move(*connect_err));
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

    /** @brief 由外层超时包装器注入超时状态并立即回收未完成槽位。 */
    void mark_timeout() noexcept
    {
        if (m_state == State::kCreating && m_connect_awaitable.has_value()) {
            if constexpr (requires(ConnectAwaitable& ca) { ca.mark_timeout(); }) {
                m_connect_awaitable->mark_timeout();
            }
        }
        cleanup_unfinished();
        m_state = State::kTimedOut;
    }

    /** @brief 返回连接池内部共享状态句柄（供 LeaseAwaitable 封装租约）。 */
    [[nodiscard]] const PoolStatePtr& pool_state() const noexcept
    {
        return m_pool_state;
    }

private:
    enum class State : uint8_t
    {
        kInvalid,
        kReady,
        kWaiting,
        kCreating,
        kEnqueueFailed,
        kInvalidParam,
        kTimedOut,
    };

    template <typename Promise>
    bool start_connect_for_slot(Client* slot, std::coroutine_handle<Promise> handle)
    {
        if (Traits::is_on_owner_scheduler(*m_pool_state)) {
            Traits::prepare_slot_for_connect_on_owner(*m_pool_state, slot);
            m_client = slot;
            m_state = State::kCreating;
            m_connect_awaitable.emplace(*m_client, Traits::connect_config(*m_pool_state));
            if (m_connect_awaitable->await_ready()) {
                return false;
            }
            return m_connect_awaitable->await_suspend(handle);
        }

        m_state = State::kWaiting;
        m_connect_awaitable.reset();
        auto local_waiter = Traits::template make_waiter<Promise>(m_pool_state, handle);
        m_waiter = local_waiter;
        if (local_waiter == nullptr ||
            !Traits::schedule_waiter_reconnect(m_pool_state, local_waiter, slot)) {
            m_waiter.reset();
            Traits::on_connect_failure(m_pool_state, slot);
            m_state = State::kEnqueueFailed;
            return false;
        }
        return Traits::arm_waiter(*local_waiter, PoolWaiterPhase::kReconnecting);
    }

    /** @brief 在等待体提前销毁时安全释放或回收所持有的槽位并隔离异步唤醒器。 */
    void cleanup_unfinished() noexcept
    {
        if (m_state == State::kReady) {
            auto pool_state = m_pool_state;
            Client* client = finish_operation();
            if (client != nullptr && pool_state != nullptr) {
                Traits::release_client(pool_state, client);
            }
            return;
        }

        if (m_state == State::kCreating) {
            auto pool_state = m_pool_state;
            m_connect_awaitable.reset();
            Client* client = finish_operation();
            if (client != nullptr && pool_state != nullptr) {
                Traits::on_connect_failure(pool_state, client);
            }
            return;
        }

        if (m_state == State::kWaiting) {
            auto pool_state = m_pool_state;
            auto waiter = std::move(m_waiter);
            finish_operation();
            if (waiter != nullptr) {
                const auto prev = Traits::waiter_phase(*waiter).exchange(
                    PoolWaiterPhase::kCancelled, std::memory_order_acq_rel);
                Traits::clear_waiter_waker(*waiter);
                if (prev == PoolWaiterPhase::kAssigned) {
                    Client* assigned = Traits::take_waiter_client(*waiter);
                    if (assigned != nullptr && pool_state != nullptr) {
                        if (Traits::waiter_needs_reconnect(*waiter)) {
                            Traits::on_connect_failure(pool_state, assigned);
                        } else {
                            Traits::release_client(pool_state, assigned);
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
        m_waiter.reset();
        m_connect_awaitable.reset();
        return std::exchange(m_client, nullptr);
    }

    /** @brief 清除当前操作的全部中间状态。 */
    void reset_operation() noexcept
    {
        m_state = State::kInvalid;
        m_client = nullptr;
        m_waiter.reset();
        m_connect_awaitable.reset();
    }

    PoolStatePtr m_pool_state;                             ///< 目标连接池共享状态。
    Client* m_client = nullptr;                            ///< 当前连接或正在建立连接的客户端。
    std::shared_ptr<Waiter> m_waiter;                      ///< 排队或跨调度器建连等待节点。
    std::optional<ConnectAwaitable> m_connect_awaitable;   ///< 同调度器内联异步建连等待体。
    State m_state = State::kInvalid;                       ///< 当前获取阶段。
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
        : m_acquire(pool)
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
        auto state_ptr = m_acquire.pool_state();
        auto acquired = m_acquire.await_resume();
        if (!acquired) {
            return std::unexpected(acquired.error());
        }
        if (!acquired->has_value()) {
            return std::optional<Lease>{};
        }
        if (state_ptr == nullptr) {
            return std::unexpected(Traits::make_error(
                ConnectionPoolAwaitableErrorCode::kInvalidState));
        }
        std::optional<Lease> lease;
        lease.emplace(Traits::make_lease(std::move(state_ptr), acquired->value()));
        return lease;
    }

    /** @brief 由外层超时包装器注入超时状态。 */
    void mark_timeout() noexcept
    {
        m_acquire.mark_timeout();
    }

private:
    ConnectionPoolAcquireAwaitable<Traits> m_acquire; ///< 底层连接获取等待体。
};

} // namespace galay::utils::detail

#endif // GALAY_UTILS_COMMON_CONNECTION_POOL_AWAITABLE_HPP
