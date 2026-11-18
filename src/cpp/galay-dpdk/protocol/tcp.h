/** @file tcp.h
 *  @brief TCP 段视图、选项迭代与构造。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 头部及选项先整体校验，迭代与载荷访问不分配内存。
 */
#ifndef GALAY_DPDK_PROTOCOL_TCP_H
#define GALAY_DPDK_PROTOCOL_TCP_H

#include "ipv4.h"

#include <optional>
#include <utility>

namespace galay::dpdk {

struct TcpFlags {
    bool fin : 1 = false;
    bool syn : 1 = false;
    bool rst : 1 = false;
    bool psh : 1 = false;
    bool ack : 1 = false;
    bool urg : 1 = false;
    bool ece : 1 = false;
    bool cwr : 1 = false;
};

enum class TcpOptionKind : uint8_t {
    kEnd = 0, kNoOperation = 1, kMaximumSegmentSize = 2, kWindowScale = 3,
    kSackPermitted = 4, kSack = 5, kTimestamp = 8,
};

struct TcpOption {
    TcpOptionKind kind;
    std::span<const std::byte> data;
};

class TcpOptionIterator {
public:
    TcpOption operator*() const noexcept;
    TcpOptionIterator& operator++() noexcept;
    bool operator==(const TcpOptionIterator& other) const noexcept;

private:
    friend class TcpOptionRange;
    explicit TcpOptionIterator(std::span<const std::byte> remaining) noexcept;

    std::span<const std::byte> m_remaining;
};

class TcpOptionRange {
public:
    TcpOptionIterator begin() const noexcept { return TcpOptionIterator{m_options}; }
    TcpOptionIterator end() const noexcept { return TcpOptionIterator{{}}; }

private:
    friend class TcpView;
    explicit TcpOptionRange(std::span<const std::byte> options) noexcept : m_options(options) {}

    std::span<const std::byte> m_options;
};

class TcpView {
public:
    static constexpr size_t kMinHeaderLength = 20;

    uint16_t source_port() const noexcept;
    uint16_t destination_port() const noexcept;
    uint32_t sequence() const noexcept;
    uint32_t acknowledgement() const noexcept;
    uint8_t header_length() const noexcept;
    TcpFlags flags() const noexcept;
    uint16_t window() const noexcept;
    uint16_t urgent_pointer() const noexcept;
    TcpOptionRange options() const noexcept;
    std::span<const std::byte> payload() const noexcept;

    std::optional<uint16_t> maximum_segment_size() const noexcept;
    std::optional<uint8_t> window_scale() const noexcept;
    bool sack_permitted() const noexcept;
    std::optional<std::pair<uint32_t, uint32_t>> timestamp() const noexcept;
    size_t sack_blocks(std::span<std::pair<uint32_t, uint32_t>, 4> out) const noexcept;

private:
    TcpView(std::span<const std::byte> bytes, uint8_t header_length) noexcept
        : m_bytes(bytes), m_header_length(header_length) {}
    friend std::expected<TcpView, ParseError> parse_tcp(std::span<const std::byte>,
        std::span<const uint8_t, 4>, std::span<const uint8_t, 4>, bool) noexcept;
    std::span<const std::byte> find_option(TcpOptionKind kind) const noexcept;

    std::span<const std::byte> m_bytes;
    uint8_t m_header_length;
};

struct TcpSpec {
    uint16_t source_port = 0;
    uint16_t destination_port = 0;
    uint32_t sequence = 0;
    uint32_t acknowledgement = 0;
    TcpFlags flags{};
    uint16_t window = 0;
    uint16_t urgent_pointer = 0;
    std::span<const std::byte> options{};
};

std::expected<TcpView, ParseError>
parse_tcp(std::span<const std::byte> segment, std::span<const uint8_t, 4> source_address,
          std::span<const uint8_t, 4> destination_address, bool skip_checksum) noexcept;

std::expected<size_t, ParseError>
write_tcp(std::span<std::byte> out, const TcpSpec& spec, std::span<const uint8_t, 4> source_address,
          std::span<const uint8_t, 4> destination_address, bool skip_checksum) noexcept;

} // namespace galay::dpdk

#endif
