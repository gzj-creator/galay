/**
 * @file timer_wheel_core.hpp
 * @brief 单线程与多线程时间轮管理器共用的分层时间轮引擎
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 引擎只处理整数 tick：不读时钟、不做同步、不管理定时器所有权。
 *          时钟换算、计数、所有权和并发协议由各管理器负责。
 *
 *          每层维护槽位占用位图，推进与下一事件查询用 ctz 跳过空槽和空的级联点，
 *          单次推进的开销为 O(到期数 + 层数 × 跳跃次数)，与经过的 tick 数无关。
 *          所有槽位位于同一块堆内存，移动引擎只转移指针，节点记录的槽位地址保持
 *          有效；摘链时由槽位地址反推层号和槽号来维护位图。
 */

#ifndef GALAY_KERNEL_TIMER_WHEEL_CORE_HPP
#define GALAY_KERNEL_TIMER_WHEEL_CORE_HPP

#include "timer.hpp"
#include "timer_wheel.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

namespace galay::kernel::detail
{

/**
 * @brief 第 tick 个边界相对纪元的纳秒数，溢出时饱和为 UINT64_MAX
 * @param tick 绝对 tick
 * @param tick_duration_ns 每 tick 的纳秒数
 * @return `tick * tick_duration_ns`，结果超出 64 位时为 UINT64_MAX
 * @details 超出最高层跨度的定时器循环挂载，级联点可能远在数十亿 tick 之后，乘积可能溢出。
 */
constexpr uint64_t saturating_tick_offset(uint64_t tick, uint64_t tick_duration_ns) noexcept
{
    if (tick_duration_ns != 0 && tick > UINT64_MAX / tick_duration_ns) {
        return UINT64_MAX;
    }
    return tick * tick_duration_ns;
}

/**
 * @brief 带占用位图的五层侵入式时间轮引擎
 *
 * @details 不变量（`10e6b401` 修复后必须保持）：
 *          - 到期 tick 由调用方按 `ceil((截止时刻 − 纪元) / tick)` 计算后传入；
 *          - 按“到期 tick − 游标”选层，级联时按节点保存的绝对到期 tick 重新放置；
 *          - 超出最高层跨度的定时器在最高层循环挂载；
 *          - 先推进游标再触发回调，回调内插入的定时器不会落入刚取走的槽位；
 *          - 取走的槽位链表移动到局部链表时节点改指向新链表，回调可安全摘除兄弟节点。
 *
 *          游标是下一个待处理的 tick，小于它的 tick 均已处理。
 */
class TimerWheelCore
{
public:
    using Geometry = TimerWheelGeometry;

    static constexpr size_t kLayerCount = Geometry::kLastWheelIndex + 1;  ///< 层数
    static constexpr size_t kSlotCount = Geometry::kWheel1Size + Geometry::kWheel2Size +
                                         Geometry::kWheel3Size + Geometry::kWheel4Size +
                                         Geometry::kWheel5Size;          ///< 全部槽位数
    static constexpr size_t kWordBits = 64;                              ///< 每个位图字的位数
    static constexpr size_t kWordCount = kSlotCount / kWordBits;         ///< 位图字数

    TimerWheelCore()
        : m_slots(std::make_unique<IntrusiveTimerList[]>(kSlotCount))
    {
    }

    /**
     * @brief 转移槽位所有权；节点记录的槽位地址不变，无需逐个重绑
     * @param other 被移动的引擎，之后只能析构或被赋值
     */
    TimerWheelCore(TimerWheelCore&& other) noexcept
        : m_slots(std::move(other.m_slots))
        , m_bits(other.m_bits)
        , m_cursor(other.m_cursor)
    {
        other.m_bits = {};
        other.m_cursor = 0;
    }

    /**
     * @brief 转移槽位所有权
     * @param other 被移动的引擎
     * @return 当前引擎
     * @note 调用前当前引擎必须为空，否则其中节点记录的槽位地址会悬空。
     */
    TimerWheelCore& operator=(TimerWheelCore&& other) noexcept
    {
        if (this != &other) {
            m_slots = std::move(other.m_slots);
            m_bits = other.m_bits;
            m_cursor = other.m_cursor;
            other.m_bits = {};
            other.m_cursor = 0;
        }
        return *this;
    }

