/** @file rss.h
 *  @brief 对称 IPv4 RSS 计算与主动连接源端口选择。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 使用端口读回的 RSS key 和重定向表。
 */
#ifndef GALAY_DPDK_TCP_RSS_H
#define GALAY_DPDK_TCP_RSS_H

#include "stack.h"
#include "../core/port.h"

namespace galay::dpdk::tcp {

/// @brief 主动连接可选的本地临时端口范围，首尾均包含在内。
struct EphemeralPorts {
    uint16_t first = 49152;
    uint16_t last = 65535;
};

/** @brief 用标准 Toeplitz RSS 预测四元组所在队列。
 *  @param flow 本地/远端四元组；仅使用对称密钥时交换方向不改变结果。
 *  @param key 从端口读回的 RSS 密钥，至少 16 字节。
 *  @param reta 从端口读回的队列重定向表，表项数须为非零的 2 的幂。
 *  @return 命中的队列编号；密钥或表长度不合法时返回 RSS 配置错误。
 */
std::expected<uint16_t, DpdkError> rss_queue(const TcpFlow& flow, std::span<const uint8_t> key,
                                            std::span<const uint16_t> reta) noexcept;

/** @brief 从 entropy 指定的起点循环扫描 range，选择未占用且回复会落到本队列的源端口。
 *  @details 单队列端口只检查四元组及本地端口是否可用，不计算 RSS。
 *  @return 成功返回选中的端口（不占用它）；参数错误或找不到匹配端口时返回 DpdkError。
 */
std::expected<uint16_t, DpdkError> select_source_port(const TcpStack& stack, const Port& port,
    uint16_t queue, Ipv4Address remote, uint16_t remote_port, uint32_t entropy, EphemeralPorts range = {}) noexcept;

} // namespace galay::dpdk::tcp

#endif
