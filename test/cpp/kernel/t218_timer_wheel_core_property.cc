/**
 * @file t218_timer_wheel_core_property.cc
 * @brief 用整数 tick 驱动 TimerWheelCore，与 std::multimap 参考模型逐一对比。
 *
 * @details 引擎不读时钟，测试用假时钟 `now` 直接给出推进目标：
 * - 随机插入（含已过期、跨层、超出最高层跨度）、立即摘除、延迟取消（留在轮中，
 *   由级联丢弃或触发时忽略）和推进；推进间隔随机，制造游标落后假时钟的滞后。
 * - 到期回调和丢弃回调内随机重入：插入、摘除同槽兄弟节点、延迟取消。
 * - 每个定时器的期望触发 tick 为插入时的 `max(到期 tick, 游标)`。回调里核对：
 *   参考模型中没有更早的条目，且该定时器的期望 tick 等于当前触发 tick；
 *   推进返回后核对：所有期望 tick 不晚于目标的定时器都已触发。
 * - 下一事件 tick 必须不早于游标、不晚于参考模型中最早的期望 tick；没有节点时为空。
 * 共 4 个种子、约 10^6 次操作。
 */
#include <galay/cpp/galay-kernel/common/timer_wheel_core.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <map>
#include <optional>
#include <random>
#include <vector>

namespace galay::kernel::detail {

struct TimerWheelCoreTestAccess {
    /** 位图第 i 位置位当且仅当第 i 个槽位非空。 */
    static bool bitmap_matches_slots(const TimerWheelCore& core)
    {
        for (size_t index = 0; index < TimerWheelCore::kSlotCount; ++index) {
            if (core.test_bit(index) == core.m_slots[index].empty()) {
                return false;
            }
        }
        return true;
    }
};

} // namespace galay::kernel::detail

namespace {

using galay::kernel::Timer;
using galay::kernel::detail::TimerWheelCore;
using galay::kernel::detail::TimerWheelCoreTestAccess;
using galay::kernel::detail::TimerWheelGeometry;

enum class ProbeState {
    kIdle,      ///< 不在轮中
    kLinked,    ///< 在轮中且有效
    kLazyDead,  ///< 已逻辑取消但仍留在轮中（模拟跨线程取消）
};

class ProbeTimer final : public Timer
{
public:
    ProbeTimer()
        : Timer(std::chrono::nanoseconds(0))
    {
    }

    void handle_timeout() override {}

    size_t id = 0;
    ProbeState state = ProbeState::kIdle;
};

struct Failure {
    bool failed = false;
    uint64_t seed = 0;
    size_t op = 0;

    void fail(const char* what, uint64_t a = 0, uint64_t b = 0)
    {
        if (!failed) {
            std::cerr << "[T218] seed=" << seed << " op=" << op << ": " << what
                      << " (" << a << ", " << b << ")\n";
        }
        failed = true;
    }
};

class PropertyRun
{
public:
    PropertyRun(uint64_t seed, size_t timer_count)
        : m_rng(seed)
        , m_timers(timer_count)
        , m_positions(timer_count)
    {
        m_failure.seed = seed;
        for (size_t i = 0; i < m_timers.size(); ++i) {
            m_timers[i].id = i;
        }
    }

    bool run(size_t operations)
    {
        for (size_t op = 0; op < operations && !m_failure.failed; ++op) {
            m_failure.op = op;
            step();
            if (op % 4096 == 0) {
                check_node_count();
            }
            if (op % 100'000 == 99'999) {
                // 移动只转移槽位指针，节点记录的槽位地址必须继续有效。
                TimerWheelCore moved(std::move(m_core));
                m_core = std::move(moved);
            }
        }
        if (!m_failure.failed) {
            drain_and_check();
        }
        return !m_failure.failed;
    }

private:
    uint64_t random_below(uint64_t bound) { return bound == 0 ? 0 : m_rng() % bound; }

    bool chance(unsigned percent) { return random_below(100) < percent; }

