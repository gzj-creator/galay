/** @file stack.h
 *  @brief 高性能确定性每线程 IPv4 TCP 协议核心（预分配 SlabPool、拉模式背压、SACK Pipe 与 TLP）。
 *  @author galay-tcp
 *  @version 2.0
 *  @details 输入为 TCP 段和单调毫秒时钟；通过 drain_events 与按配额拉取的 drain_segments 输出。
 */
#ifndef GALAY_TCP_STACK_STACK_H
#define GALAY_TCP_STACK_STACK_H

#include "flat_flow_map.h"
#include "listener.h"
#include "state.h"

#include <concepts>
#include <limits>
#include <vector>

namespace galay::tcp {

/** @brief 协议核心向应用交付的连接事件。
 *  - kConnected：握手完成，可以发送应用数据。
 *  - kData：有新的按序数据可读。
 *  - kWritable：累计 ACK 释放了发送缓冲空间。
 *  - kPeerClosed：已按序收到对端 FIN，不再有后续数据。
 *  - kClosed：连接正常关闭，控制块已移除。
 *  - kError：连接因重置或超时被移除，原因见 TcpEvent::error。
 */
enum class TcpEventType : uint8_t { kConnected, kData, kWritable, kPeerClosed, kClosed, kError };

/// @brief 一条连接事件；携带紧凑句柄及关联四元组，关闭/错误后不可继续操作连接。
struct TcpEvent {
    TcpEventType type = TcpEventType::kConnected;
    ConnectionId connection{};
    TcpFlow flow{};
    /// @brief kData 事件的载荷；需要跨回调保留时应移动或复制此对象，而非只保存 bytes()。
    TcpPayload data{};
    /// @brief 仅在 kError 事件中携带错误原因。
    TcpErrorCode error = TcpErrorCode::kNone;
};

/// @brief 应用事件输出契约。
template <typename Sink>
concept TcpEventSink = requires(Sink& sink, TcpEvent event) {
    { sink.on_event(std::move(event)) } -> std::same_as<void>;
};

/// @brief 拉模式出站段输出契约：返回 true 表示底层已成功接管；返回 false 表示队列暂时满，段状态不提交。
template <typename Sink>
concept TcpSegmentSink = requires(Sink& sink, const TcpSegment& segment) {
    { sink.on_segment(segment) } -> std::same_as<bool>;
};

/// @brief 组合事件与段输出的便捷契约（on_segment 返回 bool 支持背压）。
template <typename Sink>
concept EventSink = TcpEventSink<Sink> && TcpSegmentSink<Sink>;

/// @brief 单队列 TCP 核心的本地地址、容量上限、定时、TSO、SYN Cookie 与选项协商配置。
struct TcpConfig {
    /// @brief 本队列接收的本地 IPv4 单播地址。
    net::Ipv4Address address{};
    /// @brief 初始序号、流表散列与 SYN Cookie 所用的密钥；必须由调用方提供非全零值。
    std::array<uint64_t, 2> isn_secret{};
    /// @brief IPv4 层 MTU（字节），不含 Ethernet 头。
    uint16_t mtu = 1500;
    /// @brief 每连接的接收窗口容量（字节）；未协商窗口缩放时最多使用 65535 字节。
    uint32_t receive_capacity = 262144;
    /// @brief 每连接已接受但尚未累计确认的发送数据上限（字节）。
    uint32_t send_capacity = 262144;
    /// @brief 活跃连接上限，包含半开连接；TIME_WAIT 另有等量独立槽位。
    uint32_t max_connections = 1024;
    /// @brief 每连接可暂存的乱序片段数上限。
    uint16_t max_fragments = 128;
    /// @brief 定时轮的槽数，不限制单个定时器的最长等待时间。
    uint16_t timer_slots = 1000;
    /// @brief 定时轮每个刻度的毫秒数。
    uint16_t timer_precision_ms = 1;
    /// @brief 尚无 RTT 样本时使用的初始重传超时（毫秒）。
    uint32_t initial_rto_ms = 1000;
    /// @brief RTT 估算所得重传超时的下限（毫秒），不得大于初始值。
    uint32_t min_rto_ms = 200;
    /// @brief 延迟 ACK 的最长等待时间（毫秒）；0 表示立即应答。
    uint32_t delayed_ack_ms = 40;
    /// @brief TIME_WAIT 的保留时间（毫秒）。
    uint32_t time_wait_ms = 60000;
    /// @brief 本端 FIN 已获确认后，等待对端 FIN 的超时（毫秒）。
    uint32_t fin_wait_ms = 60000;
    /// @brief 发出首次保活探测前的空闲时间（毫秒）；0 关闭保活。
    uint32_t keepalive_idle_ms = 0;
    /// @brief 后续保活探测间隔（毫秒）。
    uint32_t keepalive_interval_ms = 75000;
    /// @brief 关闭无响应连接前发送的保活探测次数上限。
    uint8_t keepalive_probes = 9;
    /// @brief 无新的累计确认时，允许的连续超时重传次数。
    uint8_t retransmission_limit = 8;
    /// @brief TSO 单次允许生成的最大逻辑段载荷字节数；0 禁用 TSO（由 TcpEndpoint 按网卡能力自动启用）。
    uint32_t max_tso_size = 0;
    /// @brief 每秒允许发送的 RFC 5961 Challenge ACK 上限（0 表示不限速）。
    uint32_t challenge_ack_limit = 1000;
    /// @brief 是否在半连接满额时启用无状态 SYN Cookie 防护。
    bool syn_cookies = true;
    /// @brief 是否启用 RFC 8985 Tail Loss Probe（TLP）尾包探测，避免尾包丢失触发完整 RTO。
    bool tlp = true;
    /// @brief 是否提出并协商窗口缩放；关闭时 receive_capacity 不得超过 65535。
    bool window_scale = true;
    /// @brief 是否协商 TCP 时间戳。
    bool timestamps = true;
    /// @brief 是否协商选择确认（SACK）。
    bool sack = true;
    /// @brief 是否启用 Nagle 合并小块数据。
    bool nagle = true;
    /// @brief 拥塞控制算法（默认 NewReno，可选高 BDP 场景整数 CUBIC）。
    CongestionAlgorithm congestion = CongestionAlgorithm::kNewReno;
};

/** @brief 单线程 TCP 状态机，通过段和事件接口对接传输适配器。
 *  @details 使用预分配 SlabPool 与 FlatFlowMap；所有出站段经 drain_segments 按配额拉取，永不静默丢段。
 */
class TcpStack {
public:
    static std::expected<TcpStack, TcpErrorCode> create(const TcpConfig& config, uint64_t now_ms = 0);
    TcpStack(TcpStack&&) noexcept = default;
    TcpStack& operator=(TcpStack&&) = delete;

