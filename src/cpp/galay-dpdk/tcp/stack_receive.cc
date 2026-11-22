#include "stack.h"

#include <algorithm>
#include <bit>

namespace galay::dpdk::tcp {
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
    const auto mss = segment.maximum_segment_size.value_or(536);
    connection.send_mss = std::min<uint16_t>(m_config.mtu - 40, std::max<uint16_t>(mss, 1));
    connection.congestion.reset(connection.send_mss);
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
        const auto listener = m_listeners.find(connection.id.flow.local_port);
        if (listener != m_listeners.end()) {
            --listener->second.half_open;
        }
    }
    connection.state = TcpState::kEstablished;
    connection.close_at = kNoDeadline;
    if (m_config.keepalive_idle_ms) {
        connection.keepalive_at = m_now + m_config.keepalive_idle_ms;
    }
    event(connection, TcpEventType::kConnected);
}

void TcpStack::receive_new_connection(const TcpSegment& segment) {
    if (segment.flags.ack) {
        send_reset(segment);
        return;
    }
    if (segment.flags.rst) {
        return;
    }
    const auto listener = m_listeners.find(segment.flow.local_port);
    if (listener == m_listeners.end()) {
        send_reset(segment);
        return;
    }
    if (!segment.flags.syn || segment.flags.fin) {
        return;
    }
    if (m_connections.size() - m_time_wait >= m_config.max_connections ||
        listener->second.half_open >= listener->second.backlog) {
        return;
    }
    auto& connection = add_connection(segment.flow);
    ++listener->second.half_open;
    connection.passive = true;
    connection.state = TcpState::kSynReceived;
    connection.close_at = m_now + std::min(7 * m_config.initial_rto_ms, 7000u);
    negotiate(connection, segment);
    send_tracked(connection, {.syn = true, .ack = true});
    refresh_timer(connection);
}

