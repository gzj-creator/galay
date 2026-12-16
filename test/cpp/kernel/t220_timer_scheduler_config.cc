/**
 * @file t220_timer_scheduler_config.cc
 * @brief 验证 TimerScheduler 的启动配置、忙轮询选核、CPU 计数器时钟与 Runtime 传参。
 *
 * @details
 * - 选核与计数器判断是纯函数，注入各种拓扑和探测结果覆盖全部错误路径。
 * - 配置：tick 为 0、阻塞模式设置计数器或绑核都拒绝；进程内第一次启动的配置生效，
 *   不同配置返回冲突，不指定配置时沿用；失败的启动不持有使用权。
 * - 忙轮询（Linux）：指定核、避开调用方的核、核已被认领、按允许集合自动选择、
 *   回调按时触发且不提前、停止后释放认领；CPU 计数器要么可用、要么返回 kClockUnavailable。
 *   macOS 不支持绑核，忙轮询启动返回 kCpuBindFailed。
 * - Runtime：配置错误与配置冲突以 kTimerSchedulerStartFailed 返回并带原因，不影响已运行的实例。
 */
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-kernel/core/timer_clock.h>
#include <galay/cpp/galay-kernel/core/timer_scheduler.h>
#include <galay/cpp/galay-utils/system/cpu.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <span>
#include <system_error>
#include <thread>
#include <vector>

using namespace galay::kernel;
using namespace std::chrono_literals;