    /** 到期距离覆盖第 1 层、各高层、跨层边界以及超出最高层跨度的情况。 */
    uint64_t random_delay()
    {
        switch (random_below(8)) {
        case 0: return random_below(4);
        case 1: return random_below(TimerWheelGeometry::kWheel1Span + 8);
        case 2: return random_below(TimerWheelGeometry::kWheel2Span + 8);
        case 3: return random_below(TimerWheelGeometry::kWheel3Span + 8);
        case 4: return random_below(TimerWheelGeometry::kWheel4Span + 8);
        case 5: return TimerWheelGeometry::kWheel5Span - 4 + random_below(8);
        case 6: return random_below(TimerWheelGeometry::kWheel5Span * 4);
        default: {
            // 恰好落在某层跨度附近。
            const uint64_t spans[] = {TimerWheelGeometry::kWheel1Span, TimerWheelGeometry::kWheel2Span,
                                      TimerWheelGeometry::kWheel3Span, TimerWheelGeometry::kWheel4Span};
            return spans[random_below(4)] - 2 + random_below(4);
        }
        }
    }

    /** 推进距离：多数很短，偶尔跨越高层级联点乃至整圈最高层。 */
    uint64_t random_jump()
    {
        switch (random_below(10)) {
        case 0: return 0;
        case 1:
        case 2:
        case 3: return 1 + random_below(8);
        case 4:
        case 5: return random_below(TimerWheelGeometry::kWheel1Span * 2);
        case 6: return random_below(TimerWheelGeometry::kWheel2Span * 2);
        case 7: return random_below(TimerWheelGeometry::kWheel3Span * 2);
        case 8: return random_below(TimerWheelGeometry::kWheel4Span * 2);
        default: return chance(5) ? random_below(TimerWheelGeometry::kWheel5Span * 2) : 1;
        }
    }

    ProbeTimer* random_timer_in(ProbeState state)
    {
        for (int attempt = 0; attempt < 8; ++attempt) {
            ProbeTimer& timer = m_timers[random_below(m_timers.size())];
            if (timer.state == state) {
                return &timer;
            }
        }
        return nullptr;
    }

    void insert_random()
    {
        ProbeTimer* timer = random_timer_in(ProbeState::kIdle);
        if (timer == nullptr) {
            return;
        }
        uint64_t expiry = m_now + random_delay();
        if (chance(3)) {
            // 截止 tick 早于游标：引擎须放入游标所在槽位，下一次推进立即触发。
            const uint64_t back = random_below(16);
            expiry = m_core.cursor() > back ? m_core.cursor() - back : 0;
        }
        const uint64_t expected = expiry < m_core.cursor() ? m_core.cursor() : expiry;
        m_core.insert(timer, expiry);
        timer->state = ProbeState::kLinked;
        m_positions[timer->id] = m_model.emplace(expected, timer->id);
    }

    void unlink_random()
    {
        ProbeTimer* timer = random_timer_in(ProbeState::kLinked);
        if (timer == nullptr) {
            return;
        }
        m_core.unlink(timer);
        timer->state = ProbeState::kIdle;
        m_model.erase(m_positions[timer->id]);
    }

    void lazy_cancel_random()
    {
        ProbeTimer* timer = random_timer_in(ProbeState::kLinked);
        if (timer == nullptr) {
            return;
        }
        timer->state = ProbeState::kLazyDead;
        ++m_lazy_in_wheel;
        m_model.erase(m_positions[timer->id]);
    }

    void reenter()
    {
        const uint64_t action = random_below(10);
        if (action < 4) {
            insert_random();
        } else if (action < 8) {
            unlink_random();
        } else {
            lazy_cancel_random();
        }
    }

    void on_expire(Timer* node)
    {
        auto* timer = static_cast<ProbeTimer*>(node);
        if (timer->state == ProbeState::kLazyDead) {
            timer->state = ProbeState::kIdle;
            --m_lazy_in_wheel;
            return;
        }
        if (timer->state != ProbeState::kLinked) {
            m_failure.fail("expired timer is not linked", timer->id);
            return;
        }
        // 引擎先推进游标再触发，当前触发 tick 为游标减一。
        const uint64_t fire_tick = m_core.cursor() - 1;
        const uint64_t expected = m_positions[timer->id]->first;
        if (m_model.begin()->first != fire_tick || expected != fire_tick) {
            m_failure.fail("fired out of order or at the wrong tick", expected, fire_tick);
            return;
        }
        if (fire_tick > m_target) {
            m_failure.fail("fired beyond the advance target", fire_tick, m_target);
            return;
        }
        m_model.erase(m_positions[timer->id]);
        timer->state = ProbeState::kIdle;
        ++m_fired;
        if (chance(30)) {
            reenter();
        }
    }

