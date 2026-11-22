/** @file config.h
 *  @brief EAL、mempool 和端口配置。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 端口不静默降级调用者请求的卸载或对称 RSS。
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
    /// @brief 分配使用的 NUMA 节点；-1 表示不指定。
    int socket_id = -1;
};

/// @brief 端口的收发队列、卸载和 RSS 请求。
struct PortConfig {
    /// @brief DPDK 端口编号。
    uint16_t port_id = 0;
    /// @brief 成对配置的 RX/TX 队列数；多于一对时必须启用对称 RSS。
    uint16_t queue_count = 1;
    /// @brief 每条 RX 队列的请求描述符数，可由 PMD 调整。
    uint16_t rx_descriptors = 512;
    /// @brief 每条 TX 队列的请求描述符数，可由 PMD 调整。
    uint16_t tx_descriptors = 512;
    /// @brief 端口级 RX 卸载位掩码；不支持的请求会使启动失败。
    uint64_t rx_offloads = 0;
    /// @brief 端口级 TX 卸载位掩码；不支持的请求会使启动失败。
    uint64_t tx_offloads = 0;
};

} // namespace galay::dpdk

#endif
