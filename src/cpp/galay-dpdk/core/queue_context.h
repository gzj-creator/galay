/** @file queue_context.h
 *  @brief 每核独占的收发队列与 TX 批处理。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details send 成功转移所有权，失败时调用者仍拥有 mbuf。
 */
#ifndef GALAY_DPDK_CORE_QUEUE_CONTEXT_H
#define GALAY_DPDK_CORE_QUEUE_CONTEXT_H

#include "port.h"
#include "stats.h"

namespace galay::dpdk {

inline constexpr uint16_t kMaxBurst = 256;

class QueueContext {
public:
    static std::expected<QueueContext, DpdkError> create(const Port& port, uint16_t queue_id,
                                                        uint16_t tx_burst = 32) noexcept;

    QueueContext(QueueContext&& other) noexcept;
    QueueContext& operator=(QueueContext&&) = delete;

    std::expected<Mbuf, DpdkError> allocate(size_t headroom, size_t length) noexcept;
    std::expected<void, DpdkError> send(Mbuf&& packet) noexcept;
    TxBurst flush() noexcept;
    uint16_t receive(std::span<Mbuf> out, uint16_t prefetch = 4) noexcept;

    uint64_t now_tsc() const noexcept { return m_now_tsc; }
    void set_now_tsc(uint64_t now) noexcept { m_now_tsc = now; }
    uint16_t port_id() const noexcept { return m_port_id; }
    uint16_t queue_id() const noexcept { return m_queue_id; }
    uint64_t tx_offloads() const noexcept { return m_tx_offloads; }
    bool tx_is_full() const noexcept { return m_pending == m_tx_burst; }
    const Stats& stats() const noexcept { return m_stats; }

private:
    QueueContext(const Port& port, uint16_t queue_id, uint16_t tx_burst) noexcept;

    const Mempool* m_pool;
    uint16_t m_port_id;
    uint16_t m_queue_id;
    uint16_t m_tx_burst;
    uint16_t m_pending = 0;
    uint64_t m_now_tsc = 0;
    uint64_t m_tx_offloads;
    Stats m_stats{};
    std::array<Mbuf, kMaxBurst> m_packets{};
};

} // namespace galay::dpdk

#endif
