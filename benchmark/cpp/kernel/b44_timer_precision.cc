/**
 * @file b44_timer_precision.cc
 * @brief 定时器精度与空闲开销：IO 本地时间轮与全局 TimerScheduler 两条路径。
 *
 * @details 输出每种配置的晚触发 p50/p99/max（微秒）、提前触发次数，以及挂一个
 * 30s 定时器空等时每秒消耗的进程 CPU 时间。
 * - io：协程在 IO 线程上 sleep，走该线程的 TimingWheelTimerManager；
 *   tick 依次取 1ms（默认）、10µs、1µs。
 * - cpu：协程在 ParallelScheduler 上 sleep，经 TimerScheduler 唤醒。
 * - callback：CBTimer 直接提交到 TimerScheduler，在定时器线程上测回调时刻，
 *   不含唤醒消费者线程的开销。
 * - *_busy_poll：TimerScheduler 忙轮询模式。callback 同上；spin_consumer 由忙等原子变量的
 *   消费者线程计时；cpu 为阻塞在 ParallelScheduler 上的消费者，含跨线程唤醒。
 *   未指定 --timer-cpu 时自动选择隔离核，没有可用核时跳过并输出原因。
 *
 * 用法：benchmark_kernel_timer_precision [--samples N] [--timer-cpu CPU | --timer-unbound]
 *       [--timer-clock steady|counter] [--timer-slack-ns NS]
 */
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/common/timer_manager.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-kernel/core/timer_scheduler.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <sys/resource.h>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace galay::kernel;
using namespace std::chrono_literals;

namespace {

using Clock = std::chrono::steady_clock;

constexpr auto kIdleTimer = 30s;
constexpr auto kIdleWindow = 1s;

struct LatenessStats {
    size_t samples = 0;
    double p50_us = 0;
    double p99_us = 0;
    double max_us = 0;
    size_t early = 0;
};

/** @brief 记录相对截止时刻的偏差；负值表示提前触发。 */
LatenessStats summarize(std::vector<int64_t> lateness_ns)
{
    LatenessStats stats;
    stats.samples = lateness_ns.size();
    if (lateness_ns.empty()) {
        return stats;
    }
    stats.early = static_cast<size_t>(
        std::count_if(lateness_ns.begin(), lateness_ns.end(), [](int64_t v) { return v < 0; }));
    std::sort(lateness_ns.begin(), lateness_ns.end());
    const auto at = [&lateness_ns](double q) {
        const size_t index = std::min(lateness_ns.size() - 1,
                                      static_cast<size_t>(q * static_cast<double>(lateness_ns.size())));
        return static_cast<double>(lateness_ns[index]) / 1000.0;
    };
    stats.p50_us = at(0.50);
    stats.p99_us = at(0.99);
    stats.max_us = static_cast<double>(lateness_ns.back()) / 1000.0;
    return stats;
}

void print_lateness(const char* path, uint64_t tick_ns, std::chrono::nanoseconds delay,
                    const LatenessStats& stats)
{
    std::printf("[B44] path=%s tick_ns=%llu delay_us=%.1f samples=%zu late_p50_us=%.1f "
                "late_p99_us=%.1f late_max_us=%.1f early=%zu\n",
                path, static_cast<unsigned long long>(tick_ns),
                static_cast<double>(delay.count()) / 1000.0, stats.samples, stats.p50_us,
                stats.p99_us, stats.max_us, stats.early);
}

struct IdleCost {
    double cpu_ms_per_s = -1.0;      ///< 每秒进程 CPU 时间
    double switches_per_s = -1.0;    ///< 每秒上下文切换次数，近似唤醒次数
};

void print_idle(const char* path, uint64_t tick_ns, const IdleCost& cost)
{
    std::printf("[B44] path=%s tick_ns=%llu idle_timer_s=%lld cpu_ms_per_s=%.3f "
                "ctx_switches_per_s=%.0f\n",
                path, static_cast<unsigned long long>(tick_ns),
                static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(kIdleTimer).count()),
                cost.cpu_ms_per_s, cost.switches_per_s);
}