void TcpStack::receive_syn_sent(Control& connection, const TcpSegment& segment) {
    if (segment.flags.ack && segment.acknowledgement != connection.send_next) {
        send_reset(segment);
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
        // 双方同时主动打开：沿用本端已有的 SYN 序号，改为发送 SYN+ACK。
        connection.state = TcpState::kSynReceived;
        connection.flight.front().flags.ack = true;
        retransmit(connection, false);
    } else {
        if (!connection.flight.front().retransmitted) {
            update_rtt(connection, m_now - connection.flight.front().sent_at);
        }
        connection.flight.pop_front();
        connection.send_unacknowledged = segment.acknowledgement;
        connection.rto = estimate_rto(connection);
        connection.rto_at = kNoDeadline;
        connection.retries = 0;
        established(connection);
        send_ack(connection);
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
    return relative < static_cast<int32_t>(window) && (length == 0 ? relative >= 0 :
           static_cast<int64_t>(relative) + length > 0);
}

void TcpStack::input(TcpSegment segment) {
    if (segment.flow.local_address != m_config.address || !is_unicast(segment.flow.remote_address) ||
        !segment.flow.local_port || !segment.flow.remote_port || segment.payload.size() > 65535) {
        return;
    }
    const auto found = m_connections.find(segment.flow);
    if (found == m_connections.end()) {
        receive_new_connection(segment);
        return;
    }
    auto& connection = found->second;
    if (connection.state == TcpState::kSynSent) {
        receive_syn_sent(connection, segment);
        return;
    }
    if (connection.state == TcpState::kTimeWait) {
        if (!segment.flags.rst && segment.flags.fin && segment.sequence + segment.sequence_length() == connection.receive_next) {
            connection.close_at = m_now + m_config.time_wait_ms;
            send_ack(connection);
            refresh_timer(connection);
        }
        return;
    }
    bool simultaneous_open = false;
    if (connection.state == TcpState::kSynReceived && segment.flags.syn && !segment.flags.rst &&
        segment.sequence + 1 == connection.receive_next) {
        if (!segment.flags.ack) {
            retransmit(connection, false);
            refresh_timer(connection);
            return;
        }
        if (!connection.passive && segment.acknowledgement == connection.send_next) {
            segment.flags.syn = false;
            ++segment.sequence;
            simultaneous_open = true;
        }
    }
    if (!acceptable(connection, segment)) {
        if (!segment.flags.rst) {
            send_ack(connection);
            refresh_timer(connection);
        }
        return;
    }
    if (segment.flags.rst) {
        // 只有恰好命中下一期望序号的 RST 才关闭连接；窗口内其他 RST 只回 ACK。
        if (segment.sequence == connection.receive_next) {
            remove(connection, TcpErrorCode::kReset);
        } else {
            send_ack(connection);
            refresh_timer(connection);
        }
        return;
    }
    if (segment.flags.syn) {
        send_ack(connection);
        refresh_timer(connection);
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
        if (m_now - connection.timestamp_recent_at < kPawsAge && seq_before(timestamp, connection.timestamp_recent)) {
            send_ack(connection);
            refresh_timer(connection);
            return;
        }
        if (!seq_before(connection.last_ack_sent, segment.sequence)) {
            connection.timestamp_recent = timestamp;
            connection.timestamp_recent_at = m_now;
        }
    }
    if (connection.state == TcpState::kSynReceived) {
        if (segment.acknowledgement != connection.send_next) {
            send_reset(segment);
            return;
        }
        established(connection);
    }
    const auto id = connection.id;
    if (!acknowledge(connection, segment)) {
        if (auto* remaining = find(id)) {
            refresh_timer(*remaining);
        }
        return;
    }
    if (simultaneous_open) {
        send_ack(connection);
    }
    if (m_config.keepalive_idle_ms && can_send(connection.state)) {
        connection.keepalive_at = m_now + m_config.keepalive_idle_ms;
        connection.keepalive_probes = 0;
    }
    if (segment.sequence_length() != 0) {
        if (connection.peer_closed) {
            send_ack(connection);
        } else {
            receive_data(connection, segment);
        }
    }
    pump(connection);
    refresh_timer(connection);
}

void TcpStack::deliver(Control& connection, TcpPayload payload) {
    const auto size = static_cast<uint32_t>(payload.size());
    connection.receive_next += size;
    connection.receive_buffered += size;
    event(connection, TcpEventType::kData, payload.owns_bytes() ? std::move(payload) : TcpPayload::copy(payload.bytes()));
}

void TcpStack::receive_data(Control& connection, TcpSegment& segment) {
    const auto base = connection.receive_next;
    const auto window = receive_window(connection);
    // 用相对接收窗口的偏移表示区间，便于在序号回绕处裁剪重叠数据。
    const int64_t first = std::bit_cast<int32_t>(segment.sequence - base);
    const int64_t last = first + static_cast<int64_t>(segment.payload.size());
    auto& queued = connection.out_of_order;
    if (segment.flags.fin && last >= 0 && last < window &&
        (!connection.received_fin || seq_before(base + last, *connection.received_fin))) {
        // 缺口补齐前仅记录 FIN 位置；该位置之后的缓存数据不能再交付。
        const auto fin = static_cast<uint32_t>(base + last);
        connection.received_fin = fin;
        while (!queued.empty() && !seq_before(queued.back().sequence, fin)) {
            queued.pop_back();
        }
        if (!queued.empty() && seq_before(fin, queued.back().end())) {
            auto& fragment = queued.back();
            fragment.payload = fragment.payload.slice(0, fin - fragment.sequence);
        }
    }
    int64_t limit = std::min<int64_t>(last, window);
    if (connection.received_fin) {
        limit = std::min<int64_t>(limit, *connection.received_fin - base);
    }
    auto position = std::max<int64_t>(first, 0);
    const auto buffered_before = !queued.empty();
    connection.sack_hint = base + position;
    // 把相对接收起点的半开区间换算成段内切片，不复制字节。
    const auto slice = [&](int64_t start, int64_t end) {
        return segment.payload.slice(static_cast<size_t>(start - first), static_cast<size_t>(end - start));
    };
    if (position == 0 && limit > 0) {
        const auto in_order = queued.empty() ? limit : std::min<int64_t>(limit, queued.front().sequence - base);
        if (in_order > 0) {
            deliver(connection, slice(0, in_order));
            position = in_order;
        }
    }
    size_t index = 0;
    // 乱序队列按序号排序且不重叠，只插入已有片段之间尚未接收的区间。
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
        if (!payload.owns_bytes()) {
            payload = TcpPayload::copy(payload.bytes());
        }
        const auto inserted = queued.emplace(queued.begin() + index, detail::TcpFragment{
            static_cast<uint32_t>(base + position), std::move(payload)});
        index = static_cast<size_t>(inserted - queued.begin()) + 1;
        position = next;
    }
    size_t delivered = 0;
    while (delivered < queued.size() && queued[delivered].sequence == connection.receive_next) {
        deliver(connection, std::move(queued[delivered++].payload));
    }
    if (delivered) {
        queued.erase(queued.begin(), queued.begin() + delivered);
    }
    if (connection.received_fin && *connection.received_fin == connection.receive_next) {
        receive_fin(connection);
        return;
    }
    if (first != 0 || last != limit || segment.flags.fin || buffered_before || !queued.empty() ||
        !receive_window(connection) || m_config.delayed_ack_ms == 0 || ++connection.delayed_acks >= 2) {
        send_ack(connection);
    } else if (connection.ack_at == kNoDeadline) {
        connection.ack_at = m_now + m_config.delayed_ack_ms;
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
    send_ack(connection);
    event(connection, TcpEventType::kPeerClosed);
}

} // namespace galay::dpdk::tcp
