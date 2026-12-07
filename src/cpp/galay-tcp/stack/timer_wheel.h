/** @file timer_wheel.h
 *  @brief 每线程独立的毫秒定时轮。
 *  @author galay-tcp
 *  @version 1.0
 *  @details 定时节点由调用者持有并保持地址不变。
 */
#ifndef GALAY_TCP_STACK_TIMER_WHEEL_H
#define GALAY_TCP_STACK_TIMER_WHEEL_H

#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace galay::tcp::detail {

/// @brief 没有待处理截止时间；节点使用该值时不挂在定时轮上。
inline constexpr uint64_t kNoDeadline = std::numeric_limits<uint64_t>::max();

/// @brief 由调用者持有的侵入式节点，入轮期间地址不可变。
struct TimerNode {
    void* owner = nullptr;
    TimerNode* previous = nullptr;
    TimerNode* next = nullptr;
    uint64_t deadline = kNoDeadline;
    size_t slot = 0;
};

/// @brief 本线程的毫秒定时轮；维护借用节点，不拥有其 owner。
class TimerWheel {
public:
    /// @brief 以单调毫秒时间 now 初始化游标；槽数和精度至少取 1。
    TimerWheel(size_t slots, uint32_t precision_ms, uint64_t now);

    /// @brief 设置绝对毫秒截止时间，最早挂入下一个待扫描刻度；kNoDeadline 取消节点。
    void schedule(TimerNode& timer, uint64_t deadline) noexcept;
    /// @brief 从定时轮摘下节点；未挂入时无操作。
    void cancel(TimerNode& timer) noexcept;
    /// @brief 推进到 now，摘下到期节点并把其 owner 追加到 due，不保证按截止时间排序。
    void advance(uint64_t now, std::vector<void*>& due);

private:
    std::vector<TimerNode*> m_slots;
    size_t m_mask = 0;
    uint32_t m_precision;
    uint64_t m_cursor;
};

} // namespace galay::tcp::detail

#endif
