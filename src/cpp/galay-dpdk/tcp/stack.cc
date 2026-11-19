/** @file stack.cc
 *  @brief 每队列 TCP 握手、收发窗口、乱序重组、超时恢复与关闭。
 */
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

/// @brief 将 IPv4 地址的四个网络序字节读为主机序整数，供流散列使用。
uint32_t address_word(Ipv4Address address) noexcept {
    return read_be32(std::as_bytes(std::span{address}), 0);
}

/// @brief 按首字节过滤 TCP 栈不接受的地址范围，不检查路由或子网。
bool unicast(Ipv4Address address) noexcept { return address[0] != 0 && address[0] < 224; }

/// @brief 对保留收发角色的四元组做 64 位带密钥混合，供流表和初始序号使用。
uint64_t flow_prf(const TcpFlow& flow, const std::array<uint64_t, 2>& key) noexcept {
    uint64_t word0 = key[0] ^ 0x736f6d6570736575ULL;
    uint64_t word1 = key[1] ^ 0x646f72616e646f6dULL;
    uint64_t word2 = key[0] ^ 0x6c7967656e657261ULL;
    uint64_t word3 = key[1] ^ 0x7465646279746573ULL;
    // 对四个状态字执行一轮混合，供消息压缩和最终化共用。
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

/// @brief 仅按 TCP 状态判断写方向能否发送数据，写关闭标志由调用者另行检查。
bool can_send(TcpState state) noexcept { return state == TcpState::kEstablished || state == TcpState::kCloseWait; }

} // namespace

/// @brief 用连接表自己的密钥散列四元组，并转换为容器使用的 size_t。
size_t TcpStack::FlowHash::operator()(const TcpFlow& flow) const noexcept {
    return static_cast<size_t>(flow_prf(flow, secret));
}

/// @brief 以同一毫秒起点建立协议时钟和定时轮，并用配置密钥初始化流表。
TcpStack::TcpStack(const TcpConfig& config, uint64_t now_ms)
    : m_config(config), m_now(now_ms), m_timers(config.timer_slots, config.timer_precision_ms, now_ms),
      m_connections(0, FlowHash{config.isn_secret}) {}

/// @brief 统一校验地址、密钥、窗口表示范围及各项容量和超时约束，再构造实例。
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

/// @brief 为未使用的本地端口登记监听及半开连接上限。
std::expected<void, TcpErrorCode> TcpStack::listen(TcpListener listener) {
    if (listener.port == 0 || listener.backlog == 0) {
        return std::unexpected(TcpErrorCode::kInvalidConfig);
    }
    // 连接表中任一连接占用此本地端口，就不能注册监听。
    if (std::ranges::any_of(m_connections, [&](const auto& entry) { return entry.first.local_port == listener.port; }) ||
        !m_listeners.try_emplace(listener.port, ListenerState{listener.backlog}).second) {
        return std::unexpected(TcpErrorCode::kAddressInUse);
    }
    return {};
}

/// @brief 仅删除没有半开连接的监听记录，不关闭该端口上已建立的连接。
bool TcpStack::unlisten(uint16_t port) noexcept {
    const auto listener = m_listeners.find(port);
    if (listener == m_listeners.end() || listener->second.half_open) {
        return false;
    }
    m_listeners.erase(listener);
    return true;
}

/// @brief 使用本端地址构造候选四元组，在监听表和连接表中检查冲突。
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
    connection.initial_rto = connection.rto = connection.persist = m_config.initial_rto_ms;
    if (m_config.window_scale) {
        while ((m_config.receive_capacity >> connection.receive_scale) > 65535) {
            ++connection.receive_scale;
        }
    }
    return connection;
}

/// @brief 将带密钥散列叠加时间步进与代次，取低 32 位作为初始序号。
uint32_t TcpStack::initial_sequence(const TcpFlow& flow) const noexcept {
    const auto keyed = flow_prf(flow, m_config.isn_secret);
    return static_cast<uint32_t>(keyed + m_now * 250 + m_generation);
}

/// @brief 验证目标和源端口后创建主动连接，记录待确认的 SYN 并安排超时。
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

