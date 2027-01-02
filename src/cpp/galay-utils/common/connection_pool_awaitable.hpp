/**
 * @file connection_pool_awaitable.hpp
 * @brief 数据库连接池共用的协程获取与租约等待体状态机。
 */

#ifndef GALAY_UTILS_COMMON_CONNECTION_POOL_AWAITABLE_HPP
#define GALAY_UTILS_COMMON_CONNECTION_POOL_AWAITABLE_HPP

#include <galay/thirdparty/concurrentqueue/moodycamel/concurrentqueue.h>

#include <algorithm>
#include <atomic>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace galay::utils::detail
{

/** @brief 面向极短元数据临界区的轻量 atomic_flag 自旋守卫。 */
class AtomicFlagSpinGuard
{
public:
    explicit AtomicFlagSpinGuard(std::atomic_flag& flag) noexcept
        : m_flag(&flag)
    {
        while (m_flag->test_and_set(std::memory_order_acquire)) {
#if defined(__x86_64__) || defined(__i386__)
            __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
            asm volatile("yield" ::: "memory");
#endif
        }
    }

    AtomicFlagSpinGuard(const AtomicFlagSpinGuard&) = delete;
    AtomicFlagSpinGuard& operator=(const AtomicFlagSpinGuard&) = delete;

    ~AtomicFlagSpinGuard() noexcept
    {
        m_flag->clear(std::memory_order_release);
    }

private:
    std::atomic_flag* m_flag = nullptr;
};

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
    using TimeoutTimerPtr = typename Traits::TimeoutTimerPtr;  ///< 共享超时定时器句柄类型。
    using IOControllerPtr = typename Traits::IOControllerPtr;  ///< 底层 IO 控制器指针类型。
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
        , m_timeout_timer(std::move(other.m_timeout_timer))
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
            m_timeout_timer = std::move(other.m_timeout_timer);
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
            Traits::reset_timeout_timer(m_timeout_timer);
            return false;
        }
        if (m_pool_state == nullptr || Traits::max_connections(*m_pool_state) == 0) {
            m_state = State::kInvalidParam;
            Traits::reset_timeout_timer(m_timeout_timer);
            return false;
        }
        if (Traits::is_pool_closed(*m_pool_state)) {
            m_state = State::kEnqueueFailed;
            Traits::reset_timeout_timer(m_timeout_timer);
            return false;
        }

        m_client = Traits::try_acquire(*m_pool_state);
        if (m_client != nullptr) {
            m_state = State::kReady;
            m_connect_awaitable.reset();
            Traits::reset_timeout_timer(m_timeout_timer);
            return false;
        }

        if (Client* created = Traits::create_client(*m_pool_state); created != nullptr) {
            return start_connect_for_slot(created, handle);
        }

        m_state = State::kWaiting;
        m_connect_awaitable.reset();
        auto local_waiter =
            Traits::template make_waiter<Promise>(m_pool_state, handle, m_timeout_timer);
        m_waiter = local_waiter;
        if (local_waiter == nullptr || !Traits::enqueue_waiter(*m_pool_state, local_waiter)) {
            m_waiter.reset();
            Traits::reset_timeout_timer(m_timeout_timer);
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
            Traits::reset_timeout_timer(m_timeout_timer);
            return true;
        }

        if (!Traits::waiter_needs_reconnect(*local_waiter)) {
            Traits::reset_timeout_timer(m_timeout_timer);
            return false;
        }

        Client* assigned = Traits::take_waiter_client(*local_waiter);
        if (assigned == nullptr) {
            Traits::reset_timeout_timer(m_timeout_timer);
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

    /** @brief 绑定外层 WithTimeout 共享定时器以协调排队等待与内联建连超时。 */
    void bind_timeout_timer(const TimeoutTimerPtr& timer) noexcept
    {
        m_timeout_timer = timer;
        if (m_connect_awaitable.has_value()) {
            Traits::bind_connect_timeout_timer(*m_connect_awaitable, timer);
        }
    }

    /** @brief 供外层 WithTimeout 判断当前是否仍持有未完成的 IO 注册或排队等待。 */
    [[nodiscard]] bool owns_io_registration() noexcept
    {
        if (m_state == State::kCreating && m_connect_awaitable.has_value()) {
            return Traits::connect_owns_io_registration(*m_connect_awaitable);
        }
        if (m_state == State::kWaiting && m_waiter != nullptr) {
            return Traits::waiter_phase(*m_waiter).load(std::memory_order_acquire) !=
                   PoolWaiterPhase::kAssigned;
        }
        return m_state == State::kTimedOut;
    }

    /** @brief 返回 State::kCreating 内联建连所持有的底层 IOController。 */
    [[nodiscard]] IOControllerPtr io_registration_controller() noexcept
    {
        if (m_state == State::kCreating && m_connect_awaitable.has_value()) {
            return Traits::connect_io_controller(*m_connect_awaitable);
        }
        return nullptr;
    }

    /** @brief 返回 State::kCreating 内联建连在底层 IOController 上占用的槽位掩码。 */
    [[nodiscard]] uint8_t owned_io_slot_mask() noexcept
    {
        if (m_state == State::kCreating && m_connect_awaitable.has_value()) {
            return Traits::connect_io_slot_mask(*m_connect_awaitable);
        }
        return 0;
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
            if (slot == nullptr) {
                Traits::reset_timeout_timer(m_timeout_timer);
                m_state = State::kEnqueueFailed;
                return false;
            }
            m_client = slot;
            m_state = State::kCreating;
            m_connect_awaitable.emplace(*m_client, Traits::connect_config(*m_pool_state));
            if (Traits::has_timeout_timer(m_timeout_timer)) {
                Traits::bind_connect_timeout_timer(*m_connect_awaitable, m_timeout_timer);
                Traits::reset_timeout_timer(m_timeout_timer);
            }
            if (m_connect_awaitable->await_ready()) {
                return false;
            }
            return m_connect_awaitable->await_suspend(handle);
        }

        m_state = State::kWaiting;
        m_connect_awaitable.reset();
        auto local_waiter =
            Traits::template make_waiter<Promise>(m_pool_state, handle, m_timeout_timer);
        Traits::reset_timeout_timer(m_timeout_timer);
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
        Traits::reset_timeout_timer(m_timeout_timer);
        return std::exchange(m_client, nullptr);
    }

    /** @brief 清除当前操作的全部中间状态。 */
    void reset_operation() noexcept
    {
        m_state = State::kInvalid;
        m_client = nullptr;
        m_waiter.reset();
        m_connect_awaitable.reset();
        Traits::reset_timeout_timer(m_timeout_timer);
    }

    PoolStatePtr m_pool_state;                             ///< 目标连接池共享状态。
    Client* m_client = nullptr;                            ///< 当前连接或正在建立连接的客户端。
    std::shared_ptr<Waiter> m_waiter;                      ///< 排队或跨调度器建连等待节点。
    std::optional<ConnectAwaitable> m_connect_awaitable;   ///< 同调度器内联异步建连等待体。
    TimeoutTimerPtr m_timeout_timer{};                     ///< 外层 WithTimeout 绑定的共享定时器。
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

    void bind_timeout_timer(const typename Traits::TimeoutTimerPtr& timer) noexcept
    {
        m_acquire.bind_timeout_timer(timer);
    }

    [[nodiscard]] bool owns_io_registration() noexcept
    {
        return m_acquire.owns_io_registration();
    }

    [[nodiscard]] typename Traits::IOControllerPtr io_registration_controller() noexcept
    {
        return m_acquire.io_registration_controller();
    }

    [[nodiscard]] uint8_t owned_io_slot_mask() noexcept
    {
        return m_acquire.owned_io_slot_mask();
    }