    const TcpConfig& config() const noexcept { return m_config; }
    /// @brief 端点在检测到端口支持硬件 TSO 时可动态开启或调整最大 TSO 段载荷。
    void set_max_tso_size(uint32_t max_bytes) noexcept { m_config.max_tso_size = max_bytes; }
    /// @brief 返回连接槽位数组容量上限（便于上层应用按 ConnectionId::slot 预分配 O(1) 会话数组）。
    uint32_t slot_capacity() const noexcept { return m_pool.capacity(); }

    std::expected<void, TcpErrorCode> listen(TcpListener listener);
    bool unlisten(uint16_t port) noexcept;
    bool port_available(net::Ipv4Address remote, uint16_t remote_port, uint16_t local_port) const noexcept;
    bool port_reusable_time_wait(net::Ipv4Address remote, uint16_t remote_port, uint16_t local_port) const noexcept;
    std::expected<ConnectionId, TcpErrorCode> connect(net::Ipv4Address remote, uint16_t remote_port, uint16_t local_port);
    std::expected<size_t, TcpErrorCode> send(ConnectionId id, std::span<const std::byte> bytes);
    std::expected<size_t, TcpErrorCode> send(ConnectionId id, const TcpPayload& bytes);
    std::expected<void, TcpErrorCode> consume(ConnectionId id, size_t length);
    std::expected<void, TcpErrorCode> shutdown_write(ConnectionId id);
    std::expected<void, TcpErrorCode> reset(ConnectionId id);

