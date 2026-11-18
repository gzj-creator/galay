#include "mbuf.h"

#include <cerrno>
#include <utility>

namespace galay::dpdk {

Mbuf::Mbuf(Mbuf&& other) noexcept : m_raw(other.release()), m_queue(other.m_queue) {}

Mbuf& Mbuf::operator=(Mbuf&& other) noexcept {
    if (this != &other) {
        rte_pktmbuf_free(m_raw);
        m_raw = other.release();
        m_queue = other.m_queue;
    }
    return *this;
}

Mbuf::~Mbuf() { rte_pktmbuf_free(m_raw); }

bool Mbuf::is_contiguous() const noexcept { return m_raw && rte_pktmbuf_is_contiguous(m_raw) != 0; }

std::span<std::byte> Mbuf::data() noexcept {
    return m_raw ? std::span{rte_pktmbuf_mtod(m_raw, std::byte*), m_raw->data_len} : std::span<std::byte>{};
}

std::span<const std::byte> Mbuf::data() const noexcept {
    return m_raw ? std::span{rte_pktmbuf_mtod(m_raw, const std::byte*), m_raw->data_len} :
                   std::span<const std::byte>{};
}

std::span<std::byte> Mbuf::headroom() noexcept {
    return m_raw ? std::span{static_cast<std::byte*>(m_raw->buf_addr), m_raw->data_off} : std::span<std::byte>{};
}

std::expected<std::span<std::byte>, DpdkError> Mbuf::prepend_span(size_t length) noexcept {
    if (!m_raw || length > m_raw->data_off) {
        return std::unexpected(DpdkError{DpdkErrorCode::kMbufBounds, ENOSPC});
    }
    auto* bytes = rte_pktmbuf_prepend(m_raw, static_cast<uint16_t>(length));
    if (!bytes) {
        return std::unexpected(DpdkError{DpdkErrorCode::kMbufBounds, ENOSPC});
    }
    return std::span{reinterpret_cast<std::byte*>(bytes), length};
}

std::expected<void, DpdkError> Mbuf::adjust_head(size_t length) noexcept {
    if (!m_raw || length > m_raw->data_len || !rte_pktmbuf_adj(m_raw, static_cast<uint16_t>(length))) {
        return std::unexpected(DpdkError{DpdkErrorCode::kMbufBounds, EINVAL});
    }
    return {};
}

std::expected<void, DpdkError> Mbuf::trim(size_t length) noexcept {
    if (!is_contiguous() || length > m_raw->data_len || rte_pktmbuf_trim(m_raw, static_cast<uint16_t>(length)) != 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kMbufBounds, EINVAL});
    }
    return {};
}

uint16_t Mbuf::port() const noexcept { return m_raw ? m_raw->port : RTE_MBUF_PORT_INVALID; }

ChecksumStatus Mbuf::ip_checksum() const noexcept {
    const uint64_t flags = m_raw ? m_raw->ol_flags & RTE_MBUF_F_RX_IP_CKSUM_MASK : 0;
    if (flags == RTE_MBUF_F_RX_IP_CKSUM_GOOD) {
        return ChecksumStatus::kGood;
    }
    return flags == RTE_MBUF_F_RX_IP_CKSUM_BAD ? ChecksumStatus::kBad : ChecksumStatus::kUnverified;
}

ChecksumStatus Mbuf::l4_checksum() const noexcept {
    const uint64_t flags = m_raw ? m_raw->ol_flags & RTE_MBUF_F_RX_L4_CKSUM_MASK : 0;
    if (flags == RTE_MBUF_F_RX_L4_CKSUM_GOOD) {
        return ChecksumStatus::kGood;
    }
    return flags == RTE_MBUF_F_RX_L4_CKSUM_BAD ? ChecksumStatus::kBad : ChecksumStatus::kUnverified;
}

void Mbuf::set_tx_offload(uint64_t flags, uint16_t l2_length, uint16_t l3_length,
                          uint16_t l4_length, uint16_t segment_size) noexcept {
    if (m_raw) {
        m_raw->ol_flags = (m_raw->ol_flags & ~RTE_MBUF_F_TX_OFFLOAD_MASK) | (flags & RTE_MBUF_F_TX_OFFLOAD_MASK);
        m_raw->tx_offload = 0;
        m_raw->l2_len = l2_length;
        m_raw->l3_len = l3_length;
        m_raw->l4_len = l4_length;
        m_raw->tso_segsz = segment_size;
    }
}

rte_mbuf* Mbuf::release() noexcept { return std::exchange(m_raw, nullptr); }
Mbuf Mbuf::adopt(rte_mbuf* raw, uint16_t queue) noexcept { return Mbuf{raw, queue}; }

} // namespace galay::dpdk
