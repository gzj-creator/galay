/** @file congestion.h
 *  @brief TCP NewReno 发送窗口与快速恢复。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 窗口单位为字节；序号比较遵守 32 位环绕。
 */
#ifndef GALAY_DPDK_TCP_CONGESTION_H
#define GALAY_DPDK_TCP_CONGESTION_H

#include <algorithm>
#include <bit>
#include <cstdint>

namespace galay::dpdk::tcp::detail {

/// @brief 比较同一窗口范围内的 32 位序号，支持回绕；序号间距须小于半个序号空间。
inline bool seq_before(uint32_t sequence, uint32_t other) noexcept {
    return std::bit_cast<int32_t>(sequence - other) < 0;
}

/// @brief 维护单连接的拥塞窗口、慢启动阈值和 NewReno 恢复状态。
class NewReno {
public:
    /// @brief 以协商的 MSS 为新连接设定初始拥塞窗口。
    void reset(uint16_t mss) noexcept {
        m_mss = mss;
        m_window = std::min<uint32_t>(10 * mss, std::max<uint32_t>(2 * mss, 14600));
    }

    /// @brief 返回拥塞窗口字节数，不包含对端通告窗口的限制。
    uint32_t window() const noexcept { return m_window; }
    /// @brief 判断是否处于快速恢复阶段。
    bool in_recovery() const noexcept { return m_recovering; }
    /// @brief 清空连续重复 ACK 计数，不改变窗口或恢复状态。
    void reset_duplicates() noexcept { m_duplicates = 0; }

    /** @brief 处理推进累计确认序号的 ACK；bytes 为新增确认字节，flight 为剩余在途序号数。
     *  @return 快速恢复中的部分 ACK 返回 true，要求继续重传；其他情况返回 false。
     */
    bool acknowledge(uint32_t bytes, uint32_t acknowledgement, uint32_t flight) noexcept {
        reset_duplicates();
        if (m_recovering) {
            if (seq_before(acknowledgement, m_recover)) {
                m_window -= std::min(m_window - m_mss, bytes);
                if (bytes >= m_mss) {
                    m_window += m_mss;
                }
                return true;
            }
            m_window = std::min(m_threshold, std::max<uint32_t>(m_mss, flight + m_mss));
            m_recovering = false;
        } else if (bytes && m_window < m_threshold) {
            m_window += std::min<uint32_t>(bytes, m_mss);
        } else if (bytes) {
            m_ack_credit += bytes;
            if (m_ack_credit >= m_window) {
                m_ack_credit -= m_window;
                m_window += m_mss;
            }
        }
        return false;
    }

    /// @brief 处理合格的重复 ACK；第三次触发快速重传并返回 true，next 为恢复的结束边界。
    bool duplicate(uint32_t flight, uint32_t next) noexcept {
        if (m_recovering) {
            m_window = std::min(0x3fffffffu, m_window + m_mss);
            return false;
        }
        if (++m_duplicates != 3) {
            return false;
        }
        set_threshold(flight);
        m_window = m_threshold + 3 * m_mss;
        m_recover = next;
        m_recovering = true;
        return true;
    }

    /// @brief 重传超时后退出快速恢复并将窗口降为一个 MSS。
    void timeout(uint32_t flight) noexcept {
        set_threshold(flight);
        m_window = m_mss;
        m_recovering = false;
        reset_duplicates();
    }

private:
    /// @brief 以一半在途数据量更新慢启动阈值（至少两个 MSS），并清空已累计的 ACK 字节数。
    void set_threshold(uint32_t flight) noexcept {
        m_threshold = std::max<uint32_t>(flight / 2, 2 * m_mss);
        m_ack_credit = 0;
    }

    uint16_t m_mss = 536;
    uint32_t m_window = 5360;
    uint32_t m_threshold = 0x3fffffff;
    uint32_t m_recover = 0;
    uint64_t m_ack_credit = 0;
    uint8_t m_duplicates = 0;
    bool m_recovering = false;
};

} // namespace galay::dpdk::tcp::detail

#endif
