/** @file checksum.h
 *  @brief Internet checksum 与 IPv4 传输层伪首部。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 校验和以主机序返回；合并的前置和须位于偶数字节边界。
 */
#ifndef GALAY_DPDK_COMMON_CHECKSUM_H
#define GALAY_DPDK_COMMON_CHECKSUM_H

#include "binary.h"

namespace galay::dpdk {

inline uint16_t internet_checksum_finish(uint32_t sum) noexcept {
    sum = (sum & 0xffff) + (sum >> 16);
    sum = (sum & 0xffff) + (sum >> 16);
    return static_cast<uint16_t>(~sum);
}

inline uint16_t internet_checksum(std::span<const std::byte> bytes, uint32_t sum = 0) noexcept {
    sum = (sum & 0xffff) + (sum >> 16);
    while (bytes.size() >= 2) {
        const size_t chunk = bytes.size() > 65536 ? 65536 : bytes.size() & ~size_t{1};
        for (size_t offset = 0; offset < chunk; offset += 2) {
            sum += read_be16(bytes, offset);
        }
        sum = (sum & 0xffff) + (sum >> 16);
        bytes = bytes.subspan(chunk);
    }
    if (!bytes.empty()) {
        sum += static_cast<uint32_t>(read_u8(bytes, 0)) << 8;
    }
    return internet_checksum_finish(sum);
}

inline uint16_t internet_checksum_replace(uint16_t checksum, uint16_t before, uint16_t after) noexcept {
    return internet_checksum_finish(static_cast<uint16_t>(~checksum) +
                                    static_cast<uint16_t>(~before) + static_cast<uint32_t>(after));
}

inline uint32_t pseudo_header_sum(std::span<const std::byte, 4> source,
                                  std::span<const std::byte, 4> destination,
                                  uint8_t protocol, uint16_t length) noexcept {
    return static_cast<uint32_t>(read_be16(source, 0)) + read_be16(source, 2) +
           read_be16(destination, 0) + read_be16(destination, 2) + protocol + length;
}

} // namespace galay::dpdk

#endif
