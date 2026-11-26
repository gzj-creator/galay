/** @file config.h
 *  @brief EAL、mempool 和端口配置。
 *  @author galay-dpdk
 *  @version 2.0
 *  @details 支持硬件卸载自动协商、MTU 校验、NUMA 对齐与物理口链路等待。
 */
#ifndef GALAY_DPDK_COMMON_CONFIG_H
#define GALAY_DPDK_COMMON_CONFIG_H

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace galay::dpdk {

/// @brief 交给 EAL 的命令行选项；程序名由 Eal::init 补入。
struct EalConfig {
    std::vector<std::string> arguments;
};

/// @brief mbuf 池的容量、缓存和 NUMA 放置配置。
struct MempoolConfig {
    /// @brief DPDK 报文池名称，须与当前进程中的其他池区分。
    std::string name = "galay_dpdk";
    /// @brief 池中的 mbuf 数量。
    uint32_t capacity = 4095;
    /// @brief 每个 lcore 的缓存容量；默认取 256 和池容量四分之一中较小者，0 关闭。
    std::optional<uint16_t> cache_size{};
    /// @brief 每个 mbuf 的数据区字节数（含 headroom）；0 使用 DPDK 默认值。
    uint16_t data_room_size = 0;
    /// @brief 分配使用的 NUMA 节点；-1 表示 SOCKET_ID_ANY。
    int socket_id = -1;
};

/// @brief 端口的收发队列、MTU、硬件卸载、对称 RSS 与链路等待配置。
struct PortConfig {
    /// @brief DPDK 端口编号。
    uint16_t port_id = 0;
    /// @brief 成对配置的 RX/TX 队列数；多于一对时必须启用对称 RSS。
    uint16_t queue_count = 1;
    /// @brief IPv4 链路 MTU（不含二层头）；须位于设备支持的 [576, max_mtu] 范围内。
    uint16_t mtu = 1500;
    /// @brief 每条 RX 队列的请求描述符数，可由 PMD 调整。
    uint16_t rx_descriptors = 1024;
    /// @brief 每条 TX 队列的请求描述符数，可由 PMD 调整。
    uint16_t tx_descriptors = 1024;
    /// @brief 显式请求的端口级 RX 卸载位掩码；不支持的请求会使启动失败。
    uint64_t rx_offloads = 0;
    /// @brief 显式请求的端口级 TX 卸载位掩码；不支持的请求会使启动失败。
    uint64_t tx_offloads = 0;
    /// @brief 自动探测并启用设备支持的 IPv4/UDP/TCP 校验和、多段发送与 TCP TSO。
    bool auto_offloads = true;
    /// @brief 启动后等待物理链路 Link Up 的最长毫秒数；0 表示不等待。
    uint32_t link_wait_ms = 0;
};

} // namespace galay::dpdk

#endif
