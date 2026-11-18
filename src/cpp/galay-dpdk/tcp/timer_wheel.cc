#include "timer_wheel.h"

#include <algorithm>

namespace galay::dpdk::tcp::detail {

TimerWheel::TimerWheel(size_t slots, uint32_t precision_ms, uint64_t now)
    : m_slots(std::max<size_t>(slots, 1)), m_precision(std::max(precision_ms, 1u)), m_cursor(now / m_precision) {}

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

void TimerWheel::advance(uint64_t now, std::vector<void*>& due) {
    const auto target = now / m_precision;
    if (target <= m_cursor) {
        return;
    }
    const auto count = std::min<uint64_t>(target - m_cursor, m_slots.size());
    for (uint64_t offset = 0; offset < count; ++offset) {
        const auto tick = target - offset;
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

} // namespace galay::dpdk::tcp::detail
