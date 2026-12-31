/** @file stack_receive.cc
 *  @brief TCP 入站状态机、SYN Cookie 验证、小包紧凑化防内存池耗尽与 TIME_WAIT 复用。
 */
#include "stack.h"

#include <algorithm>
#include <bit>

namespace galay::tcp {
namespace {

using detail::kNoDeadline;
using detail::seq_before;

constexpr uint64_t kPawsAge = 24ULL * 24 * 60 * 60 * 1000;

} // namespace

void TcpStack::negotiate(Control& connection, const TcpSegment& segment) {
    connection.receive_next = segment.sequence + 1;
    connection.last_ack_sent = connection.receive_next;
    connection.timestamps = m_config.timestamps && segment.timestamp.has_value();
    connection.sack = m_config.sack && segment.sack_permitted;
    connection.window_scaling = m_config.window_scale && segment.window_scale.has_value();
    connection.send_scale = connection.window_scaling ? std::min<uint8_t>(*segment.window_scale, 14) : 0;
    constexpr uint16_t kMinMss = 536;
    const auto mss = segment.maximum_segment_size.value_or(kMinMss);
    connection.send_mss =
        std::min<uint16_t>(static_cast<uint16_t>(m_config.mtu - 40), std::max<uint16_t>(mss, kMinMss));
    connection.congestion.reset(connection.send_mss, m_config.congestion);
    connection.send_window = segment.window;
    connection.window_sequence = segment.sequence;
    connection.window_ack = segment.acknowledgement;
    if (segment.timestamp) {
        connection.timestamp_recent = segment.timestamp->first;
        connection.timestamp_recent_at = m_now;
    }
}

void TcpStack::established(Control& connection) {
    if (connection.passive) {
        if (auto* listener = find_listener(connection.flow.local_port); listener != nullptr && listener->half_open > 0) {
            --listener->half_open;
        }
    }
    connection.state = TcpState::kEstablished;
    connection.close_at = kNoDeadline;
    if (m_config.keepalive_idle_ms) {
        connection.keepalive_at = m_now + m_config.keepalive_idle_ms;
    }
    event(connection, TcpEventType::kConnected);
}

void TcpStack::receive_new_connection(const TcpSegment& segment,
                                      std::optional<uint32_t> tw_prev_send_next) {
    if (segment.flags.ack) {
        if (try_accept_syn_cookie(segment)) {
            return;
        }
        queue_stateless_reset(segment);
        return;
    }
    if (segment.flags.rst) {
        return;
    }
    auto* listener = find_listener(segment.flow.local_port);
    if (listener == nullptr) {
        queue_stateless_reset(segment);
        return;
    }
    if (!segment.flags.syn || segment.flags.fin) {
        return;
    }
    const bool at_capacity = (m_pool.size() - m_time_wait >= m_config.max_connections) ||
                             (listener->half_open >= listener->backlog);
    if (at_capacity) {
        // 半连接队列或连接表满额时，启用无状态 SYN Cookie 抵御 SYN Flood 而不分配控制块。
        if (m_config.syn_cookies) {
            queue_syn_cookie_reply(segment);
        }
        return;
    }
    auto* connection = add_connection(segment.flow);
    if (!connection) {
        return;
    }
    if (tw_prev_send_next && !seq_before(*tw_prev_send_next, connection->send_next)) {
        connection->send_unacknowledged = connection->send_next = *tw_prev_send_next + 65536u + 1u;
    }
    ++listener->half_open;
    connection->passive = true;
    connection->state = TcpState::kSynReceived;
    connection->close_at = m_now + std::min(7u * m_config.initial_rto_ms, 7000u);
    negotiate(*connection, segment);
    connection->pending_syn_ack = true;
    enqueue_tx_ready(*connection);
    refresh_timer(*connection);
}

void TcpStack::receive_syn_sent(Control& connection, const TcpSegment& segment) {
    if (segment.flags.ack &&
        (connection.pending_syn || segment.acknowledgement != connection.send_next)) {
        queue_stateless_reset(segment);
        return;
    }
    if (segment.flags.rst) {
        if (segment.flags.ack) {
            remove(connection, TcpErrorCode::kReset);
        }
        return;
    }
    if (!segment.flags.syn || segment.flags.fin) {
        return;
    }
    negotiate(connection, segment);
    if (!segment.flags.ack) {
        // 双方同时主动打开：沿用本端已有的 SYN 序号，改为重发 SYN+ACK。
        connection.state = TcpState::kSynReceived;
        if (!connection.flight.empty()) {
            auto& syn = connection.flight.front();
            syn.flags.ack = true;
            if (!syn.lost) {
                syn.lost = true;
                connection.lost_bytes += syn.seq_len();
            }
            enqueue_tx_ready(connection);
        } else {
            connection.pending_syn = false;
            connection.pending_syn_ack = true;
            enqueue_tx_ready(connection);
        }
    } else {
        if (!connection.flight.empty()) {
            const auto& syn = connection.flight.front();
            if (!syn.retransmitted) {
                update_rtt(connection, m_now - syn.sent_at);
            }
            if (syn.lost) {
                connection.lost_bytes -= std::min(connection.lost_bytes, syn.seq_len());
            }
            connection.flight.pop_front();
        }
        connection.send_unacknowledged = segment.acknowledgement;
        connection.rto = estimate_rto(connection);
        connection.rto_at = kNoDeadline;
        connection.retries = 0;
        established(connection);
        schedule_ack(connection);
    }
    refresh_timer(connection);
}

bool TcpStack::acceptable(const Control& connection, const TcpSegment& segment) const noexcept {
    const auto window = receive_window(connection);
    const auto length = segment.sequence_length();
    const auto relative = std::bit_cast<int32_t>(segment.sequence - connection.receive_next);
    if (!window) {
        return !length && relative == 0;
    }
    return relative < static_cast<int32_t>(window) &&
           (length == 0 ? relative >= 0 : static_cast<int64_t>(relative) + length > 0);
}

void TcpStack::input(TcpSegment segment) {
    if (segment.flow.local_address != m_config.address || !is_unicast(segment.flow.remote_address) ||
        !segment.flow.local_port || !segment.flow.remote_port || segment.payload.size() > 65535) {
        return;
    }
    const auto found = m_flow_map.find(segment.flow);
    if (!found) {
        receive_new_connection(segment);
        return;
    }
    auto* connection_ptr = m_pool.at_slot(*found);
    if (!connection_ptr) {
        return;
    }
    auto& connection = *connection_ptr;
    if (connection.state == TcpState::kSynSent) {
        receive_syn_sent(connection, segment);
        return;
    }
    if (connection.state == TcpState::kTimeWait) {
        // RFC 6191：在 TIME_WAIT 收到指向已监听端口且合法递增的纯新 SYN 时安全回收并建连。
        if (segment.flags.syn && !segment.flags.ack && !segment.flags.rst && !segment.flags.fin &&
            find_listener(segment.flow.local_port) != nullptr) {
            const bool ts_ok = !connection.timestamps || !segment.timestamp ||
                               !seq_before(segment.timestamp->first, connection.timestamp_recent);
            const bool seq_ok = seq_before(connection.receive_next, segment.sequence) ||
                                (connection.timestamps && segment.timestamp &&
                                 seq_before(connection.timestamp_recent, segment.timestamp->first));
            if (ts_ok && seq_ok) {
                const uint32_t prev_send_next = connection.send_next;
                remove(connection);
                receive_new_connection(segment, prev_send_next);
                return;
            }
        }
        if (!segment.flags.rst && segment.flags.fin &&
            segment.sequence + segment.sequence_length() == connection.receive_next) {
            connection.close_at = m_now + m_config.time_wait_ms;
            schedule_ack(connection);
            refresh_timer(connection);
        }
        return;
    }

    bool simultaneous_open = false;
    if (connection.state == TcpState::kSynReceived && segment.flags.syn && !segment.flags.rst &&
        segment.sequence + 1 == connection.receive_next) {
        if (!segment.flags.ack) {
            if (!connection.flight.empty() && !connection.flight.front().lost) {
                connection.flight.front().lost = true;
                connection.lost_bytes += connection.flight.front().seq_len();
            }
            enqueue_tx_ready(connection);
            refresh_timer(connection);
            return;
        }
        if (!connection.passive && !connection.pending_syn && !connection.pending_syn_ack &&
            segment.acknowledgement == connection.send_next) {
            segment.flags.syn = false;
            ++segment.sequence;
            simultaneous_open = true;
        }
    }
    if (!acceptable(connection, segment)) {
        if (!segment.flags.rst) {
            schedule_ack(connection);
            refresh_timer(connection);
        }
        return;
    }
    if (segment.flags.rst) {
        if (segment.sequence == connection.receive_next) {
            remove(connection, TcpErrorCode::kReset);
        } else if (allow_challenge_ack()) {
            schedule_ack(connection);
            refresh_timer(connection);
        }
        return;
    }
    if (segment.flags.syn) {
        if (allow_challenge_ack()) {
            schedule_ack(connection);
            refresh_timer(connection);
        }
        return;
    }
    if (!segment.flags.ack) {
        return;
    }
    if (connection.timestamps) {
        if (!segment.timestamp) {
            return;
        }
        const auto timestamp = segment.timestamp->first;
        if (m_now - connection.timestamp_recent_at < kPawsAge &&
            seq_before(timestamp, connection.timestamp_recent)) {
            if (allow_challenge_ack()) {
                schedule_ack(connection);
                refresh_timer(connection);
            }
            return;
        }
        if (!seq_before(connection.last_ack_sent, segment.sequence)) {
            connection.timestamp_recent = timestamp;
            connection.timestamp_recent_at = m_now;
        }
    }
    if (connection.state == TcpState::kSynReceived) {
        if (connection.pending_syn_ack || connection.pending_syn ||
            segment.acknowledgement != connection.send_next) {
            queue_stateless_reset(segment);
            return;
        }
        established(connection);
    }
    const auto id = connection.id;
    if (!acknowledge(connection, segment, simultaneous_open)) {
        if (auto* remaining = find(id)) {
            refresh_timer(*remaining);
        }
        return;
    }
    connection.persist_probes = 0;
    if (m_in_rx_burst && connection.ack_progressed_in_burst) {
        mark_rx_dirty(connection);
    }
    if (simultaneous_open) {
        schedule_ack(connection);
    }
    if (m_config.keepalive_idle_ms && can_send(connection.state)) {
        connection.keepalive_at = m_now + m_config.keepalive_idle_ms;
        connection.keepalive_probes = 0;
    }
    if (segment.sequence_length() != 0) {
        if (connection.peer_closed) {
            schedule_ack(connection);
        } else {
            receive_data(connection, segment);
        }
    }
    schedule_tx_work(connection);
    if (m_in_rx_burst) {
        mark_rx_dirty(connection);
    } else {
        refresh_timer(connection);
    }
}

void TcpStack::deliver(Control& connection, TcpPayload payload) {
    // 小载荷占用较大的外部缓冲区时，紧凑拷贝以释放原缓冲区。
    if (payload.truesize() > payload.size() && payload.size() <= kSmallPacketCopyThreshold) {
        payload = TcpPayload::copy(payload.bytes());
    } else if (!payload.owns_bytes()) {
        payload = TcpPayload::copy(payload.bytes());
    }
    const auto size = static_cast<uint32_t>(payload.size());
    const auto true_size = payload.truesize();
    connection.receive_next += size;
    connection.receive_buffered += size;
    connection.receive_truesize += true_size;
    event(connection, TcpEventType::kData, std::move(payload));
}

void TcpStack::receive_data(Control& connection, TcpSegment& segment) {
    const auto base = connection.receive_next;
    const auto window = receive_window(connection);
    const int64_t first = std::bit_cast<int32_t>(segment.sequence - base);
    const int64_t last = first + static_cast<int64_t>(segment.payload.size());
    auto& queued = connection.out_of_order;
    if (segment.flags.fin && last >= 0 && last < window &&
        (!connection.received_fin || seq_before(static_cast<uint32_t>(base + last), *connection.received_fin))) {
        const auto fin = static_cast<uint32_t>(base + last);
        connection.received_fin = fin;
        while (!queued.empty() && !seq_before(queued.back().sequence, fin)) {
            connection.ooo_bytes -= static_cast<uint32_t>(queued.back().payload.size());
            connection.ooo_truesize -= std::min(connection.ooo_truesize, queued.back().payload.truesize());
            queued.pop_back();
        }
        if (!queued.empty() && seq_before(fin, queued.back().end())) {
            auto& fragment = queued.back();
            const uint32_t old_size = static_cast<uint32_t>(fragment.payload.size());
            const uint32_t old_true = fragment.payload.truesize();
            fragment.payload = fragment.payload.slice(0, fin - fragment.sequence);
            connection.ooo_bytes -= (old_size - static_cast<uint32_t>(fragment.payload.size()));
            connection.ooo_truesize -= (old_true - fragment.payload.truesize());
        }
    }
    int64_t limit = std::min<int64_t>(last, window);
    if (connection.received_fin) {
        limit = std::min<int64_t>(limit, *connection.received_fin - base);
    }
    auto position = std::max<int64_t>(first, 0);
    const auto buffered_before = !queued.empty();
    connection.sack_hint = static_cast<uint32_t>(base + position);
    const auto slice = [&](int64_t start, int64_t end) {
        return segment.payload.slice(static_cast<size_t>(start - first), static_cast<size_t>(end - start));
    };
    if (position == 0 && limit > 0) {
        size_t delivered = 0;
        while (position < limit) {
            while (delivered < queued.size() && queued[delivered].end() - base <= position) {
                connection.ooo_bytes -= static_cast<uint32_t>(queued[delivered].payload.size());
                connection.ooo_truesize -= std::min(connection.ooo_truesize, queued[delivered].payload.truesize());
                ++delivered;
            }
            if (delivered < queued.size() && queued[delivered].sequence - base <= position) {
                const auto overlap = static_cast<size_t>(position - (queued[delivered].sequence - base));
                const auto end_off = queued[delivered].end() - base;
                auto payload = std::move(queued[delivered].payload);
                connection.ooo_bytes -= static_cast<uint32_t>(payload.size());
                connection.ooo_truesize -= std::min(connection.ooo_truesize, payload.truesize());
                ++delivered;
                if (overlap == 0) {
                    deliver(connection, std::move(payload));
                } else if (overlap < payload.size()) {
                    deliver(connection, payload.slice(overlap, payload.size() - overlap));
                }
                position = end_off;
                continue;
            }
            const auto next = delivered < queued.size()
                ? std::min<int64_t>(limit, queued[delivered].sequence - base)
                : limit;
            deliver(connection, slice(position, next));
            position = next;
        }
        while (delivered < queued.size() && queued[delivered].sequence == connection.receive_next) {
            connection.ooo_bytes -= static_cast<uint32_t>(queued[delivered].payload.size());
            connection.ooo_truesize -= std::min(connection.ooo_truesize, queued[delivered].payload.truesize());
            deliver(connection, std::move(queued[delivered++].payload));
        }
        if (delivered > 0) {
            queued.erase(queued.begin(), queued.begin() + delivered);
        }
    }
    size_t index = 0;
    while (position < limit) {
        while (index < queued.size() && queued[index].end() - base <= position) {
            ++index;
        }
        if (index < queued.size() && queued[index].sequence - base <= position) {
            position = queued[index++].end() - base;
            continue;
        }
        if (queued.size() >= m_config.max_fragments) {
            break;
        }
        const auto next = index < queued.size() ? std::min<int64_t>(limit, queued[index].sequence - base) : limit;
        auto payload = slice(position, next);
        // 乱序段一律紧凑拷贝脱离外部零拷贝 mbuf（或借用缓冲），防止丢包/乱序耗尽网卡 RX Mempool 造成死锁。
        if (!payload.owns_bytes() || payload.truesize() > payload.size()) {
            payload = TcpPayload::copy(payload.bytes());
        }
        connection.ooo_bytes += static_cast<uint32_t>(payload.size());
        connection.ooo_truesize += payload.truesize();
        const auto inserted = queued.emplace(queued.begin() + index, detail::TcpFragment{
            static_cast<uint32_t>(base + position), std::move(payload)});
        index = static_cast<size_t>(inserted - queued.begin()) + 1;
        position = next;
    }
    size_t delivered = 0;
    while (delivered < queued.size() && queued[delivered].sequence == connection.receive_next) {
        connection.ooo_bytes -= static_cast<uint32_t>(queued[delivered].payload.size());
        connection.ooo_truesize -= std::min(connection.ooo_truesize, queued[delivered].payload.truesize());
        deliver(connection, std::move(queued[delivered++].payload));
    }
    if (delivered) {
        queued.erase(queued.begin(), queued.begin() + delivered);
    }
    if (connection.received_fin && *connection.received_fin == connection.receive_next) {
        receive_fin(connection);
        return;
    }
    const bool immediate_ack = first != 0 || last != limit || segment.flags.fin || buffered_before || !queued.empty() ||
                               !receive_window(connection) || m_config.delayed_ack_ms == 0 ||
                               ++connection.delayed_acks >= 2;
    if (immediate_ack) {
        if (m_in_rx_burst && queued.empty() && first == 0 && last == limit && receive_window(connection) > 0) {
            // 批内按序正常数据段延迟至 finish_rx_burst() 统一发出单个累计 ACK，消除每 2 包发 1 次纯 ACK。
            connection.rx_burst_ack_needed = true;
            mark_rx_dirty(connection);
        } else {
            schedule_ack(connection);
        }
    } else if (connection.ack_at == kNoDeadline) {
        connection.ack_at = m_now + m_config.delayed_ack_ms;
        if (m_in_rx_burst) {
            mark_rx_dirty(connection);
        }
    }
}

void TcpStack::receive_fin(Control& connection) {
    connection.received_fin.reset();
    ++connection.receive_next;
    connection.peer_closed = true;
    switch (connection.state) {
    case TcpState::kEstablished: connection.state = TcpState::kCloseWait; break;
    case TcpState::kFinWait1: connection.state = TcpState::kClosing; break;
    case TcpState::kFinWait2: enter_time_wait(connection); break;
    default: break;
    }
    schedule_ack(connection);
    event(connection, TcpEventType::kPeerClosed);
}

} // namespace galay::tcp
