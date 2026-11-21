/** @file poll_thread.cc
 *  @brief 轮询线程的 CPU 亲和性绑定、lcore 注册和清理。
 */
#include "poll_thread.h"

#include <cerrno>
#include <utility>
#include <rte_errno.h>
#include <rte_lcore.h>

namespace galay::dpdk {

/// @brief 保存线程亲和性后绑定 CPU，只在当前线程没有 lcore 时注册。
std::expected<PollThread, DpdkError> PollThread::bind(int cpu) noexcept {
    if (cpu < -1 || cpu >= CPU_SETSIZE) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    const auto owner = rte_thread_self();
    rte_cpuset_t previous;
    if (const auto status = rte_thread_get_affinity_by_id(owner, &previous); status != 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kAffinitySetFailed, status});
    }
    if (cpu < 0) {
        for (int candidate = 0; candidate < CPU_SETSIZE; ++candidate) {
            if (CPU_ISSET(candidate, &previous)) {
                cpu = candidate;
                break;
            }
        }
        if (cpu < 0) {
            return std::unexpected(DpdkError{DpdkErrorCode::kAffinitySetFailed, ENODEV});
        }
    }

    rte_cpuset_t affinity;
    CPU_ZERO(&affinity);
    CPU_SET(cpu, &affinity);
    if (const auto status = rte_thread_set_affinity_by_id(owner, &affinity); status != 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kAffinitySetFailed, status});
    }
    PollThread thread{owner, previous};
    thread.m_bound = true;
    if (rte_thread_set_affinity(&affinity) != 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kAffinitySetFailed, EIO});
    }
    // EAL 已注册的线程只调整亲和性，不接管其 lcore 的注销责任。
    if (rte_lcore_id() == LCORE_ID_ANY) {
        if (rte_thread_register() != 0) {
            return std::unexpected(DpdkError{DpdkErrorCode::kThreadRegisterFailed, rte_errno});
        }
        thread.m_registered = true;
    }
    return thread;
}

/// @brief 移入原亲和性及清理标志，并清除源句柄的清理责任。
PollThread::PollThread(PollThread&& other) noexcept
    : m_owner(other.m_owner), m_previous(other.m_previous), m_bound(std::exchange(other.m_bound, false)),
      m_registered(std::exchange(other.m_registered, false)) {}

/// @brief 对仍生效的绑定或注册执行回滚，也用于 bind 失败时的清理。
PollThread::~PollThread() { detail::report_cleanup_error(close()); }

/// @brief 先注销自身注册的 lcore，再尝试恢复系统和 DPDK 记录的 CPU 亲和性。
std::expected<void, DpdkError> PollThread::close() noexcept {
    if (m_bound && !rte_thread_equal(m_owner, rte_thread_self())) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EPERM});
    }
    if (std::exchange(m_registered, false)) {
        rte_thread_unregister();
    }
    if (std::exchange(m_bound, false)) {
        if (const auto status = rte_thread_set_affinity_by_id(m_owner, &m_previous); status != 0) {
            return std::unexpected(DpdkError{DpdkErrorCode::kAffinitySetFailed, status});
        }
        if (rte_thread_set_affinity(&m_previous) != 0) {
            return std::unexpected(DpdkError{DpdkErrorCode::kAffinitySetFailed, EIO});
        }
    }
    return {};
}

} // namespace galay::dpdk