    void on_drop(Timer* node)
    {
        auto* timer = static_cast<ProbeTimer*>(node);
        if (timer->state != ProbeState::kLazyDead) {
            m_failure.fail("dropped a live timer", timer->id);
            return;
        }
        timer->state = ProbeState::kIdle;
        --m_lazy_in_wheel;
        ++m_dropped;
        if (chance(10)) {
            reenter();
        }
    }

    void advance_to_now()
    {
        const uint64_t before = m_core.cursor();
        m_target = m_now;
        m_core.advance(
            m_target,
            [this](Timer* node) { on_expire(node); },
            [](const Timer* node) {
                return static_cast<const ProbeTimer*>(node)->state == ProbeState::kLazyDead;
            },
            [this](Timer* node) { on_drop(node); });
        if (m_failure.failed) {
            return;
        }
        const uint64_t expected_cursor = m_target >= before ? m_target + 1 : before;
        if (m_core.cursor() != expected_cursor) {
            m_failure.fail("cursor after advance", m_core.cursor(), expected_cursor);
            return;
        }
        if (!m_model.empty() && m_model.begin()->first <= m_target) {
            m_failure.fail("due timer did not fire", m_model.begin()->first, m_target);
            return;
        }
        check_next_event();
    }

    void check_next_event()
    {
        const std::optional<uint64_t> next = m_core.next_event_tick();
        if (m_model.empty() && m_lazy_in_wheel == 0) {
            if (next || !m_core.empty()) {
                m_failure.fail("empty wheel reports an event", next.value_or(0));
            }
            return;
        }
        if (!next) {
            m_failure.fail("non-empty wheel reports no event");
            return;
        }
        if (*next < m_core.cursor()) {
            m_failure.fail("next event before cursor", *next, m_core.cursor());
            return;
        }
        if (!m_model.empty() && *next > m_model.begin()->first) {
            m_failure.fail("next event after the earliest due timer", *next, m_model.begin()->first);
        }
    }

    void sweep_random_slot()
    {
        const size_t layer = 1 + random_below(TimerWheelCore::kLayerCount - 1);
        const size_t slot = random_below(TimerWheelGeometry::kWheel2Size);
        m_core.drop_dead(
            layer,
            slot,
            [](const Timer* node) {
                return static_cast<const ProbeTimer*>(node)->state == ProbeState::kLazyDead;
            },
            [this](Timer* node) {
                auto* timer = static_cast<ProbeTimer*>(node);
                if (timer->state != ProbeState::kLazyDead) {
                    m_failure.fail("sweep dropped a live timer", timer->id);
                    return;
                }
                timer->state = ProbeState::kIdle;
                --m_lazy_in_wheel;
            });
    }

    void step()
    {
        const uint64_t action = random_below(100);
        if (action < 40) {
            insert_random();
        } else if (action < 50) {
            unlink_random();
        } else if (action < 55) {
            lazy_cancel_random();
        } else if (action < 57) {
            sweep_random_slot();
        } else if (action < 72) {
            // 只走假时钟，不推进：下一次推进时游标落后。
            m_now += random_jump();
        } else {
            m_now += random_jump();
            advance_to_now();
        }
    }

    void check_node_count()
    {
        size_t linked = 0;
        m_core.for_each([&linked](Timer*) { ++linked; });
        if (linked != m_model.size() + m_lazy_in_wheel) {
            m_failure.fail("node count", linked, m_model.size() + m_lazy_in_wheel);
        }
        // 残留的占用位会让下一事件提前，空闲时产生多余唤醒。
        if (!TimerWheelCoreTestAccess::bitmap_matches_slots(m_core)) {
            m_failure.fail("occupancy bitmap differs from slots");
        }
    }

