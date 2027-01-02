#include <galay/cpp/galay-kernel/core/task.h>
#include <galay/cpp/galay-kernel/core/timeout.hpp>
#include <galay/cpp/galay-utils/common/connection_pool_awaitable.hpp>

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <new>
#include <optional>
#include <stdexcept>
#include <utility>

#ifdef GALAY_TEST_WRAP_MALLOC
namespace {
thread_local bool fail_allocation = false;
}

extern "C" void* __real_malloc(size_t);
extern "C" void* __wrap_malloc(size_t size)
{
    return fail_allocation ? nullptr : __real_malloc(size);
}
#endif

namespace {

using galay::utils::detail::AsyncSlotPoolSharedState;
using galay::utils::detail::PoolWaiterPhase;

struct RejectingPoolPolicy {
    struct IOScheduler {};
    using TaskVoid = galay::kernel::Task<void>;
    using Error = galay::kernel::detail::TaskResultError;
    using ErrorCode = galay::kernel::detail::TaskResultErrorCode;
    using ConnectConfig = int;
    using AsyncConfig = int;
    using PoolConfig = int;
    using Waker = int;
    using TimeoutTimerPtr = void*;
    using IOControllerPtr = void*;

    struct DeferredWaker {
        explicit DeferredWaker(Waker) {}
        void clear_waker() noexcept {}
        bool request_wake() noexcept { return true; }
    };

    struct Client {
        explicit Client(IOScheduler* owner, AsyncConfig) : m_owner(owner) {}
        IOScheduler* scheduler() const { return m_owner; }
        bool is_closed() const { return true; }
        bool has_in_flight_io() const { return false; }
        TaskVoid close() { co_return; }

        galay::kernel::Task<std::optional<bool>> connect(ConnectConfig) {
            co_return std::optional<bool>{true};
        }

    private:
        IOScheduler* m_owner;
    };

    static constexpr bool kPreallocateMinConnections = false;
    static inline bool fail_return_allocation = false;

    static ConnectConfig move_connect_config(PoolConfig&) { return 0; }
    static AsyncConfig move_async_config(PoolConfig&) { return 0; }
    static size_t min_connections(const PoolConfig&) { return 0; }
    static size_t max_connections(const PoolConfig&) { return 1; }
    static bool is_current_scheduler(IOScheduler*) { return false; }
    static bool is_current_io_scheduler() { return false; }
    static IOScheduler* current_io_scheduler_or(IOScheduler* owner) { return owner; }
    static bool is_reusable_idle(const Client&) { return false; }
    static bool has_waiter_timeout_timer(const TimeoutTimerPtr& t) noexcept { return t != nullptr; }
    static void clear_waiter_timeout_waker(const TimeoutTimerPtr&) noexcept {}
    static bool is_waiter_timed_out(const TimeoutTimerPtr&) noexcept { return false; }
    static bool try_complete_waiter_timer(const TimeoutTimerPtr&) noexcept { return true; }
    template <typename WaiterT>
    static void wake_waiter(WaiterT& waiter) noexcept
    {
        (void)waiter.waker.request_wake();
    }
    static Error make_schedule_reconnect_error() { return Error(ErrorCode::kScheduleFailed); }
    static Error make_missing_slot_error() { return make_schedule_reconnect_error(); }
    static Error make_pool_closed_error(bool) { return make_schedule_reconnect_error(); }
    static Error make_connect_without_value_error() { return make_schedule_reconnect_error(); }

