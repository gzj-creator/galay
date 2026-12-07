/** @file stack_timers.cc
 *  @brief TCP 毫秒定时轮驱动：RTO 退避、TLP 尾包探测、零窗口持久探测、延迟 ACK 与保活。
 */
#include "stack.h"

#include <algorithm>

namespace galay::tcp {

using detail::kNoDeadline;

void TcpStack::refresh_timer(Control& connection) {
    const uint64_t deadline = std::min({connection.rto_at, connection.pto_at, connection.ack_at,
                                        connection.keepalive_at, connection.persist_at,
                                        connection.close_at});
    const uint64_t current = connection.timer.deadline;
    constexpr uint64_t kCoalesceSlackMs = 4;
    if (current != kNoDeadline && deadline != kNoDeadline &&
        current <= deadline && deadline - current <= kCoalesceSlackMs) {
        return;
    }
    m_timers.schedule(connection.timer, deadline);
}

void TcpStack::handle_timeout(Control& connection) {
    if (connection.close_at <= m_now) {
        remove(connection, connection.state == TcpState::kTimeWait ? TcpErrorCode::kNone : TcpErrorCode::kTimedOut);
        return;
    }
    if (connection.rto_at <= m_now) {
        if (connection.retries >= m_config.retransmission_limit) {
            remove(connection, TcpErrorCode::kTimedOut);
            return;
        }
        ++connection.retries;
        connection.rto = std::min(2u * connection.rto, kMaxRto);
        const auto unacknowledged = connection.send_next - connection.send_unacknowledged;
        connection.congestion.timeout(unacknowledged);
        connection.sacked_bytes = 0;
        connection.lost_bytes = 0;
        for (auto& sent : connection.flight) {
            sent.sacked = false;
            sent.lost = true;
            connection.lost_bytes += sent.seq_len();
        }
        connection.rto_at = m_now + connection.rto;
        connection.pto_at = kNoDeadline;
        connection.pending_tlp_probe = false;
        enqueue_tx_ready(connection);
    } else if (connection.pto_at <= m_now) {
        // RFC 8985 Tail Loss Probe：在 RTO 到期前主动重发尾部单段以触发快速恢复或累计 ACK。
        connection.pto_at = kNoDeadline;
        if (!connection.flight.empty() && connection.send_window > 0 && connection.lost_bytes == 0) {
            connection.pending_tlp_probe = true;
            enqueue_tx_ready(connection);
        }
    }

    if (connection.persist_at <= m_now) {
        if (connection.persist_probes >= m_config.retransmission_limit) {
            remove(connection, TcpErrorCode::kTimedOut);
            return;
        }
        ++connection.persist_probes;
        connection.pending_persist_probe = true;
        enqueue_tx_ready(connection);
        connection.persist = std::min(kMaxRto, connection.persist * 2u);
        connection.persist_at = m_now + connection.persist;
    }
    if (connection.ack_at <= m_now) {
        connection.ack_at = kNoDeadline;
        schedule_ack(connection);
    }
    if (connection.keepalive_at <= m_now) {
        if (!connection.flight.empty() || !connection.pending.empty()) {
            connection.keepalive_at = m_now + m_config.keepalive_idle_ms;
        } else if (connection.keepalive_probes >= m_config.keepalive_probes) {
            auto rst = build_segment(connection, connection.send_next, {.rst = true, .ack = true}, {});
            rst.connection = {};
            m_stateless_tx.emplace_back(std::move(rst));
            remove(connection, TcpErrorCode::kTimedOut);
            return;
        } else {
            ++connection.keepalive_probes;
            connection.pending_keepalive_probe = true;
            enqueue_tx_ready(connection);
            connection.keepalive_at = m_now + m_config.keepalive_interval_ms;
        }
    }
    refresh_timer(connection);
}

void TcpStack::advance(uint64_t now_ms) {
    if (now_ms <= m_now) {
        return;
    }
    m_now = now_ms;
    m_timers.advance(m_now, m_due);
    for (auto* due : m_due) {
        handle_timeout(*static_cast<Control*>(due));
    }
    m_due.clear();
}

} // namespace galay::tcp