    /// @brief 开始一个 RX 批次；批内延迟合并累计 ACK 与对端可达性通知，直到 finish_rx_burst()。
    void begin_rx_burst() noexcept { m_in_rx_burst = true; }
    /// @brief 结束当前 RX 批次，对本批活跃连接统一评估单次累计 ACK，并通过回调通知可达对端 IP。
    template <typename ReachableFn>
    void finish_rx_burst(ReachableFn&& on_reachable) {
        m_in_rx_burst = false;
        for (const uint32_t slot : m_rx_dirty_slots) {
            auto* connection = m_pool.at_slot(slot);
            if (!connection) {
                continue;
            }
            connection->in_rx_dirty_list = false;
            if (connection->ack_progressed_in_burst) {
                connection->ack_progressed_in_burst = false;
                on_reachable(connection->flow.remote_address);
            }
            if (connection->rx_burst_ack_needed) {
                connection->rx_burst_ack_needed = false;
                schedule_ack(*connection);
            }
            refresh_timer(*connection);
        }
        m_rx_dirty_slots.clear();
    }
    void finish_rx_burst() {
        finish_rx_burst([]([[maybe_unused]] net::Ipv4Address peer_ip) noexcept {});
    }

    /// @brief 输入已解析的 TCP 段（flow 为本地视角）；小包碎片自动紧凑拷贝以释放外部缓冲区。
    void input(TcpSegment segment);
    /// @brief 以单调毫秒时间推进并处理到期定时器；不晚于当前时刻的输入忽略。
    void advance(uint64_t now_ms);

    size_t connection_count() const noexcept { return m_pool.size(); }
    std::optional<ConnectionInfo> connection_info(ConnectionId id) const noexcept;
    std::optional<TcpFlow> connection_flow(ConnectionId id) const noexcept;
    /// @brief 判断当前是否仍有待发段等待底层队列消费。
    bool has_pending_tx() const noexcept { return !m_stateless_tx.empty() || m_tx_head != detail::kInvalidSlot; }

    /// @brief 交付全部累计的连接事件；回调可在同一线程调用栈接口，递归调用无操作。
    template <TcpEventSink Sink>
    void drain_events(Sink& sink) {
        if (m_draining_events) {
            return;
        }
        m_draining_events = true;
        for (size_t index = 0; index < m_events.size(); ++index) {
            auto ev = std::move(m_events[index]);
            sink.on_event(std::move(ev));
        }
        m_events.clear();
        m_draining_events = false;
    }

    /** @brief 拉模式按配额输出待发 TCP 段，严格遵守底层背压不静默丢段。
     *  @param max_segments 本次最多尝试向 sink 交付的段数。
     *  @param sink 返回 true 表示成功接管并提交状态；返回 false 停止本轮拉取并保留待发状态。
     *  @return 实际成功交付的段数。
     */
    template <TcpSegmentSink Sink>
    size_t drain_segments(size_t max_segments, Sink& sink) {
        size_t emitted = 0;
        // 1. 高优先级无状态控制帧（RST / SYN Cookie SYN+ACK）
        while (emitted < max_segments && !m_stateless_tx.empty()) {
            if (!sink.on_segment(m_stateless_tx.front())) {
                return emitted;
            }
            m_stateless_tx.pop_front();
            ++emitted;
        }
        // 2. Round-Robin 轮询活跃连接，每轮单连接至多配额 4 段防止大流饿死其他连接 ACK
        constexpr size_t kQuantum = 4;
        size_t passes_limit = m_tx_count + 1;
        while (emitted < max_segments && m_tx_head != detail::kInvalidSlot && passes_limit > 0) {
            const uint32_t slot = pop_tx_ready();
            auto* connection = m_pool.at_slot(slot);
            if (!connection) {
                continue;
            }
            size_t quota = std::min(kQuantum, max_segments - emitted);
            bool blocked = false;
            bool has_more = false;
            const size_t sent_here = emit_for_connection(*connection, quota, sink, blocked, has_more);
            emitted += sent_here;
            if (has_more || blocked) {
                enqueue_tx_ready(*connection);
            }
            refresh_timer(*connection);
            if (blocked) {
                break;
            }
            if (sent_here == 0) {
                --passes_limit;
            }
        }
        return emitted;
    }

