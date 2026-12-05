/** @file congestion.h
 *  @brief TCP NewReno / RFC 9438 纯整数 CUBIC 与 RFC 6675 SACK 快速恢复拥塞控制。
 *  @author galay-tcp
 *  @version 2.1
 *  @details 窗口单位为字节；序号比较遵守 32 位环绕；支持 NewReno 与无浮点整数 CUBIC。
 */
#ifndef GALAY_TCP_STACK_CONGESTION_H
#define GALAY_TCP_STACK_CONGESTION_H

#include <algorithm>
#include <bit>
#include <cstdint>

namespace galay::tcp {

/// @brief 拥塞控制算法选择。
enum class CongestionAlgorithm : uint8_t {
    kNewReno,  ///< 经典 RFC 6582 NewReno + RFC 6675 SACK 快速恢复
    kCubic,    ///< RFC 9438 纯整数 CUBIC（beta=0.7, C=0.4, 快速收敛 + TCP 友好区）
};

} // namespace galay::tcp

namespace galay::tcp::detail {

/// @brief 比较同一窗口范围内的 32 位序号，支持回绕；序号间距须小于半个序号空间。
inline bool seq_before(uint32_t sequence, uint32_t other) noexcept {
    return std::bit_cast<int32_t>(sequence - other) < 0;
}

/// @brief 纯整数 64 位立方根 floor(cbrt(x))，零浮点依赖。
inline uint64_t integer_cbrt64(uint64_t x) noexcept {
    if (x == 0) {
        return 0;
    }
    const unsigned bits = 64u - static_cast<unsigned>(std::countl_zero(x));
    uint64_t root = uint64_t{1} << ((bits + 2u) / 3u);
    for (;;) {
        const uint64_t next = (2u * root + x / (root * root)) / 3u;
        if (next >= root) {
            break;
        }
        root = next;
    }
    while (root > 0 && root > x / (root * root)) {
        --root;
    }
    return root;
}

/// @brief 维护单连接的拥塞窗口、慢启动阈值及 NewReno / CUBIC + SACK 快速恢复状态。
class CongestionControl {
public:
    /// @brief 以协商的 MSS 与算法为新连接设定初始拥塞窗口（RFC 6928 IW10）。
    void reset(uint16_t mss, CongestionAlgorithm algorithm = CongestionAlgorithm::kNewReno) noexcept {
        m_mss = std::max<uint16_t>(mss, 1u);
        m_algorithm = algorithm;
        m_window = std::min<uint32_t>(10u * m_mss, std::max<uint32_t>(2u * m_mss, 14600u));
        m_threshold = kMaxWindow;
        m_recover = 0;
        m_ack_credit = 0;
        m_cubic_wmax = 0;
        m_cubic_last_max = 0;
        m_cubic_w_est = m_window;
        m_cubic_w_est_credit = 0;
        m_cubic_epoch_ms = 0;
        m_cubic_k_ms = 0;
        m_cubic_min_rtt_ms = 0;
        m_duplicates = 0;
        m_recovering = false;
    }

    uint32_t window() const noexcept { return m_window; }
    uint32_t threshold() const noexcept { return m_threshold; }
    uint32_t cubic_w_est() const noexcept { return m_cubic_w_est; }
    bool in_recovery() const noexcept { return m_recovering; }
    CongestionAlgorithm algorithm() const noexcept { return m_algorithm; }
    void reset_duplicates() noexcept { m_duplicates = 0; }

    /// @brief 由 SACK 记分牌检测到丢失时直接进入 RFC 6675 快速恢复（cwnd 降至 ssthresh）。
    bool enter_sack_recovery(uint32_t flight, uint32_t next) noexcept {
        if (m_recovering) {
            return false;
        }
        on_congestion_event(flight);
        m_window = m_threshold;
        m_recover = next;
        m_recovering = true;
        m_duplicates = 0;
        return true;
    }

