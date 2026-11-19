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

/// @brief 将未取反的累加和折叠到 16 位，再取反得到校验和。
inline uint16_t internet_checksum_finish(uint32_t sum) noexcept {
    sum = (sum & 0xffff) + (sum >> 16);
    sum = (sum & 0xffff) + (sum >> 16);
    return static_cast<uint16_t>(~sum);
}

/** @brief 按网络序的 16 位字计算校验和，奇数长度的末字节视作高字节。
 *  @param bytes 待校验的数据。
 *  @param sum 偶数字节前缀（如 IPv4 伪首部）的未取反累加和。
 *  @return 主机序校验和；若输入包含正确的校验和字段，结果为 0。
 */
inline uint16_t internet_checksum(std::span<const std::byte> bytes, uint32_t sum = 0) noexcept {
    sum = (sum & 0xffff) + (sum >> 16);
    while (bytes.size() >= 2) {
        // 分块折叠进位，避免长缓冲区的 32 位累加和溢出。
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

/// @brief 替换一个 16 位字后增量更新校验和；所有参数均为主机序。
inline uint16_t internet_checksum_replace(uint16_t checksum, uint16_t before, uint16_t after) noexcept {
    return internet_checksum_finish(static_cast<uint16_t>(~checksum) +
                                    static_cast<uint16_t>(~before) + static_cast<uint32_t>(after));
}

/** @brief 累加 IPv4 传输层伪首部，不取反。
 *  @param source 源地址的 4 个线路字节。
 *  @param destination 目的地址的 4 个线路字节。
 *  @param protocol IPv4 协议号。
 *  @param length 传输层头部和载荷的总字节数，主机序。
 */
inline uint32_t pseudo_header_sum(std::span<const std::byte, 4> source,
                                  std::span<const std::byte, 4> destination,
                                  uint8_t protocol, uint16_t length) noexcept {
    return static_cast<uint32_t>(read_be16(source, 0)) + read_be16(source, 2) +
           read_be16(destination, 0) + read_be16(destination, 2) + protocol + length;
}

} // namespace galay::dpdk

#endif