    TimerWheelCore(const TimerWheelCore&) = delete;
    TimerWheelCore& operator=(const TimerWheelCore&) = delete;

    ~TimerWheelCore() = default;

    /**
     * @brief 下一个待处理的 tick
     * @return 游标
     */
    uint64_t cursor() const noexcept { return m_cursor; }

    /**
     * @brief 槽位中是否没有任何节点
     * @return 所有位图为零时返回 true
     * @note 推进期间已取走、尚未触发的节点不计入。
     */
    bool empty() const noexcept
    {
        for (const uint64_t word : m_bits) {
            if (word != 0) {
                return false;
            }
        }
        return true;
    }

    /**
     * @brief 重置游标
     * @param cursor 新游标
     * @return 无返回值
     * @note 只能在引擎为空时调用，否则已放置的节点与新游标不一致。
     */
    void reset(uint64_t cursor) noexcept { m_cursor = cursor; }

    /**
     * @brief 按到期 tick 挂入节点
     * @param node 未挂接在任何链表中的定时器
     * @param expiry_tick 绝对到期 tick；小于游标时放入游标所在槽位，下一次推进即触发
     * @return 无返回值
     */
    void insert(Timer* node, uint64_t expiry_tick) noexcept
    {
        node->m_wheel_expiry_tick = expiry_tick;
        const Geometry::Placement placement = Geometry::placement(expiry_tick, m_cursor);
        const size_t index = slot_base(placement.layer) + placement.slot;
        m_slots[index].push_back(node);
        set_bit(index);
    }

    /**
     * @brief 从所在链表摘除节点
     * @param node 已挂接的定时器；可以位于槽位，也可以位于推进期间取走的局部链表
     * @return 无返回值
     */
    void unlink(Timer* node) noexcept
    {
        IntrusiveTimerList* list = node->m_wheel_slot;
        if (list == nullptr) {
            return;
        }
        list->unlink(node);
        const std::optional<size_t> index = slot_index_of(list);
        if (index && list->empty()) {
            clear_bit(*index);
        }
    }

    /**
     * @brief 下一个需要处理的 tick（到期或非空槽位的级联点）
     * @return 不小于游标的 tick；没有节点时返回空
     * @details 返回值不晚于任何节点的触发 tick；级联点可能早于真实到期，
     *          此时推进只做级联、不触发。
     */
    std::optional<uint64_t> next_event_tick() const noexcept
    {
        std::optional<uint64_t> next;
        if (const std::optional<uint64_t> first = next_first_layer_tick()) {
            next = first;
        }
        for (size_t layer = 1; layer < kLayerCount; ++layer) {
            const uint64_t word = m_bits[kFirstLayerWords + layer - 1];
            if (word == 0) {
                continue;
            }
            const uint64_t tick = next_cascade_tick(layer, word);
            if (!next || tick < *next) {
                next = tick;
            }
        }
        return next;
    }

    /**
     * @brief 推进游标并处理所有不晚于目标的 tick
     * @param target 本次处理的最后一个 tick
     * @param on_expire 对到期槽位中每个节点调用一次；节点已摘链
     * @param is_dead 级联时判断节点是否可以直接丢弃
     * @param on_drop 对级联时丢弃的节点调用一次；节点已摘链
     * @return 无返回值
     * @details 只访问事件 tick：跳过空槽和空的级联点。回调可以插入或摘除节点。
     *          返回时游标为 `target + 1`（目标早于游标时不变）。
     */
    template <typename OnExpire, typename IsDead, typename OnDrop>
    void advance(uint64_t target, OnExpire&& on_expire, IsDead&& is_dead, OnDrop&& on_drop)
    {
        while (m_cursor <= target) {
            const std::optional<uint64_t> next = next_event_tick();
            if (!next || *next > target) {
                m_cursor = target + 1;
                return;
            }
            const uint64_t tick = *next;
            m_cursor = tick;
            // 级联必须在处理当前槽之前执行；能被第 k 层跨度整除的 tick 必然能被
            // 更低层跨度整除，第一个不满足的层之上都不是级联点。
            for (size_t layer = 1; layer < kLayerCount; ++layer) {
                if (!Geometry::is_cascade_tick(layer - 1, tick)) {
                    break;
                }
                cascade(slot_base(layer) + Geometry::slot_index(layer, tick), is_dead, on_drop);
            }
            fire(tick, on_expire);
        }
    }

