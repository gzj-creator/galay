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

#include <cerrno>
#include <concepts>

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

/** @brief 复用入站 packet 生成 UDP 回显，交换地址和端口，保留 UDP 载荷。
 *  @param datagram 由 packet 解析出的入口视图，调用时仍须有效。
 *  @return 成功将原 mbuf 交给 TX 批次；失败保留所有权，但缓冲区可能已改写。
 *  @note 调用后不应再访问原入口视图；校验和由软件计算或按端口配置卸载。
 */
std::expected<void, DpdkError>
reply_udp(QueueContext& context, Mbuf& packet, const UdpDatagram& datagram);

/// @brief UDP 处理器契约：在队列线程内处理借用视图，可移动 packet 接管报文。
template <typename Handler>
concept UdpHandler = requires(Handler& handler, QueueContext& context, Mbuf& packet, const UdpDatagram& datagram) {
    { handler.on_udp(context, packet, datagram) } -> std::same_as<void>;
};

/// @brief 本队列的 UDP 目的端口分发器，不拥有注册的处理器。
template <UdpHandler Handler>
class UdpEndpoint {
public:
    /// @brief 注册非零本地端口；端口已绑定时返回错误，handler 必须活到解绑或本对象销毁。
    std::expected<void, DpdkError> bind(uint16_t port, Handler& handler) noexcept {
        if (port == 0 || m_handlers[port]) {
            return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, port == 0 ? EINVAL : EADDRINUSE});
        }
        m_handlers[port] = &handler;
        return {};
    }

    /// @brief 移除端口绑定；未绑定时无操作。
    void unbind(uint16_t port) noexcept { m_handlers[port] = nullptr; }

    /// @brief 按目的端口调用处理器；返回值只表示是否找到并调用了处理器。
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