/// @brief 先按四元组定位，再核对代次，防止旧句柄修改后来复用该四元组的连接。
TcpStack::Control* TcpStack::find(ConnectionId id) noexcept {
    const auto found = m_connections.find(id.flow);
    return found != m_connections.end() && found->second.id == id ? &found->second : nullptr;
}

/// @brief 只读查找时同样校验代次，不为无效句柄创建表项。
const TcpStack::Control* TcpStack::find(ConnectionId id) const noexcept {
    const auto found = m_connections.find(id.flow);
    return found != m_connections.end() && found->second.id == id ? &found->second : nullptr;
}

/// @brief 按是否协商缩放选择容量上限，再扣掉应用尚未消费的交付字节。
uint32_t TcpStack::receive_window(const Control& connection) const noexcept {
    const auto capacity = connection.window_scaling ? m_config.receive_capacity : std::min(m_config.receive_capacity, 65535u);
    return capacity - connection.receive_buffered;
}

/// @brief 为仍有效的连接复制状态、窗口、缓冲占用及选项协商结果。
std::optional<ConnectionInfo> TcpStack::connection_info(ConnectionId id) const noexcept {
    if (const auto* connection = find(id)) {
        return ConnectionInfo{connection->state, connection->send_window, connection->congestion.window(),
                              receive_window(*connection), connection->send_buffered, connection->receive_buffered,
                              connection->rto, connection->timestamps, connection->sack};
    }
    return std::nullopt;
}

/// @brief 复制事件标识所需的连接句柄，将载荷移入与出站段共用的动作队列。
void TcpStack::event(Control& connection, TcpEventType type, TcpPayload payload, TcpErrorCode error) {
    m_actions.emplace_back(TcpEvent{type, connection.id, std::move(payload), error});
}

/// @brief 释放半开名额（如有），摘除定时节点并入队终止事件，再删除控制块。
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

/// @brief 填充窗口与协商选项后排入出站段，并在附带 ACK 时清除已满足的延迟确认。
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

/// @brief 以 SND.NXT 排入仅确认接收进度的段，不写入重传队列。
void TcpStack::send_ack(Control& connection) { emit(connection, connection.send_next, {.ack = true}); }

/// @brief 对带 ACK 的输入使用其确认号作为 RST 序号，否则确认输入占用的序号范围。
void TcpStack::send_reset(const TcpSegment& input) {
    if (input.flags.rst) {
        return;
    }
    m_actions.emplace_back(TcpSegment{.flow = input.flow, .sequence = input.flags.ack ? input.acknowledgement : 0,
        .acknowledgement = input.flags.ack ? 0 : input.sequence + input.sequence_length(),
        .flags = {.rst = true, .ack = !input.flags.ack}});
}

/// @brief 在保留发送副本后排入该段，推进下一发送序号并按需开始 RTO 计时。
void TcpStack::send_tracked(Control& connection, TcpFlags flags, TcpPayload payload) {
    auto& sent = connection.flight.emplace_back(detail::TcpTransmission{connection.send_next, flags,
                                                                          std::move(payload), m_now});
    emit(connection, sent.sequence, sent.flags, sent.payload);
    connection.send_next = sent.end();
    if (connection.rto_at == kNoDeadline) {
        connection.rto_at = m_now + connection.rto;
    }
}

/// @brief 以原序号重发选中的在途段，标记其已重传并重新计算重传截止时间。
void TcpStack::retransmit(Control& connection, bool select_unsacked) {
    auto found = connection.flight.begin();
    if (select_unsacked) {
        // 快速重传只选择第一个尚未被对端选择确认覆盖的段。
        found = std::ranges::find_if(connection.flight, [](const auto& sent) { return !sent.sacked; });
    }
    if (found == connection.flight.end()) {
        return;
    }
    emit(connection, found->sequence, found->flags, found->payload);
    found->retransmitted = true;
    connection.rto_at = m_now + connection.rto;
}

/// @brief 从 SYN 取得对端初始序号、窗口及选项；限制发送 MSS 和窗口缩放量。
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

/// @brief 设置已连接状态和首个保活期限（如已启用），再排入连接建立事件。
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

/// @brief 对符合监听和半开额度限制的 SYN 建立被动连接，并排入待确认的 SYN+ACK。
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

/// @brief 核对对端对 SYN 的确认；接受有效 SYN+ACK 或沿原序号处理同时打开。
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
        connection.rto_at = kNoDeadline;
        connection.retries = 0;
        established(connection);
        send_ack(connection);
    }
    refresh_timer(connection);
}

