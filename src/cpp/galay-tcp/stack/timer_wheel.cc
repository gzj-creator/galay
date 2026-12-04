/** @file timer_wheel.cc
 *  @brief 绝对毫秒截止时间到定时轮槽位的映射与到期摘除。
 */
#include "timer_wheel.h"

#include <algorithm>

namespace galay::tcp::detail {

/// @brief 以 now 对应的刻度初始化游标，槽数和每格毫秒数均至少为 1。
TimerWheel::TimerWheel(size_t slots, uint32_t precision_ms, uint64_t now)
    : m_slots(std::max<size_t>(slots, 1)), m_precision(std::max(precision_ms, 1u)), m_cursor(now / m_precision) {}

/// @brief 从所在槽的链表摘下节点并重置其截止时间；未挂载时直接返回。
void TimerWheel::cancel(TimerNode& timer) noexcept {
    if (timer.deadline == kNoDeadline) {
        return;
    }
    if (timer.previous) {
        timer.previous->next = timer.next;
    } else {
        m_slots[timer.slot] = timer.next;
    }
    if (timer.next) {
        timer.next->previous = timer.previous;
    }
    timer.next = nullptr;
    timer.previous = nullptr;
    timer.deadline = kNoDeadline;
}

/// @brief 将节点挂到不早于截止时间的下一可用刻度；kNoDeadline 表示取消。
void TimerWheel::schedule(TimerNode& timer, uint64_t deadline) noexcept {
    if (timer.deadline == deadline) {
        return;
    }
    cancel(timer);
    if (deadline == kNoDeadline) {
        return;
    }
    const auto tick = std::max(m_cursor + 1, deadline / m_precision + (deadline % m_precision != 0));
    timer.slot = tick % m_slots.size();
    timer.deadline = deadline;
    timer.next = m_slots[timer.slot];
    if (timer.next) {
        timer.next->previous = &timer;
    }
    m_slots[timer.slot] = &timer;
}

/// @brief 扫描新跨过的槽，将已到期节点的所有者追加到 due 并摘除节点。
void TimerWheel::advance(uint64_t now, std::vector<void*>& due) {
    const auto target = now / m_precision;
    if (target <= m_cursor) {
        return;
    }
    // 跨过整圈时每个槽最多扫描一次；按时间先后顺序推进槽位并排除尚未到期的节点。
    const auto count = std::min<uint64_t>(target - m_cursor, m_slots.size());
    const auto start_tick = target - count + 1;
    for (uint64_t offset = 0; offset < count; ++offset) {
        const auto tick = start_tick + offset;
        auto* timer = m_slots[tick % m_slots.size()];
        while (timer) {
            auto* next = timer->next;
            if (timer->deadline <= now) {
                due.push_back(timer->owner);
                cancel(*timer);
            }
            timer = next;
        }
    }
    m_cursor = target;
}

} // namespace galay::tcp::detail
