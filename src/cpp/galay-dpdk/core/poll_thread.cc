#include "poll_loop.h"

#include <cerrno>
#include <utility>
#include <rte_errno.h>
#include <rte_lcore.h>

namespace galay::dpdk::detail {

std::expected<PollThread, DpdkError> PollThread::bind(int cpu) noexcept {
    if (cpu < -1 || cpu >= CPU_SETSIZE) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    rte_cpuset_t previous;
    if (const auto status = rte_thread_get_affinity_by_id(rte_thread_self(), &previous); status != 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kAffinitySetFailed, status});
    }
    PollThread thread{previous};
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
    if (const auto status = rte_thread_set_affinity_by_id(rte_thread_self(), &affinity); status != 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kAffinitySetFailed, status});
    }
    thread.m_bound = true;
    if (rte_thread_set_affinity(&affinity) != 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kAffinitySetFailed, EIO});
    }
    if (rte_lcore_id() == LCORE_ID_ANY) {
        if (rte_thread_register() != 0) {
            return std::unexpected(DpdkError{DpdkErrorCode::kThreadRegisterFailed, rte_errno});
        }
        thread.m_registered = true;
    }
    return thread;
}

PollThread::PollThread(PollThread&& other) noexcept
    : m_previous(other.m_previous), m_bound(std::exchange(other.m_bound, false)),
      m_registered(std::exchange(other.m_registered, false)) {}

PollThread::~PollThread() { report_cleanup_error(close()); }

std::expected<void, DpdkError> PollThread::close() noexcept {
    if (std::exchange(m_registered, false)) {
        rte_thread_unregister();
    }
    if (std::exchange(m_bound, false)) {
        if (const auto status = rte_thread_set_affinity_by_id(rte_thread_self(), &m_previous); status != 0) {
            return std::unexpected(DpdkError{DpdkErrorCode::kAffinitySetFailed, status});
        }
        if (rte_thread_set_affinity(&m_previous) != 0) {
            return std::unexpected(DpdkError{DpdkErrorCode::kAffinitySetFailed, EIO});
        }
    }
    return {};
}

} // namespace galay::dpdk::detail