    void drain_and_check()
    {
        size_t drained = 0;
        m_core.drain([this, &drained](Timer* node) {
            auto* timer = static_cast<ProbeTimer*>(node);
            if (timer->state == ProbeState::kLazyDead) {
                --m_lazy_in_wheel;
            } else {
                m_model.erase(m_positions[timer->id]);
            }
            timer->state = ProbeState::kIdle;
            ++drained;
        });
        if (!m_model.empty() || m_lazy_in_wheel != 0 || !m_core.empty() ||
            m_core.next_event_tick()) {
            m_failure.fail("drain left timers behind", m_model.size(), m_lazy_in_wheel);
        }
    }

public:
    size_t fired() const noexcept { return m_fired; }
    size_t dropped() const noexcept { return m_dropped; }

private:
    std::mt19937_64 m_rng;
    TimerWheelCore m_core;
    std::vector<ProbeTimer> m_timers;
    std::multimap<uint64_t, size_t> m_model;
    std::vector<std::multimap<uint64_t, size_t>::iterator> m_positions;
    uint64_t m_now = 0;
    uint64_t m_target = 0;
    size_t m_lazy_in_wheel = 0;
    size_t m_fired = 0;
    size_t m_dropped = 0;
    Failure m_failure;
};

/** 单个节点时下一事件 tick 精确等于触发点或级联点。 */
bool check_exact_next_event()
{
    TimerWheelCore core;
    ProbeTimer near;
    ProbeTimer far;
    bool ok = !core.next_event_tick() && core.empty();

    core.insert(&near, 100);
    core.insert(&far, 1000);  // 第 2 层，(1000 >> 8) << 8 = 768 处级联
    ok = ok && core.next_event_tick() == 100;

    std::vector<ProbeTimer*> fired;
    const auto expire = [&fired](Timer* node) { fired.push_back(static_cast<ProbeTimer*>(node)); };
    const auto never_dead = [](const Timer*) { return false; };
    const auto no_drop = [&ok](Timer*) { ok = false; };

    core.advance(100, expire, never_dead, no_drop);
    ok = ok && fired.size() == 1 && fired[0] == &near && core.next_event_tick() == 768;
    core.advance(767, expire, never_dead, no_drop);
    ok = ok && fired.size() == 1 && core.cursor() == 768 && core.next_event_tick() == 768;
    core.advance(768, expire, never_dead, no_drop);
    ok = ok && fired.size() == 1 && core.next_event_tick() == 1000;

    // 已过期的到期 tick 落在游标所在槽位。
    core.insert(&near, 5);
    ok = ok && core.next_event_tick() == 769;
    core.advance(1000, expire, never_dead, no_drop);
    ok = ok && fired.size() == 3 && fired[1] == &near && fired[2] == &far && core.empty();

    // 摘除各层唯一的节点后不能残留事件。
    for (const uint64_t distance : {uint64_t{3}, TimerWheelGeometry::kWheel1Span,
                                    TimerWheelGeometry::kWheel2Span, TimerWheelGeometry::kWheel3Span,
                                    TimerWheelGeometry::kWheel4Span, TimerWheelGeometry::kWheel5Span * 2}) {
        core.insert(&near, core.cursor() + distance);
        core.unlink(&near);
        ok = ok && core.empty() && !core.next_event_tick() &&
             TimerWheelCoreTestAccess::bitmap_matches_slots(core);
    }

    // 超出最高层跨度：在最高层循环挂载，级联若干次后按真实到期 tick 触发。
    const uint64_t distant = core.cursor() + TimerWheelGeometry::kWheel5Span * 3 + 17;
    core.insert(&far, distant);
    core.advance(distant - 1, expire, never_dead, no_drop);
    ok = ok && fired.size() == 3 && core.next_event_tick() == distant;
    core.advance(distant, expire, never_dead, no_drop);
    ok = ok && fired.size() == 4 && fired[3] == &far && core.empty();
    if (!ok) {
        std::cerr << "[T218] exact next-event checks failed\n";
    }
    return ok;
}

} // namespace

int main()
{
    bool ok = check_exact_next_event();
    size_t fired = 0;
    size_t dropped = 0;
    for (const uint64_t seed : {1ULL, 7ULL, 2026ULL, 0x5eedULL}) {
        PropertyRun run(seed, 4096);
        ok = run.run(250'000) && ok;
        fired += run.fired();
        dropped += run.dropped();
    }
    if (!ok) {
        return 1;
    }
    std::cout << "T218-TimerWheelCoreProperty PASS fired=" << fired << " dropped=" << dropped << '\n';
    return 0;
}
