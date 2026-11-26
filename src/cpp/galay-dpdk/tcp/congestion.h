/** @file congestion.h
 *  @brief TCP NewReno / RFC 6675 SACK 快速恢复拥塞控制。
 *  @author galay-dpdk
 *  @version 2.0
 *  @details 窗口单位为字节；序号比较遵守 32 位环绕；支持 SACK Pipe 恢复与常规 NewReno。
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

/// @brief 维护单连接的拥塞窗口、慢启动阈值及 NewReno/SACK 快速恢复状态。
class NewReno {
public:
    /// @brief 以协商的 MSS 为新连接设定初始拥塞窗口（RFC 6928 IW10）。
    void reset(uint16_t mss) noexcept {
        m_mss = mss;
        m_window = std::min<uint32_t>(10u * mss, std::max<uint32_t>(2u * mss, 14600u));
        m_threshold = 0x3fffffff;
        m_recover = 0;
        m_ack_credit = 0;
        m_duplicates = 0;
        m_recovering = false;
    }

    uint32_t window() const noexcept { return m_window; }
    uint32_t threshold() const noexcept { return m_threshold; }
    bool in_recovery() const noexcept { return m_recovering; }
    void reset_duplicates() noexcept { m_duplicates = 0; }

    /// @brief 由 SACK 记分牌检测到丢失时直接进入 RFC 6675 快速恢复（cwnd 降至 ssthresh）。
    bool enter_sack_recovery(uint32_t flight, uint32_t next) noexcept {
        if (m_recovering) {
            return false;
        }
        set_threshold(flight);
        m_window = m_threshold;
        m_recover = next;
        m_recovering = true;
        m_duplicates = 0;
        return true;
    }

    /** @brief 处理推进累计确认序号的 ACK；bytes 为新增确认字节，flight 为剩余在途序号数。
     *  @param sack_active 是否启用 SACK 记分牌恢复（启用时由 pipe 驱动，不做 NewReno 膨胀/收缩）。
     *  @return 快速恢复中的部分 ACK 返回 true，提示继续补发；其他情况返回 false。
     */
    bool acknowledge(uint32_t bytes, uint32_t acknowledgement, uint32_t flight, bool sack_active = false) noexcept {
        reset_duplicates();
        if (m_recovering) {
            if (seq_before(acknowledgement, m_recover)) {
                if (!sack_active) {
                    m_window -= std::min(m_window - m_mss, bytes);
                    if (bytes >= m_mss) {
                        m_window += m_mss;
                    }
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

    /// @brief 处理合格的重复 ACK；第三次触发快速重传并返回 true，next 为恢复结束边界。
    bool duplicate(uint32_t flight, uint32_t next, bool sack_active = false) noexcept {
        if (m_recovering) {
            if (!sack_active) {
                m_window = std::min(0x3fffffffu, m_window + m_mss);
            }
            return false;
        }
        if (++m_duplicates != 3) {
            return false;
        }
        set_threshold(flight);
        m_window = sack_active ? m_threshold : m_threshold + 3u * m_mss;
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
    void set_threshold(uint32_t flight) noexcept {
        m_threshold = std::max<uint32_t>(flight / 2, 2u * m_mss);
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
