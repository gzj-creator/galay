/** @file stack.cc
 *  @brief 高性能每队列 TCP 连接池管理、拉模式发送调度、SACK 记分牌与 TIME_WAIT 链表。
 */
#include "stack.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>

namespace galay::tcp {
namespace {

using detail::kInvalidSlot;
using detail::kNoDeadline;
using detail::seq_before;

constexpr std::array<uint16_t, 8> kSynCookieMssTable{536, 1220, 1300, 1400, 1440, 1448, 1460, 8960};

uint8_t encode_cookie_mss(uint16_t mss) noexcept {
    uint8_t best = 0;
    for (uint8_t i = 0; i < kSynCookieMssTable.size(); ++i) {
        if (kSynCookieMssTable[i] <= mss) {
            best = i;
        }
    }
    return best;
}

} // namespace

TcpStack::TcpStack(const TcpConfig& config, uint64_t now_ms)
    : m_config(config), m_now(now_ms),
      m_timers(config.timer_slots, config.timer_precision_ms, now_ms),
      m_pool(config.max_connections * 2u),
      m_flow_map(static_cast<size_t>(config.max_connections) * 2u, config.isn_secret),
      m_challenge_window_ms(now_ms) {
    m_events.reserve(64);
    m_rx_dirty_slots.reserve(m_pool.capacity());
    m_due.reserve(m_pool.capacity());
}

std::expected<TcpStack, TcpErrorCode> TcpStack::create(const TcpConfig& config, uint64_t now_ms) {
    constexpr uint32_t max_window = 65535u << 14;
    if (!is_unicast(config.address) || config.mtu < 576 || config.receive_capacity == 0 ||
        config.isn_secret == std::array<uint64_t, 2>{} ||
        config.receive_capacity > max_window || config.send_capacity == 0 || config.send_capacity > max_window ||
        (!config.window_scale && config.receive_capacity > 65535) || config.max_connections == 0 ||
        config.max_connections > (std::numeric_limits<uint32_t>::max() / 2u - 1u) ||
        config.max_fragments == 0 || config.timer_slots == 0 || config.timer_precision_ms == 0 ||
        config.min_rto_ms == 0 || config.min_rto_ms > config.initial_rto_ms ||
        config.initial_rto_ms > kMaxRto || config.delayed_ack_ms > 500 ||
        config.time_wait_ms == 0 || config.fin_wait_ms == 0 || config.retransmission_limit == 0 ||
        (config.keepalive_idle_ms && (!config.keepalive_interval_ms || !config.keepalive_probes))) {
        return std::unexpected(TcpErrorCode::kInvalidConfig);
    }
    try {
        return TcpStack{config, now_ms};
    } catch (...) {
        return std::unexpected(TcpErrorCode::kCapacity);
    }
}

std::expected<void, TcpErrorCode> TcpStack::listen(TcpListener listener) {
    if (listener.port == 0 || listener.backlog == 0) {
        return std::unexpected(TcpErrorCode::kInvalidConfig);
    }
    if (m_flow_map.any_local_port(listener.port) || find_listener(listener.port) != nullptr) {
        return std::unexpected(TcpErrorCode::kAddressInUse);
    }
    try {
        m_listeners.push_back(ListenerState{listener.port, listener.backlog, 0});
    } catch (...) {
        return std::unexpected(TcpErrorCode::kCapacity);
    }
    return {};
}

bool TcpStack::unlisten(uint16_t port) noexcept {
    for (auto it = m_listeners.begin(); it != m_listeners.end(); ++it) {
        if (it->port == port) {
            if (it->half_open != 0) {
                return false;
            }
            *it = m_listeners.back();
            m_listeners.pop_back();
            return true;
        }
    }
    return false;
}

bool TcpStack::port_available(net::Ipv4Address remote, uint16_t remote_port, uint16_t local_port) const noexcept {
    return local_port != 0 && find_listener(local_port) == nullptr &&
           !m_flow_map.contains(TcpFlow{m_config.address, remote, local_port, remote_port});
}

bool TcpStack::port_reusable_time_wait(net::Ipv4Address remote, uint16_t remote_port,
                                       uint16_t local_port) const noexcept {
    if (local_port == 0 || find_listener(local_port) != nullptr) {
        return false;
    }
    const auto slot = m_flow_map.find(TcpFlow{m_config.address, remote, local_port, remote_port});
    if (!slot) {
        return false;
    }
    const auto* conn = m_pool.at_slot(*slot);
    return conn != nullptr && conn->state == TcpState::kTimeWait && m_now >= conn->time_wait_at + 1000ULL;
}

TcpStack::Control* TcpStack::add_connection(const TcpFlow& flow) {
    const auto allocated = m_pool.allocate();
    if (!allocated) {
        return nullptr;
    }
    if (!m_flow_map.insert(flow, allocated->slot)) {
        m_pool.release(allocated->slot);
        return nullptr;
    }
    auto& connection = *allocated->value;
    connection.id = {allocated->slot, allocated->generation};
    connection.flow = flow;
    connection.timer.owner = &connection;
    connection.send_unacknowledged = connection.send_next = initial_sequence(flow);
    connection.rto = m_config.initial_rto_ms;
    if (m_config.window_scale) {
        while ((m_config.receive_capacity >> connection.receive_scale) > 65535) {
            ++connection.receive_scale;
        }
    }
    return &connection;
}

uint32_t TcpStack::initial_sequence(const TcpFlow& flow) const noexcept {
    const auto keyed = detail::siphash_flow(flow, m_config.isn_secret);
    return static_cast<uint32_t>(keyed + m_now * 250ULL);
}

uint32_t TcpStack::make_syn_cookie(const TcpFlow& flow, uint32_t peer_isn, uint8_t time_bucket,
                                   uint8_t mss_index) const noexcept {
    const uint64_t salt = (static_cast<uint64_t>(time_bucket) << 40) |
                          (static_cast<uint64_t>(mss_index) << 32) | peer_isn;
    const uint32_t hash24 = static_cast<uint32_t>(detail::siphash_flow(flow, m_config.isn_secret, salt)) & 0x00ffffffU;
    return (static_cast<uint32_t>(time_bucket & 0x1fU) << 27) |
           (static_cast<uint32_t>(mss_index & 0x7U) << 24) | hash24;
}

std::expected<ConnectionId, TcpErrorCode>
TcpStack::connect(net::Ipv4Address remote, uint16_t remote_port, uint16_t local_port) {
    if (!is_unicast(remote) || remote_port == 0 || local_port == 0 ||
        (remote == m_config.address && remote_port == local_port)) {
        return std::unexpected(TcpErrorCode::kInvalidAddress);
    }
    try {
        const TcpFlow flow{m_config.address, remote, local_port, remote_port};
        std::optional<uint32_t> tw_prev_end;
        if (!port_available(remote, remote_port, local_port)) {
            if (!port_reusable_time_wait(remote, remote_port, local_port)) {
                return std::unexpected(TcpErrorCode::kAddressInUse);
            }
            if (const auto tw_slot = m_flow_map.find(flow)) {
                if (auto* tw_conn = m_pool.at_slot(*tw_slot)) {
                    tw_prev_end = tw_conn->send_next;
                    remove(*tw_conn);
                }
            }
        }
        if (m_pool.size() - m_time_wait >= m_config.max_connections) {
            return std::unexpected(TcpErrorCode::kCapacity);
        }
        auto* connection = add_connection(flow);
        if (!connection) {
            return std::unexpected(TcpErrorCode::kCapacity);
        }
        if (tw_prev_end && !seq_before(*tw_prev_end, connection->send_next)) {
            connection->send_unacknowledged = connection->send_next = *tw_prev_end + 65536u + 1u;
        }
        connection->pending_syn = true;
        enqueue_tx_ready(*connection);
        refresh_timer(*connection);
        return connection->id;
    } catch (...) {
        return std::unexpected(TcpErrorCode::kCapacity);
    }
}

TcpStack::Control* TcpStack::find(ConnectionId id) noexcept {
    return m_pool.get(id.slot, id.generation);
}

const TcpStack::Control* TcpStack::find(ConnectionId id) const noexcept {
    return m_pool.get(id.slot, id.generation);
}

uint32_t TcpStack::receive_window(const Control& connection) const noexcept {
    const uint32_t logical_cap = connection.window_scaling
                                     ? m_config.receive_capacity
                                     : std::min(m_config.receive_capacity, 65535u);
    const uint32_t logical_used = connection.receive_buffered + connection.ooo_bytes;
    if (logical_used >= logical_cap) {
        return 0;
    }
    // 同时以物理缓冲区 truesize 约束窗口，防止大量 1B~64B 零拷贝片段耗尽 Mempool。
    const uint32_t truesize_cap = logical_cap > (std::numeric_limits<uint32_t>::max() / 2u)
                                      ? std::numeric_limits<uint32_t>::max()
                                      : logical_cap * 2u;
    const uint32_t truesize_used = connection.receive_truesize + connection.ooo_truesize;
    if (truesize_used >= truesize_cap) {
        return 0;
    }
    return std::min(logical_cap - logical_used, truesize_cap - truesize_used);
}

std::optional<ConnectionInfo> TcpStack::connection_info(ConnectionId id) const noexcept {
    if (const auto* connection = find(id)) {
        return ConnectionInfo{
            connection->state, connection->flow, connection->send_window, connection->congestion.window(),
            receive_window(*connection), connection->send_buffered, connection->receive_buffered,
            connection->rto, connection->timestamps, connection->sack,
        };
    }
    return std::nullopt;
}

std::optional<TcpFlow> TcpStack::connection_flow(ConnectionId id) const noexcept {
    if (const auto* connection = find(id)) {
        return connection->flow;
    }
    return std::nullopt;
}

void TcpStack::event(const Control& connection, TcpEventType type, TcpPayload payload, TcpErrorCode error) {
    m_events.emplace_back(TcpEvent{type, connection.id, connection.flow, std::move(payload), error});
}

void TcpStack::enqueue_tx_ready(Control& connection) noexcept {
    if (connection.in_tx_queue) {
        return;
    }
    connection.in_tx_queue = true;
    connection.tx_next = kInvalidSlot;
    if (m_tx_tail == kInvalidSlot) {
        m_tx_head = m_tx_tail = connection.id.slot;
    } else {
        if (auto* tail = m_pool.at_slot(m_tx_tail)) {
            tail->tx_next = connection.id.slot;
        }
        m_tx_tail = connection.id.slot;
    }
    ++m_tx_count;
}

uint32_t TcpStack::pop_tx_ready() noexcept {
    const uint32_t slot = m_tx_head;
    if (slot == kInvalidSlot) {
        return kInvalidSlot;
    }
    auto* head = m_pool.at_slot(slot);
    m_tx_head = head ? head->tx_next : kInvalidSlot;
    if (m_tx_head == kInvalidSlot) {
        m_tx_tail = kInvalidSlot;
    }
    if (head) {
        head->in_tx_queue = false;
        head->tx_next = kInvalidSlot;
    }
    if (m_tx_count > 0) {
        --m_tx_count;
    }
    return slot;
}

void TcpStack::mark_rx_dirty(Control& connection) noexcept {
    if (!connection.in_rx_dirty_list) {
        connection.in_rx_dirty_list = true;
        connection.rx_dirty_index = static_cast<uint32_t>(m_rx_dirty_slots.size());
        m_rx_dirty_slots.push_back(connection.id.slot);
    }
}

void TcpStack::unlink_time_wait(Control& connection) noexcept {
    if (connection.tw_prev != kInvalidSlot) {
        if (auto* prev = m_pool.at_slot(connection.tw_prev)) {
            prev->tw_next = connection.tw_next;
        }
    } else if (m_tw_head == connection.id.slot) {
        m_tw_head = connection.tw_next;
    }
    if (connection.tw_next != kInvalidSlot) {
        if (auto* next = m_pool.at_slot(connection.tw_next)) {
            next->tw_prev = connection.tw_prev;
        }
    } else if (m_tw_tail == connection.id.slot) {
        m_tw_tail = connection.tw_prev;
    }
    connection.tw_prev = kInvalidSlot;
    connection.tw_next = kInvalidSlot;
}

void TcpStack::remove(Control& connection, TcpErrorCode error) {
    const uint32_t slot = connection.id.slot;
    const TcpFlow flow = connection.flow;
    if (connection.state == TcpState::kTimeWait) {
        unlink_time_wait(connection);
        --m_time_wait;
    }
    if (connection.passive && connection.state == TcpState::kSynReceived) {
        if (auto* listener = find_listener(flow.local_port); listener != nullptr && listener->half_open > 0) {
            --listener->half_open;
        }
    }
    // 从侵入式 TX 队列中安全摘除（若仍在队中）
    if (connection.in_tx_queue) {
        uint32_t prev_slot = kInvalidSlot;
        uint32_t cur = m_tx_head;
        while (cur != kInvalidSlot) {
            auto* node = m_pool.at_slot(cur);
            const uint32_t next = node ? node->tx_next : kInvalidSlot;
            if (cur == slot) {
                if (prev_slot == kInvalidSlot) {
                    m_tx_head = next;
                } else if (auto* prev = m_pool.at_slot(prev_slot)) {
                    prev->tx_next = next;
                }
                if (m_tx_tail == slot) {
                    m_tx_tail = prev_slot;
                }
                if (m_tx_count > 0) {
                    --m_tx_count;
                }
                break;
            }
            prev_slot = cur;
            cur = next;
        }
        connection.in_tx_queue = false;
        connection.tx_next = kInvalidSlot;
    }
    if (connection.in_rx_dirty_list) {
        const uint32_t dirty_idx = connection.rx_dirty_index;
        if (dirty_idx < m_rx_dirty_slots.size() && m_rx_dirty_slots[dirty_idx] == slot) {
            const uint32_t moved_slot = m_rx_dirty_slots.back();
            m_rx_dirty_slots[dirty_idx] = moved_slot;
            m_rx_dirty_slots.pop_back();
            if (moved_slot != slot) {
                if (auto* moved_conn = m_pool.at_slot(moved_slot)) {
                    moved_conn->rx_dirty_index = dirty_idx;
                }
            }
        }
        connection.in_rx_dirty_list = false;
        connection.rx_dirty_index = kInvalidSlot;
    }
    m_timers.cancel(connection.timer);
    const bool was_mapped = m_flow_map.erase(flow);
    struct SlotReleaseGuard {
        detail::SlabPool<Control>& pool;
        uint32_t slot_index;
        ~SlotReleaseGuard() { pool.release(slot_index); }
    } release_guard{m_pool, slot};
    if (was_mapped) {
        event(connection, error == TcpErrorCode::kNone ? TcpEventType::kClosed : TcpEventType::kError, {}, error);
    }
}

void TcpStack::schedule_ack(Control& connection) noexcept {
    connection.pending_ack = true;
    enqueue_tx_ready(connection);
}

bool TcpStack::allow_challenge_ack() noexcept {
    if (m_config.challenge_ack_limit == 0) {
        return true;
    }
    if (m_now >= m_challenge_window_ms + 1000ULL) {
        m_challenge_window_ms = m_now;
        m_challenge_sent = 0;
    }
    if (m_challenge_sent >= m_config.challenge_ack_limit) {
        return false;
    }
    ++m_challenge_sent;
    return true;
}

void TcpStack::queue_stateless_reset(const TcpSegment& input) noexcept {
    if (input.flags.rst) {
        return;
    }
    m_stateless_tx.emplace_back(TcpSegment{
        .flow = input.flow,
        .sequence = input.flags.ack ? input.acknowledgement : 0,
        .acknowledgement = input.flags.ack ? 0 : input.sequence + input.sequence_length(),
        .flags = {.rst = true, .ack = !input.flags.ack},
    });
}

void TcpStack::queue_syn_cookie_reply(const TcpSegment& syn) noexcept {
    const uint16_t local_mss = static_cast<uint16_t>(m_config.mtu - 40);
    const uint16_t peer_mss = syn.maximum_segment_size.value_or(536);
    const uint16_t eff_mss = std::min(local_mss, std::max<uint16_t>(peer_mss, 536));
    const uint8_t mss_index = encode_cookie_mss(eff_mss);
    const uint8_t time_bucket = static_cast<uint8_t>((m_now / 64000ULL) & 0x1fU);
    const uint32_t cookie = make_syn_cookie(syn.flow, syn.sequence, time_bucket, mss_index);
    const uint16_t adv_win = static_cast<uint16_t>(std::min<uint32_t>(m_config.receive_capacity, 65535u));
    m_stateless_tx.emplace_back(TcpSegment{
        .flow = syn.flow,
        .sequence = cookie,
        .acknowledgement = syn.sequence + 1,
        .window = adv_win,
        .flags = {.syn = true, .ack = true},
        .maximum_segment_size = local_mss,
    });
}

bool TcpStack::try_accept_syn_cookie(const TcpSegment& ack) {
    if (!m_config.syn_cookies || ack.flags.syn || ack.flags.rst || !ack.flags.ack) {
        return false;
    }
    if (find_listener(ack.flow.local_port) == nullptr) {
        return false;
    }
    const uint32_t cookie = ack.acknowledgement - 1;
    const uint32_t peer_isn = ack.sequence - 1;
    const uint8_t time_bucket = static_cast<uint8_t>((cookie >> 27) & 0x1fU);
    const uint8_t mss_index = static_cast<uint8_t>((cookie >> 24) & 0x7U);
    const uint8_t now_bucket = static_cast<uint8_t>((m_now / 64000ULL) & 0x1fU);
    const uint8_t age = static_cast<uint8_t>((now_bucket - time_bucket) & 0x1fU);
    if (age > 1 || make_syn_cookie(ack.flow, peer_isn, time_bucket, mss_index) != cookie) {
        return false;
    }
    if (m_pool.size() - m_time_wait >= m_config.max_connections) {
        return false;
    }
    auto* connection = add_connection(ack.flow);
    if (!connection) {
        return false;
    }
    connection->passive = true;
    connection->send_unacknowledged = connection->send_next = ack.acknowledgement;
    connection->receive_next = ack.sequence;
    connection->last_ack_sent = ack.sequence;
    connection->last_window_sent = std::min<uint32_t>(m_config.receive_capacity, 65535u);
    connection->window_advertised = true;
    connection->send_mss = std::min<uint16_t>(static_cast<uint16_t>(m_config.mtu - 40), kSynCookieMssTable[mss_index]);
    connection->congestion.reset(connection->send_mss, m_config.congestion);
    connection->send_window = ack.window;
    connection->window_sequence = ack.sequence;
    connection->window_ack = ack.acknowledgement;
    connection->timestamps = false;
    connection->sack = false;
    connection->window_scaling = false;
    connection->send_scale = 0;
    connection->receive_scale = 0;
    connection->state = TcpState::kEstablished;
    if (m_config.keepalive_idle_ms) {
        connection->keepalive_at = m_now + m_config.keepalive_idle_ms;
    }
    event(*connection, TcpEventType::kConnected);
    if (ack.sequence_length() != 0) {
        TcpSegment copy = ack;
        receive_data(*connection, copy);
    }
    refresh_timer(*connection);
    return true;
}

TcpSegment TcpStack::build_segment(const Control& connection, uint32_t sequence, TcpFlags flags,
                                   TcpPayload payload, uint16_t gso_mss) const noexcept {
    TcpSegment segment{
        .flow = connection.flow,
        .sequence = sequence,
        .acknowledgement = flags.ack ? connection.receive_next : 0,
        .flags = flags,
        .gso_mss = gso_mss,
        .connection = connection.id,
        .payload = std::move(payload),
    };
    if (!flags.rst) {
        uint32_t window = receive_window(connection);
        if (!flags.syn && flags.ack && connection.window_advertised) {
            const uint32_t logical_cap = connection.window_scaling
                                             ? m_config.receive_capacity
                                             : std::min(m_config.receive_capacity, 65535u);
            const uint32_t sws_threshold =
                std::min<uint32_t>(connection.send_mss, std::max<uint32_t>(1u, logical_cap / 2u));
            const uint32_t prev_right_edge = connection.last_ack_sent + connection.last_window_sent;
            const uint32_t floor_window = seq_before(connection.receive_next, prev_right_edge)
                                              ? (prev_right_edge - connection.receive_next)
                                              : 0u;
            if (window > floor_window && window < logical_cap && (window - floor_window) < sws_threshold) {
                window = floor_window;
            }
        }
        const auto shift = flags.syn || !connection.window_scaling ? 0 : connection.receive_scale;
        segment.window = static_cast<uint16_t>(std::min(window >> shift, 65535u));
        if (flags.syn) {
            segment.maximum_segment_size = static_cast<uint16_t>(m_config.mtu - 40);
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
        if (flags.ack && !flags.syn && segment.payload.empty() && !flags.fin &&
            connection.sack && !connection.out_of_order.empty()) {
            size_t count = 0;
            std::pair<uint32_t, uint32_t> block{};
            bool have_block = false;
            const auto add_block = [&](const auto& range) {
                const bool recent = !seq_before(connection.sack_hint, range.first) &&
                                    seq_before(connection.sack_hint, range.second);
                if (recent) {
                    if (count < segment.sack.size()) {
                        ++count;
                    }
                    for (size_t index = count - 1; index > 0; --index) {
                        segment.sack[index] = segment.sack[index - 1];
                    }
                    segment.sack[0] = range;
                } else if (count < segment.sack.size()) {
                    segment.sack[count++] = range;
                }
            };
            for (const auto& fragment : connection.out_of_order) {
                if (have_block && block.second == fragment.sequence) {
                    block.second = fragment.end();
                } else {
                    if (have_block) {
                        add_block(block);
                    }
                    block = {fragment.sequence, fragment.end()};
                    have_block = true;
                }
            }
            add_block(block);
            segment.sack_count = static_cast<uint8_t>(std::min<size_t>(count, connection.timestamps ? 3 : 4));
        }
    }
    return segment;
}

void TcpStack::commit_ack_sent(Control& connection, const TcpSegment& segment) noexcept {
    const auto shift = segment.flags.syn || !connection.window_scaling ? 0 : connection.receive_scale;
    connection.last_ack_sent = segment.acknowledgement;
    connection.last_window_sent = static_cast<uint32_t>(segment.window) << shift;
    connection.window_advertised = true;
    const bool needs_sack_ack = connection.pending_ack && connection.sack &&
                                !connection.out_of_order.empty() && segment.sack_count == 0;
    if (!needs_sack_ack) {
        connection.delayed_acks = 0;
        connection.ack_at = kNoDeadline;
        connection.pending_ack = false;
    }
}

uint32_t TcpStack::compute_pipe(const Control& connection) const noexcept {
    const uint32_t inflight = connection.send_next - connection.send_unacknowledged;
    const uint32_t excluded = connection.sacked_bytes + connection.lost_bytes;
    return inflight > excluded ? inflight - excluded : 0;
}

uint32_t TcpStack::effective_send_window(const Control& connection) const noexcept {
    uint32_t window = std::min(connection.send_window, connection.congestion.window());
    if (connection.retries > 0 && !connection.flight.empty()) {
        window = std::min(window, connection.flight.front().end() - connection.send_unacknowledged);
    }
    return window;
}

uint32_t TcpStack::new_send_credit(const Control& connection) const noexcept {
    // SACK 释放拥塞窗口额度，接收窗口的左边界仍由累计 ACK 决定。
    const uint32_t outstanding = connection.send_next - connection.send_unacknowledged;
    const uint32_t pipe = compute_pipe(connection);
    const uint32_t window = effective_send_window(connection);
    if (outstanding >= connection.send_window || pipe >= window) {
        return 0;
    }
    return std::min(connection.send_window - outstanding, window - pipe);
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

void TcpStack::arm_tlp_timer(Control& connection) noexcept {
    if (!m_config.tlp || connection.flight.empty() || connection.send_window == 0 ||
        connection.state == TcpState::kSynSent || connection.state == TcpState::kSynReceived ||
        connection.state == TcpState::kTimeWait || connection.lost_bytes > 0 ||
        connection.congestion.in_recovery() || connection.retries > 0) {
        connection.pto_at = kNoDeadline;
        return;
    }
    const uint32_t srtt = connection.smoothed_rtt ? connection.smoothed_rtt : m_config.min_rto_ms / 2u;
    uint32_t pto = std::max<uint32_t>(2u * srtt, 10u);
    if (connection.flight.size() == 1) {
        pto = std::max<uint32_t>(pto, srtt + m_config.delayed_ack_ms + 2u);
    }
    pto = std::min(pto, connection.rto);
    if (pto < connection.rto) {
        connection.pto_at = m_now + pto;
    } else {
        connection.pto_at = kNoDeadline;
    }
}

bool TcpStack::update_sack(Control& connection, const TcpSegment& segment) {
    if (!connection.sack || !segment.sack_count) {
        return false;
    }
    bool changed = false;
    uint32_t highest_sacked = connection.send_unacknowledged;
    bool have_sacked = false;
    for (size_t index = 0; index < std::min<size_t>(segment.sack_count, segment.sack.size()); ++index) {
        const auto [start, end] = segment.sack[index];
        if (!seq_before(start, end) || seq_before(start, connection.send_unacknowledged) ||
            seq_before(connection.send_next, end)) {
            continue;
        }
        if (!have_sacked || seq_before(highest_sacked, end)) {
            highest_sacked = end;
            have_sacked = true;
        }
        // 二分定位首个 end > start 的段，避免全量 O(flight) 扫描。
        auto it = std::ranges::upper_bound(connection.flight, start, seq_before, &detail::TcpTransmission::end);
        for (; it != connection.flight.end() && seq_before(it->sequence, end); ++it) {
            if (!it->sacked && !it->payload.empty() && !seq_before(it->sequence, start) && !seq_before(end, it->end())) {
                const uint32_t len = it->seq_len();
                it->sacked = true;
                connection.sacked_bytes += len;
                if (it->lost) {
                    it->lost = false;
                    connection.lost_bytes -= std::min(connection.lost_bytes, len);
                }
                changed = true;
            }
        }
    }
    // RFC 6675 IsLost：仅在本轮新增 SACK 标记时反向扫描记分牌；对已重传段须有 >= 3 个在其重传后发出的段被 SACK 才判丢。
    if (changed && have_sacked && !connection.flight.empty()) {
        uint32_t sacked_segs_after = 0;
        uint32_t sacked_bytes_after = 0;
        std::array<uint32_t, 3> top_sacked_seq{};
        size_t top_count = 0;
        const uint32_t threshold_bytes = 3u * connection.send_mss;
        for (auto it = connection.flight.rbegin(); it != connection.flight.rend(); ++it) {
            if (it->sacked) {
                ++sacked_segs_after;
                sacked_bytes_after += it->seq_len();
                const uint32_t eff_seq = it->retransmitted ? it->retransmitted_seq : it->sequence;
                size_t pos = top_count;
                if (top_count < top_sacked_seq.size()) {
                    ++top_count;
                } else if (!seq_before(top_sacked_seq[2], eff_seq)) {
                    pos = top_sacked_seq.size();
                } else {
                    pos = 2;
                }
                if (pos < top_sacked_seq.size()) {
                    while (pos > 0 && seq_before(top_sacked_seq[pos - 1], eff_seq)) {
                        top_sacked_seq[pos] = top_sacked_seq[pos - 1];
                        --pos;
                    }
                    top_sacked_seq[pos] = eff_seq;
                }
            } else if (!it->lost && !it->payload.empty()) {
                const bool lost_now = it->retransmitted
                    ? (top_count == 3 && !seq_before(top_sacked_seq[2], it->retransmitted_seq))
                    : (sacked_segs_after >= 3 || sacked_bytes_after >= threshold_bytes);
                if (lost_now) {
                    it->lost = true;
                    connection.lost_bytes += it->seq_len();
                    changed = true;
                }
            }
        }
    }
    return changed;
}

bool TcpStack::acknowledge(Control& connection, const TcpSegment& segment, bool unscaled_window) {
    const auto ack = segment.acknowledgement;
    if (seq_before(connection.send_next, ack)) {
        schedule_ack(connection);
        return false;
    }
    if (seq_before(ack, connection.send_unacknowledged)) {
        return true;
    }
    const auto previous_window = connection.send_window;
    const bool was_persisting = connection.persist_at != kNoDeadline;
    if (seq_before(connection.window_sequence, segment.sequence) ||
        (connection.window_sequence == segment.sequence && !seq_before(ack, connection.window_ack))) {
        const uint8_t win_shift = (segment.flags.syn || unscaled_window) ? 0 : connection.send_scale;
        connection.send_window = static_cast<uint32_t>(segment.window) << win_shift;
        connection.window_sequence = segment.sequence;
        connection.window_ack = ack;
    }
    const bool new_sack = update_sack(connection, segment);

    if (ack == connection.send_unacknowledged) {
        // SACK 记分牌检测到丢包（RTO 恢复期间 retries > 0 不重复减半 ssthresh 或抬高 cwnd）
        if (connection.sack && connection.lost_bytes > 0) {
            if (connection.retries == 0 &&
                (connection.congestion.enter_sack_recovery(
                     connection.send_next - ack, connection.send_next) ||
                 connection.congestion.in_recovery())) {
                enqueue_tx_ready(connection);
            }
        } else if (connection.retries == 0 &&
                   !connection.flight.empty() && !connection.flight.front().payload.empty() &&
                   previous_window != 0 && connection.send_window != 0 &&
                   (new_sack || previous_window == connection.send_window) &&
                   segment.sequence_length() == 0) {
            if (connection.congestion.duplicate(connection.send_next - ack, connection.send_next, connection.sack)) {
                // 标记首个未 SACK 段为丢失，由拉模式队列按窗口配额补发。
                const auto found = std::ranges::find_if(connection.flight, [](const auto& s) { return !s.sacked; });
                if (found != connection.flight.end() && !found->lost) {
                    found->lost = true;
                    connection.lost_bytes += found->seq_len();
                }
                enqueue_tx_ready(connection);
            }
        } else {
            connection.congestion.reset_duplicates();
        }
        // 零窗口重新打开：标记所有未确认段待恢复并重启 RTO。
        if ((was_persisting || !previous_window) && connection.send_window) {
            connection.persist_at = kNoDeadline;
            connection.persist_probes = 0;
            if (!connection.flight.empty()) {
                for (auto& sent : connection.flight) {
                    if (!sent.sacked && !sent.lost) {
                        sent.lost = true;
                        connection.lost_bytes += sent.seq_len();
                    }
                }
                connection.rto_at = m_now + connection.rto;
            }
            enqueue_tx_ready(connection);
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
            if (sent.sacked) {
                connection.sacked_bytes -= std::min(connection.sacked_bytes, count);
            }
            if (sent.lost) {
                connection.lost_bytes -= std::min(connection.lost_bytes, count);
            }
            sent.payload = sent.payload.slice(count);
            sent.sequence = ack;
            break;
        }
        const uint32_t seq_len = sent.seq_len();
        if (sent.sacked) {
            connection.sacked_bytes -= std::min(connection.sacked_bytes, seq_len);
        }
        if (sent.lost) {
            connection.lost_bytes -= std::min(connection.lost_bytes, seq_len);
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
    connection.persist_probes = 0;
    connection.send_buffered -= acknowledged_bytes;
    if ((was_persisting || !previous_window) && connection.send_window) {
        connection.persist_at = kNoDeadline;
        for (auto& sent : connection.flight) {
            if (!sent.sacked && !sent.lost) {
                sent.lost = true;
                connection.lost_bytes += sent.seq_len();
            }
        }
    }
    if (acknowledged_bytes > 0 && connection.shutdown && can_send(connection.state) &&
        connection.close_at != kNoDeadline) {
        connection.close_at = m_now + m_config.fin_wait_ms;
    }
    connection.rto = estimate_rto(connection);
    connection.rto_at = connection.flight.empty() ? kNoDeadline : m_now + connection.rto;
    connection.ack_progressed_in_burst = true;

    const bool partial_ack = connection.congestion.acknowledge(
        acknowledged_bytes, ack, connection.send_next - ack, connection.sack,
        m_now, connection.smoothed_rtt);
    if (partial_ack) {
        const auto found = std::ranges::find_if(connection.flight, [](const auto& s) { return !s.sacked; });
        if (found != connection.flight.end() && !found->lost) {
            found->lost = true;
            connection.lost_bytes += found->seq_len();
        }
    }
    arm_tlp_timer(connection);

    if (acknowledged_bytes && can_send(connection.state) && !connection.shutdown) {
        event(connection, TcpEventType::kWritable);
    }
    if (fin_acked) {
        switch (connection.state) {
        case TcpState::kFinWait1:
            connection.state = TcpState::kFinWait2;
            connection.close_at = m_now + m_config.fin_wait_ms;
            break;
        case TcpState::kClosing:
            enter_time_wait(connection);
            break;
        case TcpState::kLastAck:
            remove(connection);
            return false;
        default:
            break;
        }
    }
    schedule_tx_work(connection);
    return true;
}

void TcpStack::enter_time_wait(Control& connection) {
    if (m_time_wait == m_config.max_connections && m_tw_head != kInvalidSlot) {
        if (auto* oldest = m_pool.at_slot(m_tw_head)) {
            remove(*oldest);
        }
    }
    ++m_time_wait;
    connection.state = TcpState::kTimeWait;
    connection.time_wait_at = m_now;
    connection.close_at = m_now + m_config.time_wait_ms;
    connection.rto_at = kNoDeadline;
    connection.pto_at = kNoDeadline;
    connection.keepalive_at = kNoDeadline;
    connection.persist_at = kNoDeadline;
    connection.ack_at = kNoDeadline;
    connection.pending_tlp_probe = false;
    connection.pending_persist_probe = false;
    connection.pending_keepalive_probe = false;
    // O(1) 追加至 TIME_WAIT 侵入式 FIFO 队尾
    connection.tw_prev = m_tw_tail;
    connection.tw_next = kInvalidSlot;
    if (m_tw_tail == kInvalidSlot) {
        m_tw_head = m_tw_tail = connection.id.slot;
    } else if (auto* tail = m_pool.at_slot(m_tw_tail)) {
        tail->tw_next = connection.id.slot;
        m_tw_tail = connection.id.slot;
    }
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
    try {
        if (bytes.is_scattered()) {
            connection->pending.push_back(TcpPayload::copy_spans(bytes.scatter_spans(), accepted));
        } else if (bytes.owns_bytes()) {
            connection->pending.push_back(bytes.slice(0, accepted));
        } else {
            connection->pending.push_back(TcpPayload::copy(bytes.bytes().first(accepted)));
        }
    } catch (...) {
        return std::unexpected(TcpErrorCode::kCapacity);
    }
    connection->send_buffered += static_cast<uint32_t>(accepted);
    schedule_tx_work(*connection);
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
    const uint32_t before_buffered = connection->receive_buffered;
    connection->receive_buffered -= static_cast<uint32_t>(length);
    if (connection->receive_buffered == 0) {
        connection->receive_truesize = 0;
    } else if (before_buffered > 0) {
        const uint32_t delta_true = static_cast<uint32_t>(
            (static_cast<uint64_t>(connection->receive_truesize) * length + before_buffered - 1) / before_buffered);
        connection->receive_truesize -= std::min(connection->receive_truesize, delta_true);
    }

    const auto shift = connection->window_scaling ? connection->receive_scale : 0;
    const auto window = std::min(receive_window(*connection) >> shift, 65535u) << shift;
    const auto right_edge = connection->receive_next + window;
    const auto previous_edge = connection->last_ack_sent + connection->last_window_sent;
    const auto growth = std::bit_cast<int32_t>(right_edge - previous_edge);
    const uint32_t logical_cap = connection->window_scaling
                                     ? m_config.receive_capacity
                                     : std::min(m_config.receive_capacity, 65535u);
    const uint32_t sws_threshold =
        std::min<uint32_t>(connection->send_mss, std::max<uint32_t>(1u, logical_cap / 2u));
    if (length && connection->state != TcpState::kTimeWait && growth > 0 && window &&
        static_cast<uint32_t>(growth) >= sws_threshold) {
        schedule_ack(*connection);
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
    if (!connection->send_window && connection->close_at == kNoDeadline) {
        connection->close_at = m_now + m_config.fin_wait_ms;
    }
    schedule_tx_work(*connection);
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
    try {
        if (connection->state != TcpState::kSynSent) {
            auto rst = build_segment(*connection, connection->send_next, {.rst = true}, {});
            rst.connection = {};
            m_stateless_tx.emplace_back(std::move(rst));
        }
        remove(*connection, TcpErrorCode::kReset);
        return {};
    } catch (...) {
        return std::unexpected(TcpErrorCode::kCapacity);
    }
}

void TcpStack::schedule_tx_work(Control& connection) noexcept {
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
        if (connection.shutdown && can_send(connection.state) && connection.close_at == kNoDeadline) {
            connection.close_at = m_now + m_config.fin_wait_ms;
        }
        connection.rto_at = kNoDeadline;
        connection.pto_at = kNoDeadline;
        return;
    }
    // 开窗 ACK 可能在探测定时器到期后、drain 前到达。
    connection.pending_persist_probe = false;
    if (connection.persist_at != kNoDeadline) {
        connection.persist_at = kNoDeadline;
        connection.persist_probes = 0;
        if (!connection.flight.empty() && connection.rto_at == kNoDeadline) {
            connection.rto_at = m_now + connection.rto;
        }
    }
    const uint32_t window = effective_send_window(connection);
    const bool snd_una_lost = !connection.flight.empty() && connection.flight.front().lost &&
                              connection.send_window > 0;
    if (connection.lost_bytes > 0 && (compute_pipe(connection) < window || snd_una_lost)) {
        enqueue_tx_ready(connection);
        return;
    }
    if (can_send(connection.state) && connection.lost_bytes == 0 &&
        (!connection.pending.empty() || connection.shutdown) && new_send_credit(connection) > 0) {
        enqueue_tx_ready(connection);
    }
}

bool TcpStack::prepare_next_new_segment(Control& connection, uint32_t max_bytes, TcpPayload& out_payload,
                                        uint32_t& out_size, bool& out_psh, uint16_t& out_gso_mss) {
    if (connection.pending.empty() || max_bytes == 0) {
        return false;
    }
    const uint32_t mss = std::min<uint32_t>(connection.send_mss, m_config.mtu - (connection.timestamps ? 52 : 40));
    const uint32_t max_seg =
        (m_config.max_tso_size > mss && mss >= 536u) ? std::min(m_config.max_tso_size, 65535u - 80u) : mss;
    const uint32_t unsent = connection.send_buffered - (connection.send_next - connection.send_unacknowledged);
    const uint32_t size = std::min({max_seg, max_bytes, unsent});
    if (size == 0) {
        return false;
    }
    const uint32_t pipe = compute_pipe(connection);
    if (m_config.nagle && !connection.shutdown && pipe > 0 && size < mss && max_bytes >= mss) {
        return false;
    }
    out_size = size;
    out_gso_mss = size > mss ? static_cast<uint16_t>(mss) : 0;
    out_psh = (size == unsent);

    if (connection.pending.front().size() >= size) {
        out_payload = connection.pending.front().slice(0, size);
    } else {
        m_tx_scatter_spans.clear();
        size_t need = size;
        for (const auto& chunk : connection.pending) {
            const size_t take = std::min(need, chunk.size());
            if (take > 0) {
                m_tx_scatter_spans.push_back(chunk.bytes().first(take));
                need -= take;
            }
            if (need == 0) {
                break;
            }
        }
        out_payload = TcpPayload::borrow_spans(m_tx_scatter_spans);
    }
    return true;
}

void TcpStack::commit_new_segment(Control& connection, TcpFlags flags, uint32_t payload_size, uint16_t gso_mss) {
    auto take_pending_slice = [&](size_t chunk_len) -> TcpPayload {
        if (chunk_len == 0 || connection.pending.empty()) {
            return {};
        }
        auto& first = connection.pending.front();
        if (first.size() == chunk_len) {
            TcpPayload exact = std::move(first);
            connection.pending.pop_front();
            return exact;
        }
        if (first.size() > chunk_len) {
            TcpPayload head = first.slice(0, chunk_len);
            first = first.slice(chunk_len);
            return head;
        }
        // 仅跨 pending 块边界的单 MSS 段需要合并该边界小片（绝不分配整个 64 KiB TSO 超帧）。
        std::array<std::span<const std::byte>, 16> inline_spans{};
        std::vector<std::span<const std::byte>> heap_spans;
        size_t span_count = 0;
        size_t need = chunk_len;
        for (const auto& chunk : connection.pending) {
            const size_t take = std::min(need, chunk.size());
            if (take > 0) {
                if (span_count < inline_spans.size() && heap_spans.empty()) {
                    inline_spans[span_count++] = chunk.bytes().first(take);
                } else {
                    if (heap_spans.empty()) {
                        heap_spans.assign(inline_spans.begin(), inline_spans.end());
                    }
                    heap_spans.push_back(chunk.bytes().first(take));
                }
                need -= take;
            }
            if (need == 0) {
                break;
            }
        }
        TcpPayload coalesced = heap_spans.empty()
            ? TcpPayload::copy_spans(std::span{inline_spans}.first(span_count), chunk_len - need)
            : TcpPayload::copy_spans(heap_spans, chunk_len - need);

        size_t consume_rem = chunk_len - need;
        while (consume_rem > 0 && !connection.pending.empty()) {
            auto& front = connection.pending.front();
            if (consume_rem >= front.size()) {
                consume_rem -= front.size();
                connection.pending.pop_front();
            } else {
                front = front.slice(consume_rem);
                consume_rem = 0;
            }
        }
        return coalesced;
    };

    const size_t total = payload_size;
    if (gso_mss > 0 && total > gso_mss) {
        // 按硬件 TSO 实际上线的 gso_mss 粒度记录在途段（单块直接零拷贝 slice），确保 SACK 部分确认与单 MSS 精准重传。
        size_t offset = 0;
        while (offset < total) {
            const size_t chunk_len = std::min<size_t>(gso_mss, total - offset);
            const bool first_slice = (offset == 0);
            const bool last_slice = (offset + chunk_len == total);
            TcpFlags slice_flags = flags;
            if (!first_slice) {
                slice_flags.syn = false;
            }
            if (!last_slice) {
                slice_flags.psh = false;
                slice_flags.fin = false;
            }
            TcpPayload slice_payload = take_pending_slice(chunk_len);
            connection.flight.emplace_back(detail::TcpTransmission{
                connection.send_next, slice_flags, std::move(slice_payload), m_now});
            connection.send_next += static_cast<uint32_t>(chunk_len) + slice_flags.syn + slice_flags.fin;
            offset += chunk_len;
        }
    } else {
        TcpPayload seg_payload = take_pending_slice(total);
        const uint32_t seg_len = static_cast<uint32_t>(seg_payload.size());
        connection.flight.emplace_back(detail::TcpTransmission{
            connection.send_next, flags, std::move(seg_payload), m_now});
        connection.send_next += seg_len + flags.syn + flags.fin;
    }
    if (connection.rto_at == kNoDeadline) {
        connection.rto_at = m_now + connection.rto;
    }
    arm_tlp_timer(connection);
}

} // namespace galay::tcp
