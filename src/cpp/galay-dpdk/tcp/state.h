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
#include <string_view>

namespace galay::dpdk::tcp {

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

/// @brief 队列内连接句柄；代次区分四元组相同的不同连接实例。
struct ConnectionId {
    TcpFlow flow{};
    uint64_t generation = 0;
    /// @brief 同时比较四元组和连接代次，避免把重用四元组的连接视作同一个实例。
    bool operator==(const ConnectionId&) const noexcept = default;
};

/// @brief 连接状态快照；窗口和缓存量以字节计，重传超时以毫秒计。
struct ConnectionInfo {
    TcpState state;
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

/// @brief 等待累计确认的一个发送段；保留载荷以供重传。
struct TcpTransmission {
    uint32_t sequence;
    TcpFlags flags;
    TcpPayload payload;
    uint64_t sent_at;
    bool retransmitted = false;
    bool sacked = false;
    /// @brief 返回段的右开序号边界，SYN 和 FIN 各占一个序号。
    uint32_t end() const noexcept { return sequence + static_cast<uint32_t>(payload.size()) + flags.syn + flags.fin; }
};

/// @brief 已收到但未按序交付的载荷片段；片段只占用数据字节对应的序号。
struct TcpFragment {
    uint32_t sequence;
    TcpPayload payload;
    /// @brief 返回载荷末尾的右开序号边界，按 32 位序号空间回绕。
    uint32_t end() const noexcept { return sequence + static_cast<uint32_t>(payload.size()); }
};

/// @brief 一个连接的协议状态；定时器引用该对象，移除连接前须先摘除定时节点。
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
    /// @brief 超时后尚待重发的序号数，覆盖 send_next 之前的连续尾部。
    uint32_t retransmit_remaining = 0;
    uint32_t send_window = 0;
    /// @brief 最近一次有效窗口更新对应的段序号与 ACK。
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
    /// @brief 先于缺失数据到达的 FIN 序号，按序到达该位置后才确认 FIN。
    std::optional<uint32_t> received_fin{};
    uint8_t delayed_acks = 0;
    uint8_t retries = 0;
    uint8_t keepalive_probes = 0;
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
    /// @brief 一个连接只挂一个节点，其截止时间为各类协议定时的最小值。
    TimerNode timer{};
    /// @brief 已接受、尚未首次发送的数据。
    std::deque<TcpPayload> pending;
    /// @brief 已首次发送、尚未累计确认的段，按序号保存。
    std::deque<TcpTransmission> flight;
    /// @brief 按接收序号排序且互不重叠的乱序数据，补齐缺口后按序交付。
    std::vector<TcpFragment> out_of_order;
};

} // namespace detail
} // namespace galay::dpdk::tcp

#endif
