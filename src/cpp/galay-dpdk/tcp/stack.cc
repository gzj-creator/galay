#include "stack.h"
#include "../common/binary.h"

#include <algorithm>
#include <bit>

namespace galay::dpdk::tcp {
namespace {

using detail::kNoDeadline;
using detail::seq_before;

constexpr uint32_t kMaxRto = 60000;
constexpr uint64_t kPawsAge = 24ULL * 24 * 60 * 60 * 1000;

uint32_t address_word(Ipv4Address address) noexcept {
    return read_be32(std::as_bytes(std::span{address}), 0);
}

bool unicast(Ipv4Address address) noexcept { return address[0] != 0 && address[0] < 224; }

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

bool can_send(TcpState state) noexcept { return state == TcpState::kEstablished || state == TcpState::kCloseWait; }

} // namespace

size_t TcpStack::FlowHash::operator()(const TcpFlow& flow) const noexcept {
    return static_cast<size_t>(flow_prf(flow, secret));
}

TcpStack::TcpStack(const TcpConfig& config, uint64_t now_ms)
    : m_config(config), m_now(now_ms), m_timers(config.timer_slots, config.timer_precision_ms, now_ms),
      m_connections(0, FlowHash{config.isn_secret}) {}

std::expected<TcpStack, TcpErrorCode> TcpStack::create(const TcpConfig& config, uint64_t now_ms) {
    constexpr uint32_t max_window = 65535u << 14;
    if (!unicast(config.address) || config.mtu < 576 || config.receive_capacity == 0 ||
        config.isn_secret == std::array<uint64_t, 2>{} ||
        config.receive_capacity > max_window || config.send_capacity == 0 || config.send_capacity > max_window ||
        (!config.window_scale && config.receive_capacity > 65535) || config.max_connections == 0 ||
        config.max_fragments == 0 || config.timer_slots == 0 || config.timer_precision_ms == 0 ||
        config.initial_rto_ms == 0 || config.initial_rto_ms > kMaxRto || config.delayed_ack_ms > 500 ||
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

TcpStack::Control& TcpStack::add_connection(const TcpFlow& flow) {
    auto& connection = m_connections[flow];
    connection.id = {flow, ++m_generation};
    connection.timer.owner = &connection;
    connection.send_unacknowledged = connection.send_next = initial_sequence(flow);
    connection.initial_rto = connection.rto = connection.persist = m_config.initial_rto_ms;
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
    if (!unicast(remote) || remote_port == 0 || local_port == 0 ||
        (remote == m_config.address && remote_port == local_port)) {
        return std::unexpected(TcpErrorCode::kInvalidAddress);
    }
    if (!port_available(remote, remote_port, local_port)) {
        return std::unexpected(TcpErrorCode::kAddressInUse);
    }
    if (m_connections.size() >= m_config.max_connections) {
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
    auto found = connection.flight.begin();
    if (select_unsacked) {
        found = std::ranges::find_if(connection.flight, [](const auto& sent) { return !sent.sacked; });
    }
    if (found == connection.flight.end()) {
        return;
    }
    emit(connection, found->sequence, found->flags, found->payload);
    found->retransmitted = true;
    connection.rto_at = m_now + connection.rto;
}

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
    if (m_connections.size() >= m_config.max_connections || listener->second.half_open >= listener->second.backlog) {
        return;
    }
    auto& connection = add_connection(segment.flow);
    ++listener->second.half_open;
    connection.passive = true;
    connection.state = TcpState::kSynReceived;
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
        connection.state = TcpState::kSynReceived;
        connection.flight.front().flags.ack = true;
        retransmit(connection, false);
    } else {
        if (!connection.flight.front().retransmitted) {
            update_rtt(connection, m_now - connection.flight.front().sent_at);
        }
        connection.flight.pop_front();
        connection.send_unacknowledged = segment.acknowledgement;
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
    connection.rto = std::clamp(connection.smoothed_rtt + std::max<uint32_t>(m_config.timer_precision_ms,
                                4 * connection.rtt_variance), connection.initial_rto, kMaxRto);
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
    if (seq_before(connection.window_sequence, segment.sequence) ||
        (connection.window_sequence == segment.sequence && !seq_before(ack, connection.window_ack))) {
        connection.send_window = static_cast<uint32_t>(segment.window) << (segment.flags.syn ? 0 : connection.send_scale);
        connection.window_sequence = segment.sequence;
        connection.window_ack = ack;
    }
    const bool new_sack = update_sack(connection, segment);
    if (ack == connection.send_unacknowledged) {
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
    if (sample && !ambiguous) {
        update_rtt(connection, *sample);
    } else if (connection.timestamps && segment.timestamp && segment.timestamp->second != 0) {
        const auto elapsed = static_cast<uint32_t>(m_now) - segment.timestamp->second;
        if (elapsed <= kMaxRto) {
            update_rtt(connection, elapsed);
        }
    }
    connection.send_unacknowledged = ack;
    connection.retries = 0;
    connection.send_buffered -= acknowledged_bytes;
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

void TcpStack::input(TcpSegment segment) {
    if (segment.flow.local_address != m_config.address || !unicast(segment.flow.remote_address) ||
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
    const int64_t first = std::bit_cast<int32_t>(segment.sequence - base);
    const int64_t last = first + static_cast<int64_t>(segment.payload.size());
    auto& queued = connection.out_of_order;
    if (segment.flags.fin && last >= 0 && last < window &&
        (!connection.received_fin || seq_before(base + last, *connection.received_fin))) {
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

void TcpStack::enter_time_wait(Control& connection) {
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
        if (connection.persist_at == kNoDeadline) {
            connection.persist = connection.rto;
            connection.persist_at = m_now + connection.persist;
        }
        connection.rto_at = kNoDeadline;
        return;
    }
    if (connection.persist_at != kNoDeadline) {
        connection.persist_at = kNoDeadline;
        if (!connection.flight.empty() && connection.rto_at == kNoDeadline) {
            connection.rto_at = m_now + connection.rto;
        }
    }
    if (!can_send(connection.state)) {
        return;
    }
    const uint32_t mss = std::min<uint32_t>(connection.send_mss, m_config.mtu - (connection.timestamps ? 52 : 40));
    const auto window = std::min(connection.send_window, connection.congestion.window());
    auto outstanding = connection.send_next - connection.send_unacknowledged;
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
        connection.congestion.timeout(connection.send_next - connection.send_unacknowledged);
        for (auto& sent : connection.flight) {
            sent.sacked = false;
        }
        retransmit(connection, false);
    }
    if (connection.persist_at <= m_now) {
        if (!connection.flight.empty()) {
            auto& first = connection.flight.front();
            emit(connection, first.sequence, first.flags, first.payload.slice(0, std::min<size_t>(1, first.payload.size())));
            first.retransmitted = true;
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
