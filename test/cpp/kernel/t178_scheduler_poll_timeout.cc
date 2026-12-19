/**
 * @file t178_scheduler_poll_timeout.cc
 * @brief 验证不同时间轮 tick 下 poll 等待遵守纳秒上限。
 */

#if defined(USE_IOURING)
#include <galay/cpp/galay-kernel/core/uring_scheduler.h>
#elif defined(USE_KQUEUE)
#include <galay/cpp/galay-kernel/core/kqueue_scheduler.h>
#else
#include <galay/cpp/galay-kernel/core/epoll_scheduler.h>
#endif
#include <galay/cpp/galay-kernel/core/timeout.hpp>
#include <cassert>
#include <chrono>
#include <iostream>

using namespace galay::kernel;

namespace {

#if defined(USE_IOURING)
using TestScheduler = IOUringScheduler;
#elif defined(USE_KQUEUE)
using TestScheduler = KqueueScheduler;
#else
using TestScheduler = EpollScheduler;
#endif

struct SchedulerProbe final : TestScheduler {
    using IOScheduler::add_timer;
    using IOScheduler::replace_timer_manager;
    using IOScheduler::scheduler_poll_timeout_nanoseconds;
    using IOScheduler::scheduler_poll_timeout_io_uring_nanoseconds;
};

void check_tick(uint64_t tick_ns)
{
    SchedulerProbe scheduler;
    scheduler.replace_timer_manager(TimingWheelTimerManager(tick_ns));
    assert(scheduler.scheduler_poll_timeout_nanoseconds() <=
           static_cast<uint64_t>(GALAY_KERNEL_IO_POLL_TIMEOUT_MAX_MS) * 1'000'000ULL);
    assert(scheduler.scheduler_poll_timeout_io_uring_nanoseconds() <= GALAY_KERNEL_IO_POLL_WAIT_MAX_NS);

    auto timer = TimeoutTimer::create(std::chrono::seconds(1));
    assert(scheduler.add_timer(timer));
    assert(scheduler.scheduler_poll_timeout_nanoseconds() <=
           static_cast<uint64_t>(GALAY_KERNEL_IO_POLL_TIMEOUT_MAX_MS) * 1'000'000ULL);
    assert(scheduler.scheduler_poll_timeout_io_uring_nanoseconds() <= GALAY_KERNEL_IO_POLL_WAIT_MAX_NS);
}

void check_sub_millisecond_boundary()
{
    // 500µs tick 下 200µs 定时器向上取整到 tick 1（纪元后 500µs）；纳秒超时原样交给 epoll/kqueue，不再取整到 1ms。
    for (int attempt = 0; attempt < 8; ++attempt) {
        const auto start = std::chrono::steady_clock::now();
        SchedulerProbe scheduler;
        scheduler.replace_timer_manager(TimingWheelTimerManager(500'000ULL));
        auto timer = std::make_shared<CBTimer>(std::chrono::microseconds(200), []() {});
        assert(scheduler.add_timer(timer));
        const uint64_t wait_ns = scheduler.scheduler_poll_timeout_nanoseconds();
        if (std::chrono::steady_clock::now() - start < std::chrono::microseconds(250)) {
            assert(wait_ns > 0 && wait_ns < 1'000'000ULL);
            return;
        }
    }
    assert(false && "steady_clock preemption exceeded sub-millisecond probe window");
}

/** 1µs tick 下挂一个 30s 定时器：poll 等到下一事件（受上限约束），不在每个 tick 醒来。 */
void check_waits_for_next_event()
{
    SchedulerProbe scheduler;
    scheduler.replace_timer_manager(TimingWheelTimerManager(1'000ULL));
    auto timer = std::make_shared<CBTimer>(std::chrono::seconds(30), []() {});
    assert(scheduler.add_timer(timer));
    assert(scheduler.scheduler_poll_timeout_nanoseconds() ==
           static_cast<uint64_t>(GALAY_KERNEL_IO_POLL_TIMEOUT_MAX_MS) * 1'000'000ULL);
    assert(scheduler.scheduler_poll_timeout_io_uring_nanoseconds() == GALAY_KERNEL_IO_POLL_WAIT_MAX_NS);
}

/** 3ms 定时器在 1µs tick 下位于第 2 层，第一个事件是 2816µs 处的级联点。 */
void check_skips_empty_ticks()
{
    for (int attempt = 0; attempt < 8; ++attempt) {
        const auto start = std::chrono::steady_clock::now();
        SchedulerProbe scheduler;
        scheduler.replace_timer_manager(TimingWheelTimerManager(1'000ULL));
        auto timer = std::make_shared<CBTimer>(std::chrono::milliseconds(3), []() {});
        assert(scheduler.add_timer(timer));
        // 下限留出提交到查询之间的调度抖动；逐 tick 唤醒时这里不超过 1µs。
        const uint64_t wait_ns = scheduler.scheduler_poll_timeout_nanoseconds();
        if (std::chrono::steady_clock::now() - start < std::chrono::milliseconds(1)) {
            assert(wait_ns > 1'000'000ULL && wait_ns <= 2'816'000ULL);
            return;
        }
    }
    assert(false && "steady_clock preemption exceeded 1ms probe window");
}

void check_backend_specific_upper_bound()
{
    SchedulerProbe scheduler;
    scheduler.replace_timer_manager(TimingWheelTimerManager(100'000'000'000ULL));
    auto timer = TimeoutTimer::create(std::chrono::seconds(1));
    assert(scheduler.add_timer(timer));
    assert(scheduler.scheduler_poll_timeout_nanoseconds() <=
           static_cast<uint64_t>(GALAY_KERNEL_IO_POLL_TIMEOUT_MAX_MS) * 1'000'000ULL);
    assert(scheduler.scheduler_poll_timeout_io_uring_nanoseconds() <= GALAY_KERNEL_IO_POLL_WAIT_MAX_NS);
}

}  // namespace

int main()
{
    check_tick(50'000'000ULL);
    check_tick(100'000'000ULL);
    check_sub_millisecond_boundary();
    check_backend_specific_upper_bound();
    check_waits_for_next_event();
    check_skips_empty_ticks();
    std::cout << "T178-SchedulerPollTimeout PASS\n";
    return 0;
}