    /** @brief 处理推进累计确认序号的 ACK；bytes 为新增确认字节，flight 为剩余在途序号数。
     *  @param sack_active 是否启用 SACK 记分牌恢复（启用时由 pipe 驱动，不做 NewReno 膨胀/收缩）。
     *  @param now_ms 当前单调毫秒时间（供 CUBIC 纪元演化使用）。
     *  @param rtt_ms 最近一次观测或平滑 RTT（毫秒，0 表示未知）。
     *  @return 快速恢复中的部分 ACK 返回 true，提示继续补发；其他情况返回 false。
     */
    bool acknowledge(uint32_t bytes, uint32_t acknowledgement, uint32_t flight,
                     bool sack_active = false, uint64_t now_ms = 0, uint32_t rtt_ms = 0) noexcept {
        reset_duplicates();
        if (rtt_ms > 0 && (m_cubic_min_rtt_ms == 0 || rtt_ms < m_cubic_min_rtt_ms)) {
            m_cubic_min_rtt_ms = rtt_ms;
        }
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
            m_cubic_epoch_ms = 0;
        } else if (bytes && m_window < m_threshold) {
            m_window = std::min<uint32_t>(kMaxWindow, m_window + std::min<uint32_t>(bytes, m_mss));
        } else if (bytes) {
            if (m_algorithm == CongestionAlgorithm::kCubic) {
                cubic_congestion_avoidance(bytes, now_ms);
            } else {
                m_ack_credit += bytes;
                if (m_ack_credit >= m_window) {
                    m_ack_credit -= m_window;
                    m_window = std::min<uint32_t>(kMaxWindow, m_window + m_mss);
                }
            }
        }
        return false;
    }

    /// @brief 处理合格的重复 ACK；第三次触发快速重传并返回 true，next 为恢复结束边界。
    bool duplicate(uint32_t flight, uint32_t next, bool sack_active = false) noexcept {
        if (m_recovering) {
            if (!sack_active) {
                m_window = std::min(kMaxWindow, m_window + m_mss);
            }
            return false;
        }
        if (++m_duplicates != 3) {
            return false;
        }
        on_congestion_event(flight);
        m_window = sack_active ? m_threshold : m_threshold + 3u * m_mss;
        m_recover = next;
        m_recovering = true;
        return true;
    }

    /// @brief 重传超时后退出快速恢复并将窗口降为一个 MSS。
    void timeout(uint32_t flight) noexcept {
        on_congestion_event(flight);
        m_window = m_mss;
        m_recovering = false;
        m_cubic_epoch_ms = 0;
        reset_duplicates();
    }

private:
    static constexpr uint32_t kMaxWindow = 0x3fffffffu;
    // RFC 9438: beta_cubic = 0.7 (717/1024), fast convergence = (1 + beta)/2 = 0.85 (870/1024),
    // C = 0.4 (410/1024), alpha_cubic = 3*(1-beta)/(1+beta) ~= 0.5294 (542/1024).
    static constexpr uint64_t kCubicBetaScale = 717u;
    static constexpr uint64_t kCubicFastConvScale = 870u;
    static constexpr uint64_t kCubicCScale = 410u;
    static constexpr uint64_t kCubicAlphaScale = 542u;
    static constexpr uint64_t kScaleShift = 10u;

    void on_congestion_event(uint32_t flight) noexcept {
        m_ack_credit = 0;
        if (m_algorithm == CongestionAlgorithm::kCubic) {
            const uint32_t base = std::max<uint32_t>(m_window, flight);
            if (base < m_cubic_last_max) {
                // RFC 9438 §4.7 Fast Convergence
                m_cubic_last_max = base;
                m_cubic_wmax = static_cast<uint32_t>((static_cast<uint64_t>(base) * kCubicFastConvScale) >> kScaleShift);
            } else {
                m_cubic_last_max = base;
                m_cubic_wmax = base;
            }
            const uint32_t reduced =
                static_cast<uint32_t>((static_cast<uint64_t>(base) * kCubicBetaScale) >> kScaleShift);
            m_threshold = std::max<uint32_t>(reduced, 2u * m_mss);
            m_cubic_w_est = m_threshold;
            m_cubic_w_est_credit = 0;
            m_cubic_epoch_ms = 0;
            return;
        }
        m_threshold = std::max<uint32_t>(flight / 2, 2u * m_mss);
    }

