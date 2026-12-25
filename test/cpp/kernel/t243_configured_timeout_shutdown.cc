#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-kernel/core/configured_io_timeout.hpp>
#include <iostream>
#include <memory>

using namespace galay::kernel;
using namespace std::chrono_literals;

namespace {

struct PendingIo : TimeoutTimerBinding {
    detail::ConfiguredTimeoutBinder timeout{1h};
    bool await_suspend(std::coroutine_handle<>) noexcept { return true; }
    void mark_timeout() noexcept {}
};

struct PendingRequest {
    TimeoutTimerBinding** binding;
    PendingIo io;
    bool await_ready() const noexcept { return false; }
    template<class Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) {
        *binding = &io;
        return io.timeout.suspend_with_optional_timeout(io, handle);
    }
    void await_resume() { io.timeout.finish_before_resume(io); }
};

Task<void> wait_for_timeout(std::shared_ptr<int> probe, TimeoutTimerBinding** binding) {
    co_await PendingRequest{binding, {}};
    ++*probe;
}

bool check_stop(bool cancel_io) {
    auto runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!runtime.start()) return false;
    auto probe = std::make_shared<int>(0);
    {
        TimeoutTimerBinding* binding = nullptr;
        auto task = wait_for_timeout(probe, &binding);
        auto ref = detail::TaskAccess::task_ref(task);
        if (!ref.is_valid()) return false;
        detail::set_task_scheduler(ref, runtime.get_io_scheduler(0));
        // Resume outside the owning scheduler to use the shared timer.
        ref.state()->m_handle.resume();
        if (!binding || *probe != 0) return false;
        // The reactor claims the I/O result, but the scheduler may stop
        // before it can run the continuation.
        if (cancel_io) binding->cancel_bound_timeout_timer();
    }
    const bool retained_correctly = probe.use_count() == (cancel_io ? 1 : 2);
    runtime.stop();
    return retained_correctly && probe.use_count() == 1 && *probe == 0;
}

}

int main() {
    // Completion before arm must leave resumption to the reactor.
    auto timer = TimeoutTimer::create(1h);
    TimeoutTimerBinding binding;
    binding.bind_timeout_timer(timer.get());
    binding.cancel_bound_timeout_timer();
    if (!timer->arm_io_waker() || !timer->cancelled()) return 1;
    for (bool cancel_io : {false, true}) {
        if (check_stop(cancel_io)) continue;
        std::cerr << "configured timer retained or resumed a stopped request\n";
        return 1;
    }
    std::cout << "configured timeout shutdown PASS\n";
}
