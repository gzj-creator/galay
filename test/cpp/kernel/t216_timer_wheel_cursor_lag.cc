/**
 * @file t216_timer_wheel_cursor_lag.cc
 * @brief 验证时间轮在游标落后真实时间、tick 中途提交、超出最高层跨度以及回调内取消同槽
 *        定时器时，都不会提前触发、丢弃或丢失定时器。
 *
 * @details 每个场景都用真实时钟制造确定的游标滞后，修复前的实现会稳定失败：
 * - 插入：按“延迟”选层、按“真实 tick + 延迟”取槽，滞后超过一层跨度时槽位回绕，
 *   游标追赶时立即扫到（250ms 定时器约 0ms 触发）。
 * - 级联：按“游标 + 剩余时长”重新放置，滞后多少 tick 就提前多少 tick。
 * - tick 中途提交：按“向下取整的真实 tick + 向上取整的延迟”计算，最多提前 1 个 tick。
 * - 超出最高层跨度：单线程版拒绝，多线程版 push() 返回成功后又在入轮时丢弃。
 * - 回调内取消同槽定时器：链表移动后节点仍指向旧槽位，摘链破坏链表并丢失后续定时器。
 * - 回调内重新提交：时间轮刚变空时 push() 重置纪元，外层 tick() 仍按旧纪元的目标
 *   tick 推进，把新定时器立即扫出（循环 sleep 的协程每轮都会走到这里）。
 */
#include <galay/cpp/galay-kernel/common/timer_manager.hpp>
#include <galay/cpp/galay-kernel/common/timer_manager_mt.hpp>
#include <chrono>
#include <iostream>
#include <memory>
#include <thread>

namespace {

using Clock = std::chrono::steady_clock;
using galay::kernel::CBTimer;
using galay::kernel::ThreadSafeTimerManager;
using galay::kernel::TimingWheelTimerManager;
using namespace std::chrono_literals;

constexpr uint64_t kMillisecondTickNs = 1'000'000ULL;

/** 记录定时器提交与触发时刻，判断是否早于截止时刻。 */
class FireProbe
{
public:
    explicit FireProbe(std::chrono::nanoseconds delay)
        : m_delay(delay)
        , m_timer(std::make_shared<CBTimer>(delay, [this]() {
              m_fired_at = Clock::now();
              m_fired = true;
          }))
    {
    }

    FireProbe(const FireProbe&) = delete;
    FireProbe& operator=(const FireProbe&) = delete;

    template <typename Manager>
    bool submit(Manager& manager)
    {
        // 先记录再提交：定时器的截止时刻在 push() 内采样，不早于 submitted + delay。
        m_submitted = Clock::now();
        return manager.push(m_timer);
    }

    bool fired() const noexcept { return m_fired; }
    const std::shared_ptr<CBTimer>& timer() const noexcept { return m_timer; }

