/** @file poll_thread.h
 *  @brief 调用方自管轮询线程的独占 CPU 绑定、NUMA 本地物理核选取与 lcore 注册。
 */
#ifndef GALAY_DPDK_CORE_POLL_THREAD_H
#define GALAY_DPDK_CORE_POLL_THREAD_H

#include "../common/error.h"

#include <rte_thread.h>

namespace galay::dpdk {

/** @brief 持有当前线程的独占绑核和 lcore 清理责任，不创建或调度线程。
 *  @details EAL 必须先启动，且生效的句柄必须在绑定线程退出或 EAL 关闭前由原线程清理。
 *  非 EAL 线程先注册 lcore 再绑定 CPU；独占核占用表与 galay::utils::CPU 跨模块共享。
 */
class PollThread {
public:
    /** @brief 将当前线程绑定到 Linux CPU 编号。
     *  @param cpu 目标逻辑 CPU 编号；-1 自动选取当前亲和性掩码中首个未被占用的 CPU。
     *  @return 成功返回清理句柄；若目标 CPU 已被占用或无可用空闲 CPU，返回 kCpuBusy。
     */
    static std::expected<PollThread, DpdkError> bind(int cpu = -1) noexcept;

    /** @brief 在指定 NUMA 节点（如 Port::socket_id()）内自动认领空闲核并完成轮询线程绑定。
     *  @param socket_id 目标 NUMA 节点号；-1（UMA 或虚拟网卡）表示在当前线程允许集合内选核。
     *  @param physical_only 为 true 时每物理核仅选取首个可用超线程同胞，避免多队列共享同一物理核。
     *  @return 成功返回清理句柄；无匹配核返回 kAffinitySetFailed，全部已被占用返回 kCpuBusy。
     */
    static std::expected<PollThread, DpdkError> bind_on_socket(int socket_id, bool physical_only = true);

    /// @brief 转移清理责任，不改变执行清理的线程。
    PollThread(PollThread&& other) noexcept;
    /// @brief 禁止移动赋值覆盖已有绑定。
    PollThread& operator=(PollThread&&) = delete;
    /// @brief 清理尚未关闭的绑定；无法返回的错误只作诊断报告。
    ~PollThread();

    /// @brief 返回当前已绑定的逻辑 CPU 编号；句柄已关闭时返回 -1。
    int cpu() const noexcept { return m_cpu; }
    /// @brief 在原线程恢复亲和性、注销本对象注册的 lcore 并释放 CPU 占用；异线程调用返回 kWrongThread。
    std::expected<void, DpdkError> close() noexcept;

private:
    PollThread(rte_thread_t owner, rte_cpuset_t affinity, int cpu) noexcept
        : m_owner(owner), m_previous(affinity), m_cpu(cpu) {}

    static std::expected<PollThread, DpdkError>
    finish_claimed_bind(rte_thread_t owner, const rte_cpuset_t& previous, int chosen) noexcept;

    rte_thread_t m_owner;
    rte_cpuset_t m_previous;
    int m_cpu = -1;
    bool m_bound = false;
    bool m_registered = false;
};

} // namespace galay::dpdk

#endif
