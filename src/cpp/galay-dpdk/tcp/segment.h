/** @file segment.h
 *  @brief 与网卡无关的 TCP 段及共享载荷。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 所有权回调用于在同一工作线程内保留原始报文。
 */
#ifndef GALAY_DPDK_TCP_SEGMENT_H
#define GALAY_DPDK_TCP_SEGMENT_H

#include "../protocol/tcp.h"

namespace galay::dpdk::tcp {

class TcpPayload {
public:
    using Ref = void (*)(void*) noexcept;

    TcpPayload() noexcept = default;
    TcpPayload(const TcpPayload& other) noexcept;
    TcpPayload& operator=(const TcpPayload& other) noexcept;
    TcpPayload(TcpPayload&& other) noexcept;
    TcpPayload& operator=(TcpPayload&& other) noexcept;
    ~TcpPayload();

    static TcpPayload borrow(std::span<const std::byte> bytes) noexcept;
    static TcpPayload adopt(std::span<const std::byte> bytes, void* owner, Ref retain, Ref release) noexcept;
    static TcpPayload copy(std::span<const std::byte> bytes);

    TcpPayload slice(size_t offset, size_t count = std::dynamic_extent) const noexcept;
    std::span<const std::byte> bytes() const noexcept { return m_bytes; }
    size_t size() const noexcept { return m_bytes.size(); }
    bool empty() const noexcept { return m_bytes.empty(); }
    bool owns_bytes() const noexcept { return m_owner != nullptr; }

private:
    std::span<const std::byte> m_bytes{};
    void* m_owner = nullptr;
    Ref m_retain = nullptr;
    Ref m_release = nullptr;
};

struct TcpFlow {
    Ipv4Address local_address{};
    Ipv4Address remote_address{};
    uint16_t local_port = 0;
    uint16_t remote_port = 0;

    bool operator==(const TcpFlow&) const noexcept = default;
};

struct TcpSegment {
    TcpFlow flow;
    uint32_t sequence = 0;
    uint32_t acknowledgement = 0;
    uint16_t window = 0;
    TcpFlags flags{};
    std::optional<uint16_t> maximum_segment_size{};
    std::optional<uint8_t> window_scale{};
    std::optional<std::pair<uint32_t, uint32_t>> timestamp{};
    bool sack_permitted = false;
    std::array<std::pair<uint32_t, uint32_t>, 4> sack{};
    uint8_t sack_count = 0;
    TcpPayload payload{};

    uint32_t sequence_length() const noexcept {
        return static_cast<uint32_t>(payload.size()) + flags.syn + flags.fin;
    }
};

TcpSegment decode_segment(const Ipv4View& ip, const TcpView& wire, TcpPayload payload) noexcept;
size_t segment_header_length(const TcpSegment& segment) noexcept;
std::expected<size_t, ParseError> encode_segment(std::span<std::byte> out, const TcpSegment& segment,
                                               bool skip_checksum) noexcept;

} // namespace galay::dpdk::tcp

#endif
