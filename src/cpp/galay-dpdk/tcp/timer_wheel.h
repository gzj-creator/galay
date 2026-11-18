/** @file timer_wheel.h
 *  @brief 每线程独立的毫秒定时轮。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 定时节点由调用者持有并保持地址不变。
 */
#ifndef GALAY_DPDK_TCP_TIMER_WHEEL_H
#define GALAY_DPDK_TCP_TIMER_WHEEL_H

#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace galay::dpdk::tcp::detail {

inline constexpr uint64_t kNoDeadline = std::numeric_limits<uint64_t>::max();

struct TimerNode {
    void* owner = nullptr;
    TimerNode* previous = nullptr;
    TimerNode* next = nullptr;
    uint64_t deadline = kNoDeadline;
    size_t slot = 0;
};

class TimerWheel {
public:
    TimerWheel(size_t slots, uint32_t precision_ms, uint64_t now);

    void schedule(TimerNode& timer, uint64_t deadline) noexcept;
    void cancel(TimerNode& timer) noexcept;
    void advance(uint64_t now, std::vector<void*>& due);

private:
    std::vector<TimerNode*> m_slots;
    uint32_t m_precision;
    uint64_t m_cursor;
};

} // namespace galay::dpdk::tcp::detail

#endif