    static bool schedule_task(IOScheduler*, TaskVoid) {
#ifdef GALAY_TEST_WRAP_MALLOC
        fail_allocation = fail_return_allocation;
#endif
        return false;
    }
};

void check_rejected_reconnect(bool fail_return_allocation)
{
    using State = AsyncSlotPoolSharedState<RejectingPoolPolicy>;
    RejectingPoolPolicy::IOScheduler scheduler;
    auto pool = std::make_shared<State>(&scheduler, 0);
    auto first = std::make_shared<State::Waiter>(pool, 0, &scheduler);
    auto second = std::make_shared<State::Waiter>(pool, 0, &scheduler);
    first->phase.store(PoolWaiterPhase::kWaiting);
    second->phase.store(PoolWaiterPhase::kWaiting);
    assert(pool->enqueue_waiter(first));
    assert(pool->enqueue_waiter(second));

    RejectingPoolPolicy::fail_return_allocation = fail_return_allocation;
    const bool assigned = pool->wake_one_waiter();
#ifdef GALAY_TEST_WRAP_MALLOC
    fail_allocation = false;
#endif
    RejectingPoolPolicy::fail_return_allocation = false;
    assert(!assigned);
    for (const auto& waiter : {first, second}) {
        assert(waiter->phase.load() == PoolWaiterPhase::kAssigned);
        assert(waiter->connect_error &&
               waiter->connect_error->code() == RejectingPoolPolicy::make_schedule_reconnect_error().code());
        assert(waiter->client.load() == nullptr);
    }

    assert(pool->size() == (fail_return_allocation ? 0 : 1));
    assert(pool->has_available_slot());
    auto* replacement = pool->create_client();
    assert(replacement != nullptr);
    assert(pool->size() == 1);
    pool->return_disconnected_slot(replacement);
}

struct TimeoutReconnectPolicy {
    struct IOScheduler {};
    using TaskVoid = galay::kernel::Task<void>;
    using Error = galay::kernel::detail::TaskResultError;
    using ErrorCode = galay::kernel::detail::TaskResultErrorCode;
    using ConnectConfig = int;
    using AsyncConfig = int;
    using PoolConfig = int;
    using Waker = galay::kernel::Waker;
    using TaskRef = galay::kernel::TaskRef;
    using DeferredWaker = galay::kernel::detail::DeferredWaker;
    using TimeoutTimerPtr = galay::kernel::TimeoutTimer::ptr;
    using IOControllerPtr = galay::kernel::IOController*;

    struct Client {
        explicit Client(IOScheduler* owner, AsyncConfig) : m_owner(owner) {}
        IOScheduler* scheduler() const { return m_owner; }
        bool is_closed() const { return true; }
        bool has_in_flight_io() const { return false; }
        TaskVoid close() { co_return; }

        galay::kernel::Task<std::optional<bool>> connect(ConnectConfig) {
            co_return std::optional<bool>{true};
        }

    private:
        IOScheduler* m_owner;
    };

    static constexpr bool kPreallocateMinConnections = false;
    static inline bool on_owner_scheduler = false;
    static inline int scheduled_reconnect_tasks = 0;

    static ConnectConfig move_connect_config(PoolConfig&) { return 0; }
    static AsyncConfig move_async_config(PoolConfig&) { return 0; }
    static size_t min_connections(const PoolConfig&) { return 0; }
    static size_t max_connections(const PoolConfig&) { return 1; }
    static bool is_current_scheduler(IOScheduler*) { return on_owner_scheduler; }
    static bool is_current_io_scheduler() { return on_owner_scheduler; }
    static IOScheduler* current_io_scheduler_or(IOScheduler* owner) { return owner; }
    static IOScheduler* as_io_scheduler(galay::kernel::Scheduler*) noexcept { return nullptr; }
    static bool is_reusable_idle(const Client&) { return false; }
    static bool has_waiter_timeout_timer(const TimeoutTimerPtr& t) noexcept { return t != nullptr; }
    static void clear_waiter_timeout_waker(const TimeoutTimerPtr& t) noexcept
    {
        if (t != nullptr) {
            t->completion_waker().clear_waker();
        }
    }
    static bool is_waiter_timed_out(const TimeoutTimerPtr& t) noexcept
    {
        return t != nullptr && t->timeouted();
    }
    static bool try_complete_waiter_timer(const TimeoutTimerPtr& t) noexcept
    {
        return t == nullptr || t->try_complete_operation();
    }
    template <typename WaiterT>
    static void wake_waiter(WaiterT& waiter) noexcept
    {
        if (waiter.timeout_timer != nullptr) {
            (void)waiter.timeout_timer->completion_waker().request_wake();
            return;
        }
        (void)waiter.waker.request_wake();
    }
    static Error make_schedule_reconnect_error() { return Error(ErrorCode::kScheduleFailed); }
    static Error make_missing_slot_error() { return make_schedule_reconnect_error(); }
    static Error make_pool_closed_error(bool) { return make_schedule_reconnect_error(); }
    static Error make_connect_without_value_error() { return make_schedule_reconnect_error(); }

    static bool schedule_task(IOScheduler*, TaskVoid)
    {
        ++scheduled_reconnect_tasks;
        return true;
    }
};

struct DummyConnectAwaitable {
    using Client = TimeoutReconnectPolicy::Client;
    using ConnectConfig = TimeoutReconnectPolicy::ConnectConfig;
    using TimeoutTimerPtr = TimeoutReconnectPolicy::TimeoutTimerPtr;
    using Error = TimeoutReconnectPolicy::Error;

    explicit DummyConnectAwaitable(Client&, const ConnectConfig&) {}

    void bind_timeout_timer(const TimeoutTimerPtr& timer) noexcept
    {
        bound_timer = timer;
    }

