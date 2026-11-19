/** @file binary.h
 *  @brief 无对齐要求的网络字节序访问。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 调用方须先验证 span 的长度。
 */
#ifndef GALAY_DPDK_COMMON_BINARY_H
#define GALAY_DPDK_COMMON_BINARY_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace galay::dpdk {

/// @brief 读取指定字节偏移处的无符号值。
inline uint8_t read_u8(std::span<const std::byte> bytes, size_t offset) noexcept {
    return std::to_integer<uint8_t>(bytes[offset]);
}

/// @brief 读取 16 位网络序整数，返回主机序值。
inline uint16_t read_be16(std::span<const std::byte> bytes, size_t offset) noexcept {
    return static_cast<uint16_t>((read_u8(bytes, offset) << 8) | read_u8(bytes, offset + 1));
}

/// @brief 读取 32 位网络序整数，返回主机序值。
inline uint32_t read_be32(std::span<const std::byte> bytes, size_t offset) noexcept {
    return (static_cast<uint32_t>(read_be16(bytes, offset)) << 16) | read_be16(bytes, offset + 2);
}

/// @brief 将主机序值以 16 位网络序写入指定字节偏移。
inline void write_be16(std::span<std::byte> bytes, size_t offset, uint16_t value) noexcept {
    bytes[offset] = static_cast<std::byte>(value >> 8);
    bytes[offset + 1] = static_cast<std::byte>(value & 0xff);
}

/// @brief 将主机序值以 32 位网络序写入指定字节偏移。
inline void write_be32(std::span<std::byte> bytes, size_t offset, uint32_t value) noexcept {
    write_be16(bytes, offset, static_cast<uint16_t>(value >> 16));
    write_be16(bytes, offset + 2, static_cast<uint16_t>(value));
}

/// @brief 按原有字节顺序复制固定长度的字段，例如 MAC 地址。
template <size_t Size>
std::array<uint8_t, Size> read_octets(std::span<const std::byte> bytes, size_t offset) noexcept {
    std::array<uint8_t, Size> result;
    for (size_t index = 0; index < Size; ++index) {
        result[index] = read_u8(bytes, offset + index);
    }
    return result;
}

/// @brief 将字节序列按原有顺序写入，不转换字节序。
inline void write_octets(std::span<std::byte> bytes, size_t offset, std::span<const uint8_t> value) noexcept {
    for (size_t index = 0; index < value.size(); ++index) {
        bytes[offset + index] = static_cast<std::byte>(value[index]);
    }
}

} // namespace galay::dpdk

#endif
