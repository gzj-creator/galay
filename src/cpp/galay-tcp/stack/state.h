/** @file state.h
 *  @brief TCP 状态与支持记分牌和背压的连接控制块。
 *  @author galay-tcp
 *  @version 2.0
 *  @details ConnectionId 使用 {slot, generation} 实现 O(1) 连接与会话数组直索引。
 */
#ifndef GALAY_TCP_STACK_STATE_H
#define GALAY_TCP_STACK_STATE_H

#include "congestion.h"
#include "segment.h"
#include "slab_pool.h"
#include "timer_wheel.h"

#include <deque>
#include <optional>
#include <string_view>
#include <vector>

namespace galay::tcp {

/// @brief 已分配控制块的 TCP 状态；已完全关闭且移除的连接不再有状态。
enum class TcpState : uint8_t {
    kSynSent, kSynReceived, kEstablished, kFinWait1, kFinWait2, kCloseWait, kClosing, kLastAck, kTimeWait,
};

/// @brief TCP 核心的配置、连接、流控和终止错误；kNone 表示无错误。
enum class TcpErrorCode : uint8_t {
    kNone, kInvalidConfig, kInvalidAddress, kAddressInUse, kCapacity, kNoConnection, kInvalidState,
    kWouldBlock, kInvalidCount, kReset, kTimedOut,
};

constexpr std::string_view tcp_error_name(TcpErrorCode code) noexcept {
    switch (code) {
    case TcpErrorCode::kNone: return "no error";
    case TcpErrorCode::kInvalidConfig: return "invalid TCP configuration";
    case TcpErrorCode::kInvalidAddress: return "invalid TCP address";
    case TcpErrorCode::kAddressInUse: return "TCP address already in use";
    case TcpErrorCode::kCapacity: return "TCP connection limit reached";
    case TcpErrorCode::kNoConnection: return "TCP connection not found";
    case TcpErrorCode::kInvalidState: return "invalid TCP state";
    case TcpErrorCode::kWouldBlock: return "TCP send buffer full";
    case TcpErrorCode::kInvalidCount: return "invalid TCP consume length";
    case TcpErrorCode::kReset: return "TCP connection reset";
    case TcpErrorCode::kTimedOut: return "TCP connection timed out";
    }
    return "unknown TCP error";
}

/// @brief 连接状态快照；窗口和缓存量以字节计，重传超时以毫秒计。
struct ConnectionInfo {
    TcpState state;
    TcpFlow flow;
    uint32_t send_window;
    uint32_t congestion_window;
    uint32_t receive_window;
    /// @brief 包含尚未发出的数据及已发出但未累计确认的数据。
    uint32_t send_buffered;
    /// @brief 已交付但应用尚未通过 consume 归还的字节数，不含乱序片段。
    uint32_t receive_buffered;
    uint32_t retransmission_timeout_ms;
    bool timestamps;
    bool sack;
};

namespace detail {

/// @brief 等待累计确认的一个发送段；支持 RFC 6675 SACK 与丢失记分牌。
struct TcpTransmission {
    uint32_t sequence = 0;
    TcpFlags flags{};
    TcpPayload payload{};
    uint64_t sent_at = 0;
    uint32_t retransmitted_seq = 0;
    bool retransmitted = false;
    bool sacked = false;
    bool lost = false;

    uint32_t end() const noexcept { return sequence + static_cast<uint32_t>(payload.size()) + flags.syn + flags.fin; }
    uint32_t seq_len() const noexcept { return static_cast<uint32_t>(payload.size()) + flags.syn + flags.fin; }
};

/// @brief 已收到但未按序交付的载荷片段；片段只占用数据字节对应的序号。
struct TcpFragment {
    uint32_t sequence = 0;
    TcpPayload payload{};

    uint32_t end() const noexcept { return sequence + static_cast<uint32_t>(payload.size()); }
};

/// @brief 预分配于 SlabPool 的连接控制块；支持侵入式 TX 队列和 TIME_WAIT 队列。
struct TcpControlBlock {
    ConnectionId id{};
    TcpFlow flow{};
    TcpState state = TcpState::kSynSent;
    bool passive = false;
    bool peer_closed = false;
    bool shutdown = false;
    bool timestamps = false;
    bool sack = false;
    bool window_scaling = false;
    bool window_advertised = false;
    uint8_t send_scale = 0;
    uint8_t receive_scale = 0;
    uint16_t send_mss = 536;

