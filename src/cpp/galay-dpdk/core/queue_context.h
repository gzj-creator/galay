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

/// @brief 软件收发批次允许的最大报文数。
inline constexpr uint16_t kMaxBurst = 256;

/// @brief 由一个工作线程独占的 RX/TX 队列上下文，端口和报文池须保持有效。
class QueueContext {
public:
    /** @brief 为已启动端口的一对同编号 RX/TX 队列建立上下文。
     *  @param port 已启动的端口。
     *  @param queue_id 由当前工作线程独占的队列编号；调用方负责不重复绑定。
     *  @param tx_burst 软件 TX 批次容量，范围为 [1, kMaxBurst]。
     *  @return 成功返回上下文；端口未启动或参数越界时返回 kParamInvalid。
     */
    static std::expected<QueueContext, DpdkError> create(const Port& port, uint16_t queue_id,
                                                        uint16_t tx_burst = 32) noexcept;

    /// @brief 转移队列上下文及待提交的 TX 报文；移动时不能有线程正在使用。
    QueueContext(QueueContext&& other) noexcept;
    /// @brief 禁止通过赋值替换上下文，以免隐式覆盖绑定队列和待发批次。
    QueueContext& operator=(QueueContext&&) = delete;

    /// @brief 从借用的池分配 mbuf，并写入本队列的端口和队列编号。
    std::expected<Mbuf, DpdkError> allocate(size_t headroom, size_t length) noexcept;
    /** @brief 将报文排入本地 TX 批次，不会立即提交给 PMD。
     *  @return 成功时接管 packet；失败仍由调用者持有，例如批次满时返回 kTxQueueFull。
     */
    std::expected<void, DpdkError> send(Mbuf&& packet) noexcept;
    /// @brief 移交 PMD 接收的报文；未被接收的尾部保留至下次 flush。
    TxBurst flush() noexcept;
    /** @brief 接收一批报文，将连续报文的所有权交给 out 的前若干项。
     *  @param out 输出槽位；单次最多从 PMD 取 min(out.size(), kMaxBurst) 个报文。
     *  @param prefetch mbuf 元数据的预取距离，0 禁用预取。
     *  @return 有效输出项数；非连续报文已丢弃，不计入该返回值。
     */
    uint16_t receive(std::span<Mbuf> out, uint16_t prefetch = 4) noexcept;

    /// @brief 当前轮使用的 TSC 周期数，不是实时查询，也不是毫秒时间。
    uint64_t now_tsc() const noexcept { return m_now_tsc; }
    /// @brief 由轮询线程更新本轮 TSC 时间快照。
    void set_now_tsc(uint64_t now) noexcept { m_now_tsc = now; }
    /// @brief 返回队列所属的 DPDK 端口编号。
    uint16_t port_id() const noexcept { return m_port_id; }
    /// @brief 返回本上下文使用的 RX 和 TX 队列编号。
    uint16_t queue_id() const noexcept { return m_queue_id; }
    /// @brief 借用绑定端口；不可在已移出的上下文上调用。
    const Port& port() const noexcept { return *m_port; }
    /// @brief 返回所属端口已配置的 TX 卸载位掩码。
    uint64_t tx_offloads() const noexcept { return m_tx_offloads; }
    /// @brief 判断软件 TX 批次是否已满；不反映硬件队列状态。
    bool tx_is_full() const noexcept { return m_pending == m_tx_burst; }
    /// @brief 借用队列本地累计计数；只能由队列所属线程读取。
    const Stats& stats() const noexcept { return m_stats; }

private:
    /// @brief 为已校验的队列记录端口、池及软件 TX 批次容量，不配置设备。
    QueueContext(const Port& port, uint16_t queue_id, uint16_t tx_burst) noexcept;

    const Port* m_port;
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
