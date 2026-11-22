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

/// @brief 报文读写失败的分类，区分截断、不支持的协议和非法字段。
enum class ParseErrorCode : uint8_t {
    kTruncated, kUnsupportedEtherType, kUnsupportedIpProtocol, kBadVersion,
    kBadIhl, kBadTotalLength, kBadUdpLength, kBadTcpDataOffset, kBadOptionLength,
    kBadChecksum, kBadArpHeader, kBadIcmpHeader,
};

/// @brief 不分配内存的报文读写错误，携带与错误分类对应的数值详情。
class ParseError {
public:
    /// @brief 用分类和可选的数值详情构造错误。
    constexpr explicit ParseError(ParseErrorCode code, uint32_t detail = 0) noexcept
        : m_detail(detail), m_code(code) {}

    /// @brief 返回可用于程序分支的错误分类。
    constexpr ParseErrorCode code() const noexcept { return m_code; }
    /// @brief 返回报错处的字段值、长度或偏移，具体含义取决于失败的操作。
    constexpr uint32_t detail() const noexcept { return m_detail; }
    /// @brief 返回静态诊断文本，不拼接数值详情。
    std::string_view message() const noexcept {
        switch (m_code) {
        case ParseErrorCode::kTruncated: return "truncated packet";
        case ParseErrorCode::kUnsupportedEtherType: return "unsupported EtherType";
        case ParseErrorCode::kUnsupportedIpProtocol: return "unsupported IP protocol";
        case ParseErrorCode::kBadVersion: return "invalid IPv4 version";
        case ParseErrorCode::kBadIhl: return "invalid IPv4 header length";
        case ParseErrorCode::kBadTotalLength: return "invalid IPv4 total length";
        case ParseErrorCode::kBadUdpLength: return "invalid UDP length";
        case ParseErrorCode::kBadTcpDataOffset: return "invalid TCP data offset";
        case ParseErrorCode::kBadOptionLength: return "invalid TCP option length";
        case ParseErrorCode::kBadChecksum: return "invalid checksum";
        case ParseErrorCode::kBadArpHeader: return "invalid ARP header";
        case ParseErrorCode::kBadIcmpHeader: return "invalid ICMP echo header";
        }
        return "unknown parse error";
    }

private:
    uint32_t m_detail;
    ParseErrorCode m_code;
};

} // namespace galay::dpdk

#endif
