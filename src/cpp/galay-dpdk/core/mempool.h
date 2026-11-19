/** @file mempool.h
 *  @brief DPDK 报文池与 mbuf 分配。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 报文池必须比使用它的端口、队列和所有 mbuf 活得更久。
 */
#ifndef GALAY_DPDK_CORE_MEMPOOL_H
#define GALAY_DPDK_CORE_MEMPOOL_H

#include "../common/config.h"
#include "mbuf.h"

namespace galay::dpdk {

/// @brief 持有 DPDK 报文池，向端口和调用方分配 mbuf。
class Mempool {
public:
    /// @brief EAL 初始化后创建报文池；失败返回配置或 DPDK 分配错误。
    static std::expected<Mempool, DpdkError> create(const MempoolConfig& config);

    /// @brief 转移报文池所有权；建立端口或队列借用后不可再移动。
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
    /// @brief 查询池的可用 mbuf 数；已关闭时返回 0。
    uint32_t available() const noexcept;
    /// @brief 释放不再被使用的池；仍有 mbuf 在外时返回 kMempoolInUse，可归还后重试。
    std::expected<void, DpdkError> close() noexcept;

private:
    friend class Port;
    friend class QueueContext;

    /// @brief 接管已创建的报文池，直到显式关闭或将所有权移出。
    explicit Mempool(rte_mempool* pool) noexcept : m_pool(pool) {}
    /// @brief 分配带端口和队列元数据的报文，初始化失败时归还已分配的引用。
    std::expected<Mbuf, DpdkError> allocate(size_t headroom, size_t length,
                                           uint16_t port, uint16_t queue) const noexcept;

    rte_mempool* m_pool;
};

} // namespace galay::dpdk

#endif
