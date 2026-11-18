#include "mempool.h"

#include <algorithm>
#include <cerrno>
#include <utility>
#include <rte_errno.h>

namespace galay::dpdk {

std::expected<Mempool, DpdkError> Mempool::create(const MempoolConfig& config) {
    if (config.name.empty() || config.capacity == 0 ||
        (config.data_room_size != 0 && config.data_room_size <= RTE_PKTMBUF_HEADROOM)) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    const auto room = config.data_room_size == 0 ? RTE_MBUF_DEFAULT_BUF_SIZE : config.data_room_size;
    auto* pool = rte_pktmbuf_pool_create(config.name.c_str(), config.capacity, config.cache_size,
                                         0, room, config.socket_id);
    if (!pool) {
        return std::unexpected(DpdkError{DpdkErrorCode::kMempoolCreateFailed, rte_errno});
    }
    return Mempool{pool};
}

Mempool::Mempool(Mempool&& other) noexcept : m_pool(std::exchange(other.m_pool, nullptr)) {}
Mempool::~Mempool() { detail::report_cleanup_error(close()); }

std::expected<Mbuf, DpdkError> Mempool::allocate(size_t headroom, size_t length) const noexcept {
    return allocate(headroom, length, RTE_MBUF_PORT_INVALID, 0);
}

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

uint32_t Mempool::available() const noexcept { return m_pool ? rte_mempool_avail_count(m_pool) : 0; }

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
