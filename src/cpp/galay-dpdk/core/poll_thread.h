/** @file poll_thread.h
 *  @brief 调用方自管轮询线程的 CPU 绑定和 lcore 注册。
 */
#ifndef GALAY_DPDK_CORE_POLL_THREAD_H
#define GALAY_DPDK_CORE_POLL_THREAD_H

#include "../common/error.h"

#include <rte_thread.h>

namespace galay::dpdk {

/** @brief 持有当前线程的绑核和 lcore 清理责任，不创建或调度线程。
 *  @details EAL 必须先启动，且生效的句柄必须在绑定线程退出或 EAL 关闭前由原线程清理。
 *  非 EAL 线程注册 lcore 时受 DPDK 的单进程限制。
 */
class PollThread {
public:
    /// @brief 将当前线程绑定到 Linux CPU 编号；-1 选当前亲和性掩码中的首个 CPU。
    static std::expected<PollThread, DpdkError> bind(int cpu = -1) noexcept;
    /// @brief 转移清理责任，不改变执行清理的线程。
    PollThread(PollThread&& other) noexcept;
    /// @brief 清理尚未关闭的绑定；无法返回的错误只作诊断报告。
    ~PollThread();

    /// @brief 在原线程注销本对象注册的 lcore 并恢复亲和性；异线程调用返回 kParamInvalid。
    std::expected<void, DpdkError> close() noexcept;

private:
    PollThread(rte_thread_t owner, rte_cpuset_t affinity) noexcept : m_owner(owner), m_previous(affinity) {}

    rte_thread_t m_owner;
    rte_cpuset_t m_previous;
    bool m_bound = false;
    bool m_registered = false;
};

} // namespace galay::dpdk

#endif
