/** @file mempool.cc
 *  @brief 报文池生命周期、批量分配/回收、预留头部空间和分配边界检查。
 */
#include "mempool.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <utility>
#include <rte_cycles.h>
#include <rte_errno.h>

namespace galay::dpdk {

namespace detail {

uint64_t read_tsc_fallback() noexcept {
    return rte_get_tsc_cycles();
}

void free_mbuf(rte_mbuf* raw) noexcept {
    rte_pktmbuf_free(raw);
}

int chain_mbuf(rte_mbuf* head, rte_mbuf* tail) noexcept {
    return rte_pktmbuf_chain(head, tail);
}

void retain_mbuf(rte_mbuf* raw) noexcept {
    // rte_pktmbuf_refcnt_update 已自动遍历整条多段链，禁止外层再按 seg->next 循环。
    rte_pktmbuf_refcnt_update(raw, 1);
}

} // namespace detail

/// @brief 验证名称、容量和数据区配置，以默认或指定的数据区大小创建 DPDK 池。
std::expected<Mempool, DpdkError> Mempool::create(const MempoolConfig& config) {
    if (config.name.empty() || config.capacity == 0 ||
        (config.data_room_size != 0 && config.data_room_size <= RTE_PKTMBUF_HEADROOM)) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    const auto room = config.data_room_size == 0 ? RTE_MBUF_DEFAULT_BUF_SIZE : config.data_room_size;
    const auto cache = config.cache_size.value_or(std::min<uint32_t>(256, config.capacity / 4));
    auto* pool = rte_pktmbuf_pool_create(config.name.c_str(), config.capacity, cache,
                                         0, room, config.socket_id);
    if (!pool) {
        return std::unexpected(DpdkError{DpdkErrorCode::kMempoolCreateFailed, rte_errno});
    }
    return Mempool{pool};
}

/// @brief 将池指针和清理责任移入，源对象不再持有池。
Mempool::Mempool(Mempool&& other) noexcept : m_pool(std::exchange(other.m_pool, nullptr)) {}

/// @brief 尝试释放池；报文仍在使用时不释放，只报告清理失败。
Mempool::~Mempool() { detail::report_cleanup_error(close()); }

/// @brief 分配不绑定端口的报文，队列元数据置为默认值 0。
std::expected<Mbuf, DpdkError> Mempool::allocate(size_t headroom, size_t length) const noexcept {
    return allocate_from(m_pool, headroom, length, RTE_MBUF_PORT_INVALID, 0);
}

/// @brief 先接管分配出的 mbuf，再设置头部预留、初始数据长度及队列元数据。
std::expected<Mbuf, DpdkError> Mempool::allocate_from(rte_mempool* pool, size_t headroom, size_t length,
                                                      uint16_t port, uint16_t queue) noexcept {
    if (!pool) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    if (headroom > std::numeric_limits<uint16_t>::max() || length > std::numeric_limits<uint16_t>::max()) {
        return std::unexpected(DpdkError{DpdkErrorCode::kMbufBounds, ENOSPC});
    }
    auto* raw = rte_pktmbuf_alloc(pool);
    if (!raw) {
        return std::unexpected(DpdkError{DpdkErrorCode::kMbufAllocFailed, ENOBUFS});
    }
    auto packet = Mbuf::adopt(raw, queue);
    headroom = std::max(headroom, static_cast<size_t>(raw->data_off));
    if (headroom > raw->buf_len || length > raw->buf_len - headroom) {
        return std::unexpected(DpdkError{DpdkErrorCode::kMbufBounds, ENOSPC});
    }
    raw->data_off = static_cast<uint16_t>(headroom);
    raw->port = port;
    if (!rte_pktmbuf_append(raw, static_cast<uint16_t>(length))) {
        return std::unexpected(DpdkError{DpdkErrorCode::kMbufBounds, ENOSPC});
    }
    return packet;
}

/// @brief 批量从底层 pool 分配并初始化 mbuf，越界时统一批量释放。
std::expected<void, DpdkError> Mempool::allocate_bulk_from(rte_mempool* pool, std::span<rte_mbuf*> out,
                                                           size_t headroom, size_t length,
                                                           uint16_t port) noexcept {
    if (!pool || out.size() > std::numeric_limits<unsigned>::max()) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    if (headroom > std::numeric_limits<uint16_t>::max() || length > std::numeric_limits<uint16_t>::max()) {
        return std::unexpected(DpdkError{DpdkErrorCode::kMbufBounds, ENOSPC});
    }
    if (out.empty()) {
        return {};
    }
    const auto count = static_cast<unsigned>(out.size());
    if (rte_pktmbuf_alloc_bulk(pool, out.data(), count) != 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kMbufAllocFailed, ENOBUFS});
    }
    for (auto* raw : out) {
        const size_t effective_headroom = std::max(headroom, static_cast<size_t>(raw->data_off));
        if (effective_headroom > raw->buf_len || length > raw->buf_len - effective_headroom) {
            rte_pktmbuf_free_bulk(out.data(), count);
            return std::unexpected(DpdkError{DpdkErrorCode::kMbufBounds, ENOSPC});
        }
        raw->data_off = static_cast<uint16_t>(effective_headroom);
        raw->port = port;
        if (!rte_pktmbuf_append(raw, static_cast<uint16_t>(length))) {
            rte_pktmbuf_free_bulk(out.data(), count);
            return std::unexpected(DpdkError{DpdkErrorCode::kMbufBounds, ENOSPC});
        }
    }
    return {};
}

/// @brief 批量释放紧凑数组中的原始 mbuf。
void Mempool::free_bulk(std::span<rte_mbuf*> packets) noexcept {
    constexpr size_t kMaxChunk = std::numeric_limits<unsigned>::max();
    while (!packets.empty()) {
        const size_t chunk = std::min(packets.size(), kMaxChunk);
        rte_pktmbuf_free_bulk(packets.data(), static_cast<unsigned>(chunk));
        packets = packets.subspan(chunk);
    }
}

/// @brief 返回底层池所在 NUMA 节点编号，已关闭时返回 -1。
int Mempool::socket_id() const noexcept { return m_pool ? m_pool->socket_id : -1; }

/// @brief 返回每个 mbuf 的数据室容量，已关闭时返回 0。
uint16_t Mempool::data_room_size() const noexcept { return m_pool ? rte_pktmbuf_data_room_size(m_pool) : 0; }

/// @brief 查询 DPDK 池的可用对象计数，没有池时返回 0。
uint32_t Mempool::available() const noexcept { return m_pool ? rte_mempool_avail_count(m_pool) : 0; }

/// @brief 仅在没有借出报文时释放池；若仍有引用，保留池以便稍后重试。
std::expected<void, DpdkError> Mempool::close() noexcept {
    if (m_pool) {
        if (rte_mempool_in_use_count(m_pool) != 0) {
            return std::unexpected(DpdkError{DpdkErrorCode::kMempoolInUse, EBUSY});
        }
        rte_mempool_free(std::exchange(m_pool, nullptr));
    }
    return {};
}

} // namespace galay::dpdk