namespace {

using Clock = std::chrono::steady_clock;
using Topology = std::expected<std::vector<unsigned>, std::error_code>;
using Cpus = std::vector<unsigned>;

bool g_ok = true;

void check(bool condition, const char* what)
{
    if (!condition) {
        std::cerr << "[T220] FAILED: " << what << '\n';
        g_ok = false;
    }
}

template <typename Result>
bool failed_with(const Result& result, TimerSchedulerErrorCode code)
{
    return !result && result.error().code() == code;
}

void check_cpu_candidates()
{
    const Topology isolated = Cpus{2, 3, 5};
    const Topology allowed = Cpus{0, 1, 2, 3};
    const Topology unreadable = std::unexpected(std::make_error_code(std::errc::operation_not_supported));
    const Cpus none;
    const Cpus avoid_two{2};
    const Cpus avoid_three{3};
    const Cpus avoid_low{0, 1};

    TimerSchedulerConfig fixed{.mode = TimerSchedulerMode::kBusyPoll, .cpu_policy = TimerSchedulerCpuPolicy::kBind, .cpu = 3};
    auto result = detail::timer_cpu_candidates(fixed, isolated, unreadable, none);
    check(result && *result == Cpus{3}, "fixed isolated cpu is the only candidate");
    check(failed_with(detail::timer_cpu_candidates(fixed, isolated, unreadable, avoid_three),
                      TimerSchedulerErrorCode::kCpuBusy),
          "fixed cpu used by the caller's schedulers is busy");
    fixed.cpu = 1;
    check(failed_with(detail::timer_cpu_candidates(fixed, isolated, unreadable, none),
                      TimerSchedulerErrorCode::kCpuNotIsolated),
          "fixed non-isolated cpu is rejected");
    fixed.require_isolated_cpu = false;
    result = detail::timer_cpu_candidates(fixed, unreadable, unreadable, none);
    check(result && *result == Cpus{1}, "isolation not required: isolcpus is not consulted");

    TimerSchedulerConfig automatic{.mode = TimerSchedulerMode::kBusyPoll};
    const auto unreadable_isolated = detail::timer_cpu_candidates(automatic, unreadable, allowed, none);
    check(failed_with(unreadable_isolated, TimerSchedulerErrorCode::kCpuBindFailed) &&
              unreadable_isolated.error().system_code() ==
                  std::make_error_code(std::errc::operation_not_supported).value(),
          "unreadable isolcpus keeps the system error");
    result = detail::timer_cpu_candidates(automatic, Topology(Cpus{5, 2, 3, 3}), unreadable, avoid_two);
    check(result && *result == Cpus{3, 5}, "auto selection: sorted isolated cpus minus the caller's");
    check(failed_with(detail::timer_cpu_candidates(automatic, Topology(Cpus{}), allowed, none),
                      TimerSchedulerErrorCode::kNoCpuAvailable),
          "auto selection without isolated cpus");
    check(failed_with(detail::timer_cpu_candidates(automatic, Topology(Cpus{2}), allowed, avoid_two),
                      TimerSchedulerErrorCode::kNoCpuAvailable),
          "auto selection when every isolated cpu is the caller's");

    automatic.require_isolated_cpu = false;
    result = detail::timer_cpu_candidates(automatic, unreadable, allowed, avoid_low);
    check(result && *result == Cpus{2, 3}, "auto selection from the allowed cpus");
    check(failed_with(detail::timer_cpu_candidates(automatic, isolated, unreadable, none),
                      TimerSchedulerErrorCode::kCpuBindFailed),
          "unreadable allowed cpus");
}

void check_counter_decision()
{
    check(!detail::cpu_counter_unusable({}, true), "invariant counter is usable");
    const auto variant = detail::cpu_counter_unusable({}, false);
    check(variant && variant->code() == TimerSchedulerErrorCode::kClockUnavailable &&
              variant->system_code() == 0,
          "counter without invariant frequency is rejected");
    const auto denied =
        detail::cpu_counter_unusable(std::make_error_code(std::errc::operation_not_permitted), true);
    check(denied && denied->code() == TimerSchedulerErrorCode::kClockUnavailable &&
              denied->system_code() == std::make_error_code(std::errc::operation_not_permitted).value(),
          "counter creation error keeps the system error");
}

template <typename PollClock>
std::chrono::nanoseconds spin_until_reached(const PollClock& clock, std::chrono::nanoseconds wait)
{
    const auto start = Clock::now();
    const auto deadline = clock.arm(static_cast<uint64_t>(wait.count()));
    while (!clock.reached(deadline)) {
    }
    return Clock::now() - start;
}

void check_poll_clocks()
{
    check(spin_until_reached(detail::SteadyPollClock{}, 500us) >= 500us, "steady poll clock is not early");
    const auto counter = detail::CounterPollClock::create();
    if (!counter) {
        check(counter.error().code() == TimerSchedulerErrorCode::kClockUnavailable,
              "cpu counter failure is kClockUnavailable");
        std::cout << "[T220] cpu counter unavailable, system_code=" << counter.error().system_code() << '\n';
        return;
    }
    // arm() 有意提前 1/64，最多早到约 31µs；忙轮询随后再按 steady_clock 确认。
    constexpr std::chrono::nanoseconds kWait = 2ms;
    const auto waited = spin_until_reached(*counter, kWait);
    check(waited >= kWait - kWait / 64 - 5us && waited < 50ms,
          "cpu counter poll clock reaches near the deadline");
}

void check_invalid_configs(TimerScheduler& timers)
{
    check(failed_with(timers.start(TimerSchedulerConfig{.tick_ns = 0}), TimerSchedulerErrorCode::kInvalidConfig),
          "zero tick is invalid");
    check(failed_with(timers.start(TimerSchedulerConfig{.clock_source = TimerClockSource::kCpuCounter}),
                      TimerSchedulerErrorCode::kInvalidConfig),
          "blocking mode with the cpu counter is invalid");
    check(failed_with(timers.start(TimerSchedulerConfig{.mode = TimerSchedulerMode::kBusyPoll,
                                                        .cpu_policy = TimerSchedulerCpuPolicy::kUnbound,
                                                        .cpu = 0}),
                      TimerSchedulerErrorCode::kInvalidConfig),
          "unbound busy poll with a cpu is invalid");
    check(failed_with(timers.start(TimerSchedulerConfig{.mode = TimerSchedulerMode::kBusyPoll,
                                                        .cpu_policy = TimerSchedulerCpuPolicy::kBind}),
                      TimerSchedulerErrorCode::kInvalidConfig),
          "bind policy without a cpu is invalid");
    check(failed_with(timers.start(TimerSchedulerConfig{.timer_slack_ns = 0}),
                      TimerSchedulerErrorCode::kInvalidConfig),
          "zero timer slack is invalid");
    check(failed_with(timers.start(TimerSchedulerConfig{.timer_slack_ns = 2'000'000'000ULL}),
                      TimerSchedulerErrorCode::kInvalidConfig),
          "timer slack above one second is invalid");
    check(failed_with(timers.start(TimerSchedulerConfig{.cpu = 0}), TimerSchedulerErrorCode::kInvalidConfig),
          "blocking mode with a cpu is invalid");
    check(!timers.is_running(), "a failed start does not leave the scheduler running");
}

void check_config_conflict(TimerScheduler& timers)
{
    const TimerSchedulerConfig fine{.tick_ns = 1'000};
    const TimerSchedulerConfig coarse{.tick_ns = 1'000'000};
    check(timers.start(fine).has_value() && timers.tick_duration() == 1'000, "first start applies its config");
    check(failed_with(timers.start(coarse), TimerSchedulerErrorCode::kConfigConflict),
          "a different config conflicts");
    check(timers.start().has_value(), "a start without config joins the running scheduler");
    check(timers.start(fine).has_value(), "the same config joins the running scheduler");
    timers.stop();
    timers.stop();
    check(timers.is_running(), "the scheduler keeps running while a user remains");
    timers.stop();
    check(!timers.is_running(), "the last stop stops the scheduler");
    check(timers.start(coarse).has_value() && timers.tick_duration() == 1'000'000,
          "a new config applies after a full stop");
    timers.stop();
}

/** 回调按时触发且不提前；返回是否在看门狗之内触发。 */
bool fires_on_time(TimerScheduler& timers, const char* what)
{
    std::atomic<bool> fired{false};
    Clock::time_point fired_at{};
    const auto submitted = Clock::now();
    auto timer = std::make_shared<CBTimer>(2ms, [&]() {
        fired_at = Clock::now();
        fired.store(true, std::memory_order_release);
    });
    if (!timers.add_timer(timer)) {
        check(false, what);
        return false;
    }
    const auto watchdog = Clock::now() + 2s;
    while (!fired.load(std::memory_order_acquire) && Clock::now() < watchdog) {
        std::this_thread::sleep_for(100us);
    }
    const bool on_time = fired.load(std::memory_order_acquire) && fired_at - submitted >= 2ms;
    check(on_time, what);
    return on_time;
}

void check_busy_poll(TimerScheduler& timers)
{
#if defined(__linux__)
    const auto isolated = galay::utils::CPU::isolated_cpus();
    const auto automatic = timers.start(TimerSchedulerConfig{.mode = TimerSchedulerMode::kBusyPoll});
    if (isolated && isolated->empty()) {
        check(failed_with(automatic, TimerSchedulerErrorCode::kNoCpuAvailable),
              "auto selection without isolated cpus fails");
    } else if (automatic) {
        const auto bound = timers.bound_cpu();
        check(bound && isolated &&
                  std::find(isolated->begin(), isolated->end(), *bound) != isolated->end(),
              "auto selection binds an isolated cpu");
        timers.stop();
    }

    const auto allowed = galay::utils::CPU::cpu_affinity();
    check(allowed && !allowed->empty(), "process affinity is readable");
    if (!allowed || allowed->empty()) {
        return;
    }
    const unsigned cpu = allowed->back();
    const TimerSchedulerConfig fixed{.mode = TimerSchedulerMode::kBusyPoll,
                                     .cpu_policy = TimerSchedulerCpuPolicy::kBind,
                                     .cpu = cpu, .require_isolated_cpu = false};

    check(failed_with(timers.start(fixed, std::span<const unsigned>(&cpu, 1)), TimerSchedulerErrorCode::kCpuBusy),
          "fixed cpu used by the caller's schedulers is busy");
    check(galay::utils::CPU::try_claim(cpu), "claim the timer cpu for the busy check");
    check(failed_with(timers.start(fixed), TimerSchedulerErrorCode::kCpuBusy),
          "fixed cpu claimed by another component is busy");
    galay::utils::CPU::release_claim(cpu);

    const auto started = timers.start(fixed);
    check(started.has_value(), "busy poll starts on a fixed cpu");
    if (started) {
        check(timers.bound_cpu() == cpu, "busy poll reports its cpu");
        check(galay::utils::CPU::is_claimed(cpu), "busy poll claims its cpu");
        fires_on_time(timers, "busy poll fires a callback timer on time");
        timers.stop();
        check(!galay::utils::CPU::is_claimed(cpu) && !timers.bound_cpu(), "stop releases the cpu");
    }

    Cpus others;
    std::copy_if(allowed->begin(), allowed->end(), std::back_inserter(others),
                 [cpu](unsigned candidate) { return candidate != cpu; });
    const auto any = timers.start(
        TimerSchedulerConfig{.mode = TimerSchedulerMode::kBusyPoll, .require_isolated_cpu = false}, others);
    check(any.has_value() && timers.bound_cpu() == cpu, "auto selection skips the caller's cpus");
    if (any) {
        timers.stop();
    }

    TimerSchedulerConfig counter = fixed;
    counter.clock_source = TimerClockSource::kCpuCounter;
    const auto counted = timers.start(counter);
    if (counted) {
        fires_on_time(timers, "busy poll with the cpu counter fires on time");
        timers.stop();
    } else {
        check(failed_with(counted, TimerSchedulerErrorCode::kClockUnavailable),
              "cpu counter failure is kClockUnavailable");
        std::cout << "[T220] busy poll cpu counter unavailable, system_code="
                  << counted.error().system_code() << '\n';
    }
    check(!galay::utils::CPU::is_claimed(cpu), "every busy poll attempt releases its cpu");
#else
    check(failed_with(timers.start(TimerSchedulerConfig{.mode = TimerSchedulerMode::kBusyPoll}),
                      TimerSchedulerErrorCode::kCpuBindFailed),
          "busy poll auto selection needs cpu binding");
    check(failed_with(timers.start(TimerSchedulerConfig{
                          .mode = TimerSchedulerMode::kBusyPoll, .cpu_policy = TimerSchedulerCpuPolicy::kBind,
                          .cpu = 0, .require_isolated_cpu = false}),
                      TimerSchedulerErrorCode::kCpuBindFailed),
          "busy poll on a fixed cpu needs cpu binding");
#endif
    check(!timers.is_running(), "busy poll checks leave the scheduler stopped");
}

Task<bool> sleep_briefly()
{
    co_await sleep(2ms);
    co_return true;
}

/** IO 时间轮 tick 由 RuntimeBuilder::io_timer_tick 设置：0 被拒绝，1µs 能正常启动并 sleep。 */
void check_io_timer_tick()
{
    Runtime zero = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0)
                       .io_timer_tick(0ns).build();
    const auto rejected = zero.start();
    check(!rejected && rejected.error().code() == RuntimeErrorCode::kInvalidConfig,
          "zero io timer tick is rejected");
    zero.stop();

    Runtime fine = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0)
                       .io_timer_tick(1us).build();
    check(fine.start().has_value(), "1us io timer tick starts");
    const auto slept = fine.block_on_io(sleep_briefly());
    check(slept && *slept, "io sleep works with a 1us tick");
    fine.stop();
}

void check_runtime_plumbing()
{
    TimerScheduler& timers = *TimerScheduler::get_instance();
    Runtime invalid = RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .timer_scheduler(TimerSchedulerConfig{.tick_ns = 0})
        .build();
    const auto rejected = invalid.start();
    check(!rejected && rejected.error().code() == RuntimeErrorCode::kTimerSchedulerStartFailed &&
              rejected.error().timer_error() &&
              rejected.error().timer_error()->code() == TimerSchedulerErrorCode::kInvalidConfig,
          "runtime reports an invalid timer config");
    const auto after_failure = invalid.blocking_executor().submit([] {});
    check(!after_failure && after_failure.error().code() == BlockingExecutorErrorCode::kStopping,
          "failed timer startup must close blocking task admission");
    invalid.stop();
    check(!timers.is_running(), "a runtime that failed to start holds no timer user");

    Runtime plain = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(1).build();
    check(plain.start().has_value(), "runtime with the default timer config starts");
    Runtime conflicting = RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .timer_scheduler(TimerSchedulerConfig{.tick_ns = 1'000'000})
        .build();
    const auto conflict = conflicting.start();
    check(!conflict && conflict.error().code() == RuntimeErrorCode::kTimerSchedulerStartFailed &&
              conflict.error().timer_error() &&
              conflict.error().timer_error()->code() == TimerSchedulerErrorCode::kConfigConflict,
          "runtime reports a conflicting timer config");
    const auto slept = plain.block_on_cpu(sleep_briefly());
    check(slept && *slept, "the first runtime keeps its timers after the conflict");
    conflicting.stop();
    plain.stop();
    check(!timers.is_running(), "runtimes release the timer scheduler");
}

} // namespace

/** timer slack 是可调接口：Linux 接受并启动，其他平台返回 kTimerSlackUnavailable。 */
void check_timer_slack(TimerScheduler& timers)
{
    const auto started = timers.start(TimerSchedulerConfig{.timer_slack_ns = 1});
#if defined(__linux__)
    check(started.has_value(), "linux accepts a timer slack");
    if (started) {
        fires_on_time(timers, "callback timer fires on time with a custom slack");
        timers.stop();
    }
#else
    check(failed_with(started, TimerSchedulerErrorCode::kTimerSlackUnavailable),
          "timer slack is unavailable on this platform");
#endif
    check(!timers.is_running(), "timer slack check leaves the scheduler stopped");
}

/** 不绑核的忙轮询在所有平台都能启动（macOS 上也是），不认领核，线程由内核调度。 */
void check_unbound_busy_poll(TimerScheduler& timers)
{
    const TimerSchedulerConfig unbound{
        .mode = TimerSchedulerMode::kBusyPoll, .cpu_policy = TimerSchedulerCpuPolicy::kUnbound};
    const auto started = timers.start(unbound);
    check(started.has_value(), "unbound busy poll starts on every platform");
    if (!started) {
        return;
    }
    check(!timers.bound_cpu(), "unbound busy poll reports no bound cpu");
    fires_on_time(timers, "unbound busy poll fires a callback timer on time");
    timers.stop();
    check(!timers.is_running(), "unbound busy poll stops");

    TimerSchedulerConfig counter = unbound;
    counter.clock_source = TimerClockSource::kCpuCounter;
    const auto counted = timers.start(counter);
    if (counted) {
        fires_on_time(timers, "unbound busy poll with the cpu counter fires on time");
        timers.stop();
    } else {
        check(failed_with(counted, TimerSchedulerErrorCode::kClockUnavailable),
              "unbound cpu counter failure is kClockUnavailable");
    }
}

int main()
{
    TimerScheduler& timers = *TimerScheduler::get_instance();
    check_cpu_candidates();
    check_counter_decision();
    check_poll_clocks();
    check_invalid_configs(timers);
    check_config_conflict(timers);
    check_busy_poll(timers);
    check_unbound_busy_poll(timers);
    check_timer_slack(timers);
    check_io_timer_tick();
    check_runtime_plumbing();
    if (!g_ok) {
        return 1;
    }
    std::cout << "T220-TimerSchedulerConfig PASS\n";
    return 0;
}