/** @brief 主线程睡眠一个窗口，返回期间整个进程每秒的 CPU 时间与上下文切换次数。 */
IdleCost measure_idle_cost()
{
    rusage before{};
    rusage after{};
    if (::getrusage(RUSAGE_SELF, &before) != 0) {
        return {};
    }
    const auto wall_before = Clock::now();
    std::this_thread::sleep_for(kIdleWindow);
    if (::getrusage(RUSAGE_SELF, &after) != 0) {
        return {};
    }
    const double wall_s = std::chrono::duration<double>(Clock::now() - wall_before).count();
    const auto cpu_us = [](const rusage& usage) {
        return static_cast<double>(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * 1e6 +
               static_cast<double>(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec);
    };
    const auto switches = [](const rusage& usage) {
        return static_cast<double>(usage.ru_nvcsw + usage.ru_nivcsw);
    };
    return {
        .cpu_ms_per_s = (cpu_us(after) - cpu_us(before)) / 1000.0 / wall_s,
        .switches_per_s = (switches(after) - switches(before)) / wall_s,
    };
}

Task<std::vector<int64_t>> sleep_lateness(size_t samples, std::chrono::nanoseconds delay)
{
    std::vector<int64_t> lateness;
    lateness.reserve(samples);
    for (size_t i = 0; i < samples; ++i) {
        const auto start = Clock::now();
        co_await sleep(delay);
        const auto waited = Clock::now() - start;
        lateness.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(waited - delay).count());
    }
    co_return lateness;
}

/** @brief 在 IO 调度器线程上运行的一段测量，完成后由主线程读取结果。 */
struct IoProbe {
    std::vector<int64_t> lateness;
    bool armed = false;
    std::atomic<bool> done{false};

    void finish() noexcept
    {
        done.store(true, std::memory_order_release);
        done.notify_one();
    }

    void wait() noexcept
    {
        done.wait(false, std::memory_order_acquire);
        done.store(false, std::memory_order_relaxed);
    }
};

Task<void> io_sleep_lateness(IoProbe* probe, size_t samples, std::chrono::nanoseconds delay)
{
    auto lateness = co_await sleep_lateness(samples, delay);
    if (lateness) {
        probe->lateness = std::move(*lateness);
    }
    probe->finish();
}

Task<void> arm_idle_timer(IoProbe* probe)
{
    Scheduler* scheduler = detail::current_scheduler();
    probe->armed = scheduler != nullptr &&
        scheduler->add_timer(std::make_shared<CBTimer>(kIdleTimer, []() {}));
    probe->finish();
    co_return;
}

/**
 * @brief 独立 IO 调度器：首次启动前替换时间轮
 * @details 不经 Runtime 的 start → stop → start；io_uring 环以 SINGLE_ISSUER 创建，
 *          重启后由新线程提交会失败，事件循环空转，测得的空闲开销不再反映定时器。
 */
bool run_io_path(std::optional<uint64_t> tick_opt, std::chrono::nanoseconds delay, size_t samples)
{
    const uint64_t tick_ns = tick_opt.value_or(GALAY_KERNEL_TIMER_WHEEL_TICK_NS);
    IOScheduler scheduler;
    if (tick_opt) {
        scheduler.replace_timer_manager(TimingWheelTimerManager(*tick_opt));
    }
    if (!scheduler.start()) {
        std::fprintf(stderr, "[B44] io scheduler start failed\n");
        return false;
    }
    IoProbe probe;
    if (!schedule_task(scheduler, io_sleep_lateness(&probe, samples, delay))) {
        scheduler.stop();
        return false;
    }
    probe.wait();
    print_lateness("io", tick_ns, delay, summarize(std::move(probe.lateness)));

    // 对照：时间轮为空时的空闲开销，区分定时器路径和事件循环本身。
    print_idle("io_empty_wheel", tick_ns, measure_idle_cost());
    if (!schedule_task(scheduler, arm_idle_timer(&probe))) {
        scheduler.stop();
        return false;
    }
    probe.wait();
    if (!probe.armed) {
        scheduler.stop();
        return false;
    }
    print_idle("io", tick_ns, measure_idle_cost());
    scheduler.stop();
    return true;
}

/**
 * @brief ParallelScheduler 上 sleep，经 TimerScheduler 唤醒
 * @param busy_wheel 为 true 时先挂一个长定时器：时间轮不再变空，纪元不会在每次提交时
 *        重新对齐，晚触发包含 tick 量化误差
 */
