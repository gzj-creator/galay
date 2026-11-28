/**
 * @file timer_clock.h
 * @brief TimerScheduler 忙轮询判断下一事件是否到达的两种时钟
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 忙轮询线程只用这里的时钟决定何时调用 tick()；定时器是否到期仍由时间轮按
 *          steady_clock 裁决，时钟偏快只会多检查一次，不会提前触发。两种时钟由
 *          TimerSchedulerConfig::clock_source 在线程启动时选定一次，循环内没有分支。
 */

#ifndef GALAY_KERNEL_TIMER_CLOCK_H
#define GALAY_KERNEL_TIMER_CLOCK_H

#include "timer_scheduler.h"
#include "../../galay-utils/system/rdtsc.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <optional>
#include <system_error>

namespace galay::kernel::detail
{

/** @brief 当前 steady_clock 时刻（纳秒）。 */
inline uint64_t steady_now_ns() noexcept
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

/** @brief 直接比较 steady_clock。 */
class SteadyPollClock
{
public:
    /**
     * @brief 记下距现在 remaining_ns 的截止点
     * @param remaining_ns 剩余纳秒
     * @return 截止点（steady-clock 纳秒）
     */
    uint64_t arm(uint64_t remaining_ns) const noexcept { return steady_now_ns() + remaining_ns; }

    /**
     * @brief 截止点是否已到
     * @param deadline arm() 的返回值
     * @return 已到达时返回 true
     */
    bool reached(uint64_t deadline) const noexcept { return steady_now_ns() >= deadline; }
};

/**
 * @brief CPU 计数器探测结果是否可用于忙轮询
 * @param create_error 创建计数器时的错误；成功时为空
 * @param invariant 计数频率是否恒定（x86 的 invariant TSC，AArch64 恒为 true）
 * @return 不可用时返回 kClockUnavailable，否则为空
 * @details 与硬件读取分开，便于注入各种探测结果测试错误路径。
 */
inline std::optional<TimerSchedulerError> cpu_counter_unusable(std::error_code create_error,
                                                               bool invariant) noexcept
{
    if (create_error) {
        return TimerSchedulerError(TimerSchedulerErrorCode::kClockUnavailable, create_error.value());
    }
    if (!invariant) {
        return TimerSchedulerError(TimerSchedulerErrorCode::kClockUnavailable);
    }
    return std::nullopt;
}

/**
 * @brief 读 x86 TSC 或 AArch64 CNTVCT_EL0 的时钟
 * @details 频率来自架构信息，缺失时由 utils::Rdtsc 对照 CLOCK_MONOTONIC_RAW 校准。
 *          校准频率可能有千分之几的误差，arm() 因此提前 1/64 到达，再由下一轮重新计算
 *          剩余时间逼近真实截止点；剩余误差每轮缩小 64 倍，不会因计数器偏慢而晚触发。
 */
class CounterPollClock
{
public:
    /**
     * @brief 创建计数器并校验频率恒定
     * @return 可用的时钟；平台不支持、无读取权限或 x86 不具备 invariant TSC 时返回 kClockUnavailable
     * @note x86 校准可能阻塞约 100ms，应在绑核之后调用。
     */
    static std::expected<CounterPollClock, TimerSchedulerError> create()
    {
        auto counter = utils::Rdtsc::create();
        if (!counter) {
            return std::unexpected(*cpu_counter_unusable(counter.error(), false));
        }
        if (const auto unusable = cpu_counter_unusable({}, counter->has_invariant_frequency())) {
            return std::unexpected(*unusable);
        }
        return CounterPollClock(*counter);
    }

    /**
     * @brief 记下距现在约 remaining_ns 的截止点，提前 remaining_ns / 64
     * @param remaining_ns 剩余纳秒
     * @return 截止点（计数器 tick）
     */
    uint64_t arm(uint64_t remaining_ns) const noexcept
    {
        constexpr uint64_t kNsPerSecond = 1'000'000'000ULL;
        const uint64_t early_ns = remaining_ns - remaining_ns / 64;
        const uint64_t frequency = m_counter.frequency_hz();
        // 按整秒和余数分开换算：余数小于 2^30，频率低于 2^34 时乘积不溢出。
        const uint64_t ticks = early_ns / kNsPerSecond * frequency +
                               early_ns % kNsPerSecond * frequency / kNsPerSecond;
        return m_counter.read_relaxed() + ticks;
    }

    /**
     * @brief 截止点是否已到
     * @param deadline arm() 的返回值
     * @return 已到达时返回 true
     */
    bool reached(uint64_t deadline) const noexcept { return m_counter.read_relaxed() >= deadline; }

    /**
     * @brief 计数频率
     * @return 每秒 tick 数
     */
    uint64_t frequency_hz() const noexcept { return m_counter.frequency_hz(); }

private:
    explicit CounterPollClock(utils::Rdtsc counter) noexcept
        : m_counter(counter)
    {
    }

    utils::Rdtsc m_counter;
};

} // namespace galay::kernel::detail

#endif // GALAY_KERNEL_TIMER_CLOCK_H
