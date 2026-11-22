#include "stack.h"

#include <algorithm>

namespace galay::dpdk::tcp {

using detail::kNoDeadline;

void TcpStack::refresh_timer(Control& connection) {
    m_timers.schedule(connection.timer, std::min({connection.rto_at, connection.ack_at, connection.keepalive_at,
                                                  connection.persist_at, connection.close_at}));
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
        connection.rto = std::min(2 * connection.rto, kMaxRto);
        const auto unacknowledged = connection.send_next - connection.send_unacknowledged;
        connection.congestion.timeout(unacknowledged);
        for (auto& sent : connection.flight) {
            sent.sacked = false;
        }
        if (connection.state == TcpState::kSynSent || connection.state == TcpState::kSynReceived) {
            retransmit(connection, false);
        } else {
            connection.retransmit_remaining = unacknowledged;
            connection.rto_at = m_now + connection.rto;
            pump(connection);
        }
    }
    if (connection.persist_at <= m_now) {
        if (!connection.flight.empty()) {
            auto& first = connection.flight.front();
            retransmit(connection, first, first.sequence, 1);
        } else if (!connection.pending.empty()) {
            auto& first = connection.pending.front();
            auto probe = first.slice(0, 1);
            if (first.size() == 1) {
                connection.pending.pop_front();
            } else {
                first = first.slice(1);
            }
            send_tracked(connection, {.ack = true}, std::move(probe));
            connection.rto_at = kNoDeadline;
        } else {
            emit(connection, connection.send_unacknowledged - 1, {.ack = true});
        }
        connection.persist = std::min(kMaxRto, connection.persist * 2);
        connection.persist_at = m_now + connection.persist;
    }
    if (connection.ack_at <= m_now) {
        send_ack(connection);
    }
    if (connection.keepalive_at <= m_now) {
        if (!connection.flight.empty() || !connection.pending.empty()) {
            connection.keepalive_at = m_now + m_config.keepalive_idle_ms;
        } else if (connection.keepalive_probes >= m_config.keepalive_probes) {
            emit(connection, connection.send_next, {.rst = true, .ack = true});
            remove(connection, TcpErrorCode::kTimedOut);
            return;
        } else {
            ++connection.keepalive_probes;
            emit(connection, connection.send_unacknowledged - 1, {.ack = true});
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

} // namespace galay::dpdk::tcp