private:
    ConnectionPoolAcquireAwaitable<Traits> m_acquire; ///< 底层连接获取等待体。
};

template <typename Policy>
class AsyncSlotPoolSharedState;

/**
 * @brief 槽位连接池的排队等待与异步重连交接节点。
 */
template <typename Policy>
struct AsyncSlotPoolWaiter
{
    using State = AsyncSlotPoolSharedState<Policy>;
    using Client = typename Policy::Client;
    using Error = typename Policy::Error;
    using IOScheduler = typename Policy::IOScheduler;
    using Waker = typename Policy::Waker;
    using DeferredWaker = typename Policy::DeferredWaker;
    using TimeoutTimerPtr = typename Policy::TimeoutTimerPtr;

    AsyncSlotPoolWaiter(std::shared_ptr<State> state,
                        Waker waiter_waker,
                        IOScheduler* fallback_sched = nullptr,
                        TimeoutTimerPtr bound_timer = {}) noexcept
        : pool_state(std::move(state))
        , waker(std::move(waiter_waker))
        , timeout_timer(std::move(bound_timer))
        , fallback_io_scheduler(fallback_sched)
    {
    }

    ~AsyncSlotPoolWaiter()
    {
        waker.clear_waker();
        if (auto* orphan = client.exchange(nullptr, std::memory_order_acq_rel); orphan != nullptr) {
            if (pool_state != nullptr) {
                if (needs_reconnect.load(std::memory_order_acquire)) {
                    pool_state->on_slot_connect_failure(orphan);
                } else {
                    pool_state->release(orphan);
                }
            }
        }
    }

    AsyncSlotPoolWaiter(const AsyncSlotPoolWaiter&) = delete;
    AsyncSlotPoolWaiter& operator=(const AsyncSlotPoolWaiter&) = delete;

    std::shared_ptr<State> pool_state;
    DeferredWaker waker;
    const TimeoutTimerPtr timeout_timer;
    IOScheduler* fallback_io_scheduler = nullptr;
    std::atomic<Client*> client{nullptr};
    std::optional<Error> connect_error;
    std::atomic<bool> needs_reconnect{false};
    std::atomic<PoolWaiterPhase> phase{PoolWaiterPhase::kSuspending};
    std::atomic<bool> claimed{false};
};

/**
 * @brief MySQL / PostgreSQL 共用的固定最大槽位异步连接池共享状态。
 */
