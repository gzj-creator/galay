/** @file mbuf.h
 *  @brief 独占所有权的报文缓冲区。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details data() 借用第一个分段；连续报文必须先检查 is_contiguous()。
 */
#ifndef GALAY_DPDK_CORE_MBUF_H
#define GALAY_DPDK_CORE_MBUF_H

#include "../common/error.h"

#include <cstddef>
#include <span>
#include <rte_mbuf.h>

namespace galay::dpdk {

enum class ChecksumStatus : uint8_t { kUnverified, kGood, kBad };

class Mbuf {
public:
    Mbuf() noexcept = default;
    Mbuf(Mbuf&& other) noexcept;
    Mbuf& operator=(Mbuf&& other) noexcept;
    ~Mbuf();

    explicit operator bool() const noexcept { return m_raw != nullptr; }
    bool is_contiguous() const noexcept;
    std::span<std::byte> data() noexcept;
    std::span<const std::byte> data() const noexcept;
    std::span<std::byte> headroom() noexcept;
    std::expected<std::span<std::byte>, DpdkError> prepend_span(size_t length) noexcept;
    std::expected<void, DpdkError> adjust_head(size_t length) noexcept;
    std::expected<void, DpdkError> trim(size_t length) noexcept;
    uint16_t port() const noexcept;
    uint16_t queue() const noexcept { return m_queue; }
    ChecksumStatus ip_checksum() const noexcept;
    ChecksumStatus l4_checksum() const noexcept;

    void set_tx_offload(uint64_t flags, uint16_t l2_length, uint16_t l3_length,
                        uint16_t l4_length = 0, uint16_t segment_size = 0) noexcept;

    rte_mbuf* release() noexcept;
    static Mbuf adopt(rte_mbuf* raw, uint16_t queue = 0) noexcept;

private:
    Mbuf(rte_mbuf* raw, uint16_t queue) noexcept : m_raw(raw), m_queue(queue) {}

    rte_mbuf* m_raw = nullptr;
    uint16_t m_queue = 0;
};

} // namespace galay::dpdk

#endif