    bool owns_io_registration() const noexcept { return suspended; }
    galay::kernel::IOController* io_registration_controller() const noexcept { return nullptr; }
    uint8_t owned_io_slot_mask() const noexcept { return 0; }

    bool await_ready() const noexcept { return false; }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise>) noexcept
    {
        suspended = true;
        return true;
    }

    std::expected<std::optional<bool>, Error> await_resume() noexcept
    {
        suspended = false;
        return std::optional<bool>{true};
    }

    TimeoutTimerPtr bound_timer;
    bool suspended = false;
};

struct TimeoutReconnectTraits
    : galay::utils::detail::AsyncSlotPoolAwaitableTraitsBase<
          TimeoutReconnectPolicy,
          std::shared_ptr<AsyncSlotPoolSharedState<TimeoutReconnectPolicy>>,
          int,
          DummyConnectAwaitable> {
    static PoolStatePtr pool_state(Pool& pool) noexcept { return pool; }

    static Error make_error(galay::utils::detail::ConnectionPoolAwaitableErrorCode)
    {
        return Error(TimeoutReconnectPolicy::ErrorCode::kScheduleFailed);
    }
};

using TimeoutReconnectAcquireAwaitable =
    galay::utils::detail::ConnectionPoolAcquireAwaitable<TimeoutReconnectTraits>;

struct TimeoutReconnectProbeAwaiter {
    TimeoutReconnectAcquireAwaitable* acquire;
    galay::kernel::TimeoutTimer::ptr timer;
    bool on_owner;
    bool* probe_ran;

    bool await_ready() const noexcept { return false; }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle)
    {
        timer->set_waker(galay::kernel::Waker(handle));
        acquire->bind_timeout_timer(timer);
        assert(!acquire->await_ready());
        const bool suspended = acquire->await_suspend(handle);
        assert(suspended);
        assert(acquire->owns_io_registration());
        // WithTimeout::await_suspend() calls timer->arm_waker() after m_inner.await_suspend().
        // It MUST return true so the coroutine stays suspended while connect is in flight.
        assert(timer->arm_waker());
        if (!on_owner) {
            assert(TimeoutReconnectPolicy::scheduled_reconnect_tasks == 1);
        } else {
            assert(TimeoutReconnectPolicy::scheduled_reconnect_tasks == 0);
        }
        timer->cancel();
        timer->clear_waker();
        *probe_ran = true;
        return false;
    }

    void await_resume() const noexcept {}
};

struct ManualCoro {
    struct promise_type {
        galay::kernel::TaskRef ref;
        ManualCoro get_return_object() noexcept { return {}; }
        std::suspend_never initial_suspend() noexcept { return {}; }
        std::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept { std::abort(); }
        const galay::kernel::TaskRef& task_ref_view() const noexcept { return ref; }
    };
};

ManualCoro run_timeout_reconnect_probe(
    TimeoutReconnectAcquireAwaitable* acquire,
    galay::kernel::TimeoutTimer::ptr timer,
    bool on_owner,
    bool* probe_ran)
{
    co_await TimeoutReconnectProbeAwaiter{acquire, std::move(timer), on_owner, probe_ran};
    co_return;
}

void check_timeout_waker_preserved_on_reconnect(bool on_owner)
{
    using PoolState = AsyncSlotPoolSharedState<TimeoutReconnectPolicy>;

    TimeoutReconnectPolicy::on_owner_scheduler = on_owner;
    TimeoutReconnectPolicy::scheduled_reconnect_tasks = 0;

    TimeoutReconnectPolicy::IOScheduler scheduler;
    auto pool = std::make_shared<PoolState>(&scheduler, 0);

    // Populate the single slot as disconnected so await_suspend() enqueues a waiter
    // in kSuspending, wake_one_waiter() assigns that disconnected slot with
    // needs_reconnect == true, arm_waiter() fails CAS, and execution transitions into
    // start_connect_for_slot() reusing the shared TimeoutTimer.
    auto* slot = pool->create_client();
    assert(slot != nullptr);
    assert(pool->size() == 1);
    pool->return_disconnected_slot(slot);

    // 1) Direct arm_waiter() contract check: CAS failure must not clear shared TimeoutTimer waker.
    {
        auto direct_timer = galay::kernel::TimeoutTimer::create(std::chrono::milliseconds(100));
        auto waiter = std::make_shared<PoolState::Waiter>(
            pool, galay::kernel::Waker{}, &scheduler, direct_timer);
        waiter->phase.store(PoolWaiterPhase::kAssigned, std::memory_order_release);
        assert(!TimeoutReconnectTraits::arm_waiter(*waiter, PoolWaiterPhase::kWaiting));
        assert(direct_timer->completion_waker().arm());
        direct_timer->cancel();
        direct_timer->clear_waker();
    }

    // 2) Full ConnectionPoolAcquireAwaitable::await_suspend() path for both owner and non-owner.
    TimeoutReconnectAcquireAwaitable acquire(pool);
    auto timer = galay::kernel::TimeoutTimer::create(std::chrono::milliseconds(100));
    bool probe_ran = false;

    (void)run_timeout_reconnect_probe(&acquire, timer, on_owner, &probe_ran);
    assert(probe_ran);
}