    /// @brief 便捷单次排水：先交付事件，再按配额拉取待发段，最后交付回调期间新增事件。
    template <EventSink Sink>
    size_t drain(Sink& sink, size_t max_segments = 1024) {
        drain_events(sink);
        const size_t sent = drain_segments(max_segments, sink);
        drain_events(sink);
        return sent;
    }

private:
    static constexpr uint32_t kMaxRto = 60000;
    static constexpr size_t kSmallPacketCopyThreshold = 256;

    static bool is_unicast(net::Ipv4Address address) noexcept { return address[0] != 0 && address[0] < 224; }
    static bool can_send(TcpState state) noexcept {
        return state == TcpState::kEstablished || state == TcpState::kCloseWait;
    }

    struct ListenerState {
        uint16_t port = 0;
        uint32_t backlog = 0;
        uint32_t half_open = 0;
    };

    class StatelessTxRing {
    public:
        static constexpr size_t kMaxCapacity = 2048;

        bool empty() const noexcept { return m_count == 0; }
        size_t size() const noexcept { return m_count; }

        TcpSegment& front() noexcept { return m_buffer[m_head]; }
        const TcpSegment& front() const noexcept { return m_buffer[m_head]; }

        void pop_front() noexcept {
            m_buffer[m_head] = TcpSegment{};
            m_head = (m_head + 1u) & (m_buffer.size() - 1u);
            --m_count;
            if (m_count == 0) {
                m_head = 0;
            }
        }

        void emplace_back(TcpSegment segment) {
            if (m_count == kMaxCapacity) {
                return;
            }
            if (m_count == m_buffer.size()) {
                grow();
            }
            const size_t tail = (m_head + m_count) & (m_buffer.size() - 1u);
            m_buffer[tail] = std::move(segment);
            ++m_count;
        }

    private:
        void grow() {
            const size_t new_cap = m_buffer.empty() ? 64u : std::min<size_t>(m_buffer.size() * 2u, kMaxCapacity);
            std::vector<TcpSegment> next(new_cap);
            for (size_t i = 0; i < m_count; ++i) {
                next[i] = std::move(m_buffer[(m_head + i) & (m_buffer.size() - 1u)]);
            }
            m_buffer = std::move(next);
            m_head = 0;
        }

        std::vector<TcpSegment> m_buffer;
        size_t m_head = 0;
        size_t m_count = 0;
    };

    ListenerState* find_listener(uint16_t port) noexcept {
        for (auto& entry : m_listeners) {
            if (entry.port == port) {
                return &entry;
            }
        }
        return nullptr;
    }

    const ListenerState* find_listener(uint16_t port) const noexcept {
        for (const auto& entry : m_listeners) {
            if (entry.port == port) {
                return &entry;
            }
        }
        return nullptr;
    }

    using Control = detail::TcpControlBlock;

    TcpStack(const TcpConfig& config, uint64_t now_ms);

    Control* add_connection(const TcpFlow& flow);
    Control* find(ConnectionId id) noexcept;
    const Control* find(ConnectionId id) const noexcept;
    void remove(Control& connection, TcpErrorCode error = TcpErrorCode::kNone);
    void event(const Control& connection, TcpEventType type, TcpPayload payload = {},
               TcpErrorCode error = TcpErrorCode::kNone);

    void enqueue_tx_ready(Control& connection) noexcept;
    uint32_t pop_tx_ready() noexcept;
    void mark_rx_dirty(Control& connection);

