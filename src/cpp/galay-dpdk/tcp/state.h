/** @file state.h
 *  @brief TCP 状态、连接句柄与控制块。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 连接状态由所属工作线程独占。
 */
#ifndef GALAY_DPDK_TCP_STATE_H
#define GALAY_DPDK_TCP_STATE_H

#include "congestion.h"
#include "segment.h"
#include "timer_wheel.h"

#include <deque>

namespace galay::dpdk::tcp {

enum class TcpState : uint8_t {
    kSynSent, kSynReceived, kEstablished, kFinWait1, kFinWait2, kCloseWait, kClosing, kLastAck, kTimeWait,
};

enum class TcpErrorCode : uint8_t {
    kNone, kInvalidConfig, kInvalidAddress, kAddressInUse, kCapacity, kNoConnection, kInvalidState,
    kWouldBlock, kInvalidCount, kReset, kTimedOut,
};

struct ConnectionId {
    TcpFlow flow{};
    uint64_t generation = 0;
    bool operator==(const ConnectionId&) const noexcept = default;
};

struct ConnectionInfo {
    TcpState state;
    uint32_t send_window;
    uint32_t congestion_window;
    uint32_t receive_window;
    uint32_t send_buffered;
    uint32_t receive_buffered;
    uint32_t retransmission_timeout_ms;
    bool timestamps;
    bool sack;
};

namespace detail {

struct TcpTransmission {
    uint32_t sequence;
    TcpFlags flags;
    TcpPayload payload;
    uint64_t sent_at;
    bool retransmitted = false;
    bool sacked = false;
    uint32_t end() const noexcept { return sequence + static_cast<uint32_t>(payload.size()) + flags.syn + flags.fin; }
};

struct TcpFragment {
    uint32_t sequence;
    TcpPayload payload;
    uint32_t end() const noexcept { return sequence + static_cast<uint32_t>(payload.size()); }
};

struct TcpControlBlock {
    ConnectionId id;
    TcpState state = TcpState::kSynSent;
    bool passive = false;
    bool peer_closed = false;
    bool shutdown = false;
    bool timestamps = false;
    bool sack = false;
    bool window_scaling = false;
    uint8_t send_scale = 0;
    uint8_t receive_scale = 0;
    uint16_t send_mss = 536;
    uint32_t send_unacknowledged = 0;
    uint32_t send_next = 0;
    uint32_t send_window = 0;
    uint32_t window_sequence = 0;
    uint32_t window_ack = 0;
    uint32_t receive_next = 0;
    uint32_t last_ack_sent = 0;
    uint32_t last_window_sent = 0;
    uint32_t receive_buffered = 0;
    uint32_t send_buffered = 0;
    uint32_t timestamp_recent = 0;
    uint64_t timestamp_recent_at = 0;
    uint32_t sack_hint = 0;
    std::optional<uint32_t> received_fin{};
    uint8_t delayed_acks = 0;
    uint8_t retries = 0;
    uint8_t keepalive_probes = 0;
    uint32_t initial_rto = 1000;
    uint32_t rto = 1000;
    uint32_t smoothed_rtt = 0;
    uint32_t rtt_variance = 0;
    uint32_t persist = 1000;
    uint64_t rto_at = kNoDeadline;
    uint64_t ack_at = kNoDeadline;
    uint64_t keepalive_at = kNoDeadline;
    uint64_t persist_at = kNoDeadline;
    uint64_t close_at = kNoDeadline;
    NewReno congestion{};
    TimerNode timer{};
    std::deque<TcpPayload> pending;
    std::deque<TcpTransmission> flight;
    std::vector<TcpFragment> out_of_order;
};

} // namespace detail
} // namespace galay::dpdk::tcp

#endif