    /**
     * @brief 摘除指定槽位中可丢弃的节点，保留其余节点及其顺序
     * @param layer 零基层号
     * @param slot 层内槽位
     * @param is_dead 判断节点是否可以丢弃
     * @param on_drop 对丢弃的节点调用一次；节点已摘链
     * @return 无返回值
     */
    template <typename IsDead, typename OnDrop>
    void drop_dead(size_t layer, size_t slot, IsDead&& is_dead, OnDrop&& on_drop)
    {
        const size_t index = slot_base(layer) + slot;
        if (!test_bit(index)) {
            return;
        }
        IntrusiveTimerList scanned = std::move(m_slots[index]);
        clear_bit(index);
        while (Timer* node = scanned.pop_front()) {
            if (is_dead(node)) {
                on_drop(node);
            } else {
                m_slots[index].push_back(node);
                set_bit(index);
            }
        }
    }

    /**
     * @brief 依次访问槽位中的所有节点
     * @param fn 对每个节点调用一次；不得插入或摘除节点
     * @return 无返回值
     */
    template <typename Fn>
    void for_each(Fn&& fn) const
    {
        for (size_t word = 0; word < kWordCount; ++word) {
            uint64_t bits = m_bits[word];
            while (bits != 0) {
                const size_t index = word * kWordBits + static_cast<size_t>(std::countr_zero(bits));
                bits &= bits - 1;
                for (Timer* node = m_slots[index].head; node != nullptr; node = node->m_wheel_next) {
                    fn(node);
                }
            }
        }
    }

    /**
     * @brief 摘除所有节点
     * @param fn 对每个节点调用一次；节点已摘链，回调可摘除其他节点
     * @return 无返回值
     */
    template <typename Fn>
    void drain(Fn&& fn)
    {
        for (size_t word = 0; word < kWordCount; ++word) {
            while (m_bits[word] != 0) {
                const size_t index =
                    word * kWordBits + static_cast<size_t>(std::countr_zero(m_bits[word]));
                Timer* node = m_slots[index].pop_front();
                if (m_slots[index].empty()) {
                    clear_bit(index);
                }
                if (node != nullptr) {
                    fn(node);
                }
            }
        }
    }

private:
    friend struct TimerWheelCoreTestAccess;  ///< 测试核对位图与槽位一致；无布局或分支成本。

    static constexpr size_t kFirstLayerWords = Geometry::kWheel1Size / kWordBits;  ///< 第 1 层位图字数

    static_assert(Geometry::kWheel1Size % kWordBits == 0);
    static_assert(Geometry::kWheel2Size == kWordBits && Geometry::kWheel3Size == kWordBits &&
                  Geometry::kWheel4Size == kWordBits && Geometry::kWheel5Size == kWordBits,
                  "高层槽位位图各占一个字");

    /** @brief 第 k 层（k ≥ 1）级联点间隔的 log2，即第 k − 1 层的跨度。 */
    static constexpr unsigned layer_shift(size_t layer) noexcept
    {
        constexpr std::array<unsigned, kLayerCount> kShifts{
            0U,
            static_cast<unsigned>(std::countr_zero(Geometry::kWheel1Span)),
            static_cast<unsigned>(std::countr_zero(Geometry::kWheel2Span)),
            static_cast<unsigned>(std::countr_zero(Geometry::kWheel3Span)),
            static_cast<unsigned>(std::countr_zero(Geometry::kWheel4Span)),
        };
        return kShifts[layer];
    }

    static constexpr size_t slot_base(size_t layer) noexcept
    {
        return layer == 0 ? 0 : Geometry::kWheel1Size + (layer - 1) * kWordBits;
    }

    void set_bit(size_t index) noexcept
    {
        m_bits[index / kWordBits] |= uint64_t{1} << (index % kWordBits);
    }

    void clear_bit(size_t index) noexcept
    {
        m_bits[index / kWordBits] &= ~(uint64_t{1} << (index % kWordBits));
    }

    bool test_bit(size_t index) const noexcept
    {
        return (m_bits[index / kWordBits] & (uint64_t{1} << (index % kWordBits))) != 0;
    }

