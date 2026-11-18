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

struct TcpEndpointStats {
    uint64_t malformed = 0;
    uint64_t bad_checksum = 0;
    uint64_t tx_errors = 0;
    std::optional<DpdkError> last_tx_error{};
};

using TcpConnectError = std::variant<TcpErrorCode, DpdkError>;

namespace detail {
TcpPayload retain_input(Mbuf& packet, std::span<const std::byte> payload) noexcept;
std::expected<void, DpdkError> transmit_segment(QueueContext& context, stack::ArpResolver& arp,
                                                MacAddress mac, const TcpSegment& segment);
}

template <typename App>
concept TcpApplication = requires(App& app, TcpStack& stack, TcpEvent event) {
    { app.on_tcp_event(stack, std::move(event)) } -> std::same_as<void>;
};

template <TcpApplication App>
class TcpEndpoint {
public:
    TcpEndpoint(TcpStack& stack, MacAddress mac, App& app, uint64_t tsc_hz, uint64_t now_ms = 0) noexcept
        : m_stack(stack), m_mac(mac), m_app(app), m_base(rte_get_tsc_cycles()),
          m_ticks_per_ms(std::max<uint64_t>(1, tsc_hz / 1000)), m_start_ms(now_ms) {}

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

    void on_tick(QueueContext& context, stack::ArpResolver& arp) {
        advance(context);
        drain(context, arp);
    }

    const TcpEndpointStats& stats() const noexcept { return m_stats; }

private:
    struct Output {
        TcpEndpoint& endpoint;
        QueueContext& context;
        stack::ArpResolver& arp;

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

        void on_event(TcpEvent event) { endpoint.m_app.on_tcp_event(endpoint.m_stack, std::move(event)); }
    };

    void advance(QueueContext& context) {
        if (context.now_tsc() >= m_base) {
            m_stack.advance(m_start_ms + (context.now_tsc() - m_base) / m_ticks_per_ms);
        }
    }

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
