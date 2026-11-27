/**
 * @file wait_registration.h
 * @brief 单原子字无锁等待/唤醒注册槽
 * @author galay-kernel
 * @version 2.0.0
 *
 * @details 将等待者指针与提前到达的唤醒位合并进同一个 `uintptr_t` 原子字（最高位标记 pending wake），
 * 消除双原子变量之间的抢占窗口并将槽位体积减半至 8 字节。
 */

#ifndef GALAY_KERNEL_WAIT_REGISTRATION_H
#define GALAY_KERNEL_WAIT_REGISTRATION_H

#include <atomic>
#include <cstdint>

namespace galay::kernel {

/**
 * @brief 无锁单等待者注册槽
 */
class WaitRegistration
{
public:
    static constexpr uintptr_t kPendingBit =
        uintptr_t{1} << (sizeof(uintptr_t) * 8U - 1U);
    static constexpr uintptr_t kAddressMask = ~kPendingBit;

    /**
     * @brief 在给定地址注册等待者（保留已存在的提前唤醒标记）
     * @param waiter_address 标识等待实体的非空用户态地址
     * @return true 注册成功；false 地址无效或槽位仍被前一个 waiter 占用
     */
    bool arm(void* waiter_address) noexcept
    {
        const uintptr_t addr = reinterpret_cast<uintptr_t>(waiter_address);
        if (addr == 0 || (addr & kPendingBit) != 0) {
            return false;
        }
        uintptr_t cur = m_state.load(std::memory_order_relaxed);
        for (;;) {
            if ((cur & kAddressMask) != 0) {
                return false;
            }
            const uintptr_t desired = (cur & kPendingBit) | addr;
            if (m_state.compare_exchange_weak(cur,
                                              desired,
                                              std::memory_order_release,
                                              std::memory_order_relaxed)) {
                return true;
            }
        }
    }

    /**
     * @brief 移除指定等待者的注册（保留提前唤醒位）
     * @param waiter_address 期望清除的等待者地址
     * @return true 成功清除；false 地址不匹配或已为空
     */
    bool clear(void* waiter_address) noexcept
    {
        const uintptr_t addr = reinterpret_cast<uintptr_t>(waiter_address);
        if (addr == 0 || (addr & kPendingBit) != 0) {
            return false;
        }
        uintptr_t cur = m_state.load(std::memory_order_acquire);
        for (;;) {
            if ((cur & kAddressMask) != addr) {
                return false;
            }
            const uintptr_t desired = cur & kPendingBit;
            if (m_state.compare_exchange_weak(cur,
                                              desired,
                                              std::memory_order_acq_rel,
                                              std::memory_order_acquire)) {
                return true;
            }
        }
    }

    /**
     * @brief 单原子线性化地消费当前等待者；若当前无等待者则原子置位提前唤醒标记
     * @return 之前的等待者地址，若无注册则返回 nullptr
     */
    void* consume_wake() noexcept
    {
        uintptr_t cur = m_state.load(std::memory_order_acquire);
        for (;;) {
            const uintptr_t addr = cur & kAddressMask;
            const uintptr_t desired = (addr == 0) ? kPendingBit : (cur & kPendingBit);
            if (m_state.compare_exchange_weak(cur,
                                              desired,
                                              std::memory_order_acq_rel,
                                              std::memory_order_acquire)) {
                return reinterpret_cast<void*>(addr);
            }
        }
    }

    /**
     * @brief 消费一次在 waiter 注册前到达的唤醒
     * @return true 表示有一次唤醒早于 arm() 到达
     */
    bool consume_pending_wake() noexcept
    {
        return (m_state.fetch_and(~kPendingBit, std::memory_order_acq_rel) & kPendingBit) != 0;
    }

    /**
     * @brief 清理过期的提前唤醒标记
     */
    void clear_pending_wake() noexcept
    {
        (void)m_state.fetch_and(~kPendingBit, std::memory_order_release);
    }

    /**
     * @brief 检查当前是否有等待者注册
     */
    bool has_waiter() const noexcept
    {
        return (m_state.load(std::memory_order_acquire) & kAddressMask) != 0;
    }

private:
    std::atomic<uintptr_t> m_state{0};
};

}  // namespace galay::kernel

#endif  // GALAY_KERNEL_WAIT_REGISTRATION_H
