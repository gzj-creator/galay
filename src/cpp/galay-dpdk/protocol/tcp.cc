#include "tcp.h"
#include "../common/checksum.h"

#include <cstring>
#include <limits>

namespace galay::dpdk {
namespace {

size_t timestamp_offset(std::span<const std::byte> options) noexcept {
    if (options.size() == 12 && read_be32(options, 0) == 0x0101080a) {
        return 2;
    }
    if (options.size() >= 12 && read_be16(options, 0) == 0x080a) {
        const auto suffix = read_u8(options, 10);
        if (suffix == 0 || (options.size() == 12 && suffix == 1 && read_u8(options, 11) <= 1) ||
            (options.size() == 16 && read_be32(options, 10) == 0x01010101 &&
             (read_u8(options, 14) == 0 || (read_u8(options, 14) == 1 && read_u8(options, 15) <= 1)))) {
            return 0;
        }
    }
    return options.size();
}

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

std::expected<void, ParseError> validate_options(std::span<const std::byte> options) noexcept {
    if (options.empty() || timestamp_offset(options) != options.size()) {
        return {};
    }
    for (size_t offset = 0; offset < options.size();) {
        const auto kind = static_cast<TcpOptionKind>(read_u8(options, offset));
        if (kind == TcpOptionKind::kEnd) {
            break;
        }
        if (kind == TcpOptionKind::kNoOperation) {
            ++offset;
            continue;
        }
        const size_t available = options.size() - offset;
        const size_t length = available >= 2 ? read_u8(options, offset + 1) : 0;
        if (length > available || !option_length_valid(kind, length)) {
            return std::unexpected(ParseError{ParseErrorCode::kBadOptionLength,
                                               static_cast<uint32_t>(TcpView::kMinHeaderLength + offset)});
        }
        offset += length;
    }
    return {};
}

uint8_t encode_flags(TcpFlags flags) noexcept {
    return (flags.cwr ? 0x80 : 0) | (flags.ece ? 0x40 : 0) | (flags.urg ? 0x20 : 0) |
           (flags.ack ? 0x10 : 0) | (flags.psh ? 0x08 : 0) | (flags.rst ? 0x04 : 0) |
           (flags.syn ? 0x02 : 0) | (flags.fin ? 0x01 : 0);
}

} // namespace

TcpOptionIterator::TcpOptionIterator(std::span<const std::byte> remaining) noexcept
    : m_remaining(remaining.empty() || remaining.front() == std::byte{0} ?
                  std::span<const std::byte>{} : remaining) {}

TcpOption TcpOptionIterator::operator*() const noexcept {
    const auto kind = static_cast<TcpOptionKind>(read_u8(m_remaining, 0));
    if (kind == TcpOptionKind::kNoOperation) {
        return {kind, {}};
    }
    return {kind, m_remaining.subspan(2, read_u8(m_remaining, 1) - 2)};
}

TcpOptionIterator& TcpOptionIterator::operator++() noexcept {
    const size_t length = m_remaining.front() == std::byte{1} ? 1 : read_u8(m_remaining, 1);
    *this = TcpOptionIterator{m_remaining.subspan(length)};
    return *this;
}

bool TcpOptionIterator::operator==(const TcpOptionIterator& other) const noexcept {
    return m_remaining.data() == other.m_remaining.data() && m_remaining.size() == other.m_remaining.size();
}

uint16_t TcpView::source_port() const noexcept { return read_be16(m_bytes, 0); }
uint16_t TcpView::destination_port() const noexcept { return read_be16(m_bytes, 2); }
uint32_t TcpView::sequence() const noexcept { return read_be32(m_bytes, 4); }
uint32_t TcpView::acknowledgement() const noexcept { return read_be32(m_bytes, 8); }
uint8_t TcpView::header_length() const noexcept { return m_header_length; }
uint16_t TcpView::window() const noexcept { return read_be16(m_bytes, 14); }
uint16_t TcpView::urgent_pointer() const noexcept { return read_be16(m_bytes, 18); }

TcpFlags TcpView::flags() const noexcept {
    const auto flags = read_u8(m_bytes, 13);
    return {.fin = (flags & 1) != 0, .syn = (flags & 2) != 0, .rst = (flags & 4) != 0,
            .psh = (flags & 8) != 0, .ack = (flags & 16) != 0, .urg = (flags & 32) != 0,
            .ece = (flags & 64) != 0, .cwr = (flags & 128) != 0};
}

TcpOptionRange TcpView::options() const noexcept {
    return TcpOptionRange{m_bytes.first(m_header_length).subspan(kMinHeaderLength)};
}

std::span<const std::byte> TcpView::payload() const noexcept { return m_bytes.subspan(m_header_length); }

std::span<const std::byte> TcpView::find_option(TcpOptionKind kind) const noexcept {
    for (const auto option : options()) {
        if (option.kind == kind) {
            return option.data;
        }
    }
    return {};
}

std::optional<uint16_t> TcpView::maximum_segment_size() const noexcept {
    const auto data = find_option(TcpOptionKind::kMaximumSegmentSize);
    return data.empty() ? std::nullopt : std::optional{read_be16(data, 0)};
}

std::optional<uint8_t> TcpView::window_scale() const noexcept {
    const auto data = find_option(TcpOptionKind::kWindowScale);
    return data.empty() ? std::nullopt : std::optional{read_u8(data, 0)};
}

bool TcpView::sack_permitted() const noexcept {
    for (const auto option : options()) {
        if (option.kind == TcpOptionKind::kSackPermitted) {
            return true;
        }
    }
    return false;
}

std::optional<std::pair<uint32_t, uint32_t>> TcpView::timestamp() const noexcept {
    const auto raw = m_bytes.first(m_header_length).subspan(kMinHeaderLength);
    const size_t offset = timestamp_offset(raw);
    const auto data = offset != raw.size() ? raw.subspan(offset + 2, 8) : find_option(TcpOptionKind::kTimestamp);
    return data.empty() ? std::nullopt : std::optional{std::pair{read_be32(data, 0), read_be32(data, 4)}};
}

size_t TcpView::sack_blocks(std::span<std::pair<uint32_t, uint32_t>, 4> out) const noexcept {
    const auto data = find_option(TcpOptionKind::kSack);
    const size_t count = data.size() / 8;
    for (size_t index = 0; index < count; ++index) {
        out[index] = {read_be32(data, index * 8), read_be32(data, index * 8 + 4)};
    }
    return count;
}

std::expected<TcpView, ParseError>
parse_tcp(std::span<const std::byte> segment, std::span<const uint8_t, 4> source_address,
          std::span<const uint8_t, 4> destination_address, bool skip_checksum) noexcept {
    if (segment.size() < TcpView::kMinHeaderLength) {
        return std::unexpected(ParseError{ParseErrorCode::kTruncated, static_cast<uint32_t>(segment.size())});
    }
    if (segment.size() > std::numeric_limits<uint16_t>::max()) {
        return std::unexpected(ParseError{ParseErrorCode::kBadTotalLength, static_cast<uint32_t>(segment.size())});
    }
    const auto header_length = static_cast<uint8_t>((read_u8(segment, 12) >> 4) * 4);
    if (header_length < TcpView::kMinHeaderLength || header_length > segment.size()) {
        return std::unexpected(ParseError{ParseErrorCode::kBadTcpDataOffset, header_length});
    }
    if (header_length > TcpView::kMinHeaderLength) {
        const auto checked = validate_options(segment.first(header_length).subspan(TcpView::kMinHeaderLength));
        if (!checked) {
            return std::unexpected(checked.error());
        }
    }
    if (!skip_checksum && internet_checksum(segment, pseudo_header_sum(std::as_bytes(source_address),
        std::as_bytes(destination_address), kIpProtocolTcp, static_cast<uint16_t>(segment.size()))) != 0) {
        return std::unexpected(ParseError{ParseErrorCode::kBadChecksum, 16});
    }
    return TcpView{segment, header_length};
}

std::expected<size_t, ParseError>
write_tcp(std::span<std::byte> out, const TcpSpec& spec, std::span<const uint8_t, 4> source_address,
          std::span<const uint8_t, 4> destination_address, bool skip_checksum) noexcept {
    if (spec.options.size() > 40 || spec.options.size() % 4 != 0) {
        return std::unexpected(ParseError{ParseErrorCode::kBadOptionLength, static_cast<uint32_t>(spec.options.size())});
    }
    const auto header_length = TcpView::kMinHeaderLength + spec.options.size();
    if (out.size() < header_length || out.size() > std::numeric_limits<uint16_t>::max()) {
        return std::unexpected(ParseError{ParseErrorCode::kBadTotalLength, static_cast<uint32_t>(out.size())});
    }
    if (!spec.options.empty()) {
        const auto checked = validate_options(spec.options);
        if (!checked) {
            return std::unexpected(checked.error());
        }
        // memmove 返回目标地址，不报告错误。
        static_cast<void>(std::memmove(out.data() + TcpView::kMinHeaderLength,
                                      spec.options.data(), spec.options.size()));
    }
    write_be16(out, 0, spec.source_port);
    write_be16(out, 2, spec.destination_port);
    write_be32(out, 4, spec.sequence);
    write_be32(out, 8, spec.acknowledgement);
    out[12] = static_cast<std::byte>((header_length / 4) << 4);
    out[13] = static_cast<std::byte>(encode_flags(spec.flags));
    write_be16(out, 14, spec.window);
    write_be16(out, 16, 0);
    write_be16(out, 18, spec.urgent_pointer);
    const auto pseudo = pseudo_header_sum(std::as_bytes(source_address), std::as_bytes(destination_address),
                                          kIpProtocolTcp, static_cast<uint16_t>(out.size()));
    write_be16(out, 16, skip_checksum ? static_cast<uint16_t>(~internet_checksum_finish(pseudo)) :
                                      internet_checksum(out, pseudo));
    return out.size();
}

} // namespace galay::dpdk
