/** @file rss.h
 *  @brief 对称 IPv4 RSS 计算、主动连接源端口选择与每队列 O(1) 源端口池。
 *  @author galay-dpdk
 *  @version 2.0
 *  @details 同时支持标准 Toeplitz 对称密钥与 DPDK 23.11 硬件 SYMMETRIC_TOEPLITZ_SORT；取消 RETA 2 的幂限制。
 */
#ifndef GALAY_DPDK_TCP_RSS_H
#define GALAY_DPDK_TCP_RSS_H

#include <galay/cpp/galay-tcp/stack/stack.h>
#include "../core/port.h"

#include <vector>

namespace galay::dpdk::tcp {

/// @brief 主动连接可选的本地临时端口范围，首尾均包含在内。
struct EphemeralPorts {
    uint16_t first = 49152;
    uint16_t last = 65535;
};

/** @brief 用 Toeplitz 或对称排序 Toeplitz RSS 预测四元组所在队列。
 *  @param flow 本地/远端四元组。
 *  @param key 从端口读回的 RSS 密钥，至少 16 字节。
 *  @param reta 从端口读回的队列重定向表，非空即可（支持非 2 的幂表长）。
 *  @param mode 端口实际生效的 RSS 哈希模式。
 *  @return 命中的队列编号；密钥或表长度不合法时返回 RSS 配置错误。
 */
std::expected<uint16_t, DpdkError>
rss_queue(const galay::tcp::TcpFlow& flow, std::span<const uint8_t> key, std::span<const uint16_t> reta,
          RssHashMode mode = RssHashMode::kSymmetricKeyToeplitz) noexcept;

/** @brief 单队列无 RSS 场景下，从 entropy 指定的起点循环扫描 range，优先选择空闲源端口，耗尽时复用可安全回收的 TIME_WAIT 端口。
 *  @return 成功返回选中的端口（不占用它）；参数错误或找不到可用端口时返回 DpdkError。
 */
std::expected<uint16_t, DpdkError>
select_source_port(const galay::tcp::TcpStack& stack, net::Ipv4Address remote, uint16_t remote_port,
                   uint32_t entropy, EphemeralPorts range = {}) noexcept;

/** @brief 从 entropy 指定的起点循环扫描 range，选择未占用且回复会落到本队列的源端口。
 *  @details 单队列端口直接委托无 RSS 扫描路径，不计算 RSS。
 *  @return 成功返回选中的端口（不占用它）；参数错误或找不到匹配端口时返回 DpdkError。
 */
std::expected<uint16_t, DpdkError>
select_source_port(const galay::tcp::TcpStack& stack, const Port& port, uint16_t queue,
                   net::Ipv4Address remote, uint16_t remote_port, uint32_t entropy,
                   EphemeralPorts range = {}) noexcept;

class SourcePortPool;

namespace detail {
bool pool_matches_connect(const SourcePortPool& pool, uint16_t port_id, uint16_t queue,
                          net::Ipv4Address local_ip, net::Ipv4Address remote_ip,
                          uint16_t remote_port) noexcept;
} // namespace detail

/** @brief 面向固定上游（remote_ip, remote_port）的每队列预分桶 O(1) 源端口分配器。
 *  @details 构造时一次性筛选出所有 RSS 命中当前队列的本地临时端口，避免每次 connect 线性扫描 16K 端口。
 */
class SourcePortPool {
public:
    /// @brief 为指定端口队列和远端目标预筛选所有归属本队列的本地源端口。
    static std::expected<SourcePortPool, DpdkError>
    create(const Port& port, uint16_t queue, net::Ipv4Address local_ip,
           net::Ipv4Address remote_ip, uint16_t remote_port, EphemeralPorts range = {});

    /// @brief O(1) 均摊获取一个当前未被 stack 占用的归属本队列源端口。
    std::expected<uint16_t, DpdkError> acquire(const galay::tcp::TcpStack& stack) noexcept;

    /// @brief 返回预筛选后归属本队列的候选源端口总数。
    size_t capacity() const noexcept { return m_ports.size(); }

private:
    friend bool detail::pool_matches_connect(const SourcePortPool& pool, uint16_t port_id, uint16_t queue,
                                             net::Ipv4Address local_ip, net::Ipv4Address remote_ip,
                                             uint16_t remote_port) noexcept;

    SourcePortPool(uint16_t port_id, uint16_t queue, net::Ipv4Address local_ip,
                   net::Ipv4Address remote_ip, uint16_t remote_port, std::vector<uint16_t> ports) noexcept
        : m_port_id(port_id), m_queue(queue), m_local_ip(local_ip),
          m_remote_ip(remote_ip), m_remote_port(remote_port), m_ports(std::move(ports)) {}

    uint16_t m_port_id = 0;
    uint16_t m_queue = 0;
    net::Ipv4Address m_local_ip{};
    net::Ipv4Address m_remote_ip{};
    uint16_t m_remote_port = 0;
    std::vector<uint16_t> m_ports;
    size_t m_cursor = 0;
};

namespace detail {
inline bool pool_matches_connect(const SourcePortPool& pool, uint16_t port_id, uint16_t queue,
                                 net::Ipv4Address local_ip, net::Ipv4Address remote_ip,
                                 uint16_t remote_port) noexcept {
    return pool.m_port_id == port_id &&
           pool.m_queue == queue &&
           pool.m_local_ip == local_ip &&
           pool.m_remote_ip == remote_ip &&
           pool.m_remote_port == remote_port;
}
} // namespace detail

} // namespace galay::dpdk::tcp

#endif
