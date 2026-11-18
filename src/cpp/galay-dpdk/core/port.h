/** @file port.h
 *  @brief 端口、队列及对称 RSS 配置。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 端口停止前须结束轮询，报文池在端口之后销毁。
 */
#ifndef GALAY_DPDK_CORE_PORT_H
#define GALAY_DPDK_CORE_PORT_H

#include "mempool.h"
#include "../protocol/ethernet.h"

namespace galay::dpdk {

class Port {
public:
    static std::expected<Port, DpdkError> start(const PortConfig& config, const Mempool& pool);

    Port(Port&& other) noexcept;
    Port& operator=(Port&&) = delete;
    ~Port();

    uint16_t id() const noexcept { return m_id; }
    uint16_t queue_count() const noexcept { return m_queues; }
    uint64_t rx_offloads() const noexcept { return m_rx_offloads; }
    uint64_t tx_offloads() const noexcept { return m_tx_offloads; }
    std::span<const uint8_t> rss_key() const noexcept { return m_rss_key; }
    std::span<const uint16_t> rss_reta() const noexcept { return m_rss_reta; }
    std::expected<MacAddress, DpdkError> mac_address() const noexcept;
    std::expected<void, DpdkError> close() noexcept;

private:
    friend class QueueContext;

    Port(const PortConfig& config, const Mempool& pool) noexcept;
    std::expected<void, DpdkError> read_rss(uint16_t reta_size, std::span<const uint8_t> expected_key);

    const Mempool* m_pool;
    uint16_t m_id;
    uint16_t m_queues;
    uint64_t m_rx_offloads;
    uint64_t m_tx_offloads;
    bool m_configured = true;
    bool m_started = false;
    std::vector<uint8_t> m_rss_key;
    std::vector<uint16_t> m_rss_reta;
};

} // namespace galay::dpdk

#endif
