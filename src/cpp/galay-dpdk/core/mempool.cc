/** @file mempool.cc
 *  @brief 报文池生命周期、预留头部空间和分配边界检查。
 */
#include "mempool.h"

#include <algorithm>
#include <cerrno>
#include <utility>
#include <rte_errno.h>

namespace galay::dpdk {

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
    return allocate(headroom, length, RTE_MBUF_PORT_INVALID, 0);
}

/// @brief 先接管分配出的 mbuf，再设置头部预留、初始数据长度及队列元数据。
std::expected<Mbuf, DpdkError> Mempool::allocate(size_t headroom, size_t length,
                                               uint16_t port, uint16_t queue) const noexcept {
    if (!m_pool) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    auto* raw = rte_pktmbuf_alloc(m_pool);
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
