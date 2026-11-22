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

/// @brief 管理一个 DPDK 端口的配置、启动和关闭，借用 RX 报文池。
class Port {
public:
    /** @brief 配置并启动端口；在 EAL 初始化并创建报文池后调用。
     *  @return 成功返回端口所有者；配置、队列建立、启动或 RSS 验证失败时返回错误。
     *  @note 不降级请求的卸载；不支持 RX scatter。多队列时必须验证对称 RSS。
     */
    static std::expected<Port, DpdkError> start(const PortConfig& config, const Mempool& pool);

    /// @brief 转移端口关闭责任和读回的 RSS 配置。
    Port(Port&& other) noexcept;
    /// @brief 禁止赋值覆盖端口，端口停止与关闭须显式处理失败。
    Port& operator=(Port&&) = delete;
    /// @brief 尝试停止并关闭仍持有的端口，析构失败仅作诊断报告。
    ~Port();

    /// @brief 返回 DPDK 端口编号。
    uint16_t id() const noexcept { return m_id; }
    /// @brief 返回成对配置的 RX/TX 队列数。
    uint16_t queue_count() const noexcept { return m_queues; }
    /// @brief 返回已配置的 RX 卸载位掩码。
    uint64_t rx_offloads() const noexcept { return m_rx_offloads; }
    /// @brief 返回已配置的 TX 卸载位掩码。
    uint64_t tx_offloads() const noexcept { return m_tx_offloads; }
    /// @brief 借用从设备读回的 RSS 密钥；未启用 RSS 时为空。
    std::span<const uint8_t> rss_key() const noexcept { return m_rss_key; }
    /// @brief 借用从设备读回的 RSS 重定向表（表项为队列编号）；未启用时为空。
    std::span<const uint16_t> rss_reta() const noexcept { return m_rss_reta; }
    /// @brief 从设备查询端口的 MAC 地址，查询失败时保留底层错误号。
    std::expected<MacAddress, DpdkError> mac_address() const noexcept;
    /// @brief 结束所有队列轮询后调用；依次停止和关闭端口，返回失败的步骤及错误号。
    std::expected<void, DpdkError> close() noexcept;

private:
    friend class QueueContext;

    /// @brief 接管已配置但未启动的端口，并借用队列使用的报文池。
    Port(const PortConfig& config, const Mempool& pool) noexcept;
    /// @brief 校验设备实际使用的对称 RSS 算法、哈希类型和密钥，并缓存 RETA。
    std::expected<void, DpdkError> read_rss(uint16_t reta_size, std::span<const uint8_t> expected_key,
                                           bool legacy_default);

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
