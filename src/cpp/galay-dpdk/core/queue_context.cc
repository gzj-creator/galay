/** @file queue_context.cc
 *  @brief 单队列 RX 双级预取、原生 rte_mbuf* TX 零倒腾提交与空闲 TX 描述符回收。
 */
#include "queue_context.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <limits>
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

uint16_t QueueContext::data_room_size() const noexcept {
    return m_rx_pool ? rte_pktmbuf_data_room_size(m_rx_pool) : 0;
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

std::expected<Mbuf, DpdkError> QueueContext::allocate_chain(size_t header_length,
                                                            std::span<const std::byte> payload) noexcept {
    if (!m_rx_pool || !m_tx_pool) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    auto head = allocate_header(0, header_length);
    if (!head) {
        return std::unexpected(head.error());
    }
    if (payload.empty()) {
        return head;
    }
    const uint16_t data_room = rte_pktmbuf_data_room_size(m_rx_pool);
    const size_t usable_room =
        data_room > RTE_PKTMBUF_HEADROOM ? static_cast<size_t>(data_room - RTE_PKTMBUF_HEADROOM) : 0;
    if (usable_room == 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kMbufBounds, ENOSPC});
    }
    const size_t chunk_max = std::min<size_t>(1920, usable_room);
    const size_t total_segments = (payload.size() + chunk_max - 1) / chunk_max;
    if (total_segments >= std::numeric_limits<uint16_t>::max() ||
        payload.size() > std::numeric_limits<uint32_t>::max() - header_length) {
        return std::unexpected(DpdkError{DpdkErrorCode::kMbufBounds, EOVERFLOW});
    }

    rte_mbuf* const head_raw = head->raw();
    rte_mbuf* tail_raw = head_raw;
    std::array<rte_mbuf*, kMaxBurst> batch{};
    size_t offset = 0;
    size_t remaining_segments = total_segments;
    while (remaining_segments > 0) {
        const size_t batch_count = std::min<size_t>(remaining_segments, kMaxBurst);
        if (rte_pktmbuf_alloc_bulk(m_rx_pool, batch.data(), static_cast<unsigned>(batch_count)) != 0) {
            ++m_stats.allocation_failures;
            return std::unexpected(DpdkError{DpdkErrorCode::kMbufAllocFailed, ENOBUFS});
        }
        for (size_t index = 0; index < batch_count; ++index) {
            rte_mbuf* seg = batch[index];
            const size_t chunk = std::min(chunk_max, payload.size() - offset);
            seg->port = m_port_id;
            char* dst = rte_pktmbuf_append(seg, static_cast<uint16_t>(chunk));
            if (!dst) {
                Mempool::free_bulk(std::span{batch}.subspan(index, batch_count - index));
                return std::unexpected(DpdkError{DpdkErrorCode::kMbufBounds, ENOSPC});
            }
            std::memcpy(dst, payload.data() + offset, chunk);
            tail_raw->next = seg;
            tail_raw = seg;
            ++head_raw->nb_segs;
            head_raw->pkt_len += static_cast<uint32_t>(chunk);
            offset += chunk;
        }
        remaining_segments -= batch_count;
    }
    return head;
}

std::expected<Mbuf, DpdkError> QueueContext::attach_payload_chain(size_t header_length,
                                                                  rte_mbuf* source_mbuf,
                                                                  std::span<const std::byte> payload) noexcept {
    if (!m_tx_pool || !source_mbuf || payload.empty()) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    if (payload.size() > std::numeric_limits<uint16_t>::max() ||
        payload.size() > std::numeric_limits<uint32_t>::max() - header_length) {
        return std::unexpected(DpdkError{DpdkErrorCode::kMbufBounds, EOVERFLOW});
    }
    rte_mbuf* direct = RTE_MBUF_CLONED(source_mbuf) ? rte_mbuf_from_indirect(source_mbuf) : source_mbuf;
    if (!direct || !direct->buf_addr) {
        return std::unexpected(DpdkError{DpdkErrorCode::kMbufBounds, EINVAL});
    }
    const auto buf_begin = reinterpret_cast<uintptr_t>(direct->buf_addr);
    const auto buf_len = static_cast<uintptr_t>(direct->buf_len);
    const auto payload_begin = reinterpret_cast<uintptr_t>(payload.data());
    const auto payload_size = static_cast<uintptr_t>(payload.size());
    if (payload_begin < buf_begin || payload_begin - buf_begin > buf_len ||
        payload_size > buf_len - (payload_begin - buf_begin) ||
        payload_begin - buf_begin > std::numeric_limits<uint16_t>::max()) {
        return std::unexpected(DpdkError{DpdkErrorCode::kMbufBounds, EINVAL});
    }
    const auto data_off = static_cast<uint16_t>(payload_begin - buf_begin);

    auto head = allocate_header(0, header_length);
    if (!head) {
        return std::unexpected(head.error());
    }
    rte_mbuf* indirect = rte_pktmbuf_alloc(m_tx_pool);
    if (!indirect) {
        ++m_stats.allocation_failures;
        return std::unexpected(DpdkError{DpdkErrorCode::kMbufAllocFailed, ENOBUFS});
    }
    rte_pktmbuf_attach(indirect, direct);
    indirect->ol_flags &= (RTE_MBUF_F_INDIRECT | RTE_MBUF_F_EXTERNAL);
    indirect->tx_offload = 0;
    indirect->data_off = data_off;
    indirect->data_len = static_cast<uint16_t>(payload.size());
    indirect->pkt_len = static_cast<uint32_t>(payload.size());
    indirect->port = m_port_id;
    indirect->next = nullptr;
    indirect->nb_segs = 1;

    rte_mbuf* const head_raw = head->raw();
    head_raw->next = indirect;
    head_raw->nb_segs = 2;
    head_raw->pkt_len = static_cast<uint32_t>(header_length + payload.size());
    return head;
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
        std::memmove(m_tx_ring.data(), m_tx_ring.data() + sent,
                     static_cast<size_t>(remaining) * sizeof(rte_mbuf*));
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
