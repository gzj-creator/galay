/** @file error.h
 *  @brief 报文解析错误。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 错误详情为字段值、报文长度或字段偏移。
 */
#ifndef GALAY_DPDK_PROTOCOL_ERROR_H
#define GALAY_DPDK_PROTOCOL_ERROR_H

#include <cstdint>
#include <string_view>

namespace galay::dpdk {

enum class ParseErrorCode : uint8_t {
    kTruncated, kUnsupportedEtherType, kUnsupportedIpProtocol, kBadVersion,
    kBadIhl, kBadTotalLength, kBadUdpLength, kBadTcpDataOffset, kBadOptionLength,
    kBadChecksum, kBadArpHeader, kBadIcmpHeader,
};

class ParseError {
public:
    constexpr explicit ParseError(ParseErrorCode code, uint32_t detail = 0) noexcept
        : m_detail(detail), m_code(code) {}

    constexpr ParseErrorCode code() const noexcept { return m_code; }
    constexpr uint32_t detail() const noexcept { return m_detail; }
    std::string_view message() const noexcept {
        constexpr std::string_view messages[]{
            "truncated packet", "unsupported EtherType", "unsupported IP protocol", "invalid IPv4 version",
            "invalid IPv4 header length", "invalid IPv4 total length", "invalid UDP length",
            "invalid TCP data offset", "invalid TCP option length", "invalid checksum", "invalid ARP header",
            "invalid ICMP echo header",
        };
        const auto index = static_cast<uint8_t>(m_code);
        return index < sizeof(messages) / sizeof(messages[0]) ? messages[index] : "unknown parse error";
    }

private:
    uint32_t m_detail;
    ParseErrorCode m_code;
};

} // namespace galay::dpdk

#endif
