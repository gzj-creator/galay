/** @file endpoint.h
 *  @brief 将 TCP 协议核心接入 DPDK IPv4 收发。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 从 RX mbuf 保留数据；输出帧通过本队列 ARP 解析。
 */
#ifndef GALAY_DPDK_TCP_ENDPOINT_H
#define GALAY_DPDK_TCP_ENDPOINT_H

#include "rss.h"
#include "../stack/ipv4_router.h"

#include <algorithm>
#include <rte_cycles.h>

namespace galay::dpdk::tcp {

/// @brief 本队列的 TCP 端点收发计数；PollLoop 最后提交时的丢包查看 QueueContext::stats()。
struct TcpEndpointStats {
    /// @brief TCP 结构解析失败的报文数，不含校验失败。
    uint64_t malformed = 0;
    uint64_t bad_checksum = 0;
    /// @brief TCP 输出失败次数，以及端点提前 flush 时 PMD 未接受的报文数。
    uint64_t tx_errors = 0;
    /// @brief 最近一次有具体错误码的 TCP 输出错误；批量提交丢弃不更新此字段。
    std::optional<DpdkError> last_tx_error{};
};

/// @brief 主动连接失败原因：TCP 核心错误，或 DPDK/RSS 源端口选择错误。
using TcpConnectError = std::variant<TcpErrorCode, DpdkError>;

namespace detail {
/// @brief 载荷非空时将原始 RX 引用从 packet 转入 TcpPayload；空载荷不移动 packet。
TcpPayload retain_input(Mbuf& packet, std::span<const std::byte> payload) noexcept;
/// @brief 将段序列化到新 mbuf，再交给本队列的 ARP 解析和发送路径。
std::expected<void, DpdkError> transmit_segment(QueueContext& context, stack::ArpResolver& arp,
                                                MacAddress mac, const TcpSegment& segment);
}

/// @brief 应用回调契约：在队列线程接收事件，可通过传入的核心操作对应连接。
template <typename App>
concept TcpApplication = requires(App& app, TcpStack& stack, TcpEvent event) {
    { app.on_tcp_event(stack, std::move(event)) } -> std::same_as<void>;
};

/** @brief 将单队列 TCP 核心连接到 IPv4 分发、TSC 时钟和 mbuf 收发。
 *  @details RX 数据可保留原始 mbuf 引用；TX 将载荷复制到新的 mbuf，不提供原地零拷贝发送。
 *  应用保留的 RX 载荷引用必须在报文池关闭前释放。
 */
template <TcpApplication App>
class TcpEndpoint {
public:
    /** @brief 借用 stack 和 app，记录 TSC 起点。
     *  @param tsc_hz 每秒 TSC 周期数，用于转换为 TCP 核心的毫秒时钟。
     *  @param now_ms TSC 起点对应的时间，与 stack 当前毫秒时间使用同一基准。
     *  @note stack 和 app 必须比本端点活得更久；调用均在所属队列线程进行。
     */
    TcpEndpoint(TcpStack& stack, MacAddress mac, App& app, uint64_t tsc_hz, uint64_t now_ms = 0) noexcept
        : m_stack(stack), m_mac(mac), m_app(app), m_base(rte_get_tsc_cycles()),
          m_ticks_per_ms(std::max<uint64_t>(1, tsc_hz / 1000)), m_start_ms(now_ms) {}

    /** @brief 为当前队列选择源端口并启动主动握手；entropy 影响临时端口范围的扫描起点。
     *  @return 成功返回待握手的句柄，失败区分源端口选择错误和 TCP 核心错误。
     *  @note queue_id 须对应驱动本端点的 RX/TX 队列；SYN 由后续轮询的输出路径送出。
     */
    std::expected<ConnectionId, TcpConnectError> connect(const Port& port, uint16_t queue_id,
            Ipv4Address remote, uint16_t remote_port, uint32_t entropy, EphemeralPorts range = {}) {
        const auto local = select_source_port(m_stack, port, queue_id, remote, remote_port, entropy, range);
        if (!local) {
            return std::unexpected(TcpConnectError{local.error()});
        }
        const auto connected = m_stack.connect(remote, remote_port, *local);
        if (!connected) {
            return std::unexpected(TcpConnectError{connected.error()});
        }
        return *connected;
    }

    /// @brief 验证入站 TCP 段，推进核心并交付输出；非空载荷可能接管 packet 的原始引用。
    void on_tcp(QueueContext& context, Mbuf& packet, const stack::Ipv4Ingress& ingress, stack::ArpResolver& arp) {
        const auto status = packet.l4_checksum();
        if (status == ChecksumStatus::kBad) {
            ++m_stats.bad_checksum;
            return;
        }
        const auto wire = parse_tcp(ingress.ip.payload(), ingress.ip.source(), ingress.ip.destination(),
                                    status == ChecksumStatus::kGood);
        if (!wire) {
            if (wire.error().code() == ParseErrorCode::kBadChecksum) {
                ++m_stats.bad_checksum;
            } else {
                ++m_stats.malformed;
            }
            return;
        }
        advance(context);
        m_stack.input(decode_segment(ingress.ip, *wire, detail::retain_input(packet, wire->payload())));
        drain(context, arp);
    }

    /// @brief 使用队列的 TSC 快照推进 TCP 定时器，并交付核心积压的段和事件。
    void on_tick(QueueContext& context, stack::ArpResolver& arp) {
        advance(context);
        drain(context, arp);
    }

    /// @brief 借用端点的累计统计，仅由所属队列线程读取。
    const TcpEndpointStats& stats() const noexcept { return m_stats; }

private:
    struct Output {
        TcpEndpoint& endpoint;
        QueueContext& context;
        stack::ArpResolver& arp;

        /// @brief TX 批次满时先提交，再发送该段并记录丢包数或构造、入队错误。
        void on_segment(TcpSegment segment) {
            if (context.tx_is_full()) {
                endpoint.m_stats.tx_errors += context.flush().dropped;
            }
            const auto sent = detail::transmit_segment(context, arp, endpoint.m_mac, segment);
            if (!sent) {
                ++endpoint.m_stats.tx_errors;
                endpoint.m_stats.last_tx_error = sent.error();
            }
        }

        /// @brief 将连接事件及其载荷移交给应用，应用可通过同一个 TCP 核心响应。
        void on_event(TcpEvent event) { endpoint.m_app.on_tcp_event(endpoint.m_stack, std::move(event)); }
    };

    /// @brief 将队列时间快照换算为 TCP 毫秒时钟；早于端点起点的快照不推进。
    void advance(QueueContext& context) {
        if (context.now_tsc() >= m_base) {
            m_stack.advance(m_start_ms + (context.now_tsc() - m_base) / m_ticks_per_ms);
        }
    }

    /// @brief 通过当前队列派发 TCP 核心积累的出站段和应用事件。
    void drain(QueueContext& context, stack::ArpResolver& arp) {
        Output output{*this, context, arp};
        m_stack.drain(output);
    }

    TcpStack& m_stack;
    MacAddress m_mac;
    App& m_app;
    uint64_t m_base;
    uint64_t m_ticks_per_ms;
    uint64_t m_start_ms;
    TcpEndpointStats m_stats{};
};

} // namespace galay::dpdk::tcp

#endif
