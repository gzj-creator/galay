/** @file queue_context.cc
 *  @brief 单队列 RX 双级预取、原生 rte_mbuf* TX 零倒腾提交与空闲 TX 描述符回收。
 */
#include "queue_context.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <utility>
#include <rte_ethdev.h>
#include <rte_prefetch.h>

namespace galay::dpdk {

QueueContext::QueueContext(rte_mempool* rx_pool, rte_mempool* tx_pool, uint16_t port_id, uint16_t queue_id,
                           uint16_t mtu, uint16_t tx_burst, uint64_t rx_offloads, uint64_t tx_offloads) noexcept
    : m_rx_pool(rx_pool), m_tx_pool(tx_pool), m_port_id(port_id), m_queue_id(queue_id), m_mtu(mtu),
      m_tx_burst(tx_burst), m_rx_offloads(rx_offloads), m_tx_offloads(tx_offloads) {}

QueueContext::QueueContext(QueueContext&& other) noexcept
    : m_rx_pool(std::exchange(other.m_rx_pool, nullptr)), m_tx_pool(std::exchange(other.m_tx_pool, nullptr)),
      m_port_id(other.m_port_id), m_queue_id(other.m_queue_id), m_mtu(other.m_mtu),
      m_tx_burst(other.m_tx_burst), m_pending(std::exchange(other.m_pending, 0)),
      m_now_tsc(other.m_now_tsc), m_rx_offloads(other.m_rx_offloads), m_tx_offloads(other.m_tx_offloads),
      m_stats(other.m_stats), m_tx_ring(other.m_tx_ring) {}

QueueContext::~QueueContext() {
    if (m_pending > 0) {
        Mempool::free_bulk(std::span{m_tx_ring}.first(m_pending));
        m_pending = 0;
    }
}

std::expected<QueueContext, DpdkError> QueueContext::create(const Port& port, uint16_t queue_id,
                                                            uint16_t tx_burst) noexcept {
    if (!port.m_started || !port.m_rx_pool || queue_id >= port.queue_count() ||
        tx_burst == 0 || tx_burst > kMaxBurst) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    return QueueContext{port.m_rx_pool, port.m_rx_pool, port.id(), queue_id, port.mtu(),
                        tx_burst, port.rx_offloads(), port.tx_offloads()};
}

std::expected<QueueContext, DpdkError> QueueContext::create(const Port& port, uint16_t queue_id,
                                                            const Mempool& tx_header_pool,
                                                            uint16_t tx_burst) noexcept {
    rte_mempool* tx_raw = tx_header_pool.native_handle();
    if (!port.m_started || !port.m_rx_pool || !tx_raw || queue_id >= port.queue_count() ||
        tx_burst == 0 || tx_burst > kMaxBurst) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    return QueueContext{port.m_rx_pool, tx_raw, port.id(), queue_id, port.mtu(),
                        tx_burst, port.rx_offloads(), port.tx_offloads()};
}

bool QueueContext::has_multi_seg_tx() const noexcept {
    return (m_tx_offloads & RTE_ETH_TX_OFFLOAD_MULTI_SEGS) != 0;
}

bool QueueContext::has_tso() const noexcept {
    return (m_tx_offloads & RTE_ETH_TX_OFFLOAD_TCP_TSO) != 0;
}

std::expected<Mbuf, DpdkError> QueueContext::allocate(size_t headroom, size_t length) noexcept {
    if (!m_rx_pool) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    auto packet = Mempool::allocate_from(m_rx_pool, headroom, length, m_port_id, m_queue_id);
    if (!packet) {
        ++m_stats.allocation_failures;
    }
    return packet;
}

std::expected<Mbuf, DpdkError> QueueContext::allocate_header(size_t headroom, size_t length) noexcept {
    if (!m_tx_pool) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    auto packet = Mempool::allocate_from(m_tx_pool, headroom, length, m_port_id, m_queue_id);
    if (!packet) {
        ++m_stats.allocation_failures;
    }
    return packet;
}

std::expected<void, DpdkError> QueueContext::send(Mbuf&& packet) noexcept {
    if (!m_rx_pool || !packet) {
        ++m_stats.tx_rejected;
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    if (m_pending == m_tx_burst) {
        ++m_stats.tx_rejected;
        return std::unexpected(DpdkError{DpdkErrorCode::kTxQueueFull, ENOBUFS});
    }
    m_tx_ring[m_pending++] = packet.release();
    return {};
}

TxBurst QueueContext::flush() noexcept {
    if (m_pending == 0) {
        return {};
    }
    const uint16_t submitted = m_pending;
    const uint16_t sent = rte_eth_tx_burst(m_port_id, m_queue_id, m_tx_ring.data(), submitted);
    const uint16_t remaining = static_cast<uint16_t>(submitted - sent);
    if (remaining > 0 && sent > 0) {
        // memmove 返回目标地址，不报告错误。
        static_cast<void>(std::memmove(m_tx_ring.data(), m_tx_ring.data() + sent,
                                       static_cast<size_t>(remaining) * sizeof(rte_mbuf*)));
    }
    m_pending = remaining;
    m_stats.tx_packets += sent;
    return {sent, m_pending};
}

uint32_t QueueContext::reclaim_tx_done(uint32_t max_count) noexcept {
    if (!m_rx_pool) {
        return 0;
    }
    const int cleaned = rte_eth_tx_done_cleanup(m_port_id, m_queue_id, max_count);
    return cleaned > 0 ? static_cast<uint32_t>(cleaned) : 0;
}

uint16_t QueueContext::receive(std::span<Mbuf> out, uint16_t prefetch, bool allow_multiseg) noexcept {
    if (!m_rx_pool || out.empty()) {
        return 0;
    }
    std::array<rte_mbuf*, kMaxBurst> raw;
    const auto limit = static_cast<uint16_t>(std::min(out.size(), size_t{kMaxBurst}));
    const uint16_t received = rte_eth_rx_burst(m_port_id, m_queue_id, raw.data(), limit);
    if (received == 0) {
        return 0;
    }
    m_stats.rx_packets += received;

    // 双级预取流水线：前导预取 mbuf 描述符首行，紧随其后预取报文头载荷首行。
    if (prefetch > 0) {
        const uint16_t meta_warmup = std::min<uint16_t>(static_cast<uint16_t>(prefetch * 2), received);
        for (uint16_t index = 0; index < meta_warmup; ++index) {
            rte_mbuf_prefetch_part1(raw[index]);
        }
        const uint16_t data_warmup = std::min<uint16_t>(prefetch, received);
        for (uint16_t index = 0; index < data_warmup; ++index) {
            rte_prefetch0(rte_pktmbuf_mtod(raw[index], const void*));
        }
    }

    std::array<rte_mbuf*, kMaxBurst> dropped;
    uint16_t dropped_count = 0;
    uint16_t accepted = 0;
    for (uint16_t index = 0; index < received; ++index) {
        if (prefetch > 0) {
            if (index + prefetch * 2 < received) {
                rte_mbuf_prefetch_part1(raw[index + prefetch * 2]);
            }
            if (index + prefetch < received) {
                rte_prefetch0(rte_pktmbuf_mtod(raw[index + prefetch], const void*));
            }
        }
        if (!allow_multiseg && !rte_pktmbuf_is_contiguous(raw[index])) {
            dropped[dropped_count++] = raw[index];
            ++m_stats.rx_noncontiguous;
            continue;
        }
        raw[index]->port = m_port_id;
        out[accepted++] = Mbuf::adopt(raw[index], m_queue_id);
    }
    if (dropped_count > 0) {
        Mempool::free_bulk(std::span{dropped}.first(dropped_count));
    }
    return accepted;
}

} // namespace galay::dpdk
