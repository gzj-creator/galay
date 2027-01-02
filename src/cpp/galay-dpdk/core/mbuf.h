/** @file mbuf.h
 *  @brief 全内联、支持多段链式与引用计数的报文缓冲区句柄。
 *  @author galay-dpdk
 *  @version 2.0
 *  @details data() 借用首段；packet_length()/for_each_segment() 覆盖完整多段链。
 */
#ifndef GALAY_DPDK_CORE_MBUF_H
#define GALAY_DPDK_CORE_MBUF_H

#include "../common/error.h"
#include "../../galay-utils/common/defn.hpp"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <rte_mbuf.h>

namespace galay::dpdk {

namespace detail {

inline void cpu_pause() noexcept {
    ::galay::utils::cpu_pause();
}

uint64_t read_tsc_fallback() noexcept;

inline uint64_t read_tsc() noexcept {
#if defined(__x86_64__) || defined(__i386__)
    return __builtin_ia32_rdtsc();
#else
    return read_tsc_fallback();
#endif
}

void free_mbuf(rte_mbuf* raw) noexcept;
int chain_mbuf(rte_mbuf* head, rte_mbuf* tail) noexcept;
void retain_mbuf(rte_mbuf* raw) noexcept;

} // namespace detail

/// @brief PMD 提供的 RX 校验结果；kUnverified 不代表校验通过。
enum class ChecksumStatus : uint8_t { kUnverified, kGood, kBad };

/// @brief 持有一个 rte_mbuf（或其多段链）引用，所有热操作均内联。
class Mbuf {
public:
    /// @brief 构造不持有报文的句柄。
    Mbuf() noexcept = default;
    /// @brief 禁止隐式拷贝，需共享引用时显式调用 retain()。
    Mbuf(const Mbuf&) = delete;
    Mbuf& operator=(const Mbuf&) = delete;

    /// @brief 转移报文引用及队列编号。
    Mbuf(Mbuf&& other) noexcept : m_raw(other.release()), m_queue(other.m_queue) {}

    /// @brief 释放当前引用，再接管源对象持有的引用。
    Mbuf& operator=(Mbuf&& other) noexcept {
        if (this != &other) {
            if (m_raw) {
                detail::free_mbuf(m_raw);
            }
            m_raw = other.release();
            m_queue = other.m_queue;
        }
        return *this;
    }

    /// @brief 归还仍由本对象持有的引用。
    ~Mbuf() {
        if (m_raw) {
            detail::free_mbuf(m_raw);
        }
    }

    /// @brief 检查句柄是否持有报文。
    explicit operator bool() const noexcept { return m_raw != nullptr; }
    /// @brief 仅在持有单分段报文时返回 true。
    bool is_contiguous() const noexcept { return m_raw != nullptr && m_raw->nb_segs == 1; }
    /// @brief 返回整条链的数据总字节数（pkt_len）；空句柄返回 0。
    size_t packet_length() const noexcept { return m_raw ? static_cast<size_t>(m_raw->pkt_len) : 0; }
    /// @brief 返回链中分段数（nb_segs）；空句柄返回 0。
    uint16_t segment_count() const noexcept { return m_raw ? m_raw->nb_segs : 0; }
    /// @brief 返回首段底层缓冲区总容量（buf_len），用于 truesize 记账。
    uint32_t buffer_length() const noexcept { return m_raw ? static_cast<uint32_t>(m_raw->buf_len) : 0; }

    /// @brief 借用第一个分段的可写数据；空句柄返回空视图，调整缓冲区后须重新取视图。
    std::span<std::byte> data() noexcept {
        return m_raw ? std::span{rte_pktmbuf_mtod(m_raw, std::byte*), m_raw->data_len} : std::span<std::byte>{};
    }

    /// @brief 只读借用首段数据；空句柄返回空视图，调整缓冲区后须重新取视图。
    std::span<const std::byte> data() const noexcept {
        return m_raw ? std::span{rte_pktmbuf_mtod(m_raw, const std::byte*), m_raw->data_len}
                     : std::span<const std::byte>{};
    }