// ==================== UTILS-005 Exception Boundary Tests ====================

struct ManualTaskVoid {
    struct promise_type {
        ManualTaskVoid get_return_object() noexcept
        {
            return ManualTaskVoid{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept { std::abort(); }
    };

    explicit ManualTaskVoid(std::coroutine_handle<promise_type> h = {}) noexcept : handle(h) {}
    ManualTaskVoid(ManualTaskVoid&& other) noexcept
        : handle(std::exchange(other.handle, {})) {}
    ManualTaskVoid& operator=(ManualTaskVoid&& other) noexcept
    {
        if (this != &other) {
            if (handle) {
                handle.destroy();
            }
            handle = std::exchange(other.handle, {});
        }
        return *this;
    }
    ~ManualTaskVoid()
    {
        if (handle) {
            handle.destroy();
        }
    }

    void run() noexcept
    {
        if (handle && !handle.done()) {
            handle.resume();
        }
    }

    std::coroutine_handle<promise_type> handle;
};

template <typename T>
struct ReadyAwaitable {
    T value;
    bool await_ready() const noexcept { return true; }
    void await_suspend(std::coroutine_handle<>) const noexcept {}
    T await_resume() { return std::move(value); }
};

struct ThrowingClientPolicy {
    struct IOScheduler {};
    using TaskVoid = ManualTaskVoid;
    using Error = galay::kernel::detail::TaskResultError;
    using ErrorCode = galay::kernel::detail::TaskResultErrorCode;
    using ConnectConfig = int;
    using AsyncConfig = int;
    using PoolConfig = int;
    using Waker = galay::kernel::Waker;
    using TaskRef = galay::kernel::TaskRef;
    using DeferredWaker = galay::kernel::detail::DeferredWaker;
    using TimeoutTimerPtr = galay::kernel::TimeoutTimer::ptr;
    using IOControllerPtr = galay::kernel::IOController*;

    static constexpr bool kPreallocateMinConnections = false;
    static inline bool on_owner_scheduler = true;
    static inline bool throw_on_client_ctor = false;
    static inline bool client_has_in_flight_io = false;
    static inline bool run_scheduled_tasks_inline = false;
    static inline IOScheduler* override_current_io_scheduler = nullptr;
    static inline int scheduled_task_count = 0;
    static inline int wake_waiter_count = 0;

    struct Client {
        explicit Client(IOScheduler* owner, AsyncConfig) : m_owner(owner)
        {
            if (throw_on_client_ctor) {
                throw std::bad_alloc();
            }
        }
        IOScheduler* scheduler() const noexcept { return m_owner; }
        bool is_closed() const noexcept { return true; }
        bool has_in_flight_io() const noexcept { return client_has_in_flight_io; }
        ReadyAwaitable<int> close() { return ReadyAwaitable<int>{0}; }

        ReadyAwaitable<std::expected<std::optional<bool>, Error>> connect(ConnectConfig)
        {
            return ReadyAwaitable<std::expected<std::optional<bool>, Error>>{
                std::optional<bool>{true}};
        }

    private:
        IOScheduler* m_owner;
    };

    static ConnectConfig move_connect_config(PoolConfig&) { return 0; }
    static AsyncConfig move_async_config(PoolConfig&) { return 0; }
    static size_t min_connections(const PoolConfig&) { return 0; }
    static size_t max_connections(const PoolConfig&) { return 1; }
    static bool is_current_scheduler(IOScheduler*) { return on_owner_scheduler; }
    static bool is_current_io_scheduler() { return on_owner_scheduler; }
    static IOScheduler* current_io_scheduler_or(IOScheduler* owner)
    {
        return override_current_io_scheduler != nullptr ? override_current_io_scheduler : owner;
    }
    static IOScheduler* as_io_scheduler(galay::kernel::Scheduler*) noexcept { return nullptr; }
    static bool is_reusable_idle(const Client&) { return false; }
    static bool has_waiter_timeout_timer(const TimeoutTimerPtr& t) noexcept { return t != nullptr; }
    static void clear_waiter_timeout_waker(const TimeoutTimerPtr& t) noexcept
    {
        if (t != nullptr) {
            t->completion_waker().clear_waker();
        }
    }
    static bool is_waiter_timed_out(const TimeoutTimerPtr& t) noexcept
    {
        return t != nullptr && t->timeouted();
    }
    static bool try_complete_waiter_timer(const TimeoutTimerPtr& t) noexcept
    {
        return t == nullptr || t->try_complete_operation();
    }
    template <typename WaiterT>
    static void wake_waiter(WaiterT& waiter) noexcept
    {
        ++wake_waiter_count;
        (void)waiter.waker.request_wake();
    }
    static Error make_schedule_reconnect_error() { return Error(ErrorCode::kScheduleFailed); }
    static Error make_missing_slot_error() { return Error(ErrorCode::kResultUnavailable); }
    static Error make_pool_closed_error(bool) { return Error(ErrorCode::kScheduleFailed); }
    static Error make_connect_without_value_error() { return Error(ErrorCode::kScheduleFailed); }