bool run_cpu_path(std::chrono::nanoseconds delay, size_t samples, bool busy_wheel)
{
    Runtime runtime = RuntimeBuilder().io_scheduler_count(0).parallel_scheduler_count(1).build();
    if (!runtime.start()) {
        std::fprintf(stderr, "[B44] cpu runtime start failed\n");
        return false;
    }
    TimerScheduler* timers = TimerScheduler::get_instance();
    auto background = std::make_shared<CBTimer>(kIdleTimer, []() {});
    if (busy_wheel && !timers->add_timer(background)) {
        runtime.stop();
        return false;
    }
    auto lateness = runtime.block_on_cpu(sleep_lateness(samples, delay));
    background->cancel();
    const uint64_t tick_ns = timers->tick_duration();
    runtime.stop();
    if (!lateness) {
        return false;
    }
    print_lateness(busy_wheel ? "cpu_busy_wheel" : "cpu", tick_ns, delay,
                   summarize(std::move(*lateness)));
    return true;
}

/** @brief 消费端如何等待定时器回调发出的通知。 */
enum class Consumer {
    kCallback,  ///< 在回调里计时，不含通知消费者的开销
    kSpin,      ///< 消费者线程忙等原子变量
};

/**
 * @brief CBTimer 直接交给 TimerScheduler
 * @param label 输出里的路径名
 * @param config TimerScheduler 配置
 * @param consumer 计时位置
 */
bool run_timer_path(const char* label, const TimerSchedulerConfig& config, Consumer consumer,
                    std::chrono::nanoseconds delay, size_t samples)
{
    TimerScheduler* timers = TimerScheduler::get_instance();
    if (const auto started = timers->start(config); !started) {
        std::printf("[B44] path=%s skipped: %s (system_code=%d)\n", label,
                    std::string(started.error().message()).c_str(), started.error().system_code());
        return config.mode == TimerSchedulerMode::kBusyPoll;
    }
    std::vector<int64_t> lateness;
    lateness.reserve(samples);
    for (size_t i = 0; i < samples; ++i) {
        std::atomic<int64_t> fired_ns{0};
        const auto submitted = Clock::now();
        auto timer = std::make_shared<CBTimer>(delay, [&fired_ns, submitted, delay]() {
            const auto waited = Clock::now() - submitted;
            fired_ns.store(std::chrono::duration_cast<std::chrono::nanoseconds>(waited - delay).count() + 1,
                           std::memory_order_release);
        });
        if (!timers->add_timer(timer)) {
            timers->stop();
            return false;
        }
        if (consumer == Consumer::kSpin) {
            while (fired_ns.load(std::memory_order_acquire) == 0) {
            }
            const auto waited = Clock::now() - submitted;
            lateness.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(waited - delay).count());
        } else {
            while (fired_ns.load(std::memory_order_acquire) == 0) {
                std::this_thread::yield();
            }
            lateness.push_back(fired_ns.load(std::memory_order_relaxed) - 1);
        }
    }
    print_lateness(label, timers->tick_duration(), delay, summarize(std::move(lateness)));

    if (consumer == Consumer::kCallback) {
        if (!timers->add_timer(std::make_shared<CBTimer>(kIdleTimer, []() {}))) {
            timers->stop();
            return false;
        }
        print_idle(config.mode == TimerSchedulerMode::kBusyPoll ? "timer_scheduler_busy_poll"
                                                                 : "timer_scheduler",
                   timers->tick_duration(), measure_idle_cost());
    }
    timers->stop();
    return true;
}

/** @brief ParallelScheduler 上 sleep，TimerScheduler 忙轮询：消费者阻塞，需要跨线程唤醒。 */
bool run_cpu_path_busy_poll(const TimerSchedulerConfig& config, std::chrono::nanoseconds delay,
                            size_t samples)
{
    Runtime runtime = RuntimeBuilder()
        .io_scheduler_count(0)
        .parallel_scheduler_count(1)
        .timer_scheduler(config)
        .build();
    if (const auto started = runtime.start(); !started) {
        const auto timer_error = started.error().timer_error();
        std::printf("[B44] path=cpu_busy_poll skipped: %s\n",
                    timer_error ? std::string(timer_error->message()).c_str()
                                : std::string(started.error().message()).c_str());
        return true;
    }
    auto lateness = runtime.block_on_cpu(sleep_lateness(samples, delay));
    const uint64_t tick_ns = TimerScheduler::get_instance()->tick_duration();
    runtime.stop();
    if (!lateness) {
        return false;
    }
    print_lateness("cpu_busy_poll", tick_ns, delay, summarize(std::move(*lateness)));
    return true;
}