    /// @brief 按顺序遍历所有分段的只读字节视图，支持多段报文校验或复制。
    template <typename Fn>
    void for_each_segment(Fn&& fn) const noexcept {
        for (const rte_mbuf* seg = m_raw; seg != nullptr; seg = seg->next) {
            fn(std::span<const std::byte>{rte_pktmbuf_mtod(seg, const std::byte*), seg->data_len});
        }
    }

    /// @brief 借用首段数据起点之前的可写空间；空句柄返回空视图。
    std::span<std::byte> headroom() noexcept {
        return m_raw ? std::span{static_cast<std::byte*>(m_raw->buf_addr), m_raw->data_off} : std::span<std::byte>{};
    }

    /// @brief 将 length 个头部预留字节纳入数据区；成功返回新增区域，空间不足返回 kMbufBounds。
    std::expected<std::span<std::byte>, DpdkError> prepend_span(size_t length) noexcept {
        if (!m_raw || length > std::numeric_limits<uint16_t>::max() || length > m_raw->data_off ||
            std::numeric_limits<uint32_t>::max() - m_raw->pkt_len < length) {
            return std::unexpected(DpdkError{DpdkErrorCode::kMbufBounds, ENOSPC});
        }
        const auto n = static_cast<uint16_t>(length);
        m_raw->data_off = static_cast<uint16_t>(m_raw->data_off - n);
        m_raw->data_len = static_cast<uint16_t>(m_raw->data_len + n);
        m_raw->pkt_len += n;
        return std::span{rte_pktmbuf_mtod(m_raw, std::byte*), length};
    }

    /// @brief 从首段数据起点移除 length 字节；空句柄或越界返回 kMbufBounds。
    std::expected<void, DpdkError> adjust_head(size_t length) noexcept {
        if (!m_raw || length > std::numeric_limits<uint16_t>::max() || length > m_raw->data_len) {
            return std::unexpected(DpdkError{DpdkErrorCode::kMbufBounds, EINVAL});
        }
        const auto n = static_cast<uint16_t>(length);
        m_raw->data_off = static_cast<uint16_t>(m_raw->data_off + n);
        m_raw->data_len = static_cast<uint16_t>(m_raw->data_len - n);
        m_raw->pkt_len -= n;
        return {};
    }

    /// @brief 从连续报文尾部移除 length 字节；非连续或越界返回 kMbufBounds。
    std::expected<void, DpdkError> trim(size_t length) noexcept {
        if (!is_contiguous() || length > std::numeric_limits<uint16_t>::max() || length > m_raw->data_len) {
            return std::unexpected(DpdkError{DpdkErrorCode::kMbufBounds, EINVAL});
        }
        const auto n = static_cast<uint16_t>(length);
        m_raw->data_len = static_cast<uint16_t>(m_raw->data_len - n);
        m_raw->pkt_len -= n;
        return {};
    }

    /// @brief 将 tail 链接到当前报文链尾部，零拷贝组装多段报文；失败时保留 tail 所有权。
    std::expected<void, DpdkError> chain(Mbuf&& tail) noexcept {
        if (!m_raw || !tail.m_raw) {
            return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
        }
        size_t head_steps = 0;
        for (const rte_mbuf* seg = m_raw; seg != nullptr; seg = seg->next) {
            if (++head_steps > RTE_MBUF_MAX_NB_SEGS || rte_mbuf_refcnt_read(seg) != 1) {
                return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
            }
            size_t tail_steps = 0;
            for (const rte_mbuf* tseg = tail.m_raw; tseg != nullptr; tseg = tseg->next) {
                if (++tail_steps > RTE_MBUF_MAX_NB_SEGS || seg == tseg) {
                    return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
                }
            }
        }
        if (static_cast<uint32_t>(m_raw->nb_segs) + static_cast<uint32_t>(tail.m_raw->nb_segs) > RTE_MBUF_MAX_NB_SEGS ||
            std::numeric_limits<uint32_t>::max() - m_raw->pkt_len < tail.m_raw->pkt_len) {
            return std::unexpected(DpdkError{DpdkErrorCode::kMbufBounds, EOVERFLOW});
        }
        if (detail::chain_mbuf(m_raw, tail.m_raw) != 0) {
            return std::unexpected(DpdkError{DpdkErrorCode::kMbufBounds, EOVERFLOW});
        }
        static_cast<void>(tail.release());
        return {};
    }

