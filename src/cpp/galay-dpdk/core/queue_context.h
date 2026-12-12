/** @file queue_context.h
 *  @brief 每核独占的收发队列、原生 rte_mbuf* TX 批处理与 RX/TX 隔离池支持。
 *  @author galay-dpdk
 *  @version 2.0
 *  @details 直接持有底层稳定 rte_mempool* 与值元数据，移动 Port/Mempool 包装对象不会悬垂。
 */
#ifndef GALAY_DPDK_CORE_QUEUE_CONTEXT_H
#define GALAY_DPDK_CORE_QUEUE_CONTEXT_H

#include "port.h"
#include "stats.h"

#include <array>

namespace galay::dpdk {

/// @brief 软件收发批次允许的最大报文数。
inline constexpr uint16_t kMaxBurst = 256;

namespace detail {
class MbufReturnRing;
bool return_mbuf_async(rte_mbuf* raw, uint16_t port_id, uint16_t queue_id) noexcept;
} // namespace detail

/// @brief 由一个工作线程独占的 RX/TX 队列上下文，底层报文池须比本上下文活得更久。
class QueueContext {
public:
    /** @brief 为已启动端口的一对同编号 RX/TX 队列建立上下文，共用端口 RX 池分配出站报文。
     *  @param port 已启动的端口。
     *  @param queue_id 由当前工作线程独占的队列编号；调用方负责不重复绑定。
     *  @param tx_burst 软件 TX 批次容量，范围为 [1, kMaxBurst]。
     */
    static std::expected<QueueContext, DpdkError> create(const Port& port, uint16_t queue_id,
                                                         uint16_t tx_burst = 64) noexcept;

    /** @brief 为已启动端口建立上下文，并为出站协议头/控制帧指定独立的 TX 报文池。
     *  @details 隔离 RX 与 TX 头池可彻底杜绝入站积压饿死出站 ACK 与 ARP 响应。
     */
    static std::expected<QueueContext, DpdkError> create(const Port& port, uint16_t queue_id,
                                                         const Mempool& tx_header_pool,
                                                         uint16_t tx_burst = 64) noexcept;

    /// @brief 转移队列上下文及待提交的 TX 报文；移动时不能有线程正在使用。
    QueueContext(QueueContext&& other) noexcept;
    /// @brief 禁止通过赋值替换上下文，以免隐式覆盖绑定队列和待发批次。
    QueueContext& operator=(QueueContext&&) = delete;
    /// @brief 批量归还尚未提交给 PMD 的待发报文。
    ~QueueContext();

    /// @brief 从默认池（数据池）分配带端口与队列元数据的 mbuf。
    std::expected<Mbuf, DpdkError> allocate(size_t headroom, size_t length) noexcept;
    /// @brief 从 TX 协议头/控制池分配 mbuf（未单独指定时等同于默认池）。
    std::expected<Mbuf, DpdkError> allocate_header(size_t headroom, size_t length) noexcept;
    /// @brief 从 TX 头池分配头部 mbuf 并从数据池批量分配多段载荷链，适用于 TSO 等大段发送。
    std::expected<Mbuf, DpdkError> allocate_chain(size_t header_length,
                                                  std::span<const std::byte> payload) noexcept;
    /// @brief 从 TX 头池分配头部 mbuf 并将多段散列载荷切片单次直接拷入数据池 mbuf 链（零中间缓冲）。
    std::expected<Mbuf, DpdkError> allocate_chain(size_t header_length,
                                                  std::span<const std::span<const std::byte>> payload_spans,
                                                  size_t total_payload_length) noexcept;
    /// @brief 从 TX 头池分配头部 mbuf 并通过 indirect mbuf 零拷贝挂载已有 direct mbuf 的切片载荷。
    std::expected<Mbuf, DpdkError> attach_payload_chain(size_t header_length,
                                                        rte_mbuf* source_mbuf,
                                                        std::span<const std::byte> payload) noexcept;
    /** @brief 将报文排入本地 TX 批次，不会立即提交给 PMD。
     *  @return 成功时接管 packet；失败仍由调用者持有，例如批次满时返回 kTxQueueFull。
     */
    std::expected<void, DpdkError> send(Mbuf&& packet) noexcept;
    /// @brief 直接提交内部原始 rte_mbuf* 数组给 PMD，按原顺序保留未接收尾部。
    TxBurst flush() noexcept;
    /// @brief 尝试清理硬件 TX 完成环中已发完但尚未回收的描述符（不支持的 PMD 返回 0）。
    uint32_t reclaim_tx_done(uint32_t max_count = 64) noexcept;
    /// @brief 在所属轮询线程批量回收非 EAL 工作线程通过无锁 MPSC 环归还的 mbuf（直入 L1 mempool cache）。
    uint32_t drain_returned_mbufs() noexcept;
    /** @brief 批量接收并执行双级预取（mbuf 描述符 + 报文头数据缓存行）。
     *  @param out 输出槽位；单次最多从 PMD 取 min(out.size(), kMaxBurst) 个报文。
     *  @param prefetch 报文头预取距离，0 禁用预取。
     *  @param allow_multiseg 为 false 时丢弃多段 RX 报文；为 true 时保留完整链。
     *  @return 有效输出项数。
     */
    uint16_t receive(std::span<Mbuf> out, uint16_t prefetch = 4, bool allow_multiseg = false) noexcept;