    /** @brief 链表位于槽位数组内时返回其下标；推进期间的局部链表返回空。 */
    std::optional<size_t> slot_index_of(const IntrusiveTimerList* list) const noexcept
    {
        const IntrusiveTimerList* begin = m_slots.get();
        const IntrusiveTimerList* end = begin + kSlotCount;
        if (std::less<const IntrusiveTimerList*>{}(list, begin) ||
            !std::less<const IntrusiveTimerList*>{}(list, end)) {
            return std::nullopt;
        }
        return static_cast<size_t>(list - begin);
    }

    /**
     * @brief 第 1 层从游标起循环查找第一个非空槽位
     * @return 该槽位对应的 tick；第 1 层为空时返回空
     * @details 第 1 层节点距放置时的游标不足一圈，槽位下一次被扫到时就是它的到期 tick。
     */
    std::optional<uint64_t> next_first_layer_tick() const noexcept
    {
        const size_t start = static_cast<size_t>(m_cursor % Geometry::kWheel1Size);
        const size_t start_word = start / kWordBits;
        const uint64_t at_or_after = m_bits[start_word] & (~uint64_t{0} << (start % kWordBits));
        if (at_or_after != 0) {
            return m_cursor + (start_word * kWordBits +
                               static_cast<size_t>(std::countr_zero(at_or_after)) - start);
        }
        for (size_t step = 1; step <= kFirstLayerWords; ++step) {
            const size_t word = (start_word + step) % kFirstLayerWords;
            if (m_bits[word] == 0) {
                continue;
            }
            const size_t index = word * kWordBits + static_cast<size_t>(std::countr_zero(m_bits[word]));
            const size_t distance =
                (index + Geometry::kWheel1Size - start) % Geometry::kWheel1Size;
            return m_cursor + distance;
        }
        return std::nullopt;
    }

    /**
     * @brief 第 k 层（k ≥ 1）下一个非空槽位的级联 tick
     * @param layer 零基层号，至少为 1
     * @param word 该层的占用位图，非零
     * @return 不小于游标的级联 tick
     */
    uint64_t next_cascade_tick(size_t layer, uint64_t word) const noexcept
    {
        const unsigned shift = layer_shift(layer);
        // 级联点是 2^shift 的正整数倍；第一个不小于游标的倍数按槽位依次后移。
        uint64_t multiple = (m_cursor + (uint64_t{1} << shift) - 1) >> shift;
        if (multiple == 0) {
            multiple = 1;
        }
        const uint64_t rotated =
            std::rotr(word, static_cast<int>(multiple % kWordBits));
        return (multiple + static_cast<uint64_t>(std::countr_zero(rotated))) << shift;
    }

    template <typename IsDead, typename OnDrop>
    void cascade(size_t index, IsDead& is_dead, OnDrop& on_drop)
    {
        if (!test_bit(index)) {
            return;
        }
        IntrusiveTimerList pending = std::move(m_slots[index]);
        clear_bit(index);
        while (Timer* node = pending.pop_front()) {
            if (is_dead(node)) {
                on_drop(node);
                continue;
            }
            // 按绝对到期 tick 相对当前游标重新放置；不以“当前时间 + 剩余时长”估算。
            insert(node, node->m_wheel_expiry_tick);
        }
    }

    template <typename OnExpire>
    void fire(uint64_t tick, OnExpire& on_expire)
    {
        const size_t index = Geometry::slot_index(0, tick);
        IntrusiveTimerList ready = std::move(m_slots[index]);
        clear_bit(index);
        // 先推进游标再触发：回调中新插入的定时器以下一个待处理 tick 为基准放置。
        m_cursor = tick + 1;
        while (Timer* node = ready.pop_front()) {
            on_expire(node);
        }
    }

    std::unique_ptr<IntrusiveTimerList[]> m_slots;  ///< 全部层的槽位，第 1 层在前
    std::array<uint64_t, kWordCount> m_bits{};     ///< 槽位占用位图，下标与槽位一致
    uint64_t m_cursor = 0;                          ///< 下一个待处理的 tick
};

} // namespace galay::kernel::detail

#endif // GALAY_KERNEL_TIMER_WHEEL_CORE_HPP