    uint32_t send_unacknowledged = 0;
    uint32_t send_next = 0;
    uint32_t sacked_bytes = 0;
    uint32_t lost_bytes = 0;
    uint32_t send_window = 0;
    uint32_t window_sequence = 0;
    uint32_t window_ack = 0;

    uint32_t receive_next = 0;
    uint32_t last_ack_sent = 0;
    uint32_t last_window_sent = 0;
    uint32_t receive_buffered = 0;
    uint32_t receive_truesize = 0;
    uint32_t ooo_bytes = 0;
    uint32_t ooo_truesize = 0;
    uint32_t send_buffered = 0;

    uint32_t timestamp_recent = 0;
    uint64_t timestamp_recent_at = 0;
    uint64_t time_wait_at = 0;
    uint32_t sack_hint = 0;
    std::optional<uint32_t> received_fin{};

    uint8_t delayed_acks = 0;
    uint8_t retries = 0;
    uint8_t keepalive_probes = 0;
    uint8_t persist_probes = 0;
    uint32_t rto = 1000;
    uint32_t smoothed_rtt = 0;
    uint32_t rtt_variance = 0;
    uint32_t persist = 1000;

    uint64_t rto_at = kNoDeadline;
    uint64_t pto_at = kNoDeadline;
    uint64_t ack_at = kNoDeadline;
    uint64_t keepalive_at = kNoDeadline;
    uint64_t persist_at = kNoDeadline;
    uint64_t close_at = kNoDeadline;

    CongestionControl congestion{};
    TimerNode timer{};

    // 拉模式背压与控制帧挂起标志
    bool in_tx_queue = false;
    uint32_t tx_next = kInvalidSlot;
    bool pending_syn = false;
    bool pending_syn_ack = false;
    bool pending_ack = false;
    bool pending_persist_probe = false;
    bool pending_keepalive_probe = false;
    bool pending_tlp_probe = false;
    bool rx_burst_ack_needed = false;
    bool in_rx_dirty_list = false;
    uint32_t rx_dirty_index = kInvalidSlot;
    bool ack_progressed_in_burst = false;

    // 侵入式 O(1) TIME_WAIT FIFO 双向链表
    uint32_t tw_prev = kInvalidSlot;
    uint32_t tw_next = kInvalidSlot;

    std::deque<TcpPayload> pending;
    std::deque<TcpTransmission> flight;
    std::vector<TcpFragment> out_of_order;

    void reset() noexcept {
        id = {};
        flow = {};
        state = TcpState::kSynSent;
        passive = false;
        peer_closed = false;
        shutdown = false;
        timestamps = false;
        sack = false;
        window_scaling = false;
        window_advertised = false;
        send_scale = 0;
        receive_scale = 0;
        send_mss = 536;

        send_unacknowledged = 0;
        send_next = 0;
        sacked_bytes = 0;
        lost_bytes = 0;
        send_window = 0;
        window_sequence = 0;
        window_ack = 0;

        receive_next = 0;
        last_ack_sent = 0;
        last_window_sent = 0;
        receive_buffered = 0;
        receive_truesize = 0;
        ooo_bytes = 0;
        ooo_truesize = 0;
        send_buffered = 0;

        timestamp_recent = 0;
        timestamp_recent_at = 0;
        time_wait_at = 0;
        sack_hint = 0;
        received_fin.reset();

        delayed_acks = 0;
        retries = 0;
        keepalive_probes = 0;
        persist_probes = 0;
        rto = 1000;
        smoothed_rtt = 0;
        rtt_variance = 0;
        persist = 1000;

        rto_at = kNoDeadline;
        pto_at = kNoDeadline;
        ack_at = kNoDeadline;
        keepalive_at = kNoDeadline;
        persist_at = kNoDeadline;
        close_at = kNoDeadline;

        congestion = CongestionControl{};
        timer = TimerNode{};

        in_tx_queue = false;
        tx_next = kInvalidSlot;
        pending_syn = false;
        pending_syn_ack = false;
        pending_ack = false;
        pending_persist_probe = false;
        pending_keepalive_probe = false;
        pending_tlp_probe = false;
        rx_burst_ack_needed = false;
        in_rx_dirty_list = false;
        rx_dirty_index = kInvalidSlot;
        ack_progressed_in_burst = false;

        tw_prev = kInvalidSlot;
        tw_next = kInvalidSlot;

        pending.clear();
        flight.clear();
        out_of_order.clear();
    }
};

} // namespace detail
} // namespace galay::tcp

#endif