    /// @brief 当前轮使用的 TSC 周期数，不是实时查询，也不是毫秒时间。
    uint64_t now_tsc() const noexcept { return m_now_tsc; }
    /// @brief 由轮询线程更新本轮 TSC 时间快照。
    void set_now_tsc(uint64_t now) noexcept { m_now_tsc = now; }
    /// @brief 返回队列所属的 DPDK 端口编号。
    uint16_t port_id() const noexcept { return m_port_id; }
    /// @brief 返回本上下文使用的 RX 和 TX 队列编号。
    uint16_t queue_id() const noexcept { return m_queue_id; }
    /// @brief 返回所属端口生效的 MTU。
    uint16_t mtu() const noexcept { return m_mtu; }
    /// @brief 返回数据池每个 mbuf 的数据室容量（字节），已移走时返回 0。
    uint16_t data_room_size() const noexcept;
    /// @brief 返回所属端口已配置的 RX 卸载位掩码。
    uint64_t rx_offloads() const noexcept { return m_rx_offloads; }
    /// @brief 返回所属端口已配置的 TX 卸载位掩码。
    uint64_t tx_offloads() const noexcept { return m_tx_offloads; }
    /// @brief 返回本地 TX 批次剩余可写入槽位数。
    uint16_t tx_free_slots() const noexcept { return static_cast<uint16_t>(m_tx_burst - m_pending); }
    /// @brief 返回本地 TX 批次当前积压数。
    uint16_t tx_pending() const noexcept { return m_pending; }
    /// @brief 判断软件 TX 批次是否已满；不反映硬件队列状态。
    bool tx_is_full() const noexcept { return m_pending == m_tx_burst; }
    /// @brief 返回所属端口是否支持多段发送与 TSO。
    bool has_multi_seg_tx() const noexcept;
    bool has_tso() const noexcept;
    /// @brief 借用队列本地累计计数；只能由队列所属线程读取。
    const Stats& stats() const noexcept { return m_stats; }

private:
    QueueContext(rte_mempool* rx_pool, rte_mempool* tx_pool, uint16_t port_id, uint16_t queue_id,
                 uint16_t mtu, uint16_t tx_burst, uint64_t rx_offloads, uint64_t tx_offloads) noexcept;

    rte_mempool* m_rx_pool = nullptr;
    rte_mempool* m_tx_pool = nullptr;
    detail::MbufReturnRing* m_return_ring = nullptr;
    uint16_t m_port_id = 0;
    uint16_t m_queue_id = 0;
    uint16_t m_mtu = 1500;
    uint16_t m_tx_burst = 0;
    uint16_t m_pending = 0;
    uint64_t m_now_tsc = 0;
    uint64_t m_rx_offloads = 0;
    uint64_t m_tx_offloads = 0;
    Stats m_stats{};
    std::array<rte_mbuf*, kMaxBurst> m_tx_ring{};
};

} // namespace galay::dpdk

#endif
