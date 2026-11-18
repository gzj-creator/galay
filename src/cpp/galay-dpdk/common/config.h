/** @file config.h
 *  @brief EAL、mempool 和端口配置。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 端口不静默降级调用者请求的卸载或对称 RSS。
 */
#ifndef GALAY_DPDK_COMMON_CONFIG_H
#define GALAY_DPDK_COMMON_CONFIG_H

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace galay::dpdk {

struct EalConfig {
    std::vector<std::string> arguments;
};

struct MempoolConfig {
    std::string name = "galay_dpdk";
    uint32_t capacity = 4095;
    uint16_t cache_size = 0;
    uint16_t data_room_size = 0;
    int socket_id = -1;
};

struct PortConfig {
    uint16_t port_id = 0;
    uint16_t queue_count = 1;
    uint16_t rx_descriptors = 512;
    uint16_t tx_descriptors = 512;
    uint64_t rx_offloads = 0;
    uint64_t tx_offloads = 0;
    bool require_symmetric_rss = false;
    std::vector<uint8_t> rss_key{
        0x6d, 0x5a, 0x56, 0xda, 0x25, 0x5b, 0x0e, 0xc2, 0x41, 0x67,
        0x25, 0x3d, 0x43, 0xa3, 0x8f, 0xb0, 0xd0, 0xca, 0x2b, 0xcb,
        0xae, 0x7b, 0x30, 0xb4, 0x77, 0xcb, 0x2d, 0xa3, 0x80, 0x30,
        0xf2, 0x0c, 0x6a, 0x42, 0xb7, 0x3b, 0xbe, 0xac, 0x01, 0xfa,
    };
};

} // namespace galay::dpdk

#endif