    static bool schedule_task(IOScheduler*, TaskVoid task)
    {
        ++scheduled_task_count;
        if (run_scheduled_tasks_inline) {
            task.run();
        }
        return true;
    }
};

struct ThrowingClientConnectAwaitable {
    using Client = ThrowingClientPolicy::Client;
    using ConnectConfig = ThrowingClientPolicy::ConnectConfig;
    using TimeoutTimerPtr = ThrowingClientPolicy::TimeoutTimerPtr;
    using Error = ThrowingClientPolicy::Error;

    explicit ThrowingClientConnectAwaitable(Client&, const ConnectConfig&) {}

    void bind_timeout_timer(const TimeoutTimerPtr&) noexcept {}
    bool owns_io_registration() const noexcept { return suspended; }
    galay::kernel::IOController* io_registration_controller() const noexcept { return nullptr; }
    uint8_t owned_io_slot_mask() const noexcept { return 0; }
    bool await_ready() const noexcept { return false; }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise>) noexcept
    {
        suspended = true;
        return true;
    }

    std::expected<std::optional<bool>, Error> await_resume() noexcept
    {
        suspended = false;
        return std::optional<bool>{true};
    }

    bool suspended = false;
};

struct ThrowingClientTraits
    : galay::utils::detail::AsyncSlotPoolAwaitableTraitsBase<
          ThrowingClientPolicy,
          std::shared_ptr<AsyncSlotPoolSharedState<ThrowingClientPolicy>>,
          int,
          ThrowingClientConnectAwaitable> {
    static PoolStatePtr pool_state(Pool& pool) noexcept { return pool; }

    static Error make_error(galay::utils::detail::ConnectionPoolAwaitableErrorCode code)
    {
        if (code == galay::utils::detail::ConnectionPoolAwaitableErrorCode::kEnqueueFailed) {
            return Error(ThrowingClientPolicy::ErrorCode::kResultUnavailable);
        }
        return Error(ThrowingClientPolicy::ErrorCode::kScheduleFailed);
    }
};

using ThrowingClientAcquireAwaitable =
    galay::utils::detail::ConnectionPoolAcquireAwaitable<ThrowingClientTraits>;

struct NullSlotAcquireProbeAwaiter {
    ThrowingClientAcquireAwaitable* acquire;
    galay::kernel::TimeoutTimer::ptr timer;
    bool* suspended_out;
    bool* probe_ran;

    bool await_ready() const noexcept { return false; }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle)
    {
        acquire->bind_timeout_timer(timer);
        assert(!acquire->await_ready());
        *suspended_out = acquire->await_suspend(handle);
        *probe_ran = true;
        return false;
    }

    void await_resume() const noexcept {}
};

ManualCoro run_null_slot_acquire_probe(
    ThrowingClientAcquireAwaitable* acquire,
    galay::kernel::TimeoutTimer::ptr timer,
    bool* suspended_out,
    bool* probe_ran)
{
    co_await NullSlotAcquireProbeAwaiter{acquire, std::move(timer), suspended_out, probe_ran};
    co_return;
}

struct ThrowingWakerPolicy : TimeoutReconnectPolicy {
    static inline bool throw_on_waker_ctor = false;

    struct Waker {
        Waker() = default;
        template <typename Promise>
        explicit Waker(std::coroutine_handle<Promise>)
        {
            if (throw_on_waker_ctor) {
                throw std::runtime_error("waker ctor failed");
            }
        }
    };

    struct DeferredWaker {
        explicit DeferredWaker(Waker) {}
        void clear_waker() noexcept {}
        bool arm() noexcept { return true; }
        bool request_wake() noexcept { return true; }
    };
};

