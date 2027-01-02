/** @file poll_thread.cc
 *  @brief 复用 galay::utils::CPU / Numa 的跨模块独占核认领、NUMA 物理核选取与 DPDK lcore 绑定。
 */
#include "poll_thread.h"

#include <galay/cpp/galay-utils/system/cpu.hpp>
#include <galay/cpp/galay-utils/system/numa.hpp>

#include <cerrno>
#include <optional>
#include <utility>
#include <vector>
#include <rte_errno.h>
#include <rte_lcore.h>

namespace galay::dpdk {

std::expected<PollThread, DpdkError>
PollThread::finish_claimed_bind(rte_thread_t owner, const rte_cpuset_t& previous, int chosen) noexcept
{
    bool registered = false;
    // EAL 已注册线程只调整亲和性，不接管其 lcore 注销责任；非 EAL 线程先注册再绑定。
    if (rte_lcore_id() == LCORE_ID_ANY) {
        if (rte_thread_register() != 0) {
            const int err = rte_errno;
            utils::CPU::release_claim(static_cast<unsigned>(chosen));
            return std::unexpected(DpdkError{DpdkErrorCode::kThreadRegisterFailed, err});
        }
        registered = true;
    }

    rte_cpuset_t affinity;
    CPU_ZERO(&affinity);
    CPU_SET(chosen, &affinity);
    if (const auto status = rte_thread_set_affinity_by_id(owner, &affinity); status != 0) {
        if (registered) {
            rte_thread_unregister();
        }
        utils::CPU::release_claim(static_cast<unsigned>(chosen));
        return std::unexpected(DpdkError{DpdkErrorCode::kAffinitySetFailed, status});
    }

    PollThread thread{owner, previous, chosen};
    thread.m_bound = true;
    thread.m_registered = registered;
    if (rte_thread_set_affinity(&affinity) != 0) {
        // 析构函数将恢复系统亲和性、按需注销 lcore 并释放 CPU 占用。
        return std::unexpected(DpdkError{DpdkErrorCode::kAffinitySetFailed, EIO});
    }
    return thread;
}

/// @brief 独占认领目标或首个空闲允许 CPU，先注册 lcore 再同步系统与 DPDK 线程亲和性。
std::expected<PollThread, DpdkError> PollThread::bind(int cpu) noexcept
{
    if (cpu < -1 || cpu >= CPU_SETSIZE ||
        (cpu >= 0 && static_cast<unsigned>(cpu) >= utils::CPU::kMaxClaimableCpus)) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    const auto owner = rte_thread_self();
    rte_cpuset_t previous;
    if (const auto status = rte_thread_get_affinity_by_id(owner, &previous); status != 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kAffinitySetFailed, status});
    }

    int chosen = -1;
    if (cpu < 0) {
        bool any_allowed = false;
        for (int candidate = 0; candidate < CPU_SETSIZE; ++candidate) {
            if (!CPU_ISSET(candidate, &previous)) {
                continue;
            }
            any_allowed = true;
            if (utils::CPU::try_claim(static_cast<unsigned>(candidate))) {
                chosen = candidate;
                break;
            }
        }
        if (chosen < 0) {
            return std::unexpected(DpdkError{any_allowed ? DpdkErrorCode::kCpuBusy : DpdkErrorCode::kAffinitySetFailed,
                                             any_allowed ? EBUSY : ENODEV});
        }
    } else {
        if (!utils::CPU::try_claim(static_cast<unsigned>(cpu))) {
            return std::unexpected(DpdkError{DpdkErrorCode::kCpuBusy, EBUSY});
        }
        chosen = cpu;
    }

    return finish_claimed_bind(owner, previous, chosen);
}

std::expected<PollThread, DpdkError> PollThread::bind_on_socket(int socket_id, bool physical_only)
{
    if (socket_id < -1) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    const auto owner = rte_thread_self();
    rte_cpuset_t previous;
    if (const auto status = rte_thread_get_affinity_by_id(owner, &previous); status != 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kAffinitySetFailed, status});
    }

    std::vector<unsigned> candidates;
    try {
        if (socket_id >= 0) {
            auto usable = utils::Numa::usable_cpus_of_node(static_cast<unsigned>(socket_id), physical_only);
            if (!usable) {
                const int err = usable.error().value();
                const auto code = usable.error() == std::errc::invalid_argument
                                      ? DpdkErrorCode::kParamInvalid
                                      : DpdkErrorCode::kAffinitySetFailed;
                return std::unexpected(DpdkError{code, err});
            }
            for (const unsigned c : *usable) {
                if (c < static_cast<unsigned>(CPU_SETSIZE) && CPU_ISSET(static_cast<int>(c), &previous)) {
                    candidates.push_back(c);
                }
            }
        } else {
            for (int c = 0; c < CPU_SETSIZE; ++c) {
                if (CPU_ISSET(c, &previous)) {
                    candidates.push_back(static_cast<unsigned>(c));
                }
            }
            if (physical_only && !candidates.empty()) {
                auto primaries = utils::CPU::filter_physical_primaries(candidates);
                if (primaries && !primaries->empty()) {
                    candidates = std::move(*primaries);
                }
            }
        }
    } catch (...) {
        return std::unexpected(DpdkError{DpdkErrorCode::kResourceAllocFailed, ENOMEM});
    }

    if (candidates.empty()) {
        return std::unexpected(DpdkError{DpdkErrorCode::kAffinitySetFailed, ENODEV});
    }

    for (const unsigned candidate : candidates) {
        if (candidate >= utils::CPU::kMaxClaimableCpus) {
            continue;
        }
        if (utils::CPU::try_claim(candidate)) {
            return finish_claimed_bind(owner, previous, static_cast<int>(candidate));
        }
    }
    return std::unexpected(DpdkError{DpdkErrorCode::kCpuBusy, EBUSY});
}

/// @brief 移入原亲和性及清理标志，并清除源句柄的清理责任。
PollThread::PollThread(PollThread&& other) noexcept
    : m_owner(other.m_owner), m_previous(other.m_previous), m_cpu(std::exchange(other.m_cpu, -1)),
      m_bound(std::exchange(other.m_bound, false)), m_registered(std::exchange(other.m_registered, false)) {}

/// @brief 对仍生效的绑定或注册执行回滚，也用于 bind 失败时的清理。
PollThread::~PollThread() { detail::report_cleanup_error(close()); }

/// @brief 先恢复系统和 DPDK 亲和性，再注销自身注册的 lcore 并释放共享 CPU 占用位。
std::expected<void, DpdkError> PollThread::close() noexcept
{
    if (!m_bound && !m_registered) {
        return {};
    }
    if (!rte_thread_equal(m_owner, rte_thread_self())) {
        return std::unexpected(DpdkError{DpdkErrorCode::kWrongThread, EPERM});
    }
    std::optional<DpdkError> restore_error;
    if (m_bound) {
        if (const auto status = rte_thread_set_affinity_by_id(m_owner, &m_previous); status != 0) {
            restore_error = DpdkError{DpdkErrorCode::kAffinitySetFailed, status};
        } else if (rte_thread_set_affinity(&m_previous) != 0) {
            restore_error = DpdkError{DpdkErrorCode::kAffinitySetFailed, EIO};
        }
        m_bound = false;
    }
    if (std::exchange(m_registered, false)) {
        rte_thread_unregister();
    }
    const int released = std::exchange(m_cpu, -1);
    if (released >= 0) {
        utils::CPU::release_claim(static_cast<unsigned>(released));
    }
    if (restore_error) {
        return std::unexpected(*restore_error);
    }
    return {};
}

} // namespace galay::dpdk