template <typename Policy>
class AsyncSlotPoolSharedState
    : public std::enable_shared_from_this<AsyncSlotPoolSharedState<Policy>>
{
public:
    using Client = typename Policy::Client;
    using ConnectConfig = typename Policy::ConnectConfig;
    using AsyncConfig = typename Policy::AsyncConfig;
    using PoolConfig = typename Policy::PoolConfig;
    using Error = typename Policy::Error;
    using IOScheduler = typename Policy::IOScheduler;
    using TaskVoid = typename Policy::TaskVoid;
    using Waiter = AsyncSlotPoolWaiter<Policy>;

    AsyncSlotPoolSharedState(IOScheduler* scheduler, PoolConfig config)
        : m_scheduler(scheduler)
        , m_connect_config(Policy::move_connect_config(config))
        , m_async_config(Policy::move_async_config(config))
        , m_min_connections(std::min(Policy::min_connections(config), Policy::max_connections(config)))
        , m_max_connections(Policy::max_connections(config))
        , m_idle_clients(m_max_connections == 0 ? 1 : m_max_connections)
        , m_disconnected_clients(m_max_connections == 0 ? 1 : m_max_connections)
        , m_waiters(m_max_connections == 0 ? 1 : m_max_connections)
        , m_all_clients(m_max_connections)
        , m_slot_ptrs(m_max_connections)
    {
        if constexpr (Policy::kPreallocateMinConnections) {
            for (size_t slot = 0; slot < m_min_connections; ++slot) {
                auto client = std::make_unique<Client>(m_scheduler, m_async_config);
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
    }

    ~AsyncSlotPoolSharedState()
    {
        shutdown();
        std::vector<std::unique_ptr<Client>> slots_snapshot;
        {
            AtomicFlagSpinGuard guard(m_slots_lock);
            slots_snapshot.swap(m_all_clients);
        }
        for (auto& client : slots_snapshot) {
            if (client == nullptr) {
                continue;
            }
            auto* owner = client->scheduler() != nullptr ? client->scheduler() : m_scheduler;
            if (owner == nullptr) {
                continue;
            }
            const bool off_owner = !Policy::is_current_scheduler(owner);
            bool needs_async_close = false;
            if (!off_owner) {
                needs_async_close = !client->is_closed() || client->has_in_flight_io();
                if constexpr (requires(Client& c) { Policy::has_open_handle(c); }) {
                    needs_async_close = needs_async_close || Policy::has_open_handle(*client);
                }
            }
            if (off_owner || needs_async_close) {
                if (!Policy::schedule_task(owner, retire_client_on_owner(std::move(client)))) {
                    // Owner scheduler is already stopped; safe to destroy inline on current thread.
                }
            }
        }
    }

    AsyncSlotPoolSharedState(const AsyncSlotPoolSharedState&) = delete;
    AsyncSlotPoolSharedState& operator=(const AsyncSlotPoolSharedState&) = delete;

    void shutdown() noexcept
    {
        {
            AtomicFlagSpinGuard guard(m_slots_lock);
            m_closed.store(true, std::memory_order_release);
        }
        while (fail_one_waiter()) {}

        Client* client = nullptr;
        while (m_idle_clients.try_dequeue(client)) {
            m_idle_connections.fetch_sub(1, std::memory_order_acq_rel);
        }
        while (m_disconnected_clients.try_dequeue(client)) {
            m_disconnected_connections.fetch_sub(1, std::memory_order_acq_rel);
        }
    }

    [[nodiscard]] size_t max_connections() const noexcept { return m_max_connections; }
    [[nodiscard]] size_t size() const noexcept
    {
        return m_total_connections.load(std::memory_order_acquire);
    }
    [[nodiscard]] size_t idle_count() const noexcept
    {
        return m_idle_connections.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool is_closed() const noexcept
    {
        return m_closed.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool is_on_owner_scheduler() const noexcept
    {
        if (!Policy::is_current_io_scheduler()) {
            return false;
        }
        return m_scheduler == nullptr || Policy::is_current_scheduler(m_scheduler);
    }
    [[nodiscard]] const ConnectConfig& connect_config() const noexcept { return m_connect_config; }
    [[nodiscard]] IOScheduler* scheduler() const noexcept { return m_scheduler; }

    void prepare_slot_for_connect_on_owner(Client*& client)
    {
        const size_t slot = find_slot_index(client);
        if (slot >= m_max_connections || client == nullptr) {
            return;
        }
        auto* io_sched = Policy::current_io_scheduler_or(m_scheduler);
        if (!is_on_client_owner_scheduler(client)) {
            client = retire_and_replace_slot(slot, io_sched);
            return;
        }
        if (client->has_in_flight_io()) {
            client = retire_and_replace_slot(slot, io_sched);
        } else if (client->scheduler() != io_sched) {
            try {
                *client = Client(io_sched, m_async_config);
            } catch (...) {
                release_slot_inline(slot);
                client = nullptr;
            }
        }
    }

    Client* try_acquire()
    {
        if (is_closed()) {
            return nullptr;
        }
        Client* client = nullptr;
        while (m_idle_clients.try_dequeue(client)) {
            m_idle_connections.fetch_sub(1, std::memory_order_acq_rel);
            if (client == nullptr) {
                continue;
            }
            if (!Policy::is_reusable_idle(*client)) {
                recycle_disconnected(client);
                continue;
            }
            return client;
        }
        return nullptr;
    }

    Client* create_client()
    {
        if (is_closed()) {
            return nullptr;
        }
        Client* recycled = nullptr;
        if (m_disconnected_clients.try_dequeue(recycled)) {
            m_disconnected_connections.fetch_sub(1, std::memory_order_acq_rel);
            return recycled;
        }

        size_t count = m_total_connections.load(std::memory_order_acquire);
        while (count < m_max_connections) {
            if (m_total_connections.compare_exchange_weak(
                    count, count + 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
                std::unique_ptr<Client> client;
                try {
                    client = std::make_unique<Client>(m_scheduler, m_async_config);
                } catch (...) {
                    m_total_connections.fetch_sub(1, std::memory_order_seq_cst);
                    return nullptr;
                }
                auto* pointer = client.get();
                for (size_t slot = 0; slot < m_max_connections; ++slot) {
                    Client* expected = nullptr;
                    if (m_slot_ptrs[slot].compare_exchange_strong(
                            expected, pointer, std::memory_order_acq_rel, std::memory_order_acquire)) {
                        AtomicFlagSpinGuard guard(m_slots_lock);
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

    void return_disconnected_slot(Client* client)
    {
        if (client == nullptr || is_closed()) {
            return;
        }
        m_disconnected_connections.fetch_add(1, std::memory_order_seq_cst);
        if (!m_disconnected_clients.enqueue(client)) {
            m_disconnected_connections.fetch_sub(1, std::memory_order_acq_rel);
            // This slot has no active connection. Release its capacity even
            // when the current thread could not allocate a queue producer.
            std::unique_ptr<Client> retired;
            const size_t slot = find_slot_index(client);
            if (slot < m_max_connections) {
                AtomicFlagSpinGuard guard(m_slots_lock);
                retired = std::move(m_all_clients[slot]);
                m_slot_ptrs[slot].store(nullptr, std::memory_order_release);
                m_total_connections.fetch_sub(1, std::memory_order_seq_cst);
            }
            (void)fail_one_waiter(); // No active waiter may be queued
        }
    }

    void recycle_disconnected(Client* client)
    {
        if (client == nullptr) {
            return;
        }
        const size_t slot = find_slot_index(client);
        if (slot >= m_max_connections) {
            return;
        }
        Client* slot_to_return = client;
        if (is_on_client_owner_scheduler(client) && !client->has_in_flight_io()) {
            auto* io_sched = Policy::current_io_scheduler_or(m_scheduler);
            try {
                *client = Client(io_sched, m_async_config);
            } catch (...) {
                release_slot_inline(slot);
                slot_to_return = nullptr;
            }
        } else {
            slot_to_return = retire_and_replace_slot(slot, m_scheduler);
        }
        if (!is_closed() && slot_to_return != nullptr) {
            return_disconnected_slot(slot_to_return);
        }
    }

    void on_slot_connect_failure(Client* client)
    {
        if (client == nullptr) {
            return;
        }
        recycle_disconnected(client);
        (void)wake_one_waiter(); // No queued waiter may be present
    }

    [[nodiscard]] bool has_available_slot() const noexcept
    {
        if (is_closed()) {
            return false;
        }
        return m_idle_connections.load(std::memory_order_seq_cst) > 0 ||
               m_disconnected_connections.load(std::memory_order_seq_cst) > 0 ||
               m_disconnected_clients.size_approx() > 0 ||
               m_total_connections.load(std::memory_order_seq_cst) < m_max_connections;
    }

    bool enqueue_waiter(std::shared_ptr<Waiter> waiter)
    {
        AtomicFlagSpinGuard guard(m_slots_lock);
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

    bool dispatch_waiter_reconnect(std::shared_ptr<Waiter> waiter)
    {
        if (waiter == nullptr || is_closed()) {
            return false;
        }
        IOScheduler* target_sched =
            waiter->fallback_io_scheduler != nullptr ? waiter->fallback_io_scheduler : m_scheduler;
        if (target_sched == nullptr) {
            return false;
        }
        return Policy::schedule_task(
            target_sched, run_pool_reconnect(this->shared_from_this(), std::move(waiter)));
    }

    bool wake_one_waiter()
    {
        if (is_closed()) {
            return false;
        }
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (m_waiter_count.load(std::memory_order_seq_cst) == 0) {
                return false;
            }

            bool needs_reconnect = false;
            Client* slot_client = try_acquire();
            if (slot_client == nullptr) {
                slot_client = create_client();
                if (slot_client == nullptr) {
                    return false;
                }
                needs_reconnect = true;
            }

            std::shared_ptr<Waiter> waiter;
            while (m_waiters.try_dequeue(waiter)) {
                m_waiter_count.fetch_sub(1, std::memory_order_seq_cst);
                if (waiter == nullptr ||
                    Policy::is_waiter_timed_out(waiter->timeout_timer) ||
                    !try_claim_waiter(*waiter)) {
                    continue;
                }

                waiter->client.store(slot_client, std::memory_order_release);
                waiter->needs_reconnect.store(needs_reconnect, std::memory_order_release);

                auto expected = waiter->phase.load(std::memory_order_acquire);
                bool transitioned = false;
                bool claimed_timer = false;
                while (expected == PoolWaiterPhase::kSuspending ||
                       expected == PoolWaiterPhase::kWaiting) {
                    if (expected == PoolWaiterPhase::kWaiting) {
                        if (!needs_reconnect) {
                            if (!claimed_timer) {
                                if (!Policy::try_complete_waiter_timer(waiter->timeout_timer)) {
                                    break;
                                }
                                claimed_timer = true;
                            }
                        } else if (Policy::is_waiter_timed_out(waiter->timeout_timer)) {
                            break;
                        }
                    }
                    const PoolWaiterPhase desired =
                        (expected == PoolWaiterPhase::kWaiting && needs_reconnect)
                            ? PoolWaiterPhase::kReconnecting
                            : PoolWaiterPhase::kAssigned;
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

                if (expected == PoolWaiterPhase::kSuspending) {
                    return true;
                }

                if (!needs_reconnect) {
                    Policy::wake_waiter(*waiter);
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
                waiter->connect_error = Policy::make_schedule_reconnect_error();
                const auto prev =
                    waiter->phase.exchange(PoolWaiterPhase::kAssigned, std::memory_order_acq_rel);
                if (prev != PoolWaiterPhase::kCancelled &&
                    Policy::try_complete_waiter_timer(waiter->timeout_timer)) {
                    Policy::wake_waiter(*waiter);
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

    bool fail_one_waiter()
    {
        std::shared_ptr<Waiter> waiter;
        while (m_waiters.try_dequeue(waiter)) {
            m_waiter_count.fetch_sub(1, std::memory_order_seq_cst);
            if (try_fail_waiter(waiter)) {
                return true;
            }
        }
        return false;
    }

    void release(Client* client)
    {
        if (client == nullptr) {
            return;
        }
        if (!is_on_client_owner_scheduler(client) && find_slot_index(client) < m_max_connections) {
            auto* owner = client->scheduler() != nullptr ? client->scheduler() : m_scheduler;
            if (owner != nullptr &&
                Policy::schedule_task(
                    owner, release_client_on_owner(this->shared_from_this(), client))) {
                return;
            }
            recycle_disconnected(client);
            if (!is_closed()) {
                (void)wake_one_waiter();
            }
            return;
        }
        if (is_closed()) {
            recycle_disconnected(client);
            return;
        }
        if (!Policy::is_reusable_idle(*client)) {
            recycle_disconnected(client);
            (void)wake_one_waiter();
            return;
        }
        m_idle_connections.fetch_add(1, std::memory_order_seq_cst);
        if (!m_idle_clients.enqueue(client)) {
            m_idle_connections.fetch_sub(1, std::memory_order_seq_cst);
            recycle_disconnected(client);
            (void)wake_one_waiter();
            return;
        }
        (void)wake_one_waiter();
    }

private:
    static bool try_claim_waiter(Waiter& waiter) noexcept
    {
        bool expected = false;
        return waiter.claimed.compare_exchange_strong(
            expected, true, std::memory_order_acq_rel, std::memory_order_acquire);
    }

    static bool try_fail_waiter(const std::shared_ptr<Waiter>& waiter) noexcept
    {
        if (waiter == nullptr ||
            Policy::is_waiter_timed_out(waiter->timeout_timer) ||
            !try_claim_waiter(*waiter)) {
            return false;
        }
        waiter->client.store(nullptr, std::memory_order_release);
        waiter->needs_reconnect.store(false, std::memory_order_release);
        auto expected = waiter->phase.load(std::memory_order_acquire);
        bool claimed_timer = false;
        while (expected == PoolWaiterPhase::kSuspending ||
               expected == PoolWaiterPhase::kWaiting) {
            if (expected == PoolWaiterPhase::kWaiting && !claimed_timer) {
                if (!Policy::try_complete_waiter_timer(waiter->timeout_timer)) {
                    return false;
                }
                claimed_timer = true;
            }
            if (waiter->phase.compare_exchange_weak(
                    expected,
                    PoolWaiterPhase::kAssigned,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                if (expected == PoolWaiterPhase::kWaiting) {
                    Policy::wake_waiter(*waiter);
                }
                return true;
            }
        }
        return false;
    }

    static TaskVoid retire_client_on_owner(std::unique_ptr<Client> client)
    {
        if (client == nullptr) {
            co_return;
        }
        if (!client->is_closed() && !client->has_in_flight_io()) {
            auto cl = co_await client->close();
            (void)cl; // Best-effort graceful protocol close on owner scheduler
        }
        if constexpr (requires(Client& c) { Policy::has_open_handle(c); }) {
            if (client->has_in_flight_io() || Policy::has_open_handle(*client)) {
                client->set_closed(true);
                auto sc = co_await client->socket().close();
                (void)sc; // Force-cancel parked reactor/uring registrations before freeing buffers
                client->clear_tls();
            }
        } else if (client->has_in_flight_io()) {
            auto cl = co_await client->close();
            (void)cl; // Drain in-flight IO on owner scheduler
        }
        co_return;
    }

    static TaskVoid release_client_on_owner(
        std::shared_ptr<AsyncSlotPoolSharedState> state,
        Client* client)
    {
        if (state != nullptr && client != nullptr) {
            state->release(client);
        }
        co_return;
    }

    static TaskVoid run_pool_reconnect(
        std::shared_ptr<AsyncSlotPoolSharedState> state,
        std::shared_ptr<Waiter> waiter)
    {
        if (state == nullptr || waiter == nullptr) {
            co_return;
        }

        PoolWaiterPhase expected = PoolWaiterPhase::kReconnecting;
        if (Policy::is_waiter_timed_out(waiter->timeout_timer) ||
            !waiter->phase.compare_exchange_strong(
                expected,
                PoolWaiterPhase::kExecutingReconnect,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            if (auto* orphan = waiter->client.exchange(nullptr, std::memory_order_acq_rel);
                orphan != nullptr) {
                state->on_slot_connect_failure(orphan);
            }
            co_return;
        }

        Client* slot = waiter->client.exchange(nullptr, std::memory_order_acq_rel);
        if (slot == nullptr) {
            waiter->connect_error = Policy::make_missing_slot_error();
            PoolWaiterPhase fin = PoolWaiterPhase::kExecutingReconnect;
            if (Policy::try_complete_waiter_timer(waiter->timeout_timer) &&
                waiter->phase.compare_exchange_strong(
                    fin, PoolWaiterPhase::kAssigned, std::memory_order_acq_rel, std::memory_order_acquire)) {
                Policy::wake_waiter(*waiter);
            }
            co_return;
        }

        if (state->is_closed()) {
            state->recycle_disconnected(slot);
            waiter->connect_error = Policy::make_pool_closed_error(false);
            PoolWaiterPhase fin = PoolWaiterPhase::kExecutingReconnect;
            if (Policy::try_complete_waiter_timer(waiter->timeout_timer) &&
                waiter->phase.compare_exchange_strong(
                    fin, PoolWaiterPhase::kAssigned, std::memory_order_acq_rel, std::memory_order_acquire)) {
                Policy::wake_waiter(*waiter);
            }
            co_return;
        }

        state->prepare_slot_for_connect_on_owner(slot);
        if (slot == nullptr) {
            waiter->connect_error = Policy::make_missing_slot_error();
            waiter->needs_reconnect.store(false, std::memory_order_release);
            PoolWaiterPhase fin = PoolWaiterPhase::kExecutingReconnect;
            if (Policy::try_complete_waiter_timer(waiter->timeout_timer) &&
                waiter->phase.compare_exchange_strong(
                    fin, PoolWaiterPhase::kAssigned, std::memory_order_acq_rel, std::memory_order_acquire)) {
                Policy::wake_waiter(*waiter);
            }
            co_return;
        }
        auto connect_aw = slot->connect(state->connect_config());
        std::optional<std::expected<std::optional<bool>, Error>> connected_opt;
        if constexpr (requires(const typename Policy::TimeoutTimerPtr& t) {
                          Policy::waiter_timeout_budget(t);
                      }) {
            if (const auto budget = Policy::waiter_timeout_budget(waiter->timeout_timer);
                budget.has_value()) {
                (void)connected_opt.emplace(co_await std::move(connect_aw).timeout(*budget));
            }
        }
        if (!connected_opt.has_value()) {
            (void)connected_opt.emplace(co_await std::move(connect_aw));
        }
        auto& connected = *connected_opt;
        if (!connected || !connected->has_value()) {
            Error err = !connected
                ? std::move(connected.error())
                : Policy::make_connect_without_value_error();
            state->on_slot_connect_failure(slot);
            waiter->connect_error = std::move(err);
            waiter->needs_reconnect.store(false, std::memory_order_release);
            PoolWaiterPhase fin = PoolWaiterPhase::kExecutingReconnect;
            if (Policy::try_complete_waiter_timer(waiter->timeout_timer) &&
                waiter->phase.compare_exchange_strong(
                    fin, PoolWaiterPhase::kAssigned, std::memory_order_acq_rel, std::memory_order_acquire)) {
                Policy::wake_waiter(*waiter);
            }
            co_return;
        }

        if (state->is_closed()) {
            state->recycle_disconnected(slot);
            waiter->connect_error = Policy::make_pool_closed_error(true);
            waiter->needs_reconnect.store(false, std::memory_order_release);
            PoolWaiterPhase fin = PoolWaiterPhase::kExecutingReconnect;
            if (Policy::try_complete_waiter_timer(waiter->timeout_timer) &&
                waiter->phase.compare_exchange_strong(
                    fin, PoolWaiterPhase::kAssigned, std::memory_order_acq_rel, std::memory_order_acquire)) {
                Policy::wake_waiter(*waiter);
            }
            co_return;
        }

        if (!Policy::try_complete_waiter_timer(waiter->timeout_timer)) {
            state->release(slot);
            co_return;
        }

        waiter->needs_reconnect.store(false, std::memory_order_release);
        waiter->client.store(slot, std::memory_order_release);
        PoolWaiterPhase fin = PoolWaiterPhase::kExecutingReconnect;
        if (waiter->phase.compare_exchange_strong(
                fin, PoolWaiterPhase::kAssigned, std::memory_order_acq_rel, std::memory_order_acquire)) {
            Policy::wake_waiter(*waiter);
            co_return;
        }

        if (auto* orphan = waiter->client.exchange(nullptr, std::memory_order_acq_rel);
            orphan != nullptr) {
            state->release(orphan);
        }
    }

    size_t find_slot_index(const Client* client) const noexcept
    {
        if (client == nullptr) {
            return m_max_connections;
        }
        for (size_t slot = 0; slot < m_max_connections; ++slot) {
            if (m_slot_ptrs[slot].load(std::memory_order_acquire) == client) {
                return slot;
            }
        }
        return m_max_connections;
    }

    [[nodiscard]] bool is_on_client_owner_scheduler(const Client* client) const noexcept
    {
        if (!Policy::is_current_io_scheduler()) {
            return false;
        }
        auto* owner = (client != nullptr && client->scheduler() != nullptr)
            ? client->scheduler()
            : m_scheduler;
        return owner == nullptr || Policy::is_current_scheduler(owner);
    }

    void release_slot_inline(size_t slot) noexcept
    {
        if (slot >= m_max_connections) {
            return;
        }
        std::unique_ptr<Client> old_client;
        {
            AtomicFlagSpinGuard guard(m_slots_lock);
            old_client = std::move(m_all_clients[slot]);
            m_slot_ptrs[slot].store(nullptr, std::memory_order_release);
            if (old_client != nullptr) {
                m_total_connections.fetch_sub(1, std::memory_order_seq_cst);
            }
        }
        old_client.reset();
    }

    Client* retire_and_replace_slot(size_t slot, IOScheduler* new_owner)
    {
        if (slot >= m_max_connections) {
            return nullptr;
        }
        std::unique_ptr<Client> replacement;
        try {
            replacement = std::make_unique<Client>(new_owner, m_async_config);
        } catch (...) {
            replacement.reset();
        }
        auto* new_ptr = replacement.get();
        std::unique_ptr<Client> old_client;
        {
            AtomicFlagSpinGuard guard(m_slots_lock);
            old_client = std::move(m_all_clients[slot]);
            m_all_clients[slot] = std::move(replacement);
            m_slot_ptrs[slot].store(new_ptr, std::memory_order_release);
            if (new_ptr == nullptr && old_client != nullptr) {
                m_total_connections.fetch_sub(1, std::memory_order_seq_cst);
            }
        }
        if (old_client != nullptr) {
            auto* old_owner =
                old_client->scheduler() != nullptr ? old_client->scheduler() : m_scheduler;
            if (old_owner != nullptr) {
                if (!Policy::schedule_task(
                        old_owner, retire_client_on_owner(std::move(old_client)))) {
                    // Owner scheduler already stopped; safe to destroy inline.
                }
            }
        }
        return new_ptr;
    }

    IOScheduler* m_scheduler = nullptr;
    ConnectConfig m_connect_config;
    AsyncConfig m_async_config;
    size_t m_min_connections = 0;
    size_t m_max_connections = 0;
    std::atomic<bool> m_closed{false};
    mutable std::atomic_flag m_slots_lock = ATOMIC_FLAG_INIT;

    moodycamel::ConcurrentQueue<Client*> m_idle_clients;
    moodycamel::ConcurrentQueue<Client*> m_disconnected_clients;
    moodycamel::ConcurrentQueue<std::shared_ptr<Waiter>> m_waiters;
    std::vector<std::unique_ptr<Client>> m_all_clients;
    std::vector<std::atomic<Client*>> m_slot_ptrs;
    std::atomic<size_t> m_total_connections{0};
    std::atomic<size_t> m_idle_connections{0};
    std::atomic<size_t> m_disconnected_connections{0};
    std::atomic<size_t> m_waiter_count{0};
};

/**
 * @brief 为 AsyncSlotPoolSharedState 提供 ConnectionPoolAcquireAwaitable 通用 traits 实现。
 */
template <typename Policy, typename PoolT, typename LeaseT, typename ConnectAwaitableT>
struct AsyncSlotPoolAwaitableTraitsBase
{
    using Pool = PoolT;
    using PoolState = AsyncSlotPoolSharedState<Policy>;
    using PoolStatePtr = std::shared_ptr<PoolState>;
    using Client = typename Policy::Client;
    using Waiter = AsyncSlotPoolWaiter<Policy>;
    using ConnectAwaitable = ConnectAwaitableT;
    using Lease = LeaseT;
    using Error = typename Policy::Error;
    using TaskRef = typename Policy::TaskRef;
    using TimeoutTimerPtr = typename Policy::TimeoutTimerPtr;
    using IOControllerPtr = typename Policy::IOControllerPtr;

    static bool has_timeout_timer(const TimeoutTimerPtr& timer) noexcept
    {
        return Policy::has_waiter_timeout_timer(timer);
    }

    static void reset_timeout_timer(TimeoutTimerPtr& timer) noexcept
    {
        timer = TimeoutTimerPtr{};
    }

    static void bind_connect_timeout_timer(ConnectAwaitable& ca,
                                           const TimeoutTimerPtr& timer) noexcept
    {
        ca.bind_timeout_timer(timer);
    }

    static bool connect_owns_io_registration(ConnectAwaitable& ca) noexcept
    {
        return ca.owns_io_registration();
    }

    static IOControllerPtr connect_io_controller(ConnectAwaitable& ca) noexcept
    {
        return ca.io_registration_controller();
    }

    static uint8_t connect_io_slot_mask(ConnectAwaitable& ca) noexcept
    {
        return ca.owned_io_slot_mask();
    }

    static size_t max_connections(const PoolState& state) noexcept
    {
        return state.max_connections();
    }

    static bool is_pool_closed(const PoolState& state) noexcept
    {
        return state.is_closed();
    }

    static bool is_on_owner_scheduler(const PoolState& state) noexcept
    {
        return state.is_on_owner_scheduler();
    }

    static void prepare_slot_for_connect_on_owner(PoolState& state, Client*& slot)
    {
        state.prepare_slot_for_connect_on_owner(slot);
    }

    static Client* try_acquire(PoolState& state)
    {
        return state.try_acquire();
    }

    static Client* create_client(PoolState& state)
    {
        return state.create_client();
    }

    static const typename Policy::ConnectConfig& connect_config(const PoolState& state) noexcept
    {
        return state.connect_config();
    }

    template <typename Promise>
    static std::shared_ptr<Waiter> make_waiter(
        const PoolStatePtr& state,
        std::coroutine_handle<Promise> handle,
        const TimeoutTimerPtr& timeout_timer = {})
    {
        try {
            auto* belong_sched = handle.promise().task_ref_view().belong_scheduler();
            return std::make_shared<Waiter>(
                state,
                typename Policy::Waker(handle),
                Policy::as_io_scheduler(belong_sched),
                timeout_timer);
        } catch (...) {
            return nullptr;
        }
    }

    static bool enqueue_waiter(PoolState& state, const std::shared_ptr<Waiter>& waiter)
    {
        return state.enqueue_waiter(waiter);
    }

    static bool has_idle_connection(const PoolState& state) noexcept
    {
        return state.has_available_slot();
    }

    static bool wake_one_waiter(PoolState& state)
    {
        return state.wake_one_waiter();
    }

    static bool schedule_waiter_reconnect(const PoolStatePtr& state,
                                          const std::shared_ptr<Waiter>& waiter,
                                          Client* slot)
    {
        if (state == nullptr || waiter == nullptr || slot == nullptr) {
            return false;
        }
        waiter->client.store(slot, std::memory_order_release);
        waiter->needs_reconnect.store(true, std::memory_order_release);
        waiter->phase.store(PoolWaiterPhase::kReconnecting, std::memory_order_release);
        if (state->dispatch_waiter_reconnect(waiter)) {
            return true;
        }
        waiter->client.store(nullptr, std::memory_order_release);
        waiter->needs_reconnect.store(false, std::memory_order_release);
        waiter->phase.store(PoolWaiterPhase::kCancelled, std::memory_order_release);
        return false;
    }

    static bool arm_waiter(Waiter& waiter, PoolWaiterPhase target_phase) noexcept
    {
        if (target_phase == PoolWaiterPhase::kWaiting) {
            PoolWaiterPhase expected = PoolWaiterPhase::kSuspending;
            if (!waiter.phase.compare_exchange_strong(
                    expected,
                    PoolWaiterPhase::kWaiting,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                waiter.waker.clear_waker();
                return false;
            }
        }
        if (Policy::has_waiter_timeout_timer(waiter.timeout_timer)) {
            return true;
        }
        return waiter.waker.arm();
    }

    static Client* take_waiter_client(Waiter& waiter) noexcept
    {
        return waiter.client.exchange(nullptr, std::memory_order_acq_rel);
    }

    static std::optional<Error> take_waiter_error(Waiter& waiter) noexcept
    {
        auto err = std::move(waiter.connect_error);
        waiter.connect_error.reset();
        return err;
    }

    static bool waiter_needs_reconnect(Waiter& waiter) noexcept
    {
        return waiter.needs_reconnect.load(std::memory_order_acquire);
    }

    static std::atomic<PoolWaiterPhase>& waiter_phase(Waiter& waiter) noexcept
    {
        return waiter.phase;
    }

    static void clear_waiter_waker(Waiter& waiter) noexcept
    {
        waiter.waker.clear_waker();
        Policy::clear_waiter_timeout_waker(waiter.timeout_timer);
    }

    static void release_client(const PoolStatePtr& state, Client* client)
    {
        if (state != nullptr) {
            state->release(client);
        }
    }

    static void on_connect_failure(const PoolStatePtr& state, Client* client)
    {
        if (state != nullptr && client != nullptr) {
            state->on_slot_connect_failure(client);
        }
    }
};

} // namespace galay::utils::detail

#endif // GALAY_UTILS_COMMON_CONNECTION_POOL_AWAITABLE_HPP