    /// @brief 为链中所有分段递增引用计数，返回共享底层缓冲的新句柄。
    Mbuf retain() const noexcept {
        if (!m_raw) {
            return {};
        }
        detail::retain_mbuf(m_raw);
        return Mbuf{m_raw, m_queue};
    }

    /// @brief 返回报文端口元数据；空句柄返回 RTE_MBUF_PORT_INVALID。
    uint16_t port() const noexcept { return m_raw ? m_raw->port : RTE_MBUF_PORT_INVALID; }
    /// @brief 返回随句柄记录的队列编号，仅在持有报文时作为队列元数据使用。
    uint16_t queue() const noexcept { return m_queue; }
    /// @brief 只读借用底层原始指针，不转移所有权。
    rte_mbuf* raw() noexcept { return m_raw; }
    const rte_mbuf* raw() const noexcept { return m_raw; }

    /// @brief 读取 PMD 标记的 RX IPv4 头校验结果。
    ChecksumStatus ip_checksum() const noexcept {
        const uint64_t flags = m_raw ? m_raw->ol_flags & RTE_MBUF_F_RX_IP_CKSUM_MASK : 0;
        if (flags == RTE_MBUF_F_RX_IP_CKSUM_GOOD) {
            return ChecksumStatus::kGood;
        }
        return flags == RTE_MBUF_F_RX_IP_CKSUM_BAD ? ChecksumStatus::kBad : ChecksumStatus::kUnverified;
    }

    /// @brief 读取 PMD 标记的 RX 传输层校验结果。
    ChecksumStatus l4_checksum() const noexcept {
        const uint64_t flags = m_raw ? m_raw->ol_flags & RTE_MBUF_F_RX_L4_CKSUM_MASK : 0;
        if (flags == RTE_MBUF_F_RX_L4_CKSUM_GOOD) {
            return ChecksumStatus::kGood;
        }
        return flags == RTE_MBUF_F_RX_L4_CKSUM_BAD ? ChecksumStatus::kBad : ChecksumStatus::kUnverified;
    }

    /// @brief 读取 PMD 写入的硬件 RX 时间戳；未启用硬件时间戳卸载或本包无时间戳时返回空。
    std::optional<uint64_t> rx_timestamp() const noexcept;

    /** @brief 设置 mbuf 的 TX 卸载标志及各层头长，不修改报文字段或端口配置。
     *  @param flags RTE_MBUF_F_TX_* 标志，替换原有 TX 标志并保留其他元数据标志。
     *  @param l2_length 链路层头部字节数。
     *  @param l3_length 网络层头部字节数。
     *  @param l4_length 传输层头部字节数。
     *  @param segment_size 分段卸载（TSO）的每段载荷字节数；非分段时为 0。
     */
    void set_tx_offload(uint64_t flags, uint16_t l2_length, uint16_t l3_length,
                        uint16_t l4_length = 0, uint16_t segment_size = 0) noexcept {
        if (m_raw) {
            m_raw->ol_flags = (m_raw->ol_flags & ~RTE_MBUF_F_TX_OFFLOAD_MASK) | (flags & RTE_MBUF_F_TX_OFFLOAD_MASK);
            m_raw->tx_offload = 0;
            m_raw->l2_len = l2_length;
            m_raw->l3_len = l3_length;
            m_raw->l4_len = l4_length;
            m_raw->tso_segsz = segment_size;
        }
    }

    /// @brief 交出底层引用而不释放，清空本句柄；接收者负责后续提交或释放。
    rte_mbuf* release() noexcept { return std::exchange(m_raw, nullptr); }
    /// @brief 接管 raw 的既有引用，不增加引用计数；raw 为空时得到空句柄。
    static Mbuf adopt(rte_mbuf* raw, uint16_t queue = 0) noexcept { return Mbuf{raw, queue}; }

private:
    Mbuf(rte_mbuf* raw, uint16_t queue) noexcept : m_raw(raw), m_queue(queue) {}

    rte_mbuf* m_raw = nullptr;
    uint16_t m_queue = 0;
};

} // namespace galay::dpdk

#endif
