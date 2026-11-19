/** @file listener.h
 *  @brief 每核 TCP 监听队列的配置。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details backlog 限制尚未完成握手的被动连接数。
 */
#ifndef GALAY_DPDK_TCP_LISTENER_H
#define GALAY_DPDK_TCP_LISTENER_H

#include <cstdint>

namespace galay::dpdk::tcp {

/// @brief 本队列的 TCP 监听参数；端口和半开连接上限必须非零。
struct TcpListener {
    uint16_t port = 0;
    uint32_t backlog = 128;
};

} // namespace galay::dpdk::tcp

#endif