struct ThrowingWakerTraits
    : galay::utils::detail::AsyncSlotPoolAwaitableTraitsBase<
          ThrowingWakerPolicy,
          std::shared_ptr<AsyncSlotPoolSharedState<ThrowingWakerPolicy>>,
          int,
          DummyConnectAwaitable> {
    static PoolStatePtr pool_state(Pool& pool) noexcept { return pool; }
    static Error make_error(galay::utils::detail::ConnectionPoolAwaitableErrorCode)
    {
        return Error(ThrowingWakerPolicy::ErrorCode::kScheduleFailed);
    }
};

struct MakeWaiterProbeAwaiter {
    std::shared_ptr<AsyncSlotPoolSharedState<ThrowingWakerPolicy>> throwing_pool;
    std::shared_ptr<AsyncSlotPoolSharedState<TimeoutReconnectPolicy>> oom_pool;
    bool* probe_ran;

    bool await_ready() const noexcept { return false; }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle)
    {
        ThrowingWakerPolicy::throw_on_waker_ctor = true;
        auto null_waiter = ThrowingWakerTraits::make_waiter(throwing_pool, handle);
        ThrowingWakerPolicy::throw_on_waker_ctor = false;
        assert(null_waiter == nullptr);

        auto ok_waiter = ThrowingWakerTraits::make_waiter(throwing_pool, handle);
        assert(ok_waiter != nullptr);

#ifdef GALAY_TEST_WRAP_MALLOC
        fail_allocation = true;
        auto oom_waiter = TimeoutReconnectTraits::make_waiter(oom_pool, handle);
        fail_allocation = false;
        assert(oom_waiter == nullptr);
#else
        (void)oom_pool;
#endif
        *probe_ran = true;
        return false;
    }

    void await_resume() const noexcept {}
};

ManualCoro run_make_waiter_probe(
    std::shared_ptr<AsyncSlotPoolSharedState<ThrowingWakerPolicy>> throwing_pool,
    std::shared_ptr<AsyncSlotPoolSharedState<TimeoutReconnectPolicy>> oom_pool,
    bool* probe_ran)
{
    co_await MakeWaiterProbeAwaiter{std::move(throwing_pool), std::move(oom_pool), probe_ran};
    co_return;
}

