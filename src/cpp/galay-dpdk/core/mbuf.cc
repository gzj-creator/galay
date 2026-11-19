/** @file mbuf.cc
 *  @brief mbuf 引用转移、缓冲区范围调整与卸载元数据。
 */
#include "mbuf.h"

#include <cerrno>
#include <utility>

namespace galay::dpdk {

/// @brief 移入首段指针和队列编号，同时将源句柄置空。
Mbuf::Mbuf(Mbuf&& other) noexcept : m_raw(other.release()), m_queue(other.m_queue) {}

/// @brief 非自赋值时归还原引用，再移入源报文和队列编号。
Mbuf& Mbuf::operator=(Mbuf&& other) noexcept {
    if (this != &other) {
        rte_pktmbuf_free(m_raw);
        m_raw = other.release();
        m_queue = other.m_queue;
    }
    return *this;
}

/// @brief 向 DPDK 归还所持引用，空句柄无需释放报文。
Mbuf::~Mbuf() { rte_pktmbuf_free(m_raw); }

/// @brief 仅当底层报文存在且由单个分段组成时返回 true。
bool Mbuf::is_contiguous() const noexcept { return m_raw && rte_pktmbuf_is_contiguous(m_raw) != 0; }

/// @brief 从首段数据起点构造可写视图，长度不包含其他分段。
std::span<std::byte> Mbuf::data() noexcept {
    return m_raw ? std::span{rte_pktmbuf_mtod(m_raw, std::byte*), m_raw->data_len} : std::span<std::byte>{};
}

/// @brief 从首段数据起点构造只读视图，空句柄返回空视图。
std::span<const std::byte> Mbuf::data() const noexcept {
    return m_raw ? std::span{rte_pktmbuf_mtod(m_raw, const std::byte*), m_raw->data_len} :
                   std::span<const std::byte>{};
}

/// @brief 借用从首段缓冲区起点到当前数据起点之间的可写区间。
std::span<std::byte> Mbuf::headroom() noexcept {
    return m_raw ? std::span{static_cast<std::byte*>(m_raw->buf_addr), m_raw->data_off} : std::span<std::byte>{};
}

/// @brief 检查预留空间后前移数据起点，返回调用者需要填充的新增区域。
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

/// @brief 在首段范围内跳过前导字节，由 DPDK 同步调整数据长度。
std::expected<void, DpdkError> Mbuf::adjust_head(size_t length) noexcept {
    if (!m_raw || length > m_raw->data_len || !rte_pktmbuf_adj(m_raw, static_cast<uint16_t>(length))) {
        return std::unexpected(DpdkError{DpdkErrorCode::kMbufBounds, EINVAL});
    }
    return {};
}

/// @brief 验证报文连续且长度足够后缩短尾部，不搬移剩余数据。
std::expected<void, DpdkError> Mbuf::trim(size_t length) noexcept {
    if (!is_contiguous() || length > m_raw->data_len || rte_pktmbuf_trim(m_raw, static_cast<uint16_t>(length)) != 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kMbufBounds, EINVAL});
    }
    return {};
}

/// @brief 返回 mbuf 的端口元数据，空句柄返回无效端口编号。
uint16_t Mbuf::port() const noexcept { return m_raw ? m_raw->port : RTE_MBUF_PORT_INVALID; }

/// @brief 将 IPv4 头校验标志映射为通过、失败或未验证，不重新计算校验和。
ChecksumStatus Mbuf::ip_checksum() const noexcept {
    const uint64_t flags = m_raw ? m_raw->ol_flags & RTE_MBUF_F_RX_IP_CKSUM_MASK : 0;
    if (flags == RTE_MBUF_F_RX_IP_CKSUM_GOOD) {
        return ChecksumStatus::kGood;
    }
    return flags == RTE_MBUF_F_RX_IP_CKSUM_BAD ? ChecksumStatus::kBad : ChecksumStatus::kUnverified;
}

/// @brief 将传输层校验标志映射为通过、失败或未验证，不重新计算校验和。
ChecksumStatus Mbuf::l4_checksum() const noexcept {
    const uint64_t flags = m_raw ? m_raw->ol_flags & RTE_MBUF_F_RX_L4_CKSUM_MASK : 0;
    if (flags == RTE_MBUF_F_RX_L4_CKSUM_GOOD) {
        return ChecksumStatus::kGood;
    }
    return flags == RTE_MBUF_F_RX_L4_CKSUM_BAD ? ChecksumStatus::kBad : ChecksumStatus::kUnverified;
}

/// @brief 替换 TX 卸载标志并重新填写卸载长度字段，保留非 TX 标志。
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

/// @brief 返回所持指针并将句柄置空，不减少引用计数。
rte_mbuf* Mbuf::release() noexcept { return std::exchange(m_raw, nullptr); }
/// @brief 为交入的既有引用加上队列元数据，不重新分配报文。
Mbuf Mbuf::adopt(rte_mbuf* raw, uint16_t queue) noexcept { return Mbuf{raw, queue}; }

} // namespace galay::dpdk
