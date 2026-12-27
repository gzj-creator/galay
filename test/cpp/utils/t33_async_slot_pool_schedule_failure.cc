#include <galay/cpp/galay-kernel/core/task.h>
#include <galay/cpp/galay-utils/common/connection_pool_awaitable.hpp>

#include <cassert>
#include <cstdlib>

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
    static void reset_waiter_timeout_timer(TimeoutTimerPtr& t) noexcept { t = nullptr; }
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

} // namespace

int main()
{
    check_rejected_reconnect(false);
#ifdef GALAY_TEST_WRAP_MALLOC
    check_rejected_reconnect(true);
#endif
    return 0;
}
