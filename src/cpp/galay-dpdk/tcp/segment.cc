/** @file segment.cc
 *  @brief TCP 段选项编码及载荷引用的复制、转移与释放。
 */
#include "segment.h"
#include "../common/binary.h"

#include <algorithm>
#include <vector>

namespace galay::dpdk::tcp {
namespace {

struct OwnedBytes {
    std::vector<std::byte> bytes;
    size_t refs = 1;
};

/** @brief 按 SYN 和已携带的参数选择并编码选项，超过选项区容量的 SACK 块不写入。
 *  @param out 预先清零的选项缓冲区；末尾补齐字节使用已有的零值。
 *  @return 按 4 字节边界向上取整后的选项区长度。
 */
size_t encode_options(const TcpSegment& segment, std::span<std::byte, 40> out) noexcept {
    size_t offset = 0;
    if (segment.flags.syn) {
        if (segment.maximum_segment_size) {
            write_be16(out, offset, 0x0204);
            write_be16(out, offset + 2, *segment.maximum_segment_size);
            offset += 4;
        }
        if (segment.sack_permitted) {
            write_be16(out, offset, 0x0402);
            offset += 2;
        }
    }
    if (segment.timestamp) {
        if (!segment.flags.syn) {
            write_be16(out, offset, 0x0101);
            offset += 2;
        }
        write_be16(out, offset, 0x080a);
        write_be32(out, offset + 2, segment.timestamp->first);
        write_be32(out, offset + 6, segment.timestamp->second);
        offset += 10;
    }
    if (segment.flags.syn && segment.window_scale) {
        out[offset++] = std::byte{1};
        write_be16(out, offset, 0x0303);
        out[offset + 2] = static_cast<std::byte>(*segment.window_scale);
        offset += 3;
    }
    if (!segment.flags.syn && segment.sack_count) {
        // TCP 选项总共 40 字节；有时间戳时至多还能容纳三个 SACK 块。
        const size_t count = std::min<size_t>(segment.sack_count, segment.timestamp ? 3 : 4);
        write_be16(out, offset, 0x0101);
        out[offset + 2] = std::byte{5};
        out[offset + 3] = static_cast<std::byte>(2 + count * 8);
        offset += 4;
        for (size_t index = 0; index < count; ++index) {
            write_be32(out, offset, segment.sack[index].first);
            write_be32(out, offset + 4, segment.sack[index].second);
            offset += 8;
        }
    }
    return (offset + 3) & ~size_t{3};
}

} // namespace

/// @brief 复制视图和管理回调；仅在持有所有者时调用 retain。
TcpPayload::TcpPayload(const TcpPayload& other) noexcept
    : m_bytes(other.m_bytes), m_owner(other.m_owner), m_retain(other.m_retain), m_release(other.m_release) {
    if (m_owner) {
        m_retain(m_owner);
    }
}

/// @brief 非自赋值时先取得新引用，再借助移动赋值释放旧引用。
TcpPayload& TcpPayload::operator=(const TcpPayload& other) noexcept {
    if (this != &other) {
        *this = TcpPayload{other};
    }
    return *this;
}

/// @brief 移入视图和引用，不改变引用计数，并清空源视图与所有者指针。
TcpPayload::TcpPayload(TcpPayload&& other) noexcept
    : m_bytes(std::exchange(other.m_bytes, {})), m_owner(std::exchange(other.m_owner, nullptr)),
      m_retain(other.m_retain), m_release(other.m_release) {}

/// @brief 非自赋值时先释放当前所有者的引用，再移入原样保留的源引用。
TcpPayload& TcpPayload::operator=(TcpPayload&& other) noexcept {
    if (this != &other) {
        if (m_owner) {
            m_release(m_owner);
        }
        m_bytes = std::exchange(other.m_bytes, {});
        m_owner = std::exchange(other.m_owner, nullptr);
        m_retain = other.m_retain;
        m_release = other.m_release;
    }
    return *this;
}

/// @brief 对持有的引用调用 release，不处理纯借用视图的底层缓冲区。
TcpPayload::~TcpPayload() {
    if (m_owner) {
        m_release(m_owner);
    }
}

/// @brief 创建没有所有者或引用管理回调的字节视图。
TcpPayload TcpPayload::borrow(std::span<const std::byte> bytes) noexcept {
    return adopt(bytes, nullptr, nullptr, nullptr);
}

/// @brief 记录字节范围及其引用的管理回调，不额外调用 retain。
TcpPayload TcpPayload::adopt(std::span<const std::byte> bytes, void* owner, Ref retain, Ref release) noexcept {
    TcpPayload result;
    result.m_bytes = bytes;
    result.m_owner = owner;
    result.m_retain = retain;
    result.m_release = release;
    return result;
}

/// @brief 为非空输入复制一份数据，以引用计数管理复制出的缓冲区。
TcpPayload TcpPayload::copy(std::span<const std::byte> bytes) {
    if (bytes.empty()) {
        return {};
    }
    auto* owned = new OwnedBytes{{bytes.begin(), bytes.end()}};
    return adopt(owned->bytes, owned, [](void* owner) noexcept {
        // 为新的载荷视图保留一份所有权。
        ++static_cast<OwnedBytes*>(owner)->refs;
    }, [](void* owner) noexcept {
        // 最后一个视图释放引用时销毁缓冲区。
        auto* buffer = static_cast<OwnedBytes*>(owner);
        if (--buffer->refs == 0) {
            delete buffer;
        }
    });
}

/// @brief 先复制引用，再缩小字节视图；即使子范围为空也保留引用。
TcpPayload TcpPayload::slice(size_t offset, size_t count) const noexcept {
    TcpPayload result{*this};
    result.m_bytes = m_bytes.subspan(offset, count);
    return result;
}

/// @brief 将入站目的地址和端口映射为本地端点，解析选项并移入调用者提供的载荷。
TcpSegment decode_segment(const Ipv4View& ip, const TcpView& wire, TcpPayload payload) noexcept {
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

/// @brief 根据选项和 SACK 块上限计算带 4 字节对齐填充的头部长度，不编码报文。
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

/// @brief 计算选项编码并核对输出大小，复制载荷后写入头部和校验和字段。
std::expected<size_t, ParseError> encode_segment(std::span<std::byte> out, const TcpSegment& segment,
                                               bool skip_checksum) noexcept {
    std::array<std::byte, 40> options{};
    const auto option_size = encode_options(segment, options);
    const auto prefix = TcpView::kMinHeaderLength + option_size;
    if (out.size() < prefix || out.size() - prefix != segment.payload.size()) {
        return std::unexpected(ParseError{ParseErrorCode::kBadTotalLength, static_cast<uint32_t>(out.size())});
    }
    const auto bytes = segment.payload.bytes();
    auto destination = out.subspan(prefix);
    for (size_t index = 0; index < bytes.size(); ++index) {
        destination[index] = bytes[index];
    }
    const TcpSpec spec{.source_port = segment.flow.local_port, .destination_port = segment.flow.remote_port,
                       .sequence = segment.sequence, .acknowledgement = segment.acknowledgement,
                       .flags = segment.flags, .window = segment.window, .options = std::span{options}.first(option_size)};
    return write_tcp(out, spec, segment.flow.local_address, segment.flow.remote_address, skip_checksum);
}

} // namespace galay::dpdk::tcp