    bool verify(const char* manager_name, const char* scenario) const
    {
        if (!m_fired) {
            std::cerr << "[T216] " << manager_name << " " << scenario
                      << ": timer did not fire\n";
            return false;
        }
        const auto waited = m_fired_at - m_submitted;
        if (waited < m_delay) {
            std::cerr << "[T216] " << manager_name << " " << scenario
                      << ": fired early, waited_us="
                      << std::chrono::duration_cast<std::chrono::microseconds>(waited).count()
                      << " delay_us="
                      << std::chrono::duration_cast<std::chrono::microseconds>(m_delay).count()
                      << '\n';
            return false;
        }
        return true;
    }

private:
    std::chrono::nanoseconds m_delay;
    std::shared_ptr<CBTimer> m_timer;
    Clock::time_point m_submitted{};
    Clock::time_point m_fired_at{};
    bool m_fired = false;
};

template <typename Manager, typename Done>
void tick_until(Manager& manager, Done&& done, std::chrono::milliseconds budget)
{
    const auto deadline = Clock::now() + budget;
    while (!done() && Clock::now() < deadline) {
        manager.tick();
        if (!done()) {
            std::this_thread::sleep_for(200us);
        }
    }
}

/** 插入时游标落后 20 个 tick：250ms 定时器距游标已超出第 1 层跨度。 */
template <typename Manager>
bool check_lagging_cursor_insert(const char* name)
{
    Manager manager(kMillisecondTickNs);
    auto keep_alive = std::make_shared<CBTimer>(10s, []() {});
    if (!manager.push(keep_alive)) {
        std::cerr << "[T216] " << name << " keep-alive push failed\n";
        return false;
    }
    manager.tick();
    std::this_thread::sleep_for(20ms);

    FireProbe probe(250ms);
    if (!probe.submit(manager)) {
        std::cerr << "[T216] " << name << " lagging insert: push failed\n";
        return false;
    }
    tick_until(manager, [&]() { return probe.fired(); }, 1000ms);
    keep_alive->cancel();
    return probe.verify(name, "lagging-cursor insert");
}

/** 首次级联（tick 256）发生时游标已落后真实时间约 6 个 tick。 */
template <typename Manager>
bool check_lagging_cursor_cascade(const char* name)
{
    Manager manager(kMillisecondTickNs);
    FireProbe probe(270ms);
    if (!probe.submit(manager)) {
        std::cerr << "[T216] " << name << " lagging cascade: push failed\n";
        return false;
    }
    manager.tick();
    std::this_thread::sleep_for(262ms);
    tick_until(manager, [&]() { return probe.fired(); }, 1000ms);
    return probe.verify(name, "lagging-cursor cascade");
}

/** 在 20ms tick 的中途提交恰好 1 个 tick 的定时器。 */
template <typename Manager>
bool check_mid_tick_submission(const char* name)
{
    Manager manager(20 * kMillisecondTickNs);
    auto keep_alive = std::make_shared<CBTimer>(10s, []() {});
    if (!manager.push(keep_alive)) {
        std::cerr << "[T216] " << name << " keep-alive push failed\n";
        return false;
    }
    manager.tick();
    std::this_thread::sleep_for(15ms);

    FireProbe probe(20ms);
    if (!probe.submit(manager)) {
        std::cerr << "[T216] " << name << " mid-tick submission: push failed\n";
        return false;
    }
    tick_until(manager, [&]() { return probe.fired(); }, 1000ms);
    keep_alive->cancel();
    return probe.verify(name, "mid-tick submission");
}

/** 1µs tick 下五层跨度约 71.6 分钟，2 小时的定时器必须被接受并保留。 */
template <typename Manager>
bool check_beyond_top_span(const char* name)
{
    Manager manager(1'000ULL);
    FireProbe probe(2h);
    const bool accepted = probe.submit(manager);
    manager.tick();
    std::this_thread::sleep_for(2ms);
    manager.tick();
    const bool retained = manager.size() == 1;
    const bool early = probe.fired();
    probe.timer()->cancel();
    if (!accepted || !retained || early) {
        std::cerr << "[T216] " << name << " beyond top span: accepted=" << accepted
                  << " retained=" << retained << " fired_early=" << early << '\n';
        return false;
    }
    return true;
}

/** owner 线程上，到期回调取消同一槽位中尚未触发的定时器。 */
bool check_callback_cancels_slot_sibling()
{
    TimingWheelTimerManager manager(kMillisecondTickNs);
    int sibling_fired = 0;
    int tail_fired = 0;
    std::shared_ptr<CBTimer> sibling;
    // 5.3ms 让三个定时器落在同一个 tick（提交间隔远小于 0.7ms）。
    auto first = std::make_shared<CBTimer>(5300us, [&sibling]() { sibling->cancel(); });
    sibling = std::make_shared<CBTimer>(5300us, [&sibling_fired]() { ++sibling_fired; });
    auto tail = std::make_shared<CBTimer>(5300us, [&tail_fired]() { ++tail_fired; });
    if (!manager.push(first) || !manager.push(sibling) || !manager.push(tail)) {
        std::cerr << "[T216] slot sibling: push failed\n";
        return false;
    }
    tick_until(manager, [&]() { return tail_fired != 0; }, 200ms);
    if (sibling_fired != 0 || tail_fired != 1 || !manager.empty()) {
        std::cerr << "[T216] slot sibling: sibling_fired=" << sibling_fired
                  << " tail_fired=" << tail_fired << " size=" << manager.size() << '\n';
        return false;
    }
    return true;
}

/** 唯一的定时器在到期回调里提交下一个定时器，模拟协程循环 sleep。 */
bool check_rearm_from_callback()
{
    TimingWheelTimerManager manager(kMillisecondTickNs);
    FireProbe next(30ms);
    bool next_accepted = false;
    auto first = std::make_shared<CBTimer>(40ms, [&]() { next_accepted = next.submit(manager); });
    if (!manager.push(first)) {
        std::cerr << "[T216] re-arm: push failed\n";
        return false;
    }
    tick_until(manager, [&]() { return next.fired(); }, 1000ms);
    if (!next_accepted) {
        std::cerr << "[T216] re-arm: push from callback failed\n";
        return false;
    }
    return next.verify("single-thread", "re-arm from callback");
}

} // namespace

int main()
{
    bool ok = true;
    ok = check_lagging_cursor_insert<TimingWheelTimerManager>("single-thread") && ok;
    ok = check_lagging_cursor_insert<ThreadSafeTimerManager>("thread-safe") && ok;
    ok = check_lagging_cursor_cascade<TimingWheelTimerManager>("single-thread") && ok;
    ok = check_lagging_cursor_cascade<ThreadSafeTimerManager>("thread-safe") && ok;
    ok = check_mid_tick_submission<TimingWheelTimerManager>("single-thread") && ok;
    ok = check_mid_tick_submission<ThreadSafeTimerManager>("thread-safe") && ok;
    ok = check_beyond_top_span<TimingWheelTimerManager>("single-thread") && ok;
    ok = check_beyond_top_span<ThreadSafeTimerManager>("thread-safe") && ok;
    ok = check_callback_cancels_slot_sibling() && ok;
    ok = check_rearm_from_callback() && ok;
    if (!ok) {
        return 1;
    }
    std::cout << "T216-TimerWheelCursorLag PASS\n";
    return 0;
}
