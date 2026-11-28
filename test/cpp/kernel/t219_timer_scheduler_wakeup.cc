/**
 * @file t219_timer_scheduler_wakeup.cc
 * @brief 验证 TimerScheduler 按下一事件阻塞时的唤醒与回收语义。
 *
 * @details
 * - 先提交 10s 定时器，定时器线程按它计划休眠；再提交 5ms 定时器，必须按时触发。
 *   提交方只在截止时刻早于计划唤醒时刻时唤醒线程，漏唤醒时 5ms 定时器要等到
 *   计划唤醒时刻（数十毫秒乃至 10s）才触发。
 * - 已取消的 10s 定时器留在高层槽位，靠渐进扫描回收。定时器线程长时间休眠时
 *   扫描也必须按真实时间推进，1 秒内回收全部 1000 个。
 */
#include <galay/cpp/galay-kernel/core/timer_scheduler.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <thread>
#include <vector>

using namespace galay::kernel;
using namespace std::chrono_literals;

namespace {

using Clock = std::chrono::steady_clock;

bool check_earlier_submission_wakes(TimerScheduler& timers)
{
    auto far = std::make_shared<CBTimer>(10s, []() {});
    if (!timers.add_timer(far)) {
        std::cerr << "[T219] far timer rejected\n";
        return false;
    }
    std::vector<int64_t> lateness_us;
    for (int round = 0; round < 5; ++round) {
        // 让定时器线程进入按 10s 定时器计划的休眠。
        std::this_thread::sleep_for(20ms);
        std::atomic<bool> fired{false};
        Clock::time_point fired_at{};
        const auto submitted = Clock::now();
        auto near = std::make_shared<CBTimer>(5ms, [&]() {
            fired_at = Clock::now();
            fired.store(true, std::memory_order_release);
        });
        if (!timers.add_timer(near)) {
            std::cerr << "[T219] near timer rejected\n";
            far->cancel();
            return false;
        }
        const auto watchdog = Clock::now() + 2s;
        while (!fired.load(std::memory_order_acquire) && Clock::now() < watchdog) {
            std::this_thread::sleep_for(200us);
        }
        if (!fired.load(std::memory_order_acquire)) {
            std::cerr << "[T219] 5ms timer did not fire within 2s\n";
            far->cancel();
            return false;
        }
        const auto waited = fired_at - submitted;
        if (waited < 5ms) {
            std::cerr << "[T219] 5ms timer fired early\n";
            far->cancel();
            return false;
        }
        lateness_us.push_back(std::chrono::duration_cast<std::chrono::microseconds>(waited - 5ms).count());
    }
    far->cancel();
    std::sort(lateness_us.begin(), lateness_us.end());
    // 中位数排除偶发的调度抖动；漏唤醒时每轮都要多等约 30ms。
    const int64_t median_us = lateness_us[lateness_us.size() / 2];
    if (median_us > 10'000) {
        std::cerr << "[T219] earlier submission did not wake the timer thread, median lateness "
                  << median_us << "us\n";
        return false;
    }
    return true;
}

bool check_cancelled_long_timers_reclaimed(TimerScheduler& timers)
{
    constexpr size_t kCount = 1000;
    std::vector<Timer::ptr> pending;
    pending.reserve(kCount);
    for (size_t i = 0; i < kCount; ++i) {
        auto timer = std::make_shared<CBTimer>(10s, []() {});
        if (!timers.add_timer(timer)) {
            std::cerr << "[T219] long timer rejected\n";
            return false;
        }
        pending.push_back(std::move(timer));
    }
    // 等它们全部入轮，再让定时器线程休眠一会儿。
    std::this_thread::sleep_for(100ms);
    for (const auto& timer : pending) {
        timer->cancel();
    }
    const auto cancelled_at = Clock::now();
    while (timers.size() != 0 && Clock::now() - cancelled_at < 3s) {
        std::this_thread::sleep_for(5ms);
    }
    const auto reclaimed_after = Clock::now() - cancelled_at;
    if (timers.size() != 0 || reclaimed_after > 1s) {
        std::cerr << "[T219] cancelled long timers not reclaimed: remaining=" << timers.size()
                  << " after_ms="
                  << std::chrono::duration_cast<std::chrono::milliseconds>(reclaimed_after).count()
                  << '\n';
        return false;
    }
    return true;
}

} // namespace

int main()
{
    TimerScheduler& timers = *TimerScheduler::get_instance();
    if (const auto started = timers.start(); !started) {
        std::cerr << "[T219] TimerScheduler start failed: " << started.error().message() << '\n';
        return 1;
    }
    const bool woke = check_earlier_submission_wakes(timers);
    const bool reclaimed = check_cancelled_long_timers_reclaimed(timers);
    timers.stop();
    if (!woke || !reclaimed) {
        return 1;
    }
    std::cout << "T219-TimerSchedulerWakeup PASS\n";
    return 0;
}