/// @brief 以接收起点为原点检查段与窗口的重叠；零窗口只接受位于起点的空段。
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

/// @brief 用样本更新平滑 RTT 与偏差，以初始 RTO、最大 RTO 和时钟精度约束估算。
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

/// @brief 忽略无效或超出在途序号范围的 SACK 块，只标记被整段覆盖的数据。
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

/// @brief 根据 ACK 更新窗口、重传和发送缓冲，并在 FIN 得到确认时推进关闭状态。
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

/// @brief 按连接状态处理入站段，验证接收序号和已协商时间戳后再推进收发状态。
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

/// @brief 推进接收序号并占用窗口额度，向应用排入持有底层存储的载荷。
void TcpStack::deliver(Control& connection, TcpPayload payload) {
    const auto size = static_cast<uint32_t>(payload.size());
    connection.receive_next += size;
    connection.receive_buffered += size;
    event(connection, TcpEventType::kData, payload.owns_bytes() ? std::move(payload) : TcpPayload::copy(payload.bytes()));
}

/// @brief 裁去重复和越界字节，填补乱序缺口，再根据接收进度决定立即或延迟确认。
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

/// @brief 消费 FIN 占用的一个序号，按本地关闭状态迁移并排入 ACK 和对端关闭事件。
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

/// @brief 设置 TIME_WAIT 到期时间，停用重传、保活、零窗口探测和延迟确认计时。
void TcpStack::enter_time_wait(Control& connection) {
    connection.state = TcpState::kTimeWait;
    connection.close_at = m_now + m_config.time_wait_ms;
    connection.rto_at = kNoDeadline;
    connection.keepalive_at = kNoDeadline;
    connection.persist_at = kNoDeadline;
    connection.ack_at = kNoDeadline;
}

/// @brief 将字节包装为借用视图，交由载荷重载决定接收并复制的长度。
std::expected<size_t, TcpErrorCode> TcpStack::send(ConnectionId id, std::span<const std::byte> bytes) {
    return send(id, TcpPayload::borrow(bytes));
}

/// @brief 验证写方向可用后缓存可接受的前缀，并尝试立即发送已有窗口额度内的数据。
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

/// @brief 归还接收额度；已通告零窗口重开或窗口右边界增长达到阈值时发出更新。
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

/// @brief 标记写方向关闭，交由发送流程在待发数据清空且窗口有余量时发送 FIN。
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

/// @brief 拒绝中止 TIME_WAIT 连接；其他状态下按需发送 RST 后直接移除连接。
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

/// @brief 按 MSS、窗口与 Nagle 策略组织出站段，并管理待发 FIN 和零窗口探测。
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
        if (!connection.flight.empty() && connection.rto_at == kNoDeadline) {
            connection.rto_at = m_now + connection.rto;
        }
    }
    if (!can_send(connection.state)) {
        return;
    }
    const uint32_t mss = std::min<uint32_t>(connection.send_mss, m_config.mtu - (connection.timestamps ? 52 : 40));
    // 实际可用发送额度同时受对端通告窗口和本端拥塞窗口约束。
    const auto window = std::min(connection.send_window, connection.congestion.window());
    auto outstanding = connection.send_next - connection.send_unacknowledged;
    while (!connection.pending.empty() && outstanding < window) {
        const auto size = std::min({mss, window - outstanding, connection.send_buffered - outstanding});
        if (!size || (m_config.nagle && !connection.shutdown && outstanding && size < mss &&
            window - outstanding >= mss)) {
            break;
        }
        TcpPayload payload;
        // 从队首取出指定字节数，整块移走或保留未取出的后缀。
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

/// @brief 用一个定时轮节点追踪连接各类定时事件中最早的截止时间。
void TcpStack::refresh_timer(Control& connection) {
    m_timers.schedule(connection.timer, std::min({connection.rto_at, connection.ack_at, connection.keepalive_at,
                                                  connection.persist_at, connection.close_at}));
}

/// @brief 优先处理关闭期限，再处理到期的重传、零窗口探测、延迟确认和保活。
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

/// @brief 忽略未前进的时间，收集本轮到期控制块并逐一处理其定时事件。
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
