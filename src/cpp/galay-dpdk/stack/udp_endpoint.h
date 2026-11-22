/** @file udp_endpoint.h
 *  @brief UDP 端口分发与原地应答。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 回调期间借用报文视图；需要保留数据时转移 mbuf，之后从持有的缓冲区重新取视图。
 */
#ifndef GALAY_DPDK_STACK_UDP_ENDPOINT_H
#define GALAY_DPDK_STACK_UDP_ENDPOINT_H

#include "../core/queue_context.h"
#include "../protocol/udp.h"

#include <algorithm>
#include <cerrno>
#include <concepts>
#include <vector>

namespace galay::dpdk::stack {

/// @brief 入口帧的链路地址及借用原始 RX 数据的 IPv4 视图。
struct Ipv4Ingress {
    MacAddress source_mac;
    MacAddress destination_mac;
    Ipv4View ip;
};

/// @brief 本地 UDP 回调的入站信息；IPv4 和 UDP 视图均借用同一报文。
struct UdpDatagram {
    Ipv4Ingress ingress;
    UdpView udp;
};

/// @brief UDP 处理器契约：在队列线程内处理借用视图，可移动 packet 接管报文。
template <typename Handler>
concept UdpHandler = requires(Handler& handler, QueueContext& context, Mbuf& packet, const UdpDatagram& datagram) {
    { handler.on_udp(context, packet, datagram) } -> std::same_as<void>;
};

/// @brief 本队列的 UDP 目的端口分发器，不拥有注册的处理器。
template <UdpHandler Handler>
class UdpEndpoint {
public:
    /// @brief 注册非零本地端口；端口已绑定时返回错误，handler 须比本端点活得更久。
    std::expected<void, DpdkError> bind(uint16_t port, Handler& handler) {
        if (port == 0 || std::ranges::find(m_handlers, port, &Binding::port) != m_handlers.end()) {
            return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, port == 0 ? EINVAL : EADDRINUSE});
        }
        m_handlers.push_back({port, &handler});
        return {};
    }

    /// @brief 按目的端口调用处理器；返回值只表示是否找到并调用了处理器。
    bool dispatch(QueueContext& context, Mbuf& packet, const UdpDatagram& datagram) {
        const auto binding = std::ranges::find(m_handlers, datagram.udp.destination_port(), &Binding::port);
        if (binding != m_handlers.end()) {
            binding->handler->on_udp(context, packet, datagram);
            return true;
        }
        return false;
    }

private:
    struct Binding {
        uint16_t port;
        Handler* handler;
    };
    std::vector<Binding> m_handlers;
};

} // namespace galay::dpdk::stack

#endif
