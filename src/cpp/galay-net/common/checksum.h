/** @file checksum.h
 *  @brief 高速 64 位字宽 Internet checksum、分段累加器与 IPv4 传输层伪首部。
 *  @author galay-net
 *  @version 2.0
 *  @details 校验和以主机序返回；支持 8 字节字宽折叠与多段跨奇偶边界累加。
 */
#ifndef GALAY_NET_COMMON_CHECKSUM_H
#define GALAY_NET_COMMON_CHECKSUM_H

#include "binary.h"

#include <bit>
#include <cstring>

namespace galay::net {

/// @brief 将未取反的主机序累加和折叠到 16 位，不取反。
inline uint16_t internet_checksum_fold(uint64_t sum) noexcept {
    sum = (sum & 0xffffffffULL) + (sum >> 32);
    sum = (sum & 0xffffULL) + ((sum >> 16) & 0xffffULL) + (sum >> 32);
    sum = (sum & 0xffffULL) + (sum >> 16);
    return static_cast<uint16_t>(sum);
}

/// @brief 将未取反的主机序累加和折叠到 16 位，再取反得到校验和。
inline uint16_t internet_checksum_finish(uint32_t sum) noexcept {
    sum = (sum & 0xffff) + (sum >> 16);
    sum = (sum & 0xffff) + (sum >> 16);
    return static_cast<uint16_t>(~sum);
}

/** @brief 计算连续字节区的未取反 16 位主机序校验和（64 位字宽批量折叠）。
 *  @param bytes 待校验数据；奇数长度的末字节视作网络序高字节。
 *  @return 主机序未取反折叠和，可直接继续累加或交由 internet_checksum_finish 取反。
 */
inline uint32_t internet_checksum_sum(std::span<const std::byte> bytes) noexcept {
    const auto* ptr = bytes.data();
    size_t remaining = bytes.size();
    uint64_t s0 = 0;
    uint64_t s1 = 0;
    uint64_t s2 = 0;
    uint64_t s3 = 0;

    while (remaining >= 32) {
        uint64_t w0 = 0;
        uint64_t w1 = 0;
        uint64_t w2 = 0;
        uint64_t w3 = 0;
        std::memcpy(&w0, ptr, 8);
        std::memcpy(&w1, ptr + 8, 8);
        std::memcpy(&w2, ptr + 16, 8);
        std::memcpy(&w3, ptr + 24, 8);
        s0 += w0;
        s0 += s0 < w0;
        s1 += w1;
        s1 += s1 < w1;
        s2 += w2;
        s2 += s2 < w2;
        s3 += w3;
        s3 += s3 < w3;
        ptr += 32;
        remaining -= 32;
    }

    s0 += s1;
    s0 += s0 < s1;
    s2 += s3;
    s2 += s2 < s3;
    uint64_t raw_sum = s0 + s2;
    raw_sum += raw_sum < s2;
    while (remaining >= 8) {
        uint64_t w = 0;
        std::memcpy(&w, ptr, 8);
        raw_sum += w;
        raw_sum += raw_sum < w;
        ptr += 8;
        remaining -= 8;
    }
    if (remaining >= 4) {
        uint32_t w = 0;
        std::memcpy(&w, ptr, 4);
        raw_sum += w;
        raw_sum += raw_sum < w;
        ptr += 4;
        remaining -= 4;
    }
    if (remaining >= 2) {
        uint16_t w = 0;
        std::memcpy(&w, ptr, 2);
        raw_sum += w;
        raw_sum += raw_sum < w;
        ptr += 2;
        remaining -= 2;
    }
    if (remaining == 1) {
        const uint64_t tail = std::to_integer<uint8_t>(*ptr);
        if constexpr (std::endian::native == std::endian::little) {
            raw_sum += tail;
            raw_sum += raw_sum < tail;
        } else {
            const uint64_t shifted = tail << 8;
            raw_sum += shifted;
            raw_sum += raw_sum < shifted;
        }
    }

    uint16_t folded = internet_checksum_fold(raw_sum);
    if constexpr (std::endian::native == std::endian::little) {
        folded = std::byteswap(folded);
    }
    return folded;
}

/// @brief 跨多段缓冲区（支持任意奇偶段长）的流式 Internet checksum 累加器。
class ChecksumAccumulator {
public:
    /// @brief 以已有的主机序偶数字节前缀和（例如伪首部和）初始化累加器。
    explicit constexpr ChecksumAccumulator(uint32_t initial_sum = 0) noexcept : m_sum(initial_sum) {}

    /// @brief 追加一段连续字节，自动处理跨段奇数边界对齐。
    void add(std::span<const std::byte> bytes) noexcept {
        if (bytes.empty()) {
            return;
        }
        if (m_odd) {
            m_sum += read_u8(bytes, 0);
            bytes = bytes.subspan(1);
            m_odd = false;
        }
        m_sum += internet_checksum_sum(bytes);
        m_odd = (bytes.size() & 1U) != 0;
    }

    /// @brief 返回未取反的 16 位主机序折叠和。
    uint32_t sum() const noexcept { return internet_checksum_fold(m_sum); }

    /// @brief 折叠并取反得到最终主机序校验和。
    uint16_t finish() const noexcept { return static_cast<uint16_t>(~internet_checksum_fold(m_sum)); }

private:
    uint64_t m_sum = 0;
    bool m_odd = false;
};

/** @brief 按网络序的 16 位字计算校验和，奇数长度的末字节视作高字节。
 *  @param bytes 待校验的数据。
 *  @param sum 偶数字节前缀（如 IPv4 伪首部）的未取反累加和。
 *  @return 主机序校验和；若输入包含正确的校验和字段，结果为 0。
 */
inline uint16_t internet_checksum(std::span<const std::byte> bytes, uint32_t sum = 0) noexcept {
    const uint32_t folded = internet_checksum_fold(static_cast<uint64_t>(sum) + internet_checksum_sum(bytes));
    return static_cast<uint16_t>(~folded);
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
 *  @param length 传输层头部和载荷的总字节数，主机序；TSO 卸载时传 0。
 */
inline uint32_t pseudo_header_sum(std::span<const std::byte, 4> source,
                                  std::span<const std::byte, 4> destination,
                                  uint8_t protocol, uint16_t length) noexcept {
    return static_cast<uint32_t>(read_be16(source, 0)) + read_be16(source, 2) +
           read_be16(destination, 0) + read_be16(destination, 2) + protocol + length;
}

/// @brief 构造 TSO 所需的 IPv4 伪首部累加和（传输层长度置 0）。
inline uint32_t tso_pseudo_header_sum(std::span<const std::byte, 4> source,
                                      std::span<const std::byte, 4> destination,
                                      uint8_t protocol) noexcept {
    return pseudo_header_sum(source, destination, protocol, 0);
}

} // namespace galay::net

#endif
