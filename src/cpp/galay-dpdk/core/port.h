/** @file port.h
 *  @brief 端口、队列、硬件卸载自动协商、显式 RETA 对称 RSS 与硬件统计。
 *  @author galay-dpdk
 *  @version 2.0
 *  @details Port 直接持有底层 rte_mempool* 而非 Mempool 包装对象指针，移动 Mempool 不会导致悬垂。
 */
#ifndef GALAY_DPDK_CORE_PORT_H
#define GALAY_DPDK_CORE_PORT_H

#include "mempool.h"
#include "stats.h"
#include <galay/cpp/galay-net/protocol/ethernet.h>

namespace galay::dpdk {

/// @brief 端口实际生效的对称 RSS 哈希模式。
enum class RssHashMode : uint8_t {
    kNone,
    /// @brief 标准 Toeplitz 配合重复 0x6d5a 对称密钥。
    kSymmetricKeyToeplitz,
    /// @brief 硬件原生 SYMMETRIC_TOEPLITZ_SORT 配合高熵密钥。
    kSymmetricToeplitzSort,
};

/// @brief 管理一个 DPDK 端口的配置、启动、监控和关闭，借用底层 RX 报文池句柄。
class Port {
public:
    /** @brief 配置并启动端口；在 EAL 初始化并创建报文池后调用。
     *  @return 成功返回端口所有者；配置、MTU、卸载、队列建立、启动、链路或 RSS 验证失败时返回错误。
     *  @note 显式请求的卸载不支持时直接失败；auto_offloads=true 时按设备能力自动启用校验和/多段/TSO。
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
    /// @brief 返回端口所在 NUMA 节点编号（-1 表示 SOCKET_ID_ANY）。
    int socket_id() const noexcept { return m_socket_id; }
    /// @brief 返回端口生效的 IPv4 MTU（字节）。
    uint16_t mtu() const noexcept { return m_mtu; }
    /// @brief 返回成对配置的 RX/TX 队列数。
    uint16_t queue_count() const noexcept { return m_queues; }
    /// @brief 返回已启用的 RX 卸载位掩码。
    uint64_t rx_offloads() const noexcept { return m_rx_offloads; }
    /// @brief 返回已启用的 TX 卸载位掩码。
    uint64_t tx_offloads() const noexcept { return m_tx_offloads; }
    /// @brief 返回端口是否启用了多段发送卸载（MULTI_SEGS）。
    bool has_multi_seg_tx() const noexcept;
    /// @brief 返回端口是否启用了硬件 TCP TSO。
    bool has_tso() const noexcept;
    /// @brief 返回生效的 RSS 哈希模式。
    RssHashMode rss_mode() const noexcept { return m_rss_mode; }
    /// @brief 借用从设备读回的 RSS 密钥；未启用 RSS 时为空。
    std::span<const uint8_t> rss_key() const noexcept { return m_rss_key; }
    /// @brief 借用从设备读回的 RSS 重定向表（表项为队列编号）；未启用时为空。
    std::span<const uint16_t> rss_reta() const noexcept { return m_rss_reta; }
    /// @brief 从设备查询端口的 MAC 地址，查询失败时保留底层错误号。
    std::expected<net::MacAddress, DpdkError> mac_address() const noexcept;
    /// @brief 非阻塞查询当前链路状态（Link Up、速率与双工模式）。
    std::expected<PortLinkStatus, DpdkError> link_status() const noexcept;
    /// @brief 查询 PMD 硬件收发与丢包统计（含 imissed 与 rx_nombuf）。
    std::expected<PortHardwareStats, DpdkError> hardware_stats() const noexcept;
    /// @brief 在控制阶段替换端口的完整组播 MAC 过滤表，传入空列表清除该表。
    std::expected<void, DpdkError> set_multicast_macs(std::span<const net::MacAddress> addresses) noexcept;
    /// @brief 结束所有队列轮询后调用；依次停止和关闭端口，返回失败的步骤及错误号。
    std::expected<void, DpdkError> close() noexcept;

private:
    friend class QueueContext;

    Port(uint16_t id, int socket_id, uint16_t mtu, uint16_t queues,
         uint64_t rx_offloads, uint64_t tx_offloads, rte_mempool* rx_pool) noexcept;
    std::expected<void, DpdkError> configure_and_read_rss(uint16_t reta_size,
                                                          std::span<const uint8_t> expected_key,
                                                          RssHashMode mode, bool legacy_default);

    rte_mempool* m_rx_pool = nullptr;
    uint16_t m_id = 0;
    int m_socket_id = -1;
    uint16_t m_mtu = 1500;
    uint16_t m_queues = 0;
    uint64_t m_rx_offloads = 0;
    uint64_t m_tx_offloads = 0;
    RssHashMode m_rss_mode = RssHashMode::kNone;
    bool m_configured = true;
    bool m_started = false;
    std::vector<uint8_t> m_rss_key;
    std::vector<uint16_t> m_rss_reta;
};

} // namespace galay::dpdk

#endif
