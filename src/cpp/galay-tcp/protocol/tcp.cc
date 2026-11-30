/** @file tcp.cc
 *  @brief TCP 头部与选项边界验证、零拷贝迭代和段头构造。
 */
#include "tcp.h"
#include <galay/cpp/galay-net/common/checksum.h>

#include <cstring>
#include <limits>

namespace galay::tcp {
namespace {

/// @brief 识别 NOP NOP TS 布局；未命中时返回选项区长度。
size_t timestamp_offset(std::span<const std::byte> options) noexcept {
    if (options.size() == 12 && net::read_be32(options, 0) == 0x0101080a) {
        return 2;
    }
    return options.size();
}

/// @brief 检查含类型和长度字段的选项长度；单字节 NOP 与 EOL 由调用者处理。
bool option_length_valid(TcpOptionKind kind, size_t length) noexcept {
    switch (kind) {
    case TcpOptionKind::kMaximumSegmentSize: return length == 4;
    case TcpOptionKind::kWindowScale: return length == 3;
    case TcpOptionKind::kSackPermitted: return length == 2;
    case TcpOptionKind::kSack: return length >= 10 && length <= 34 && (length - 2) % 8 == 0;
    case TcpOptionKind::kTimestamp: return length == 10;
    default: return length >= 2;
    }
}

/// @brief 在 EOL 前检查每个选项的边界和规定长度，失败时携带相对 TCP 头的字节偏移。
std::expected<void, net::ParseError> validate_options(std::span<const std::byte> options) noexcept {
    // 常见时间戳布局已连同其 NOP/EOL 检查，无需再逐项遍历。
    if (options.empty() || timestamp_offset(options) != options.size()) {
        return {};
    }
    for (size_t offset = 0; offset < options.size();) {
        const auto kind = static_cast<TcpOptionKind>(net::read_u8(options, offset));
        if (kind == TcpOptionKind::kEnd) {
            break;
        }
        if (kind == TcpOptionKind::kNoOperation) {
            ++offset;
            continue;
        }
        const size_t available = options.size() - offset;
        const size_t length = available >= 2 ? net::read_u8(options, offset + 1) : 0;
        if (length > available || !option_length_valid(kind, length)) {
            return std::unexpected(net::ParseError{net::ParseErrorCode::kBadOptionLength,
                                               static_cast<uint32_t>(TcpView::kMinHeaderLength + offset)});
        }
        offset += length;
    }
    return {};
}

/// @brief 将八个布尔控制标志编码为 TCP 头中的一个字节。
uint8_t encode_flags(TcpFlags flags) noexcept {
    return (flags.cwr ? 0x80 : 0) | (flags.ece ? 0x40 : 0) | (flags.urg ? 0x20 : 0) |
           (flags.ack ? 0x10 : 0) | (flags.psh ? 0x08 : 0) | (flags.rst ? 0x04 : 0) |
           (flags.syn ? 0x02 : 0) | (flags.fin ? 0x01 : 0);
}

} // namespace

/// @brief 将空区间和 EOL 统一为同一个末尾迭代位置。
TcpOptionIterator::TcpOptionIterator(std::span<const std::byte> remaining) noexcept
    : m_remaining(remaining.empty() || remaining.front() == std::byte{0} ?
                  std::span<const std::byte>{} : remaining) {}

/// @brief 借用当前选项中类型和长度之后的数据；NOP 不含数据，不可解引用末尾。
TcpOption TcpOptionIterator::operator*() const noexcept {
    const auto kind = static_cast<TcpOptionKind>(net::read_u8(m_remaining, 0));
    if (kind == TcpOptionKind::kNoOperation) {
        return {kind, {}};
    }
    return {kind, m_remaining.subspan(2, net::read_u8(m_remaining, 1) - 2)};
}

/// @brief 将非末尾迭代器推进一个选项；NOP 占一字节，其他选项使用其长度字段。
TcpOptionIterator& TcpOptionIterator::operator++() noexcept {
    const size_t length = m_remaining.front() == std::byte{1} ? 1 : net::read_u8(m_remaining, 1);
    *this = TcpOptionIterator{m_remaining.subspan(length)};
    return *this;
}

/// @brief 同时比较剩余区间的起点与长度，不比较字节内容。
bool TcpOptionIterator::operator==(const TcpOptionIterator& other) const noexcept {
    return m_remaining.data() == other.m_remaining.data() && m_remaining.size() == other.m_remaining.size();
}

/// @brief 从 TCP 头的起始字段读取主机序源端口。
uint16_t TcpView::source_port() const noexcept { return net::read_be16(m_bytes, 0); }
/// @brief 从源端口之后读取主机序目的端口。
uint16_t TcpView::destination_port() const noexcept { return net::read_be16(m_bytes, 2); }
/// @brief 解码段起始序号，不解释 SYN 或 FIN 占用的序号空间。
uint32_t TcpView::sequence() const noexcept { return net::read_be32(m_bytes, 4); }
/// @brief 解码对端确认号，不判断确认是否有效。
uint32_t TcpView::acknowledgement() const noexcept { return net::read_be32(m_bytes, 8); }
/// @brief 返回解析时从数据偏移字段换算出的头部字节数。
uint8_t TcpView::header_length() const noexcept { return m_header_length; }
/// @brief 读取未做缩放的 16 位接收窗口字段。
uint16_t TcpView::window() const noexcept { return net::read_be16(m_bytes, 14); }
/// @brief 读取紧急指针字段，不根据 URG 位过滤。
uint16_t TcpView::urgent_pointer() const noexcept { return net::read_be16(m_bytes, 18); }

/// @brief 将控制字节拆成独立标志，不解释其组合含义。
TcpFlags TcpView::flags() const noexcept {
    const auto flags = net::read_u8(m_bytes, 13);
    return {.fin = (flags & 1) != 0, .syn = (flags & 2) != 0, .rst = (flags & 4) != 0,
            .psh = (flags & 8) != 0, .ack = (flags & 16) != 0, .urg = (flags & 32) != 0,
            .ece = (flags & 64) != 0, .cwr = (flags & 128) != 0};
}

/// @brief 借用固定头末尾到已验证头部末尾之间的选项区。
TcpOptionRange TcpView::options() const noexcept {
    return TcpOptionRange{m_bytes.first(m_header_length).subspan(kMinHeaderLength)};
}

/// @brief 借用 TCP 头之后的字节，排除选项和填充。
std::span<const std::byte> TcpView::payload() const noexcept { return m_bytes.subspan(m_header_length); }

/// @brief 按线路顺序遍历有效选项，返回首个匹配项的数据部分。
std::span<const std::byte> TcpView::find_option(TcpOptionKind kind) const noexcept {
    for (const auto option : options()) {
        if (option.kind == kind) {
            return option.data;
        }
    }
    return {};
}

/// @brief 读取 MSS 选项中的 16 位载荷上限，不应用本端限制。
std::optional<uint16_t> TcpView::maximum_segment_size() const noexcept {
    const auto data = find_option(TcpOptionKind::kMaximumSegmentSize);
    return data.empty() ? std::nullopt : std::optional{net::read_be16(data, 0)};
}

/// @brief 读出对端声明的窗口缩放值；未携带选项时不返回默认值。
std::optional<uint8_t> TcpView::window_scale() const noexcept {
    const auto data = find_option(TcpOptionKind::kWindowScale);
    return data.empty() ? std::nullopt : std::optional{net::read_u8(data, 0)};
}

/// @brief 按选项类型判断是否允许 SACK，因为该选项没有数据字段。
bool TcpView::sack_permitted() const noexcept {
    for (const auto option : options()) {
        if (option.kind == TcpOptionKind::kSackPermitted) {
            return true;
        }
    }
    return false;
}

/// @brief 优先从常见布局直接取时间戳，否则遍历选项查找 TSval 和 TSecr。
std::optional<std::pair<uint32_t, uint32_t>> TcpView::timestamp() const noexcept {
    const auto raw = m_bytes.first(m_header_length).subspan(kMinHeaderLength);
    const size_t offset = timestamp_offset(raw);
    const auto data = offset != raw.size() ? raw.subspan(offset + 2, 8) : find_option(TcpOptionKind::kTimestamp);
    return data.empty() ? std::nullopt : std::optional{std::pair{net::read_be32(data, 0), net::read_be32(data, 4)}};
}

/// @brief 按线路顺序解码最多四个 SACK 块，只写实际存在的块。
size_t TcpView::sack_blocks(std::span<std::pair<uint32_t, uint32_t>, 4> out) const noexcept {
    const auto data = find_option(TcpOptionKind::kSack);
    const size_t count = data.size() / 8;
    for (size_t index = 0; index < count; ++index) {
        out[index] = {net::read_be32(data, index * 8), net::read_be32(data, index * 8 + 4)};
    }
    return count;
}

/// @brief 校验段长度、数据偏移和选项边界，再按需结合 IPv4 伪首部校验整段。
std::expected<TcpView, net::ParseError>
parse_tcp(std::span<const std::byte> segment, std::span<const uint8_t, 4> source_address,
          std::span<const uint8_t, 4> destination_address, bool skip_checksum) noexcept {
    if (segment.size() < TcpView::kMinHeaderLength) {
        return std::unexpected(net::ParseError{net::ParseErrorCode::kTruncated, static_cast<uint32_t>(segment.size())});
    }
    if (segment.size() > std::numeric_limits<uint16_t>::max()) {
        return std::unexpected(net::ParseError{net::ParseErrorCode::kBadTotalLength, static_cast<uint32_t>(segment.size())});
    }
    const auto header_length = static_cast<uint8_t>((net::read_u8(segment, 12) >> 4) * 4);
    if (header_length < TcpView::kMinHeaderLength || header_length > segment.size()) {
        return std::unexpected(net::ParseError{net::ParseErrorCode::kBadTcpDataOffset, header_length});
    }
    if (header_length > TcpView::kMinHeaderLength) {
        const auto checked = validate_options(segment.first(header_length).subspan(TcpView::kMinHeaderLength));
        if (!checked) {
            return std::unexpected(checked.error());
        }
    }
    if (!skip_checksum && net::internet_checksum(segment, net::pseudo_header_sum(std::as_bytes(source_address),
        std::as_bytes(destination_address), net::kIpProtocolTcp, static_cast<uint16_t>(segment.size()))) != 0) {
        return std::unexpected(net::ParseError{net::ParseErrorCode::kBadChecksum, 16});
    }
    return TcpView{segment, header_length};
}

/// @brief 验证选项后仅写入 TCP 头与选项，支持链式负载软件校验、硬件校验卸载与 TSO 卸载。
std::expected<size_t, net::ParseError>
write_tcp_header(std::span<std::byte> header_out, const TcpSpec& spec, size_t payload_length,
                 uint32_t payload_checksum_sum, std::span<const uint8_t, 4> source_address,
                 std::span<const uint8_t, 4> destination_address, TcpChecksumMode mode) noexcept {
    if (spec.options.size() > 40 || spec.options.size() % 4 != 0) {
        return std::unexpected(net::ParseError{net::ParseErrorCode::kBadOptionLength, static_cast<uint32_t>(spec.options.size())});
    }
    const auto header_length = TcpView::kMinHeaderLength + spec.options.size();
    const auto total_length = header_length + payload_length;
    if (header_out.size() < header_length) {
        return std::unexpected(net::ParseError{net::ParseErrorCode::kTruncated, static_cast<uint32_t>(header_out.size())});
    }
    if (total_length > std::numeric_limits<uint16_t>::max()) {
        return std::unexpected(net::ParseError{net::ParseErrorCode::kBadTotalLength, static_cast<uint32_t>(total_length)});
    }
    if (!spec.options.empty()) {
        const auto checked = validate_options(spec.options);
        if (!checked) {
            return std::unexpected(checked.error());
        }
        // memmove 返回目标地址，不报告错误。
        static_cast<void>(std::memmove(header_out.data() + TcpView::kMinHeaderLength,
                                      spec.options.data(), spec.options.size()));
    }
    net::write_be16(header_out, 0, spec.source_port);
    net::write_be16(header_out, 2, spec.destination_port);
    net::write_be32(header_out, 4, spec.sequence);
    net::write_be32(header_out, 8, spec.acknowledgement);
    header_out[12] = static_cast<std::byte>((header_length / 4) << 4);
    header_out[13] = static_cast<std::byte>(encode_flags(spec.flags));
    net::write_be16(header_out, 14, spec.window);
    net::write_be16(header_out, 16, 0);
    net::write_be16(header_out, 18, spec.urgent_pointer);

    if (mode == TcpChecksumMode::kHardwareTso) {
        const auto pseudo = net::tso_pseudo_header_sum(std::as_bytes(source_address),
                                                  std::as_bytes(destination_address), net::kIpProtocolTcp);
        net::write_be16(header_out, 16, net::internet_checksum_fold(pseudo));
    } else {
        const auto pseudo = net::pseudo_header_sum(std::as_bytes(source_address), std::as_bytes(destination_address),
                                              net::kIpProtocolTcp, static_cast<uint16_t>(total_length));
        if (mode == TcpChecksumMode::kHardwareChecksum) {
            net::write_be16(header_out, 16, net::internet_checksum_fold(pseudo));
        } else {
            const uint32_t header_sum = net::internet_checksum_sum(header_out.first(header_length));
            net::write_be16(header_out, 16,
                       net::internet_checksum_finish(pseudo + header_sum + payload_checksum_sum));
        }
    }
    return header_length;
}

/// @brief 验证长度与选项后写入头部，再基于预置载荷生成校验和或卸载初值。
std::expected<size_t, net::ParseError>
write_tcp(std::span<std::byte> out, const TcpSpec& spec, std::span<const uint8_t, 4> source_address,
          std::span<const uint8_t, 4> destination_address, bool skip_checksum) noexcept {
    if (spec.options.size() > 40 || spec.options.size() % 4 != 0) {
        return std::unexpected(net::ParseError{net::ParseErrorCode::kBadOptionLength, static_cast<uint32_t>(spec.options.size())});
    }
    const auto header_length = TcpView::kMinHeaderLength + spec.options.size();
    if (out.size() < header_length || out.size() > std::numeric_limits<uint16_t>::max()) {
        return std::unexpected(net::ParseError{net::ParseErrorCode::kBadTotalLength, static_cast<uint32_t>(out.size())});
    }
    const auto payload = out.subspan(header_length);
    const uint32_t payload_sum = skip_checksum ? 0 : net::internet_checksum_sum(payload);
    const auto written = write_tcp_header(
        out.first(header_length), spec, payload.size(), payload_sum, source_address, destination_address,
        skip_checksum ? TcpChecksumMode::kHardwareChecksum : TcpChecksumMode::kSoftware);
    if (!written) {
        return std::unexpected(written.error());
    }
    return out.size();
}

} // namespace galay::tcp
