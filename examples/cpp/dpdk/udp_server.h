#ifndef GALAY_DPDK_EXAMPLE_UDP_SERVER_H
#define GALAY_DPDK_EXAMPLE_UDP_SERVER_H

#include "udp_echo.h"

namespace galay::dpdk::example {

struct UdpEchoEndpoint {
    uint64_t errors = 0;

    void on_udp(QueueContext& context, Mbuf& packet, const stack::UdpDatagram& datagram) {
        if (!stack::reply_udp(context, packet, datagram)) {
            ++errors;
        }
    }
};

inline int run_udp_server() {
    UdpEchoEndpoint handler;
    stack::UdpEndpoint<UdpEchoEndpoint> endpoint;
    const auto bound = endpoint.bind(kEchoPort, handler);
    if (!bound) {
        return example_error(bound.error());
    }
    stack::Ipv4Router router{kLocalIp, kLocalMac, rte_get_tsc_hz(), &endpoint};
    return run_udp_echo(router);
}

} // namespace galay::dpdk::example

#endif
