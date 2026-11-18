/** @file stack.h
 *  @brief 确定性的每线程 IPv4 TCP 协议核心。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 输入为 TCP 段和单调毫秒时钟，输出为段和应用事件。
 */
#ifndef GALAY_DPDK_TCP_STACK_H
#define GALAY_DPDK_TCP_STACK_H

#include "listener.h"
#include "state.h"

#include <concepts>
#include <unordered_map>
#include <variant>

namespace galay::dpdk::tcp {

enum class TcpEventType : uint8_t { kConnected, kData, kWritable, kPeerClosed, kClosed, kError };

struct TcpEvent {
    TcpEventType type;
    ConnectionId connection;
    TcpPayload data{};
    TcpErrorCode error = TcpErrorCode::kNone;
};

template <typename Sink>
concept EventSink = requires(Sink& sink, TcpSegment segment, TcpEvent event) {
    { sink.on_segment(std::move(segment)) } -> std::same_as<void>;
    { sink.on_event(std::move(event)) } -> std::same_as<void>;
};

struct TcpConfig {
    Ipv4Address address{};
    std::array<uint64_t, 2> isn_secret{};
    uint16_t mtu = 1500;
    uint32_t receive_capacity = 262144;
    uint32_t send_capacity = 262144;
    uint32_t max_connections = 1024;
    uint16_t max_fragments = 128;
    uint16_t timer_slots = 1000;
    uint16_t timer_precision_ms = 1;
    uint32_t initial_rto_ms = 1000;
    uint32_t delayed_ack_ms = 40;
    uint32_t time_wait_ms = 120000;
    uint32_t fin_wait_ms = 60000;
    uint32_t keepalive_idle_ms = 0;
    uint32_t keepalive_interval_ms = 75000;
    uint8_t keepalive_probes = 9;
    uint8_t retransmission_limit = 8;
    bool window_scale = true;
    bool timestamps = true;
    bool sack = true;
    bool nagle = true;
};

class TcpStack {
public:
    static std::expected<TcpStack, TcpErrorCode> create(const TcpConfig& config, uint64_t now_ms = 0);
    TcpStack(TcpStack&&) noexcept = default;
    TcpStack& operator=(TcpStack&&) = delete;

    const TcpConfig& config() const noexcept { return m_config; }
    std::expected<void, TcpErrorCode> listen(TcpListener listener);
    bool unlisten(uint16_t port) noexcept;
    bool port_available(Ipv4Address remote, uint16_t remote_port, uint16_t local_port) const noexcept;
    std::expected<ConnectionId, TcpErrorCode> connect(Ipv4Address remote, uint16_t remote_port, uint16_t local_port);
    std::expected<size_t, TcpErrorCode> send(ConnectionId id, std::span<const std::byte> bytes);
    std::expected<size_t, TcpErrorCode> send(ConnectionId id, const TcpPayload& bytes);
    std::expected<void, TcpErrorCode> consume(ConnectionId id, size_t length);
    std::expected<void, TcpErrorCode> shutdown_write(ConnectionId id);
    std::expected<void, TcpErrorCode> reset(ConnectionId id);

    void input(TcpSegment segment);
    void advance(uint64_t now_ms);

    size_t connection_count() const noexcept { return m_connections.size(); }
    std::optional<ConnectionInfo> connection_info(ConnectionId id) const noexcept;

    template <EventSink Sink>
    void drain(Sink& sink) {
        if (m_draining) {
            return;
        }
        m_draining = true;
        for (size_t index = 0; index < m_actions.size(); ++index) {
            auto action = std::move(m_actions[index]);
            if (auto* segment = std::get_if<TcpSegment>(&action)) {
                sink.on_segment(std::move(*segment));
            } else if (auto* event = std::get_if<TcpEvent>(&action)) {
                sink.on_event(std::move(*event));
            }
        }
        m_actions.clear();
        m_draining = false;
    }

private:
    struct ListenerState {
        uint32_t backlog;
        uint32_t half_open = 0;
    };
    struct FlowHash {
        std::array<uint64_t, 2> secret;
        size_t operator()(const TcpFlow& flow) const noexcept;
    };

    using Control = detail::TcpControlBlock;
    using Action = std::variant<TcpSegment, TcpEvent>;

    TcpStack(const TcpConfig& config, uint64_t now_ms);
    Control& add_connection(const TcpFlow& flow);
    Control* find(ConnectionId id) noexcept;
    const Control* find(ConnectionId id) const noexcept;
    void remove(Control& connection, TcpErrorCode error = TcpErrorCode::kNone);
    void event(Control& connection, TcpEventType type, TcpPayload payload = {}, TcpErrorCode error = TcpErrorCode::kNone);
    void emit(Control& connection, uint32_t sequence, TcpFlags flags, const TcpPayload& payload = {});
    void send_ack(Control& connection);
    void send_reset(const TcpSegment& segment);
    void send_tracked(Control& connection, TcpFlags flags, TcpPayload payload = {});
    void retransmit(Control& connection, bool select_unsacked);
    uint32_t receive_window(const Control& connection) const noexcept;
    uint32_t initial_sequence(const TcpFlow& flow) const noexcept;
    void negotiate(Control& connection, const TcpSegment& segment);
    void established(Control& connection);
    void receive_new_connection(const TcpSegment& segment);
    void receive_syn_sent(Control& connection, const TcpSegment& segment);
    bool acknowledge(Control& connection, const TcpSegment& segment);
    bool acceptable(const Control& connection, const TcpSegment& segment) const noexcept;
    void receive_data(Control& connection, TcpSegment& segment);
    void receive_fin(Control& connection);
    void deliver(Control& connection, TcpPayload payload);
    void pump(Control& connection);
    void refresh_timer(Control& connection);
    void handle_timeout(Control& connection);
    void enter_time_wait(Control& connection);
    void update_rtt(Control& connection, uint64_t elapsed);
    bool update_sack(Control& connection, const TcpSegment& segment);

    TcpConfig m_config;
    uint64_t m_now;
    uint64_t m_generation = 0;
    detail::TimerWheel m_timers;
    std::unordered_map<TcpFlow, Control, FlowHash> m_connections;
    std::unordered_map<uint16_t, ListenerState> m_listeners;
    std::vector<Action> m_actions;
    std::vector<void*> m_due;
    bool m_draining = false;
};

} // namespace galay::dpdk::tcp

#endif
