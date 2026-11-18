/** @file udp_endpoint.h
 *  @brief UDP 端口分发与原地应答。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 回调期间可读取视图，也可移动原始 mbuf；两者不可同时保留。
 */
#ifndef GALAY_DPDK_STACK_UDP_ENDPOINT_H
#define GALAY_DPDK_STACK_UDP_ENDPOINT_H

#include "../core/queue_context.h"
#include "../protocol/udp.h"

#include <cerrno>
#include <concepts>

namespace galay::dpdk::stack {

struct Ipv4Ingress {
    MacAddress source_mac;
    MacAddress destination_mac;
    Ipv4View ip;
};

struct UdpDatagram {
    Ipv4Ingress ingress;
    UdpView udp;
};

std::expected<void, DpdkError>
reply_udp(QueueContext& context, Mbuf& packet, const UdpDatagram& datagram);

template <typename Handler>
concept UdpHandler = requires(Handler& handler, QueueContext& context, Mbuf& packet, const UdpDatagram& datagram) {
    { handler.on_udp(context, packet, datagram) } -> std::same_as<void>;
};

template <UdpHandler Handler>
class UdpEndpoint {
public:
    std::expected<void, DpdkError> bind(uint16_t port, Handler& handler) noexcept {
        if (port == 0 || m_handlers[port]) {
            return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, port == 0 ? EINVAL : EADDRINUSE});
        }
        m_handlers[port] = &handler;
        return {};
    }

    void unbind(uint16_t port) noexcept { m_handlers[port] = nullptr; }

    bool dispatch(QueueContext& context, Mbuf& packet, const UdpDatagram& datagram) {
        if (auto* handler = m_handlers[datagram.udp.destination_port()]) {
            handler->on_udp(context, packet, datagram);
            return true;
        }
        return false;
    }

private:
    std::array<Handler*, 65536> m_handlers{};
};

} // namespace galay::dpdk::stack

#endif