struct Options {
    size_t samples = 500;
    std::optional<unsigned> timer_cpu;  ///< 指定核时为绑核（kBind）
    bool timer_unbound = false;         ///< --timer-unbound：不绑核（kUnbound）；与 --timer-cpu 互斥
    std::optional<uint64_t> timer_slack_ns;  ///< 定时器线程 timer slack（Linux）
    TimerClockSource clock_source = TimerClockSource::kSteady;
};

template <typename Value>
bool parse_number(std::string_view text, Value& value)
{
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
}

bool parse_options(int argc, char** argv, Options& options)
{
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--timer-unbound") {
            options.timer_unbound = true;
            continue;
        }
        if (i + 1 == argc) {
            return false;
        }
        const std::string_view value(argv[++i]);
        if (arg == "--samples") {
            if (!parse_number(value, options.samples) || options.samples == 0) {
                return false;
            }
        } else if (arg == "--timer-cpu") {
            unsigned cpu = 0;
            if (!parse_number(value, cpu)) {
                return false;
            }
            options.timer_cpu = cpu;
        } else if (arg == "--timer-slack-ns") {
            uint64_t slack = 0;
            if (!parse_number(value, slack)) {
                return false;
            }
            options.timer_slack_ns = slack;
        } else if (arg == "--timer-clock") {
            if (value == "steady") {
                options.clock_source = TimerClockSource::kSteady;
            } else if (value == "counter") {
                options.clock_source = TimerClockSource::kCpuCounter;
            } else {
                return false;
            }
        } else {
            return false;
        }
    }
    return !(options.timer_unbound && options.timer_cpu);
}

} // namespace

int main(int argc, char** argv)
{
    Options options;
    if (!parse_options(argc, argv, options)) {
        std::fprintf(stderr, "usage: %s [--samples N] [--timer-cpu CPU | --timer-unbound] [--timer-clock steady|counter] [--timer-slack-ns NS]\n",
                     argv[0]);
        return 2;
    }
    const size_t samples = options.samples;
    bool ok = true;
    // IO 调度器默认时间轮（GALAY_KERNEL_TIMER_WHEEL_TICK_NS），用于检查默认 tick 的空闲开销与精度。
    ok = run_io_path(std::nullopt, 20us, samples) && ok;
    ok = run_io_path(std::nullopt, 1ms, samples) && ok;
    for (const uint64_t tick_ns : {1'000'000ULL, 10'000ULL, 1'000ULL}) {
        ok = run_io_path(tick_ns, 20us, samples) && ok;
        ok = run_io_path(tick_ns, 1ms, samples) && ok;
    }
    ok = run_cpu_path(1ms, samples, false) && ok;
    ok = run_cpu_path(1ms, samples, true) && ok;
    const TimerSchedulerConfig blocking{.timer_slack_ns = options.timer_slack_ns};
    ok = run_timer_path("callback", blocking, Consumer::kCallback, 1ms, samples) && ok;

    // 指定 --timer-cpu 时不要求隔离核，便于在没有 isolcpus 的机器上测量。
    // 绑核方式：指定核为 kBind；--timer-unbound 为 kUnbound；否则 kAuto 自动选择隔离核。
    const auto policy = options.timer_unbound ? TimerSchedulerCpuPolicy::kUnbound
                        : options.timer_cpu   ? TimerSchedulerCpuPolicy::kBind
                                              : TimerSchedulerCpuPolicy::kAuto;
    const TimerSchedulerConfig busy{
        .mode = TimerSchedulerMode::kBusyPoll,
        .clock_source = options.clock_source,
        .cpu_policy = policy,
        .cpu = options.timer_cpu,
        .require_isolated_cpu = policy == TimerSchedulerCpuPolicy::kAuto,
        .timer_slack_ns = options.timer_slack_ns,
    };
    ok = run_timer_path("callback_busy_poll", busy, Consumer::kCallback, 1ms, samples) && ok;
    ok = run_timer_path("spin_consumer_busy_poll", busy, Consumer::kSpin, 1ms, samples) && ok;
    ok = run_cpu_path_busy_poll(busy, 1ms, samples) && ok;
    if (!ok) {
        std::fprintf(stderr, "[B44] FAILED\n");
        return 1;
    }
    std::printf("[B44] PASS\n");
    return 0;
}
