/** @file mempool.h
 *  @brief DPDK 报文池、单包/批量 mbuf 分配与批量回收。
 *  @author galay-dpdk
 *  @version 2.0
 *  @details 底层 rte_mempool* 地址在池存活期间稳定，移动 Mempool 包装对象不会使已借用的底层句柄悬垂。
 */
#ifndef GALAY_DPDK_CORE_MEMPOOL_H
#define GALAY_DPDK_CORE_MEMPOOL_H

#include "../common/config.h"
#include "mbuf.h"

#include <span>

namespace galay::dpdk {

/// @brief 持有 DPDK 报文池所有权，向端口和队列提供单包与批量 mbuf 分配。
class Mempool {
public:
    /// @brief EAL 初始化后创建报文池；失败返回配置或 DPDK 分配错误。
    static std::expected<Mempool, DpdkError> create(const MempoolConfig& config);

    /// @brief 转移报文池所有权；底层 rte_mempool* 地址保持不变。
    Mempool(Mempool&& other) noexcept;
    /// @brief 禁止通过赋值覆盖池；当前池可能仍有未归还的报文。
    Mempool& operator=(Mempool&&) = delete;
    /// @brief 清理尚未关闭的报文池；池仍在使用时报告错误而不强制释放。
    ~Mempool();

    /** @brief 分配单分段报文，数据区内容由调用者填充。
     *  @param headroom 请求的最小头部预留字节数；实际值取请求值和默认预留量的较大者。
     *  @param length 数据区的初始字节数，不含 headroom。
     *  @return 成功返回持有报文的 Mbuf；池耗尽或数据区放不下时返回对应错误。
     */
    std::expected<Mbuf, DpdkError> allocate(size_t headroom, size_t length) const noexcept;

    /// @brief 从指定原始池分配带端口和队列元数据的单分段报文。
    static std::expected<Mbuf, DpdkError> allocate_from(rte_mempool* pool, size_t headroom, size_t length,
                                                        uint16_t port, uint16_t queue) noexcept;

    /// @brief 从指定原始池批量分配并初始化报文数组，失败时自动全数归还。
    static std::expected<void, DpdkError> allocate_bulk_from(rte_mempool* pool, std::span<rte_mbuf*> out,
                                                             size_t headroom, size_t length,
                                                             uint16_t port) noexcept;

    /// @brief 批量归还非空原始 mbuf 指针。
    static void free_bulk(std::span<rte_mbuf*> packets) noexcept;

    /// @brief 返回底层地址稳定的 DPDK 报文池指针；已关闭时返回 nullptr。
    rte_mempool* native_handle() const noexcept { return m_pool; }
    /// @brief 返回报文池所在 NUMA 节点；已关闭时返回 -1。
    int socket_id() const noexcept;
    /// @brief 返回每个 mbuf 的数据区总字节数（含 headroom）；已关闭时返回 0。
    uint16_t data_room_size() const noexcept;
    /// @brief 查询池的可用 mbuf 数；已关闭时返回 0。
    uint32_t available() const noexcept;
    /// @brief 释放不再被使用的池；仍有 mbuf 在外时返回 kMempoolInUse，可归还后重试。
    std::expected<void, DpdkError> close() noexcept;

private:
    friend class Port;
    friend class QueueContext;

    explicit Mempool(rte_mempool* pool) noexcept : m_pool(pool) {}

    rte_mempool* m_pool;
};

} // namespace galay::dpdk

#endif
