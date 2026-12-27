#include <galay/cpp/galay-kernel/core/task.h>
#include <galay/cpp/galay-kernel/core/timeout.hpp>
#include <galay/cpp/galay-utils/common/connection_pool_awaitable.hpp>

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <optional>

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

    auto runner = [&]() -> ManualCoro {
        co_await TimeoutReconnectProbeAwaiter{&acquire, timer, on_owner, &probe_ran};
        co_return;
    };

    (void)runner();
    assert(probe_ran);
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
    return 0;
}
