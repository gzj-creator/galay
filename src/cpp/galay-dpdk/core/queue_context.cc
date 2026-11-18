#include "queue_context.h"

#include <algorithm>
#include <cerrno>
#include <utility>
#include <rte_ethdev.h>

namespace galay::dpdk {

QueueContext::QueueContext(const Port& port, uint16_t queue_id, uint16_t tx_burst) noexcept
    : m_pool(port.m_pool), m_port_id(port.id()), m_queue_id(queue_id), m_tx_burst(tx_burst),
      m_tx_offloads(port.tx_offloads()) {}

QueueContext::QueueContext(QueueContext&& other) noexcept
    : m_pool(std::exchange(other.m_pool, nullptr)), m_port_id(other.m_port_id), m_queue_id(other.m_queue_id),
      m_tx_burst(other.m_tx_burst), m_pending(std::exchange(other.m_pending, 0)), m_now_tsc(other.m_now_tsc),
      m_tx_offloads(other.m_tx_offloads), m_stats(other.m_stats), m_packets(std::move(other.m_packets)) {}

std::expected<QueueContext, DpdkError> QueueContext::create(const Port& port, uint16_t queue_id,
                                                          uint16_t tx_burst) noexcept {
    if (!port.m_started || queue_id >= port.queue_count() || tx_burst == 0 || tx_burst > kMaxBurst) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    return QueueContext{port, queue_id, tx_burst};
}

std::expected<Mbuf, DpdkError> QueueContext::allocate(size_t headroom, size_t length) noexcept {
    if (!m_pool) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    auto packet = m_pool->allocate(headroom, length, m_port_id, m_queue_id);
    if (!packet) {
        ++m_stats.allocation_failures;
    }
    return packet;
}

std::expected<void, DpdkError> QueueContext::send(Mbuf&& packet) noexcept {
    if (!m_pool || !packet) {
        ++m_stats.tx_rejected;
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    if (m_pending == m_tx_burst) {
        ++m_stats.tx_rejected;
        return std::unexpected(DpdkError{DpdkErrorCode::kTxQueueFull, ENOBUFS});
    }
    m_packets[m_pending++] = std::move(packet);
    return {};
}

TxBurst QueueContext::flush() noexcept {
    if (m_pending == 0) {
        return {};
    }
    std::array<rte_mbuf*, kMaxBurst> raw;
    const auto submitted = std::exchange(m_pending, 0);
    for (uint16_t index = 0; index < submitted; ++index) {
        raw[index] = m_packets[index].release();
    }
    const auto sent = rte_eth_tx_burst(m_port_id, m_queue_id, raw.data(), submitted);
    for (uint16_t index = sent; index < submitted; ++index) {
        rte_pktmbuf_free(raw[index]);
    }
    const auto dropped = static_cast<uint16_t>(submitted - sent);
    m_stats.tx_packets += sent;
    m_stats.tx_dropped += dropped;
    return {sent, dropped};
}

uint16_t QueueContext::receive(std::span<Mbuf> out, uint16_t prefetch) noexcept {
    if (!m_pool || out.empty()) {
        return 0;
    }
    std::array<rte_mbuf*, kMaxBurst> raw;
    const auto limit = static_cast<uint16_t>(std::min(out.size(), size_t{kMaxBurst}));
    const auto received = rte_eth_rx_burst(m_port_id, m_queue_id, raw.data(), limit);
    m_stats.rx_packets += received;
    for (uint16_t index = 0; index < std::min(prefetch, received); ++index) {
        rte_mbuf_prefetch_part1(raw[index]);
    }
    uint16_t accepted = 0;
    for (uint16_t index = 0; index < received; ++index) {
        if (prefetch && index + prefetch < received) {
            rte_mbuf_prefetch_part1(raw[index + prefetch]);
        }
        if (!rte_pktmbuf_is_contiguous(raw[index])) {
            rte_pktmbuf_free(raw[index]);
            ++m_stats.rx_noncontiguous;
            continue;
        }
        raw[index]->port = m_port_id;
        out[accepted++] = Mbuf::adopt(raw[index], m_queue_id);
    }
    return accepted;
}

} // namespace galay::dpdk
