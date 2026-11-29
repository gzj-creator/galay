/**
 * @file t221_io_sub_millisecond_sleep.cc
 * @brief 验证 IO 线程上的亚毫秒 sleep 不再被 poll 超时取整到 1ms。
 *
 * @details 1µs tick 下，IO 线程上的协程连续 sleep(100µs)。三个后端的 poll 都以纳秒精度
 * 等到下一事件，晚触发只剩内核定时余量（Linux timer slack 默认 50µs）。epoll 改用
 * epoll_pwait2 之前，毫秒超时向上取整且最少 1ms，每次 sleep 都要等满约 1ms。
 * 用独立调度器、首次启动前替换时间轮，不经调度器重启。
 */
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/common/timer_manager.hpp>
#include <galay/cpp/galay-kernel/core/io_scheduler.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iostream>
#include <vector>

using namespace galay::kernel;
using namespace std::chrono_literals;

namespace {

using Clock = std::chrono::steady_clock;

constexpr size_t kSamples = 41;
constexpr auto kDelay = 100us;

struct Probe {
    std::vector<std::chrono::nanoseconds> lateness;
    std::atomic<bool> done{false};
};

Task<void> sleep_repeatedly(Probe* probe)
{
    for (size_t i = 0; i < kSamples; ++i) {
        const auto start = Clock::now();
        co_await sleep(kDelay);
        probe->lateness.push_back(Clock::now() - start - kDelay);
    }
    probe->done.store(true, std::memory_order_release);
    probe->done.notify_one();
}

/** 跑一组亚毫秒 sleep，返回是否满足阈值；replace_tick 为 false 时使用 IO 调度器的默认时间轮。 */
bool check_lateness(const char* label, bool replace_tick)
{
    IOScheduler scheduler;
    if (replace_tick) {
        scheduler.replace_timer_manager(TimingWheelTimerManager(1'000ULL));
    }
    if (!scheduler.start()) {
        std::cerr << "[T221] " << label << ": scheduler start failed\n";
        return false;
    }
    Probe probe;
    if (!schedule_task(scheduler, sleep_repeatedly(&probe))) {
        scheduler.stop();
        std::cerr << "[T221] " << label << ": schedule failed\n";
        return false;
    }
    probe.done.wait(false, std::memory_order_acquire);
    scheduler.stop();

    auto lateness = probe.lateness;
    std::sort(lateness.begin(), lateness.end());
    const auto median = lateness[lateness.size() / 2];
    const auto median_us = std::chrono::duration_cast<std::chrono::microseconds>(median).count();
    // 中位数排除偶发调度抖动；取整到 1ms 时中位数约 900µs。
    if (lateness.front() < 0ns || median > 500us) {
        std::cerr << "[T221] " << label << ": sub-millisecond sleep lateness: min_us="
                  << std::chrono::duration_cast<std::chrono::microseconds>(lateness.front()).count()
                  << " median_us=" << median_us << '\n';
        return false;
    }
    std::cout << "[T221] " << label << " median_us=" << median_us << '\n';
    return true;
}

} // namespace

int main()
{
    const bool default_ok = check_lateness("default_tick", false);
    const bool explicit_ok = check_lateness("tick_1us", true);
    if (!default_ok || !explicit_ok) {
        return 1;
    }
    std::cout << "T221-IoSubMillisecondSleep PASS\n";
    return 0;
}
