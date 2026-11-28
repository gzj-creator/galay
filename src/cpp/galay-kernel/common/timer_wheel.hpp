/**
 * @file timer_wheel.hpp
 * @brief 分层时间轮共用的容量、槽位和到期 tick 计算
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 为单线程和多线程时间轮提供相同的五层几何定义。这里只计算纯数值，
 *          不持有定时器、时钟或队列状态；容量、计数和并发协议仍由各管理器负责。
 */

#ifndef GALAY_KERNEL_TIMER_WHEEL_HPP
#define GALAY_KERNEL_TIMER_WHEEL_HPP

#include <cstddef>
#include <cstdint>

namespace galay::kernel::detail
{

/** 分层时间轮共用的五层槽位容量和跨度。 */
struct TimerWheelGeometry
{
    static constexpr size_t kWheel1Size = 256;  ///< 第 1 层槽位数量
    static constexpr size_t kWheel2Size = 64;   ///< 第 2 层槽位数量
    static constexpr size_t kWheel3Size = 64;   ///< 第 3 层槽位数量
    static constexpr size_t kWheel4Size = 64;   ///< 第 4 层槽位数量
    static constexpr size_t kWheel5Size = 64;   ///< 第 5 层槽位数量

    static constexpr uint64_t kWheel1Span = kWheel1Size;                        ///< 第 1 层跨度
    static constexpr uint64_t kWheel2Span = kWheel1Span * kWheel2Size;          ///< 第 2 层跨度
    static constexpr uint64_t kWheel3Span = kWheel2Span * kWheel3Size;          ///< 第 3 层跨度
    static constexpr uint64_t kWheel4Span = kWheel3Span * kWheel4Size;          ///< 第 4 层跨度
    static constexpr uint64_t kWheel5Span = kWheel4Span * kWheel5Size;          ///< 第 5 层跨度

    static constexpr size_t kLastWheelIndex = 4;  ///< 最后一层的零基索引

    /** 定时器在时间轮中的落点。 */
    struct Placement
    {
        size_t layer;  ///< 零基层号
        size_t slot;   ///< 层内槽位
    };

    /** @brief 返回指定层在当前 tick 对应的槽位。 */
    static constexpr size_t slot_index(size_t layer,
                                       uint64_t tick) noexcept
    {
        if (layer == 0) {
            return tick & (kWheel1Size - 1);
        }
        if (layer == 1) {
            return (tick >> 8) & (kWheel2Size - 1);
        }
        if (layer == 2) {
            return (tick >> 14) & (kWheel3Size - 1);
        }
        if (layer == 3) {
            return (tick >> 20) & (kWheel4Size - 1);
        }
        return (tick >> 26) & (kWheel5Size - 1);
    }

    /** @brief 判断绝对 tick 是否到达该层向下一层级联的边界。 */
    static constexpr bool is_cascade_tick(size_t layer,
                                          uint64_t tick) noexcept
    {
        if (layer == 0) {
            return (tick & (kWheel1Size - 1)) == 0 && tick > 0;
        }
        if (layer == 1) {
            return (tick & (kWheel2Span - 1)) == 0 && tick > 0;
        }
        if (layer == 2) {
            return (tick & (kWheel3Span - 1)) == 0 && tick > 0;
        }
        return (tick & (kWheel4Span - 1)) == 0 && tick > 0;
    }

    /** @brief 将纳秒剩余时长向上取整为 tick，确保放在截止时刻或之后。 */
    static constexpr uint64_t ceil_ticks(uint64_t remaining_ns,
                                         uint64_t tick_duration_ns) noexcept
    {
        return remaining_ns / tick_duration_ns +
               (remaining_ns % tick_duration_ns != 0);
    }

    /**
     * @brief 返回不早于截止时刻的第一个 tick 边界。
     * @param deadline_ns 绝对截止时刻（steady-clock 纳秒）
     * @param epoch_ns 时间轮纪元（steady-clock 纳秒），tick 0 的起点
     * @param tick_duration_ns 每 tick 的纳秒数
     * @return 绝对到期 tick；tick 边界 `epoch + tick * tick_duration` 不早于截止时刻
     *
     * @details 到期 tick 只由截止时刻和纪元决定，与插入或级联发生的时刻无关，
     *          因此游标落后真实时间时也不会让定时器提前触发。
     */
    static constexpr uint64_t deadline_tick(uint64_t deadline_ns,
                                            uint64_t epoch_ns,
                                            uint64_t tick_duration_ns) noexcept
    {
        return deadline_ns <= epoch_ns
            ? 0
            : ceil_ticks(deadline_ns - epoch_ns, tick_duration_ns);
    }

    /**
     * @brief 按到期 tick 与处理游标的距离选择层和槽位。
     * @param expiry_tick 绝对到期 tick
     * @param cursor 下一个待处理的 tick；小于它的 tick 均已处理
     * @return 定时器落点
     *
     * @details 层号必须按“到期 tick − 游标”选择：第 k 层的槽位每 span(k) 个 tick
     *          才会被再次扫到，只有距离小于 span(k) 时槽位才不会回绕到更早的时刻。
     *          已过期的 tick 放入游标所在的第 1 层槽位，下一次推进即处理；
     *          超出最高层跨度的定时器按最远可表示的位置挂入最高层，级联时用真实
     *          到期 tick 重新放置，因此不会提前触发也不会被丢弃。
     */
    static constexpr Placement placement(uint64_t expiry_tick,
                                         uint64_t cursor) noexcept
    {
        if (expiry_tick < cursor) {
            return {0, slot_index(0, cursor)};
        }
        const uint64_t distance = expiry_tick - cursor;
        if (distance < kWheel1Span) {
            return {0, slot_index(0, expiry_tick)};
        }
        if (distance < kWheel2Span) {
            return {1, slot_index(1, expiry_tick)};
        }
        if (distance < kWheel3Span) {
            return {2, slot_index(2, expiry_tick)};
        }
        if (distance < kWheel4Span) {
            return {3, slot_index(3, expiry_tick)};
        }
        const uint64_t placed_tick =
            distance < kWheel5Span ? expiry_tick : cursor + (kWheel5Span - 1);
        return {kLastWheelIndex, slot_index(kLastWheelIndex, placed_tick)};
    }
};

} // namespace galay::kernel::detail

#endif // GALAY_KERNEL_TIMER_WHEEL_HPP
