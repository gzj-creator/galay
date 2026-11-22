/** @file stack.cc
 *  @brief 每队列 TCP 连接管理与发送侧状态。
 */
#include "stack.h"
#include "../common/binary.h"

#include <algorithm>
#include <bit>

namespace galay::dpdk::tcp {
namespace {

using detail::kNoDeadline;
using detail::seq_before;

uint32_t address_word(Ipv4Address address) noexcept {
    return read_be32(std::as_bytes(std::span{address}), 0);
}

/// @brief 对保留收发角色的四元组做 64 位带密钥混合，供流表和初始序号使用。
uint64_t flow_prf(const TcpFlow& flow, const std::array<uint64_t, 2>& key) noexcept {
    uint64_t word0 = key[0] ^ 0x736f6d6570736575ULL;
    uint64_t word1 = key[1] ^ 0x646f72616e646f6dULL;
    uint64_t word2 = key[0] ^ 0x6c7967656e657261ULL;
    uint64_t word3 = key[1] ^ 0x7465646279746573ULL;
    const auto round = [&] {
        word0 += word1;
        word1 = std::rotl(word1, 13) ^ word0;
        word0 = std::rotl(word0, 32);
        word2 += word3;
        word3 = std::rotl(word3, 16) ^ word2;
        word0 += word3;
        word3 = std::rotl(word3, 21) ^ word0;
        word2 += word1;
        word1 = std::rotl(word1, 17) ^ word2;
        word2 = std::rotl(word2, 32);
    };
    const uint64_t addresses = (static_cast<uint64_t>(address_word(flow.local_address)) << 32) |
                               address_word(flow.remote_address);
    const uint64_t ports = (uint64_t{12} << 56) | (static_cast<uint64_t>(flow.local_port) << 16) | flow.remote_port;
    word3 ^= addresses;
    round(); round();
    word0 ^= addresses;
    word3 ^= ports;
    round(); round();
    word0 ^= ports;
    word2 ^= 0xff;
    round(); round(); round(); round();
    return word0 ^ word1 ^ word2 ^ word3;
}

} // namespace

size_t TcpStack::FlowHash::operator()(const TcpFlow& flow) const noexcept {
    return static_cast<size_t>(flow_prf(flow, secret));
}

TcpStack::TcpStack(const TcpConfig& config, uint64_t now_ms)
    : m_config(config), m_now(now_ms), m_timers(config.timer_slots, config.timer_precision_ms, now_ms),
      m_connections(0, FlowHash{config.isn_secret}) {}

std::expected<TcpStack, TcpErrorCode> TcpStack::create(const TcpConfig& config, uint64_t now_ms) {
    constexpr uint32_t max_window = 65535u << 14;
    if (!is_unicast(config.address) || config.mtu < 576 || config.receive_capacity == 0 ||
        config.isn_secret == std::array<uint64_t, 2>{} ||
        config.receive_capacity > max_window || config.send_capacity == 0 || config.send_capacity > max_window ||
        (!config.window_scale && config.receive_capacity > 65535) || config.max_connections == 0 ||
        config.max_fragments == 0 || config.timer_slots == 0 || config.timer_precision_ms == 0 ||
        config.min_rto_ms == 0 || config.min_rto_ms > config.initial_rto_ms ||
        config.initial_rto_ms > kMaxRto || config.delayed_ack_ms > 500 ||
        config.time_wait_ms == 0 || config.fin_wait_ms == 0 || config.retransmission_limit == 0 ||
        (config.keepalive_idle_ms && (!config.keepalive_interval_ms || !config.keepalive_probes))) {
        return std::unexpected(TcpErrorCode::kInvalidConfig);
    }
    return TcpStack{config, now_ms};
}

std::expected<void, TcpErrorCode> TcpStack::listen(TcpListener listener) {
    if (listener.port == 0 || listener.backlog == 0) {
        return std::unexpected(TcpErrorCode::kInvalidConfig);
    }
    if (std::ranges::any_of(m_connections, [&](const auto& entry) { return entry.first.local_port == listener.port; }) ||
        !m_listeners.try_emplace(listener.port, ListenerState{listener.backlog}).second) {
        return std::unexpected(TcpErrorCode::kAddressInUse);
    }
    return {};
}

bool TcpStack::unlisten(uint16_t port) noexcept {
    const auto listener = m_listeners.find(port);
    if (listener == m_listeners.end() || listener->second.half_open) {
        return false;
    }
    m_listeners.erase(listener);
    return true;
}

bool TcpStack::port_available(Ipv4Address remote, uint16_t remote_port, uint16_t local_port) const noexcept {
    return local_port != 0 && !m_listeners.contains(local_port) &&
           !m_connections.contains(TcpFlow{m_config.address, remote, local_port, remote_port});
}

/// @brief 初始化新连接的标识、定时节点、发送序号和本端窗口缩放量。
TcpStack::Control& TcpStack::add_connection(const TcpFlow& flow) {
    auto& connection = m_connections[flow];
    connection.id = {flow, ++m_generation};
    connection.timer.owner = &connection;
    connection.send_unacknowledged = connection.send_next = initial_sequence(flow);
    connection.rto = m_config.initial_rto_ms;
    if (m_config.window_scale) {
        while ((m_config.receive_capacity >> connection.receive_scale) > 65535) {
            ++connection.receive_scale;
        }
    }
    return connection;
}

uint32_t TcpStack::initial_sequence(const TcpFlow& flow) const noexcept {
    const auto keyed = flow_prf(flow, m_config.isn_secret);
    return static_cast<uint32_t>(keyed + m_now * 250 + m_generation);
}

std::expected<ConnectionId, TcpErrorCode>
TcpStack::connect(Ipv4Address remote, uint16_t remote_port, uint16_t local_port) {
    if (!is_unicast(remote) || remote_port == 0 || local_port == 0 ||
        (remote == m_config.address && remote_port == local_port)) {
        return std::unexpected(TcpErrorCode::kInvalidAddress);
    }
    if (!port_available(remote, remote_port, local_port)) {
        return std::unexpected(TcpErrorCode::kAddressInUse);
    }
    if (m_connections.size() - m_time_wait >= m_config.max_connections) {
        return std::unexpected(TcpErrorCode::kCapacity);
    }
    auto& connection = add_connection(TcpFlow{m_config.address, remote, local_port, remote_port});
    send_tracked(connection, {.syn = true});
    refresh_timer(connection);
    return connection.id;
}

TcpStack::Control* TcpStack::find(ConnectionId id) noexcept {
    const auto found = m_connections.find(id.flow);
    return found != m_connections.end() && found->second.id == id ? &found->second : nullptr;
}

const TcpStack::Control* TcpStack::find(ConnectionId id) const noexcept {
    const auto found = m_connections.find(id.flow);
    return found != m_connections.end() && found->second.id == id ? &found->second : nullptr;
}

uint32_t TcpStack::receive_window(const Control& connection) const noexcept {
    const auto capacity = connection.window_scaling ? m_config.receive_capacity : std::min(m_config.receive_capacity, 65535u);
    return capacity - connection.receive_buffered;
}

std::optional<ConnectionInfo> TcpStack::connection_info(ConnectionId id) const noexcept {
    if (const auto* connection = find(id)) {
        return ConnectionInfo{connection->state, connection->send_window, connection->congestion.window(),
                              receive_window(*connection), connection->send_buffered, connection->receive_buffered,
                              connection->rto, connection->timestamps, connection->sack};
    }
    return std::nullopt;
}

void TcpStack::event(Control& connection, TcpEventType type, TcpPayload payload, TcpErrorCode error) {
    m_actions.emplace_back(TcpEvent{type, connection.id, std::move(payload), error});
}

void TcpStack::remove(Control& connection, TcpErrorCode error) {
    if (connection.state == TcpState::kTimeWait) {
        --m_time_wait;
    }
    if (connection.passive && connection.state == TcpState::kSynReceived) {
        const auto listener = m_listeners.find(connection.id.flow.local_port);
        if (listener != m_listeners.end()) {
            --listener->second.half_open;
        }
    }
    m_timers.cancel(connection.timer);
    event(connection, error == TcpErrorCode::kNone ? TcpEventType::kClosed : TcpEventType::kError, {}, error);
    m_connections.erase(m_connections.find(connection.id.flow));
}

void TcpStack::emit(Control& connection, uint32_t sequence, TcpFlags flags, const TcpPayload& payload) {
    TcpSegment segment{.flow = connection.id.flow, .sequence = sequence,
                       .acknowledgement = flags.ack ? connection.receive_next : 0, .flags = flags, .payload = payload};
    if (!flags.rst) {
        const auto window = receive_window(connection);
        // SYN 上报未缩放的窗口，缩放只用于协商完成后的非 SYN 段。
        const auto shift = flags.syn || !connection.window_scaling ? 0 : connection.receive_scale;
        segment.window = static_cast<uint16_t>(std::min(window >> shift, 65535u));
        if (flags.syn) {
            segment.maximum_segment_size = m_config.mtu - 40;
            const bool active = connection.state == TcpState::kSynSent;
            if ((active && m_config.window_scale) || connection.window_scaling) {
                segment.window_scale = connection.receive_scale;
            }
            segment.sack_permitted = (active && m_config.sack) || connection.sack;
            if ((active && m_config.timestamps) || connection.timestamps) {
                segment.timestamp = {static_cast<uint32_t>(m_now), flags.ack ? connection.timestamp_recent : 0};
            }
        } else if (connection.timestamps) {
            segment.timestamp = {static_cast<uint32_t>(m_now), connection.timestamp_recent};
        }
        if (flags.ack) {
            connection.last_ack_sent = connection.receive_next;
            connection.last_window_sent = static_cast<uint32_t>(segment.window) << shift;
            connection.delayed_acks = 0;
            connection.ack_at = kNoDeadline;
            if (!flags.syn && payload.empty() && !flags.fin && connection.sack && !connection.out_of_order.empty()) {
                size_t count = 0;
                std::pair<uint32_t, uint32_t> block{};
                bool have_block = false;
                // 加入一个已合并的 SACK 块，优先保留覆盖最近接收位置的块。
                const auto add_block = [&](const auto& range) {
                    const bool recent = !seq_before(connection.sack_hint, range.first) &&
                                         seq_before(connection.sack_hint, range.second);
                    if (recent) {
                        if (count < segment.sack.size()) { ++count; }
                        for (size_t index = count - 1; index > 0; --index) { segment.sack[index] = segment.sack[index - 1]; }
                        segment.sack[0] = range;
                    } else if (count < segment.sack.size()) {
                        segment.sack[count++] = range;
                    }
                };
                // 相邻片段合并为一个 SACK 块，包含本次接收位置的块优先上报。
                for (const auto& fragment : connection.out_of_order) {
                    if (have_block && block.second == fragment.sequence) {
                        block.second = fragment.end();
                    } else {
                        if (have_block) { add_block(block); }
                        block = {fragment.sequence, fragment.end()};
                        have_block = true;
                    }
                }
                add_block(block);
                segment.sack_count = static_cast<uint8_t>(std::min<size_t>(count, connection.timestamps ? 3 : 4));
            }
        }
    }
    m_actions.emplace_back(std::move(segment));
}

void TcpStack::send_ack(Control& connection) { emit(connection, connection.send_next, {.ack = true}); }

void TcpStack::send_reset(const TcpSegment& input) {
    if (input.flags.rst) {
        return;
    }
    m_actions.emplace_back(TcpSegment{.flow = input.flow, .sequence = input.flags.ack ? input.acknowledgement : 0,
        .acknowledgement = input.flags.ack ? 0 : input.sequence + input.sequence_length(),
        .flags = {.rst = true, .ack = !input.flags.ack}});
}

void TcpStack::send_tracked(Control& connection, TcpFlags flags, TcpPayload payload) {
    auto& sent = connection.flight.emplace_back(detail::TcpTransmission{connection.send_next, flags,
                                                                          std::move(payload), m_now});
    emit(connection, sent.sequence, sent.flags, sent.payload);
    connection.send_next = sent.end();
    if (connection.rto_at == kNoDeadline) {
        connection.rto_at = m_now + connection.rto;
    }
}

void TcpStack::retransmit(Control& connection, bool select_unsacked) {
    const auto found = select_unsacked
        ? std::ranges::find_if(connection.flight, [](const auto& sent) { return !sent.sacked; })
        : connection.flight.begin();
    if (found == connection.flight.end()) {
        return;
    }
    retransmit(connection, *found, found->sequence, found->end() - found->sequence);
    connection.rto_at = m_now + connection.rto;
}

void TcpStack::retransmit(Control& connection, detail::TcpTransmission& sent, uint32_t sequence, uint32_t length) {
    const bool last = sequence + length == sent.end();
    if (last && sequence == sent.sequence) {
        emit(connection, sequence, sent.flags, sent.payload);
    } else {
        auto flags = sent.flags;
        flags.fin &= last;
        flags.psh &= last;
        emit(connection, sequence, flags, sent.payload.slice(sequence - sent.sequence, length - flags.fin));
    }
    sent.retransmitted = true;
}

void TcpStack::update_rtt(Control& connection, uint64_t elapsed) {
    const auto sample = static_cast<uint32_t>(std::clamp<uint64_t>(elapsed, 1, kMaxRto));
    if (!connection.smoothed_rtt) {
        connection.smoothed_rtt = sample;
        connection.rtt_variance = std::max(sample / 2, 1u);
    } else {
        const auto mean = connection.smoothed_rtt;
        const auto difference = sample > mean ? sample - mean : mean - sample;
        connection.rtt_variance = (3 * connection.rtt_variance + difference) / 4;
        connection.smoothed_rtt = (7 * mean + sample) / 8;
    }
}

uint32_t TcpStack::estimate_rto(const Control& connection) const noexcept {
    if (!connection.smoothed_rtt) {
        return m_config.initial_rto_ms;
    }
    return std::clamp(connection.smoothed_rtt + std::max<uint32_t>(m_config.timer_precision_ms,
                      4 * connection.rtt_variance), m_config.min_rto_ms, kMaxRto);
}

bool TcpStack::update_sack(Control& connection, const TcpSegment& segment) {
    if (!connection.sack || !segment.sack_count) {
        return false;
    }
    bool changed = false;
    for (size_t index = 0; index < std::min<size_t>(segment.sack_count, segment.sack.size()); ++index) {
        const auto [start, end] = segment.sack[index];
        if (!seq_before(start, end) || seq_before(start, connection.send_unacknowledged) ||
            seq_before(connection.send_next, end)) {
            continue;
        }
        for (auto& sent : connection.flight) {
            if (!sent.sacked && !sent.payload.empty() && !seq_before(sent.sequence, start) && !seq_before(end, sent.end())) {
                sent.sacked = true;
                changed = true;
            }
        }
    }
    return changed;
}

bool TcpStack::acknowledge(Control& connection, const TcpSegment& segment) {
    const auto ack = segment.acknowledgement;
    if (seq_before(connection.send_next, ack)) {
        send_ack(connection);
        return false;
    }
    if (seq_before(ack, connection.send_unacknowledged)) {
        return true;
    }
    const auto previous_window = connection.send_window;
    // 只接受更新的窗口通告，避免乱序到达的旧报文覆盖当前发送窗口。
    if (seq_before(connection.window_sequence, segment.sequence) ||
        (connection.window_sequence == segment.sequence && !seq_before(ack, connection.window_ack))) {
        connection.send_window = static_cast<uint32_t>(segment.window) << (segment.flags.syn ? 0 : connection.send_scale);
        connection.window_sequence = segment.sequence;
        connection.window_ack = ack;
    }
    const bool new_sack = update_sack(connection, segment);
    if (ack == connection.send_unacknowledged) {
        if (connection.retransmit_remaining) {
            return true;
        }
        if (!connection.flight.empty() && !connection.flight.front().payload.empty() && previous_window != 0 &&
            connection.send_window != 0 && (new_sack || previous_window == connection.send_window) &&
            segment.sequence_length() == 0) {
            if (connection.congestion.duplicate(connection.send_next - ack, connection.send_next)) {
                retransmit(connection, true);
            }
        } else {
            connection.congestion.reset_duplicates();
        }
        if (!previous_window && connection.send_window && !connection.flight.empty()) {
            retransmit(connection, false);
        }
        return true;
    }

    uint32_t acknowledged_bytes = 0;
    bool ambiguous = false;
    bool fin_acked = false;
    std::optional<uint64_t> sample;
    while (!connection.flight.empty()) {
        auto& sent = connection.flight.front();
        if (!seq_before(sent.sequence, ack)) {
            break;
        }
        ambiguous |= sent.retransmitted;
        if (seq_before(ack, sent.end())) {
            // 累计 ACK 落在段内时，仅释放前缀额度，保留未确认后缀供重传。
            const auto count = static_cast<uint32_t>(std::min<size_t>(ack - sent.sequence, sent.payload.size()));
            acknowledged_bytes += count;
            sent.payload = sent.payload.slice(count);
            sent.sequence = ack;
            break;
        }
        acknowledged_bytes += static_cast<uint32_t>(sent.payload.size());
        fin_acked |= sent.flags.fin;
        if (!sent.retransmitted) {
            sample = m_now - sent.sent_at;
        }
        connection.flight.pop_front();
    }
    // 重传后的 ACK 无法区分确认了哪次发送，优先用无歧义样本，否则尝试时间戳回显。
    if (sample && !ambiguous) {
        update_rtt(connection, *sample);
    } else if (connection.timestamps && segment.timestamp && segment.timestamp->second != 0) {
        const auto elapsed = static_cast<uint32_t>(m_now) - segment.timestamp->second;
        if (elapsed <= kMaxRto) {
            update_rtt(connection, elapsed);
        }
    }
    connection.send_unacknowledged = ack;
    connection.retransmit_remaining = std::min(connection.retransmit_remaining, connection.send_next - ack);
    connection.retries = 0;
    connection.send_buffered -= acknowledged_bytes;
    connection.rto = estimate_rto(connection);
    connection.rto_at = connection.flight.empty() ? kNoDeadline : m_now + connection.rto;
    if (connection.congestion.acknowledge(acknowledged_bytes, ack, connection.send_next - ack)) {
        retransmit(connection, true);
    }
    if (acknowledged_bytes && can_send(connection.state) && !connection.shutdown) {
        event(connection, TcpEventType::kWritable);
    }
    if (fin_acked) {
        switch (connection.state) {
        case TcpState::kFinWait1:
            connection.state = TcpState::kFinWait2;
            connection.close_at = m_now + m_config.fin_wait_ms;
            break;
        case TcpState::kClosing: enter_time_wait(connection); break;
        case TcpState::kLastAck:
            remove(connection);
            return false;
        default: break;
        }
    }
    return true;
}

void TcpStack::enter_time_wait(Control& connection) {
    if (m_time_wait == m_config.max_connections) {
        Control* oldest = nullptr;
        for (auto& [flow, candidate] : m_connections) {
            if (candidate.state == TcpState::kTimeWait && (!oldest || candidate.close_at < oldest->close_at)) {
                oldest = &candidate;
            }
        }
        remove(*oldest);
    }
    ++m_time_wait;
    connection.state = TcpState::kTimeWait;
    connection.close_at = m_now + m_config.time_wait_ms;
    connection.rto_at = kNoDeadline;
    connection.keepalive_at = kNoDeadline;
    connection.persist_at = kNoDeadline;
    connection.ack_at = kNoDeadline;
}

std::expected<size_t, TcpErrorCode> TcpStack::send(ConnectionId id, std::span<const std::byte> bytes) {
    return send(id, TcpPayload::borrow(bytes));
}

std::expected<size_t, TcpErrorCode> TcpStack::send(ConnectionId id, const TcpPayload& bytes) {
    auto* connection = find(id);
    if (!connection) {
        return std::unexpected(TcpErrorCode::kNoConnection);
    }
    if (!can_send(connection->state) || connection->shutdown) {
        return std::unexpected(TcpErrorCode::kInvalidState);
    }
    if (bytes.empty()) {
        return 0;
    }
    const auto accepted = std::min<size_t>(m_config.send_capacity - connection->send_buffered, bytes.size());
    if (!accepted) {
        return std::unexpected(TcpErrorCode::kWouldBlock);
    }
    connection->pending.push_back(bytes.owns_bytes() ? bytes.slice(0, accepted) : TcpPayload::copy(bytes.bytes().first(accepted)));
    connection->send_buffered += static_cast<uint32_t>(accepted);
    pump(*connection);
    refresh_timer(*connection);
    return accepted;
}

std::expected<void, TcpErrorCode> TcpStack::consume(ConnectionId id, size_t length) {
    auto* connection = find(id);
    if (!connection) {
        return std::unexpected(TcpErrorCode::kNoConnection);
    }
    if (length > connection->receive_buffered) {
        return std::unexpected(TcpErrorCode::kInvalidCount);
    }
    connection->receive_buffered -= static_cast<uint32_t>(length);
    const auto shift = connection->window_scaling ? connection->receive_scale : 0;
    const auto window = std::min(receive_window(*connection) >> shift, 65535u) << shift;
    const auto right_edge = connection->receive_next + window;
    const auto previous_edge = connection->last_ack_sent + connection->last_window_sent;
    const auto growth = std::bit_cast<int32_t>(right_edge - previous_edge);
    if (length && connection->state != TcpState::kTimeWait && growth > 0 && window &&
        (!connection->last_window_sent || static_cast<uint32_t>(growth) >=
            std::min<uint32_t>(connection->send_mss, m_config.receive_capacity / 2))) {
        send_ack(*connection);
    }
    refresh_timer(*connection);
    return {};
}

std::expected<void, TcpErrorCode> TcpStack::shutdown_write(ConnectionId id) {
    auto* connection = find(id);
    if (!connection) {
        return std::unexpected(TcpErrorCode::kNoConnection);
    }
    if (!can_send(connection->state) || connection->shutdown) {
        return std::unexpected(TcpErrorCode::kInvalidState);
    }
    connection->shutdown = true;
    pump(*connection);
    refresh_timer(*connection);
    return {};
}

std::expected<void, TcpErrorCode> TcpStack::reset(ConnectionId id) {
    auto* connection = find(id);
    if (!connection) {
        return std::unexpected(TcpErrorCode::kNoConnection);
    }
    if (connection->state == TcpState::kTimeWait) {
        return std::unexpected(TcpErrorCode::kInvalidState);
    }
    const bool has_peer = connection->state != TcpState::kSynSent;
    if (has_peer) {
        emit(*connection, connection->send_next, {.rst = true});
    }
    remove(*connection, TcpErrorCode::kReset);
    return {};
}

void TcpStack::pump(Control& connection) {
    if (connection.state == TcpState::kSynSent || connection.state == TcpState::kSynReceived ||
        connection.state == TcpState::kTimeWait) {
        return;
    }
    if (!connection.send_window && (!connection.flight.empty() || !connection.pending.empty() ||
        (can_send(connection.state) && connection.shutdown))) {
        // 对端通告零窗口时，用持续探测等待窗口重开，不按普通重传超时处理。
        if (connection.persist_at == kNoDeadline) {
            connection.persist = connection.rto;
            connection.persist_at = m_now + connection.persist;
        }
        connection.rto_at = kNoDeadline;
        return;
    }
    if (connection.persist_at != kNoDeadline) {
        connection.persist_at = kNoDeadline;
        if (connection.retransmit_remaining) {
            connection.retransmit_remaining = connection.send_next - connection.send_unacknowledged;
        }
        if (!connection.flight.empty() && connection.rto_at == kNoDeadline) {
            connection.rto_at = m_now + connection.rto;
        }
    }
    auto window = std::min(connection.send_window, connection.congestion.window());
    if (connection.retries && !connection.flight.empty()) {
        window = std::min(window, connection.flight.front().end() - connection.send_unacknowledged);
    }
    auto outstanding = connection.send_next - connection.send_unacknowledged - connection.retransmit_remaining;
    if (connection.retransmit_remaining && outstanding < window) {
        auto sequence = connection.send_next - connection.retransmit_remaining;
        auto sent = std::ranges::upper_bound(connection.flight, sequence, seq_before, &detail::TcpTransmission::end);
        for (; sent != connection.flight.end() && outstanding < window; ++sent) {
            const auto remaining = sent->end() - sequence;
            const auto length = std::min(remaining, window - outstanding);
            if (length < remaining && outstanding) {
                break;
            }
            retransmit(connection, *sent, sequence, length);
            sequence += length;
            outstanding += length;
        }
        connection.retransmit_remaining = connection.send_next - sequence;
    }
    if (connection.retransmit_remaining || !can_send(connection.state)) {
        return;
    }
    const uint32_t mss = std::min<uint32_t>(connection.send_mss, m_config.mtu - (connection.timestamps ? 52 : 40));
    while (!connection.pending.empty() && outstanding < window) {
        const auto size = std::min({mss, window - outstanding, connection.send_buffered - outstanding});
        if (!size || (m_config.nagle && !connection.shutdown && outstanding && size < mss &&
            window - outstanding >= mss)) {
            break;
        }
        TcpPayload payload;
        const auto take = [&connection](size_t count) {
            auto& front = connection.pending.front();
            if (count == front.size()) {
                auto whole = std::move(front);
                connection.pending.pop_front();
                return whole;
            }
            auto part = front.slice(0, count);
            front = front.slice(count);
            return part;
        };
        if (connection.pending.front().size() >= size) {
            payload = take(size);
        } else {
            std::vector<std::byte> combined;
            combined.reserve(size);
            while (combined.size() < size) {
                const auto part = take(std::min(size - combined.size(), connection.pending.front().size()));
                combined.insert(combined.end(), part.bytes().begin(), part.bytes().end());
            }
            payload = TcpPayload::copy(combined);
        }
        send_tracked(connection, {.psh = connection.pending.empty(), .ack = true}, std::move(payload));
        outstanding += size;
    }
    if (connection.shutdown && connection.pending.empty() && outstanding < window) {
        connection.state = connection.state == TcpState::kEstablished ? TcpState::kFinWait1 : TcpState::kLastAck;
        connection.keepalive_at = kNoDeadline;
        send_tracked(connection, {.fin = true, .ack = true});
    }
}

} // namespace galay::dpdk::tcp