    void cubic_congestion_avoidance(uint32_t bytes, uint64_t now_ms) noexcept {
        if (m_cubic_epoch_ms == 0) {
            m_cubic_epoch_ms = now_ms == 0 ? 1u : now_ms;
            m_cubic_w_est = m_window;
            m_cubic_w_est_credit = 0;
            if (m_cubic_wmax <= m_window) {
                m_cubic_wmax = m_window;
                m_cubic_k_ms = 0;
            } else {
                // K_ms = cbrt(((W_max - cwnd) / mss) * 1000^3 / C) = cbrt(delta_segs * 2,500,000,000)
                const uint64_t delta_segs =
                    std::max<uint64_t>(1u, (m_cubic_wmax - m_window + m_mss - 1u) / m_mss);
                m_cubic_k_ms = integer_cbrt64(delta_segs * 2500000000ULL);
            }
        }

        // TCP-friendly window estimate W_est (RFC 9438 §4.3): accumulate credit against (cwnd << kScaleShift)
        // so single-MSS ACKs at multi-MiB cwnd never truncate integer division to zero.
        m_cubic_w_est_credit += static_cast<uint64_t>(bytes) * kCubicAlphaScale;
        const uint64_t est_denom = std::max<uint64_t>(m_window, m_mss) << kScaleShift;
        if (m_cubic_w_est_credit >= est_denom) {
            const uint64_t est_segs = m_cubic_w_est_credit / est_denom;
            m_cubic_w_est_credit %= est_denom;
            const uint64_t est_inc = est_segs * m_mss;
            m_cubic_w_est = static_cast<uint32_t>(
                std::min<uint64_t>(kMaxWindow, static_cast<uint64_t>(m_cubic_w_est) + est_inc));
        }

        const uint64_t effective_now = now_ms == 0 ? m_cubic_epoch_ms : now_ms;
        const uint64_t elapsed_ms = effective_now > m_cubic_epoch_ms ? (effective_now - m_cubic_epoch_ms) : 0u;
        const uint64_t t_ms = elapsed_ms + std::max<uint32_t>(m_cubic_min_rtt_ms, 1u);
        const uint64_t dt_ms = std::min<uint64_t>(
            t_ms >= m_cubic_k_ms ? (t_ms - m_cubic_k_ms) : (m_cubic_k_ms - t_ms),
            2000000ULL);

#if defined(__SIZEOF_INT128__)
        const __uint128_t dt_cubed = static_cast<__uint128_t>(dt_ms) * dt_ms * dt_ms;
        const uint64_t delta_segs =
            static_cast<uint64_t>((dt_cubed * kCubicCScale) / (1024ULL * 1000000000ULL));
#else
        const uint64_t dt_10ms = std::min<uint64_t>(dt_ms / 10u, 35000ULL);
        const uint64_t delta_segs = (dt_10ms * dt_10ms * dt_10ms * kCubicCScale) / (1024ULL * 1000000ULL);
#endif
        const uint64_t delta_bytes = std::min<uint64_t>(delta_segs * m_mss, kMaxWindow);
        uint32_t w_cubic = m_cubic_wmax;
        if (t_ms < m_cubic_k_ms) {
            w_cubic = m_cubic_wmax > delta_bytes ? static_cast<uint32_t>(m_cubic_wmax - delta_bytes) : m_mss;
        } else {
            w_cubic = static_cast<uint32_t>(std::min<uint64_t>(kMaxWindow, m_cubic_wmax + delta_bytes));
        }

        const uint32_t target = std::max(w_cubic, m_cubic_w_est);
        m_ack_credit += bytes;
        if (target > m_window) {
            // Smoothly advance cwnd toward target over one RTT (capped at 1.5x per ACK burst).
            const uint32_t gap = std::min<uint32_t>(target - m_window, std::max<uint32_t>(m_mss, m_window / 2u));
            const uint64_t threshold_bytes = std::max<uint64_t>(
                m_mss, (static_cast<uint64_t>(m_window) * m_mss) / std::max<uint32_t>(gap, m_mss));
            if (m_ack_credit >= threshold_bytes) {
                const uint64_t steps = std::min<uint64_t>(
                    m_ack_credit / threshold_bytes,
                    std::max<uint64_t>(1u, (gap + m_mss - 1u) / m_mss));
                m_ack_credit -= steps * threshold_bytes;
                m_window = static_cast<uint32_t>(std::min<uint64_t>(kMaxWindow, m_window + steps * m_mss));
            }
        } else {
            // Cap plateau credit to 1 cwnd so hoarded plateau credit cannot burst when crossing K.
            m_ack_credit = std::min<uint64_t>(m_ack_credit, m_window);
        }
    }

    uint16_t m_mss = 536;
    CongestionAlgorithm m_algorithm = CongestionAlgorithm::kNewReno;
    uint32_t m_window = 5360;
    uint32_t m_threshold = kMaxWindow;
    uint32_t m_recover = 0;
    uint64_t m_ack_credit = 0;
    uint32_t m_cubic_wmax = 0;
    uint32_t m_cubic_last_max = 0;
    uint32_t m_cubic_w_est = 5360;
    uint64_t m_cubic_w_est_credit = 0;
    uint64_t m_cubic_epoch_ms = 0;
    uint64_t m_cubic_k_ms = 0;
    uint32_t m_cubic_min_rtt_ms = 0;
    uint8_t m_duplicates = 0;
    bool m_recovering = false;
};

using NewReno = CongestionControl;

} // namespace galay::tcp::detail

#endif
