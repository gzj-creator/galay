/** @file segment.cc
 *  @brief TCP 段选项编码、truesize 载荷引用管理与头部分离编码实现。
 */
#include "segment.h"
#include <galay/cpp/galay-net/common/binary.h>
#include <galay/cpp/galay-net/common/checksum.h>

#include <algorithm>
#include <cstring>
#include <vector>

namespace galay::tcp {
namespace {

struct OwnedBytes {
    std::vector<std::byte> bytes;
    size_t refs = 1;
};

TcpPayload adopt_owned_bytes(OwnedBytes* owned) noexcept {
    const auto size = static_cast<uint32_t>(owned->bytes.size());
    return TcpPayload::adopt(owned->bytes, owned, [](void* owner) noexcept {
        ++static_cast<OwnedBytes*>(owner)->refs;
    }, [](void* owner) noexcept {
        auto* buffer = static_cast<OwnedBytes*>(owner);
        if (--buffer->refs == 0) {
            delete buffer;
        }
    }, size);
}

size_t encode_options(const TcpSegment& segment, std::span<std::byte, 40> out) noexcept {
    size_t offset = 0;
    if (segment.flags.syn) {
        if (segment.maximum_segment_size) {
            net::write_be16(out, offset, 0x0204);
            net::write_be16(out, offset + 2, *segment.maximum_segment_size);
            offset += 4;
        }
        if (segment.sack_permitted) {
            net::write_be16(out, offset, 0x0402);
            offset += 2;
        }
    }
    if (segment.timestamp) {
        if (!segment.flags.syn) {
            net::write_be16(out, offset, 0x0101);
            offset += 2;
        }
        net::write_be16(out, offset, 0x080a);
        net::write_be32(out, offset + 2, segment.timestamp->first);
        net::write_be32(out, offset + 6, segment.timestamp->second);
        offset += 10;
    }
    if (segment.flags.syn && segment.window_scale) {
        out[offset++] = std::byte{1};
        net::write_be16(out, offset, 0x0303);
        out[offset + 2] = static_cast<std::byte>(*segment.window_scale);
        offset += 3;
    }
    if (!segment.flags.syn && segment.sack_count) {
        const size_t count = std::min<size_t>(segment.sack_count, segment.timestamp ? 3 : 4);
        net::write_be16(out, offset, 0x0101);
        out[offset + 2] = std::byte{5};
        out[offset + 3] = static_cast<std::byte>(2 + count * 8);
        offset += 4;
        for (size_t index = 0; index < count; ++index) {
            net::write_be32(out, offset, segment.sack[index].first);
            net::write_be32(out, offset + 4, segment.sack[index].second);
            offset += 8;
        }
    }
    return (offset + 3) & ~size_t{3};
}

} // namespace

TcpPayload::TcpPayload(const TcpPayload& other) noexcept
    : m_bytes(other.m_bytes), m_owner(other.m_owner), m_retain(other.m_retain),
      m_release(other.m_release), m_truesize(other.m_truesize) {
    if (m_owner) {
        m_retain(m_owner);
    }
}

TcpPayload& TcpPayload::operator=(const TcpPayload& other) noexcept {
    if (this != &other) {
        *this = TcpPayload{other};
    }
    return *this;
}

TcpPayload::TcpPayload(TcpPayload&& other) noexcept
    : m_bytes(std::exchange(other.m_bytes, {})), m_owner(std::exchange(other.m_owner, nullptr)),
      m_retain(other.m_retain), m_release(other.m_release), m_truesize(std::exchange(other.m_truesize, 0)) {}

TcpPayload& TcpPayload::operator=(TcpPayload&& other) noexcept {
    if (this != &other) {
        if (m_owner) {
            m_release(m_owner);
        }
        m_bytes = std::exchange(other.m_bytes, {});
        m_owner = std::exchange(other.m_owner, nullptr);
        m_retain = other.m_retain;
        m_release = other.m_release;
        m_truesize = std::exchange(other.m_truesize, 0);
    }
    return *this;
}

TcpPayload::~TcpPayload() {
    if (m_owner) {
        m_release(m_owner);
    }
}

TcpPayload TcpPayload::borrow(std::span<const std::byte> bytes) noexcept {
    return adopt(bytes, nullptr, nullptr, nullptr, static_cast<uint32_t>(bytes.size()));
}

TcpPayload TcpPayload::adopt(std::span<const std::byte> bytes, void* owner, Ref retain, Ref release,
                             uint32_t truesize) noexcept {
    TcpPayload result;
    result.m_bytes = bytes;
    result.m_owner = owner;
    result.m_retain = retain;
    result.m_release = release;
    result.m_truesize = truesize ? truesize : static_cast<uint32_t>(bytes.size());
    return result;
}

TcpPayload TcpPayload::copy(std::span<const std::byte> bytes) {
    if (bytes.empty()) {
        return {};
    }
    return adopt_owned_bytes(new OwnedBytes{{bytes.begin(), bytes.end()}});
}

TcpPayload TcpPayload::from_vector(std::vector<std::byte>&& bytes) {
    if (bytes.empty()) {
        return {};
    }
    return adopt_owned_bytes(new OwnedBytes{std::move(bytes)});
}

TcpPayload TcpPayload::slice(size_t offset, size_t count) const noexcept {
    TcpPayload result{*this};
    result.m_bytes = m_bytes.subspan(offset, count);
    if (!m_owner || m_truesize <= m_bytes.size()) {
        result.m_truesize = static_cast<uint32_t>(result.m_bytes.size());
    }
    return result;
}

TcpSegment decode_segment(const net::Ipv4View& ip, const TcpView& wire, TcpPayload payload) noexcept {
    TcpSegment result{
        .flow = {ip.destination(), ip.source(), wire.destination_port(), wire.source_port()},
        .sequence = wire.sequence(), .acknowledgement = wire.acknowledgement(), .window = wire.window(),
        .flags = wire.flags(), .maximum_segment_size = wire.flags().syn ? wire.maximum_segment_size() : std::nullopt,
        .window_scale = wire.flags().syn ? wire.window_scale() : std::nullopt, .timestamp = wire.timestamp(),
        .sack_permitted = wire.flags().syn && wire.sack_permitted(), .payload = std::move(payload),
    };
    result.sack_count = static_cast<uint8_t>(wire.sack_blocks(result.sack));
    return result;
}

size_t segment_header_length(const TcpSegment& segment) noexcept {
    size_t length = 0;
    if (segment.flags.syn) {
        length = (segment.maximum_segment_size ? 4 : 0) + (segment.sack_permitted ? 2 : 0) +
                 (segment.timestamp ? 10 : 0) + (segment.window_scale ? 4 : 0);
    } else {
        length = (segment.timestamp ? 12 : 0) + (segment.sack_count ?
            4 + 8 * std::min<size_t>(segment.sack_count, segment.timestamp ? 3 : 4) : 0);
    }
    return TcpView::kMinHeaderLength + ((length + 3) & ~size_t{3});
}

std::expected<size_t, net::ParseError> encode_segment_header(std::span<std::byte> header_out,
                                                        const TcpSegment& segment,
                                                        TcpChecksumMode mode) noexcept {
    std::array<std::byte, 40> options{};
    const auto option_size = encode_options(segment, options);
    const auto prefix = TcpView::kMinHeaderLength + option_size;
    if (header_out.size() < prefix) {
        return std::unexpected(net::ParseError{net::ParseErrorCode::kTruncated, static_cast<uint32_t>(header_out.size())});
    }
    const uint32_t payload_sum =
        mode == TcpChecksumMode::kSoftware ? net::internet_checksum_sum(segment.payload.bytes()) : 0;
    const TcpSpec spec{
        .source_port = segment.flow.local_port,
        .destination_port = segment.flow.remote_port,
        .sequence = segment.sequence,
        .acknowledgement = segment.acknowledgement,
        .flags = segment.flags,
        .window = segment.window,
        .options = std::span{options}.first(option_size),
    };
    return write_tcp_header(header_out.first(prefix), spec, segment.payload.size(), payload_sum,
                            segment.flow.local_address, segment.flow.remote_address, mode);
}

std::expected<size_t, net::ParseError> encode_segment(std::span<std::byte> out, const TcpSegment& segment,
                                                 bool skip_checksum) noexcept {
    std::array<std::byte, 40> options{};
    const auto option_size = encode_options(segment, options);
    const auto prefix = TcpView::kMinHeaderLength + option_size;
    if (out.size() < prefix || out.size() - prefix != segment.payload.size()) {
        return std::unexpected(net::ParseError{net::ParseErrorCode::kBadTotalLength, static_cast<uint32_t>(out.size())});
    }
    const auto bytes = segment.payload.bytes();
    if (!bytes.empty()) {
        std::memcpy(out.data() + prefix, bytes.data(), bytes.size());
    }
    const TcpSpec spec{
        .source_port = segment.flow.local_port,
        .destination_port = segment.flow.remote_port,
        .sequence = segment.sequence,
        .acknowledgement = segment.acknowledgement,
        .flags = segment.flags,
        .window = segment.window,
        .options = std::span{options}.first(option_size),
    };
    const auto mode = (skip_checksum && segment.gso_mss > 0) ? TcpChecksumMode::kHardwareTso
                    : (skip_checksum ? TcpChecksumMode::kHardwareChecksum : TcpChecksumMode::kSoftware);
    const uint32_t payload_sum = mode == TcpChecksumMode::kSoftware ? net::internet_checksum_sum(bytes) : 0;
    const auto written = write_tcp_header(out.first(prefix), spec, bytes.size(), payload_sum,
                                          segment.flow.local_address, segment.flow.remote_address, mode);
    if (!written) {
        return std::unexpected(written.error());
    }
    return out.size();
}

} // namespace galay::tcp