void check_exception_boundaries()
{
    using PoolState = AsyncSlotPoolSharedState<ThrowingClientPolicy>;
    ThrowingClientPolicy::IOScheduler scheduler;

    // 1. create_client() throwing Client ctor rolls back m_total_connections and returns nullptr.
    {
        ThrowingClientPolicy::on_owner_scheduler = true;
        ThrowingClientPolicy::throw_on_client_ctor = true;
        ThrowingClientPolicy::client_has_in_flight_io = false;
        ThrowingClientPolicy::run_scheduled_tasks_inline = false;
        ThrowingClientPolicy::scheduled_task_count = 0;

        auto pool = std::make_shared<PoolState>(&scheduler, 0);
        assert(pool->create_client() == nullptr);
        assert(pool->size() == 0);

        ThrowingClientPolicy::throw_on_client_ctor = false;
        auto* created = pool->create_client();
        assert(created != nullptr);
        assert(pool->size() == 1);
    }

    // 2. retire_and_replace_slot() throwing Client ctor via cleanup_unfinished() noexcept
    //    clears slot, rolls back m_total_connections, retires old client, and does not terminate.
    {
        ThrowingClientPolicy::on_owner_scheduler = true;
        ThrowingClientPolicy::throw_on_client_ctor = false;
        ThrowingClientPolicy::client_has_in_flight_io = false;
        ThrowingClientPolicy::run_scheduled_tasks_inline = false;
        ThrowingClientPolicy::scheduled_task_count = 0;

        auto pool = std::make_shared<PoolState>(&scheduler, 0);
        auto timer = galay::kernel::TimeoutTimer::create(std::chrono::milliseconds(100));
        bool suspended = false;
        bool probe_ran = false;
        {
            ThrowingClientAcquireAwaitable acquire(pool);
            (void)run_null_slot_acquire_probe(&acquire, timer, &suspended, &probe_ran);
            assert(probe_ran);
            assert(suspended);
            assert(pool->size() == 1);

            // Destroy acquire in State::kCreating while off-owner with throwing Client ctor.
            // cleanup_unfinished() noexcept -> on_connect_failure -> recycle_disconnected -> retire_and_replace_slot.
            ThrowingClientPolicy::on_owner_scheduler = false;
            ThrowingClientPolicy::throw_on_client_ctor = true;
        }
        assert(pool->size() == 0);
        assert(ThrowingClientPolicy::scheduled_task_count >= 1);

        ThrowingClientPolicy::throw_on_client_ctor = false;
        ThrowingClientPolicy::on_owner_scheduler = true;
        auto* recreated = pool->create_client();
        assert(recreated != nullptr);
        assert(pool->size() == 1);
        timer->cancel();
        timer->clear_waker();
    }

    // 3a. prepare_slot_for_connect_on_owner() returning nullptr in start_connect_for_slot().
    {
        ThrowingClientPolicy::on_owner_scheduler = true;
        ThrowingClientPolicy::throw_on_client_ctor = false;
        ThrowingClientPolicy::client_has_in_flight_io = true;
        ThrowingClientPolicy::run_scheduled_tasks_inline = false;
        ThrowingClientPolicy::scheduled_task_count = 0;

        auto pool = std::make_shared<PoolState>(&scheduler, 0);
        auto* slot = pool->create_client();
        assert(slot != nullptr);
        assert(pool->size() == 1);
        pool->return_disconnected_slot(slot);

        // Next create_client() recycles the disconnected slot; start_connect_for_slot() calls
        // prepare_slot_for_connect_on_owner() -> has_in_flight_io() -> retire_and_replace_slot() -> nullptr.
        ThrowingClientPolicy::throw_on_client_ctor = true;
        ThrowingClientAcquireAwaitable acquire(pool);
        auto timer = galay::kernel::TimeoutTimer::create(std::chrono::milliseconds(100));
        bool suspended = true;
        bool probe_ran = false;
        (void)run_null_slot_acquire_probe(&acquire, timer, &suspended, &probe_ran);
        ThrowingClientPolicy::throw_on_client_ctor = false;

        assert(probe_ran);
        assert(!suspended);
        assert(pool->size() == 0);
        auto res = acquire.await_resume();
        assert(!res.has_value());
        assert(res.error().code() == ThrowingClientPolicy::ErrorCode::kResultUnavailable);
        timer->cancel();
        timer->clear_waker();
    }

    // 3b. prepare_slot_for_connect_on_owner() returning nullptr in run_pool_reconnect().
    {
        ThrowingClientPolicy::on_owner_scheduler = true;
        ThrowingClientPolicy::throw_on_client_ctor = false;
        ThrowingClientPolicy::client_has_in_flight_io = true;
        ThrowingClientPolicy::run_scheduled_tasks_inline = true;
        ThrowingClientPolicy::scheduled_task_count = 0;
        ThrowingClientPolicy::wake_waiter_count = 0;

        auto pool = std::make_shared<PoolState>(&scheduler, 0);
        auto* slot = pool->create_client();
        assert(slot != nullptr);
        assert(pool->size() == 1);
        pool->return_disconnected_slot(slot);

        auto waiter = std::make_shared<PoolState::Waiter>(pool, galay::kernel::Waker{}, &scheduler);
        waiter->phase.store(PoolWaiterPhase::kWaiting, std::memory_order_release);
        assert(pool->enqueue_waiter(waiter));

        ThrowingClientPolicy::throw_on_client_ctor = true;
        const bool dispatched = pool->wake_one_waiter();
        ThrowingClientPolicy::throw_on_client_ctor = false;
        ThrowingClientPolicy::run_scheduled_tasks_inline = false;

        assert(dispatched);
        assert(waiter->connect_error.has_value());
        assert(waiter->connect_error->code() == ThrowingClientPolicy::ErrorCode::kResultUnavailable);
        assert(!waiter->needs_reconnect.load(std::memory_order_acquire));
        assert(waiter->phase.load(std::memory_order_acquire) == PoolWaiterPhase::kAssigned);
        assert(ThrowingClientPolicy::wake_waiter_count == 1);
        assert(pool->size() == 0);
    }

    // 4. AsyncSlotPoolAwaitableTraitsBase::make_waiter() exception boundary (unconditional + OOM).
    {
        ThrowingWakerPolicy::IOScheduler tw_sched;
        TimeoutReconnectPolicy::IOScheduler tr_sched;
        auto throwing_pool = std::make_shared<AsyncSlotPoolSharedState<ThrowingWakerPolicy>>(&tw_sched, 0);
        auto oom_pool = std::make_shared<AsyncSlotPoolSharedState<TimeoutReconnectPolicy>>(&tr_sched, 0);
        bool probe_ran = false;
        (void)run_make_waiter_probe(throwing_pool, oom_pool, &probe_ran);
        assert(probe_ran);
    }

    // 5a. UTILS-R2-001: recycle_disconnected() same-scheduler in-place rebuild throwing via
    //     ConnectionPoolAcquireAwaitable::cleanup_unfinished() noexcept does not terminate and rolls back slot.
    {
        ThrowingClientPolicy::on_owner_scheduler = true;
        ThrowingClientPolicy::throw_on_client_ctor = false;
        ThrowingClientPolicy::client_has_in_flight_io = false;
        ThrowingClientPolicy::run_scheduled_tasks_inline = false;
        ThrowingClientPolicy::override_current_io_scheduler = nullptr;
        ThrowingClientPolicy::scheduled_task_count = 0;

        auto pool = std::make_shared<PoolState>(&scheduler, 0);
        auto timer = galay::kernel::TimeoutTimer::create(std::chrono::milliseconds(100));
        bool suspended = false;
        bool probe_ran = false;
        {
            ThrowingClientAcquireAwaitable acquire(pool);
            (void)run_null_slot_acquire_probe(&acquire, timer, &suspended, &probe_ran);
            assert(probe_ran);
            assert(suspended);
            assert(pool->size() == 1);

            // Destroy acquire in State::kCreating while on-owner and !has_in_flight_io() with throwing ctor.
            ThrowingClientPolicy::throw_on_client_ctor = true;
        }
        ThrowingClientPolicy::throw_on_client_ctor = false;
        assert(pool->size() == 0);
        assert(ThrowingClientPolicy::scheduled_task_count == 0);

        auto* recreated = pool->create_client();
        assert(recreated != nullptr);
        assert(pool->size() == 1);
        timer->cancel();
        timer->clear_waker();
    }

    // 5b. UTILS-R2-001: ~AsyncSlotPoolWaiter() (implicitly noexcept) with orphan needs_reconnect slot
    //     throwing during same-scheduler in-place rebuild does not terminate and rolls back slot.
    {
        ThrowingClientPolicy::on_owner_scheduler = true;
        ThrowingClientPolicy::throw_on_client_ctor = false;
        ThrowingClientPolicy::client_has_in_flight_io = false;
        ThrowingClientPolicy::run_scheduled_tasks_inline = false;
        ThrowingClientPolicy::override_current_io_scheduler = nullptr;
        ThrowingClientPolicy::scheduled_task_count = 0;

        auto pool = std::make_shared<PoolState>(&scheduler, 0);
        auto* slot = pool->create_client();
        assert(slot != nullptr);
        assert(pool->size() == 1);
        {
            auto waiter = std::make_shared<PoolState::Waiter>(pool, galay::kernel::Waker{}, &scheduler);
            waiter->client.store(slot, std::memory_order_release);
            waiter->needs_reconnect.store(true, std::memory_order_release);
            ThrowingClientPolicy::throw_on_client_ctor = true;
        }
        ThrowingClientPolicy::throw_on_client_ctor = false;
        assert(pool->size() == 0);
        assert(ThrowingClientPolicy::scheduled_task_count == 0);

        auto* recreated = pool->create_client();
        assert(recreated != nullptr);
        assert(pool->size() == 1);
    }

    // 5c. UTILS-R2-001: prepare_slot_for_connect_on_owner() same-scheduler in-place rebuild throwing
    //     when client->scheduler() != io_sched does not escape, clears client pointer, and rolls back slot.
    {
        ThrowingClientPolicy::IOScheduler other_scheduler;
        ThrowingClientPolicy::on_owner_scheduler = true;
        ThrowingClientPolicy::throw_on_client_ctor = false;
        ThrowingClientPolicy::client_has_in_flight_io = false;
        ThrowingClientPolicy::run_scheduled_tasks_inline = false;
        ThrowingClientPolicy::override_current_io_scheduler = nullptr;
        ThrowingClientPolicy::scheduled_task_count = 0;

        auto pool = std::make_shared<PoolState>(&scheduler, 0);
        auto* client = pool->create_client();
        assert(client != nullptr);
        assert(pool->size() == 1);

        ThrowingClientPolicy::override_current_io_scheduler = &other_scheduler;
        ThrowingClientPolicy::throw_on_client_ctor = true;
        pool->prepare_slot_for_connect_on_owner(client);
        ThrowingClientPolicy::throw_on_client_ctor = false;
        ThrowingClientPolicy::override_current_io_scheduler = nullptr;

        assert(client == nullptr);
        assert(pool->size() == 0);

        auto* recreated = pool->create_client();
        assert(recreated != nullptr);
        assert(pool->size() == 1);
    }
}

} // namespace

int main()
{
    check_rejected_reconnect(false);
#ifdef GALAY_TEST_WRAP_MALLOC
    check_rejected_reconnect(true);
#endif
    check_timeout_waker_preserved_on_reconnect(true);
    check_timeout_waker_preserved_on_reconnect(false);
    check_exception_boundaries();
    return 0;
}
