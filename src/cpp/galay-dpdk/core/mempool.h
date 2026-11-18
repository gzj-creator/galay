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

class Mempool {
public:
    static std::expected<Mempool, DpdkError> create(const MempoolConfig& config);

    Mempool(Mempool&& other) noexcept;
    Mempool& operator=(Mempool&&) = delete;
    ~Mempool();

    std::expected<Mbuf, DpdkError> allocate(size_t headroom, size_t length) const noexcept;
    uint32_t available() const noexcept;
    std::expected<void, DpdkError> close() noexcept;

private:
    friend class Port;
    friend class QueueContext;

    explicit Mempool(rte_mempool* pool) noexcept : m_pool(pool) {}
    std::expected<Mbuf, DpdkError> allocate(size_t headroom, size_t length,
                                           uint16_t port, uint16_t queue) const noexcept;

    rte_mempool* m_pool;
};

} // namespace galay::dpdk

#endif