    void schedule_ack(Control& connection) noexcept;
    void queue_stateless_reset(const TcpSegment& input);
    void queue_syn_cookie_reply(const TcpSegment& syn);
    bool try_accept_syn_cookie(const TcpSegment& ack);
    bool allow_challenge_ack() noexcept;

    TcpSegment build_segment(const Control& connection, uint32_t sequence, TcpFlags flags,
                             TcpPayload payload, uint16_t gso_mss = 0) const noexcept;
    void commit_ack_sent(Control& connection, const TcpSegment& segment) noexcept;

    uint32_t compute_pipe(const Control& connection) const noexcept;
    uint32_t effective_send_window(const Control& connection) const noexcept;
    uint32_t receive_window(const Control& connection) const noexcept;
    uint32_t initial_sequence(const TcpFlow& flow) const noexcept;
    uint32_t make_syn_cookie(const TcpFlow& flow, uint32_t peer_isn, uint8_t time_bucket,
                             uint8_t mss_index) const noexcept;

    void negotiate(Control& connection, const TcpSegment& segment);
    void established(Control& connection);
    void receive_new_connection(const TcpSegment& segment,
                                std::optional<uint32_t> tw_prev_send_next = std::nullopt);
    void receive_syn_sent(Control& connection, const TcpSegment& segment);
    bool acknowledge(Control& connection, const TcpSegment& segment, bool unscaled_window = false);
    bool acceptable(const Control& connection, const TcpSegment& segment) const noexcept;
    void receive_data(Control& connection, TcpSegment& segment);
    void receive_fin(Control& connection);
    void deliver(Control& connection, TcpPayload payload);

    void schedule_tx_work(Control& connection) noexcept;
    void refresh_timer(Control& connection);
    void handle_timeout(Control& connection);
    void enter_time_wait(Control& connection);
    void unlink_time_wait(Control& connection) noexcept;
    void update_rtt(Control& connection, uint64_t elapsed);
    uint32_t estimate_rto(const Control& connection) const noexcept;
    void arm_tlp_timer(Control& connection) noexcept;
    bool update_sack(Control& connection, const TcpSegment& segment);

    /// @brief 尝试为单个连接构造最多 quota 个出站段并提交给 sink。
    template <TcpSegmentSink Sink>
    size_t emit_for_connection(Control& connection, size_t quota, Sink& sink, bool& blocked, bool& has_more);

    bool prepare_next_new_segment(Control& connection, uint32_t max_bytes, TcpPayload& out_payload,
                                  uint32_t& out_size, bool& out_psh, uint16_t& out_gso_mss);
    void commit_new_segment(Control& connection, TcpFlags flags, uint32_t payload_size, uint16_t gso_mss = 0);

    TcpConfig m_config;
    uint64_t m_now;
    detail::TimerWheel m_timers;
    detail::SlabPool<Control> m_pool;
    detail::FlatFlowMap m_flow_map;
    size_t m_time_wait = 0;
    uint32_t m_tw_head = detail::kInvalidSlot;
    uint32_t m_tw_tail = detail::kInvalidSlot;
    uint32_t m_tx_head = detail::kInvalidSlot;
    uint32_t m_tx_tail = detail::kInvalidSlot;
    size_t m_tx_count = 0;
    uint64_t m_challenge_window_ms = 0;
    uint32_t m_challenge_sent = 0;
    std::vector<ListenerState> m_listeners;
    StatelessTxRing m_stateless_tx;
    std::vector<TcpEvent> m_events;
    std::vector<uint32_t> m_rx_dirty_slots;
    std::vector<void*> m_due;
    std::vector<std::span<const std::byte>> m_tx_scatter_spans;
    bool m_in_rx_burst = false;
    bool m_draining_events = false;
};

template <TcpSegmentSink Sink>
size_t TcpStack::emit_for_connection(Control& connection, size_t quota, Sink& sink,
                                     bool& blocked, bool& has_more) {
    size_t emitted = 0;
    const auto try_send = [&](const TcpSegment& seg) -> bool {
        if (!sink.on_segment(seg)) {
            blocked = true;
            return false;
        }
        if (seg.flags.ack && !seg.flags.rst) {
            commit_ack_sent(connection, seg);
        }
        ++emitted;
        return true;
    };

    // 1. 主动握手 SYN / 被动握手 SYN+ACK 首次发射
    if (emitted < quota && (connection.pending_syn || connection.pending_syn_ack)) {
        if (connection.state != TcpState::kSynSent && connection.state != TcpState::kSynReceived) {
            connection.pending_syn = false;
            connection.pending_syn_ack = false;
        } else {
            const TcpFlags flags{.syn = true, .ack = connection.pending_syn_ack};
            const auto seg = build_segment(connection, connection.send_next, flags, {});
            if (!try_send(seg)) {
                return emitted;
            }
            connection.pending_syn = false;
            connection.pending_syn_ack = false;
            connection.flight.emplace_back(detail::TcpTransmission{connection.send_next, flags, {}, m_now});
            connection.send_next += 1;
            if (connection.rto_at == detail::kNoDeadline) {
                connection.rto_at = m_now + connection.rto;
            }
        }
    }

    // 2. 零窗口持续探测（Persist Probe）
    if (emitted < quota && connection.pending_persist_probe) {
        if (!connection.flight.empty()) {
            auto& first = connection.flight.front();
            auto flags = first.flags;
            const bool whole = first.seq_len() <= 1;
            flags.fin &= whole;
            flags.psh &= whole;
            TcpPayload probe = whole ? first.payload : first.payload.slice(0, 1);
            const auto seg = build_segment(connection, first.sequence, flags, probe);
            if (!try_send(seg)) {
                return emitted;
            }
            first.retransmitted = true;
            first.retransmitted_seq = connection.send_next;
        } else if (!connection.pending.empty()) {
            auto& first = connection.pending.front();
            auto probe = first.slice(0, 1);
            const auto seg = build_segment(connection, connection.send_next, {.ack = true}, probe);
            if (!try_send(seg)) {
                return emitted;
            }
            if (first.size() == 1) {
                connection.pending.pop_front();
            } else {
                first = first.slice(1);
            }
            connection.flight.emplace_back(detail::TcpTransmission{
                connection.send_next, {.ack = true}, std::move(probe), m_now});
            connection.send_next += 1;
            connection.rto_at = detail::kNoDeadline;
        } else {
            const auto seg = build_segment(connection, connection.send_unacknowledged - 1, {.ack = true}, {});
            if (!try_send(seg)) {
                return emitted;
            }
        }
        connection.pending_persist_probe = false;
    }

    // 3. 保活探测（Keepalive Probe）
    if (emitted < quota && connection.pending_keepalive_probe) {
        const auto seg = build_segment(connection, connection.send_unacknowledged - 1, {.ack = true}, {});
        if (!try_send(seg)) {
            return emitted;
        }
        connection.pending_keepalive_probe = false;
    }

    // 4. 记分牌丢失段重传（RFC 6675 SACK Pipe / RTO 后跳过已 SACK 段）
    if (emitted < quota && connection.lost_bytes > 0 &&
        connection.state != TcpState::kTimeWait) {
        const bool handshake = connection.state == TcpState::kSynSent || connection.state == TcpState::kSynReceived;
        const uint32_t window = handshake ? std::numeric_limits<uint32_t>::max() : effective_send_window(connection);
        for (auto it = connection.flight.begin(); it != connection.flight.end(); ++it) {
            if (emitted >= quota) {
                break;
            }
            if (!it->lost || it->sacked) {
                continue;
            }
            const uint32_t pipe = compute_pipe(connection);
            const bool snd_una_fast_retransmit =
                !handshake && it->sequence == connection.send_unacknowledged && connection.send_window > 0;
            if (!handshake && pipe >= window && !snd_una_fast_retransmit) {
                break;
            }
            const uint32_t seq_len = it->seq_len();
            const uint32_t allow = handshake
                ? seq_len
                : (snd_una_fast_retransmit
                       ? std::max<uint32_t>(window > pipe ? window - pipe : 0,
                                            std::min<uint32_t>(seq_len, connection.send_window))
                       : std::max<uint32_t>(1, window > pipe ? window - pipe : 0));
            if (!handshake && window == 0) {
                break;
            }
            const uint16_t eff_mss = static_cast<uint16_t>(
                std::max<uint32_t>(1, std::min<uint32_t>(connection.send_mss,
                                                         m_config.mtu - (connection.timestamps ? 52 : 40))));
            if (allow < seq_len && !handshake && !it->payload.empty()) {
                // 窗口不足以重传整段且当前无在途数据时，先发可容纳前缀并将未发后缀拆留在 flight 保持 lost=true。
                if (pipe > 0) {
                    break;
                }
                const uint32_t part_len = std::min<uint32_t>(allow, static_cast<uint32_t>(it->payload.size()));
                auto flags = it->flags;
                flags.fin = false;
                flags.psh = false;
                const uint16_t retransmit_gso = part_len > eff_mss ? eff_mss : uint16_t{0};
                const auto seg = build_segment(connection, it->sequence, flags,
                                               it->payload.slice(0, part_len), retransmit_gso);
                if (!try_send(seg)) {
                    return emitted;
                }
                TcpFlags suffix_flags = it->flags;
                suffix_flags.syn = false;
                detail::TcpTransmission suffix{
                    .sequence = it->sequence + part_len,
                    .flags = suffix_flags,
                    .payload = part_len < it->payload.size() ? it->payload.slice(part_len) : TcpPayload{},
                    .sent_at = it->sent_at,
                    .retransmitted_seq = it->retransmitted_seq,
                    .retransmitted = it->retransmitted,
                    .sacked = false,
                    .lost = true,
                };
                it->flags = flags;
                it->payload = it->payload.slice(0, part_len);
                it->retransmitted = true;
                it->retransmitted_seq = connection.send_next;
                it->lost = false;
                connection.lost_bytes -= std::min(connection.lost_bytes, part_len);
                connection.flight.insert(it + 1, std::move(suffix));
                if (connection.rto_at == detail::kNoDeadline) {
                    connection.rto_at = m_now + connection.rto;
                }
                break;
            }
            const uint16_t retransmit_gso = it->payload.size() > eff_mss ? eff_mss : uint16_t{0};
            const auto seg = build_segment(connection, it->sequence, it->flags, it->payload, retransmit_gso);
            if (!try_send(seg)) {
                return emitted;
            }
            it->retransmitted = true;
            it->retransmitted_seq = connection.send_next;
            it->lost = false;
            connection.lost_bytes -= std::min(connection.lost_bytes, seq_len);
            if (connection.rto_at == detail::kNoDeadline) {
                connection.rto_at = m_now + connection.rto;
            }
        }
    }

    // 5. Tail Loss Probe（TLP）：重发最末一个未确认数据段探测尾包丢失
    if (emitted < quota && connection.pending_tlp_probe) {
        if (!connection.flight.empty() && connection.send_window > 0) {
            auto& tail = connection.flight.back();
            const uint16_t eff_mss = static_cast<uint16_t>(
                std::max<uint32_t>(1, std::min<uint32_t>(connection.send_mss,
                                                         m_config.mtu - (connection.timestamps ? 52 : 40))));
            const uint16_t tlp_gso = tail.payload.size() > eff_mss ? eff_mss : uint16_t{0};
            const auto seg = build_segment(connection, tail.sequence, tail.flags, tail.payload, tlp_gso);
            if (!try_send(seg)) {
                return emitted;
            }
            tail.retransmitted = true;
            tail.retransmitted_seq = connection.send_next;
        }
        connection.pending_tlp_probe = false;
    }

    // 5b. 存在乱序片段待回报 SACK 块时，优先于新数据发送纯 SACK ACK，防止数据段无 SACK 捎带吞没 SACK 反馈
    if (emitted < quota && connection.pending_ack && connection.sack && !connection.out_of_order.empty()) {
        const auto seg = build_segment(connection, connection.send_next, {.ack = true}, {});
        if (!try_send(seg)) {
            return emitted;
        }
    }

    // 6. 新数据发送（支持 Nagle 与硬件 TSO 超大段）及延迟 FIN
    if (emitted < quota && can_send(connection.state) && connection.lost_bytes == 0 &&
        connection.send_window > 0) {
        const uint32_t window = effective_send_window(connection);
        while (emitted < quota && !connection.pending.empty()) {
            const uint32_t pipe = compute_pipe(connection);
            if (pipe >= window) {
                break;
            }
            const uint32_t avail_window = window - pipe;
            TcpPayload payload;
            uint32_t seg_size = 0;
            bool psh = false;
            uint16_t gso_mss = 0;
            if (!prepare_next_new_segment(connection, avail_window, payload, seg_size, psh, gso_mss)) {
                break;
            }
            const TcpFlags flags{.psh = psh, .ack = true};
            const auto seg = build_segment(connection, connection.send_next, flags, std::move(payload), gso_mss);
            if (!try_send(seg)) {
                // 失败时不修改 pending / flight / send_next，保持完全无损重试。
                return emitted;
            }
            commit_new_segment(connection, flags, seg_size, gso_mss);
        }

        if (emitted < quota && connection.shutdown && connection.pending.empty() &&
            compute_pipe(connection) < window) {
            const TcpFlags flags{.fin = true, .ack = true};
            const auto seg = build_segment(connection, connection.send_next, flags, {});
            if (!try_send(seg)) {
                return emitted;
            }
            connection.state = connection.state == TcpState::kEstablished ? TcpState::kFinWait1 : TcpState::kLastAck;
            connection.keepalive_at = detail::kNoDeadline;
            connection.flight.emplace_back(detail::TcpTransmission{connection.send_next, flags, {}, m_now});
            connection.send_next += 1;
            if (connection.rto_at == detail::kNoDeadline) {
                connection.rto_at = m_now + connection.rto;
            }
        }
    }

    // 7. 若仍有未捎带的纯 ACK / 窗口更新，单独发射纯 ACK
    if (emitted < quota && connection.pending_ack) {
        const auto seg = build_segment(connection, connection.send_next, {.ack = true}, {});
        if (!try_send(seg)) {
            return emitted;
        }
    }

    // 检查是否因配额耗尽仍有剩余工作需继续排入下轮调度
    if (connection.pending_syn || connection.pending_syn_ack || connection.pending_ack ||
        connection.pending_persist_probe || connection.pending_keepalive_probe || connection.pending_tlp_probe) {
        has_more = true;
    } else if (connection.lost_bytes > 0 && connection.send_window > 0 &&
               compute_pipe(connection) < effective_send_window(connection)) {
        has_more = true;
    } else if (can_send(connection.state) && connection.lost_bytes == 0 && connection.send_window > 0 &&
               compute_pipe(connection) < effective_send_window(connection) &&
               (!connection.pending.empty() || connection.shutdown)) {
        // 避免 Nagle 故意暂缓时无意义自旋：仅当非 Nagle 阻塞或已 shutdown 或满 MSS 时继续排队。
        const uint32_t mss = std::min<uint32_t>(connection.send_mss, m_config.mtu - (connection.timestamps ? 52 : 40));
        const uint32_t unsent = connection.send_buffered - (connection.send_next - connection.send_unacknowledged);
        const uint32_t avail = effective_send_window(connection) - compute_pipe(connection);
        const bool nagle_hold = m_config.nagle && !connection.shutdown && compute_pipe(connection) > 0 &&
                                std::min(unsent, avail) < mss && avail >= mss;
        if (!nagle_hold && (unsent > 0 || (connection.shutdown && connection.pending.empty()))) {
            has_more = true;
        }
    }
    return emitted;
}

} // namespace galay::tcp

#endif
