#ifndef GALAY_UTILS_SYSTEM_CPU_HPP
#define GALAY_UTILS_SYSTEM_CPU_HPP

#include "detail/sysfs.hpp"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <sched.h>
#endif

namespace galay::utils {

class CPU;

#if defined(__linux__)
namespace detail {

inline constexpr unsigned kMaxCpuIdBound = static_cast<unsigned>(std::numeric_limits<int>::max());

struct CpuMaskDeleter {
    void operator()(cpu_set_t* mask) const noexcept { CPU_FREE(mask); }
};

struct CpuMask {
    std::unique_ptr<cpu_set_t, CpuMaskDeleter> data;
    std::size_t size = 0;
};

[[nodiscard]] inline std::expected<CpuMask, std::error_code> query_cpu_mask(pid_t pid)
{
    // sched_getaffinity returns EINVAL when the userspace mask is too small.
    // Grow by whole words, as documented by CPU_ALLOC(3), without relying on
    // hardware_concurrency or assuming that CPU IDs are contiguous.
    std::size_t capacity = CPU_SETSIZE;
    constexpr std::size_t max_capacity = std::numeric_limits<int>::max();
    for (;;) {
        CpuMask mask{std::unique_ptr<cpu_set_t, CpuMaskDeleter>(CPU_ALLOC(capacity)),
                     CPU_ALLOC_SIZE(capacity)};
        if (!mask.data) {
            return std::unexpected(std::error_code(errno, std::generic_category()));
        }
        CPU_ZERO_S(mask.size, mask.data.get());
        if (sched_getaffinity(pid, mask.size, mask.data.get()) == 0) {
            return mask;
        }
        const auto error = std::error_code(errno, std::generic_category());
        if (error.value() != EINVAL || capacity == max_capacity) {
            return std::unexpected(error);
        }
        capacity = std::min(capacity * 2, max_capacity);
    }
}

[[nodiscard]] inline std::expected<std::vector<unsigned>, std::error_code>
cpus_from_mask(const CpuMask& mask)
{
    std::vector<unsigned> cpus;
    const std::size_t bit_count = mask.size * 8;
    for (std::size_t cpu = 0; cpu < bit_count; ++cpu) {
        if (CPU_ISSET_S(cpu, mask.size, mask.data.get())) {
            if (cpu >= static_cast<std::size_t>(kMaxCpuIdBound)) {
                return std::unexpected(std::make_error_code(std::errc::value_too_large));
            }
            cpus.push_back(static_cast<unsigned>(cpu));
        }
    }
    return cpus;
}

[[nodiscard]] inline std::expected<std::vector<unsigned>, std::error_code>
query_cpu_affinity(pid_t pid)
{
    const auto mask = query_cpu_mask(pid);
    if (!mask) {
        return std::unexpected(mask.error());
    }
    return cpus_from_mask(*mask);
}

[[nodiscard]] inline std::expected<void, std::error_code>
apply_cpu_mask(pid_t pid, const CpuMask& mask) noexcept
{
    if (!mask.data || mask.size == 0) {
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }
    if (sched_setaffinity(pid, mask.size, mask.data.get()) != 0) {
        return std::unexpected(std::error_code(errno, std::generic_category()));
    }
    return {};
}

[[nodiscard]] inline std::expected<void, std::error_code>
set_cpu_affinity_with_capacity(pid_t pid, std::size_t mask_bytes, std::span<const unsigned> cpus)
{
    if (cpus.empty() || mask_bytes == 0) {
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }
    const std::size_t capacity_cpus = mask_bytes * 8;
    CpuMask target{std::unique_ptr<cpu_set_t, CpuMaskDeleter>(CPU_ALLOC(capacity_cpus)), mask_bytes};
    if (!target.data) {
        return std::unexpected(std::error_code(errno, std::generic_category()));
    }
    CPU_ZERO_S(target.size, target.data.get());
    for (const unsigned cpu : cpus) {
        if (cpu >= target.size * 8 || cpu >= kMaxCpuIdBound) {
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        }
        CPU_SET_S(cpu, target.size, target.data.get());
    }
    return apply_cpu_mask(pid, target);
}

[[nodiscard]] inline std::expected<void, std::error_code>
set_cpu_affinity(pid_t pid, std::span<const unsigned> cpus)
{
    if (cpus.empty()) {
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }
    const auto mask = query_cpu_mask(pid);
    if (!mask) {
        return std::unexpected(mask.error());
    }
    return set_cpu_affinity_with_capacity(pid, mask->size, cpus);
}

// Internal sysfs reader with injectable root for unit tests.
class CpuTopology {
public:
    explicit CpuTopology(std::string root = "/sys/devices/system/cpu")
        : m_root(std::move(root)) {}

    [[nodiscard]] std::expected<std::vector<unsigned>, std::error_code> online_cpus() const
    {
        return read_system_ids(m_root + "/online", kMaxCpuIdBound);
    }

    [[nodiscard]] std::expected<std::vector<unsigned>, std::error_code> isolated_cpus() const
    {
        return read_system_ids(m_root + "/isolated", kMaxCpuIdBound, true);
    }

    [[nodiscard]] std::expected<std::vector<unsigned>, std::error_code> nohz_full_cpus() const
    {
        return read_system_ids(m_root + "/nohz_full", kMaxCpuIdBound, true);
    }

    [[nodiscard]] std::expected<std::vector<unsigned>, std::error_code>
    thread_siblings(unsigned cpu) const
    {
        if (cpu >= kMaxCpuIdBound) {
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        }
        const auto online = online_cpus();
        if (!online) {
            return std::unexpected(online.error());
        }
        if (!std::binary_search(online->begin(), online->end(), cpu)) {
            return std::unexpected(std::make_error_code(std::errc::no_such_device));
        }
        const auto siblings = read_system_ids(
            m_root + "/cpu" + std::to_string(cpu) + "/topology/thread_siblings_list",
            kMaxCpuIdBound);
        if (!siblings) {
            return std::unexpected(siblings.error());
        }
        std::vector<unsigned> online_siblings;
        std::set_intersection(online->begin(), online->end(),
                              siblings->begin(), siblings->end(),
                              std::back_inserter(online_siblings));
        if (online_siblings.empty()) {
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        }
        return online_siblings;
    }

    [[nodiscard]] std::expected<std::vector<unsigned>, std::error_code>
    filter_physical_primaries(std::span<const unsigned> cpus) const
    {
        std::vector<unsigned> sorted(cpus.begin(), cpus.end());
        std::sort(sorted.begin(), sorted.end());
        sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());

        std::vector<unsigned> covered;
        std::vector<unsigned> primaries;
        for (const unsigned cpu : sorted) {
            if (std::binary_search(covered.begin(), covered.end(), cpu)) {
                continue;
            }
            const auto siblings = thread_siblings(cpu);
            if (!siblings) {
                return std::unexpected(siblings.error());
            }
            primaries.push_back(cpu);
            for (const unsigned sib : *siblings) {
                const auto pos = std::lower_bound(covered.begin(), covered.end(), sib);
                if (pos == covered.end() || *pos != sib) {
                    covered.insert(pos, sib);
                }
            }
        }
        return primaries;
    }

    [[nodiscard]] std::expected<std::vector<unsigned>, std::error_code> physical_cpus() const
    {
        const auto online = online_cpus();
        if (!online) {
            return std::unexpected(online.error());
        }
        return filter_physical_primaries(*online);
    }

private:
    std::string m_root;
};

} // namespace detail
#endif

/**
 * @brief RAII 线程亲和性与可选独占核占用守卫。
 * @details 析构或调用 restore() 时自动恢复绑定前的线程亲和性掩码并释放已认领的独占核；
 *          跨线程调用 restore() 返回 operation_not_permitted。
 */
class CpuAffinityGuard {
public:
    CpuAffinityGuard() noexcept = default;
    CpuAffinityGuard(const CpuAffinityGuard&) = delete;
    CpuAffinityGuard& operator=(const CpuAffinityGuard&) = delete;

    CpuAffinityGuard(CpuAffinityGuard&& other) noexcept
        : m_owner(other.m_owner),
          m_bound_cpus(std::move(other.m_bound_cpus)),
          m_claimed_cpu(std::exchange(other.m_claimed_cpu, std::nullopt)),
          m_active(std::exchange(other.m_active, false))
#if defined(__linux__)
        , m_previous(std::move(other.m_previous))
#endif
    {}

    CpuAffinityGuard& operator=(CpuAffinityGuard&& other) noexcept
    {
        if (this != &other) {
            if (const auto res = restore(); !res) {
                release_claimed_on_destroy();
            }
            m_owner = other.m_owner;
            m_bound_cpus = std::move(other.m_bound_cpus);
            m_claimed_cpu = std::exchange(other.m_claimed_cpu, std::nullopt);
            m_active = std::exchange(other.m_active, false);
#if defined(__linux__)
            m_previous = std::move(other.m_previous);
#endif
        }
        return *this;
    }

    ~CpuAffinityGuard()
    {
        if (const auto res = restore(); !res) {
            release_claimed_on_destroy();
        }
    }

    [[nodiscard]] bool active() const noexcept { return m_active; }
    [[nodiscard]] std::span<const unsigned> bound_cpus() const noexcept { return m_bound_cpus; }
    [[nodiscard]] std::optional<unsigned> claimed_cpu() const noexcept { return m_claimed_cpu; }

    /**
     * @brief 在原绑定线程恢复亲和性并归还已认领核。
     */
    [[nodiscard]] std::expected<void, std::error_code> restore() noexcept;

    /**
     * @brief 取消析构时的亲和性自动回滚与独占核自动归还（调用方接管后续释放责任）。
     */
    void dismiss_restore() noexcept
    {
        m_active = false;
        m_claimed_cpu.reset();
    }

private:
    friend class CPU;

#if defined(__linux__)
    CpuAffinityGuard(std::thread::id owner, detail::CpuMask previous,
                     std::vector<unsigned> bound_cpus, std::optional<unsigned> claimed_cpu) noexcept
        : m_owner(owner),
          m_bound_cpus(std::move(bound_cpus)),
          m_claimed_cpu(claimed_cpu),
          m_active(true),
          m_previous(std::move(previous)) {}
#endif

    void release_claimed_on_destroy() noexcept;

    std::thread::id m_owner{};
    std::vector<unsigned> m_bound_cpus{};
    std::optional<unsigned> m_claimed_cpu{};
    bool m_active = false;
#if defined(__linux__)
    detail::CpuMask m_previous{};
#endif
};

/**
 * @brief 硬件并发度、在线/物理/隔离 CPU 拓扑、进程内独占核认领及当前线程亲和性控制。
 * @details 亲和性操作只修改调用线程；独占核位图在当前进程的所有动态库间共享唯一实例。
 */
class CPU {
public:
    /// @brief 进程内原子独占核位图支持的最大逻辑 CPU 数量上界。
    static constexpr unsigned kMaxClaimableCpus = 4096;

    /**
     * @brief 返回 std::thread::hardware_concurrency() 的硬件并发度提示。
     */
    [[nodiscard]] static unsigned count() noexcept
    {
        return std::thread::hardware_concurrency();
    }

    /**
     * @brief 在进程级无锁位图中尝试原子认领指定 CPU；成功返回 true，已被认领或越界返回 false。
     */
    [[nodiscard]] static bool try_claim(unsigned cpu) noexcept;

    /**
     * @brief 释放此前由 try_claim 认领的 CPU 占用标记。
     */
    static void release_claim(unsigned cpu) noexcept;

    /**
     * @brief 查询指定 CPU 当前是否已被进程内某活跃组件认领。
     */
    [[nodiscard]] static bool is_claimed(unsigned cpu) noexcept;

    /**
     * @brief 查询系统在线 CPU ID 快照，不按当前线程的 cpuset 过滤。
     */
    [[nodiscard]] static std::expected<std::vector<unsigned>, std::error_code>
    online_cpus()
    {
#if defined(__linux__)
        return detail::CpuTopology{}.online_cpus();
#else
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    /**
     * @brief 查询指定在线 CPU 所属物理核的全部在线超线程同胞 ID。
     */
    [[nodiscard]] static std::expected<std::vector<unsigned>, std::error_code>
    thread_siblings([[maybe_unused]] unsigned cpu)
    {
#if defined(__linux__)
        return detail::CpuTopology{}.thread_siblings(cpu);
#else
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    /**
     * @brief 返回每个在线物理核的首个逻辑 CPU ID（剔除同物理核次级超线程）。
     */
    [[nodiscard]] static std::expected<std::vector<unsigned>, std::error_code>
    physical_cpus()
    {
#if defined(__linux__)
        return detail::CpuTopology{}.physical_cpus();
#else
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    /**
     * @brief 在候选集合中每物理核仅保留最小逻辑 CPU ID，消除超线程同核争抢。
     */
    [[nodiscard]] static std::expected<std::vector<unsigned>, std::error_code>
    filter_physical_primaries([[maybe_unused]] std::span<const unsigned> cpus)
    {
#if defined(__linux__)
        return detail::CpuTopology{}.filter_physical_primaries(cpus);
#else
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    /**
     * @brief 读取内核 isolcpus 隔离核列表；未配置隔离时成功返回空集合。
     */
    [[nodiscard]] static std::expected<std::vector<unsigned>, std::error_code>
    isolated_cpus()
    {
#if defined(__linux__)
        return detail::CpuTopology{}.isolated_cpus();
#else
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    /**
     * @brief 读取内核 nohz_full 无调度滴答核列表；未配置时成功返回空集合。
     */
    [[nodiscard]] static std::expected<std::vector<unsigned>, std::error_code>
    nohz_full_cpus()
    {
#if defined(__linux__)
        return detail::CpuTopology{}.nohz_full_cpus();
#else
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    /**
     * @brief 查询瞬间正在执行调用线程的 CPU ID；不保证后续绑定或不迁移。
     */
    [[nodiscard]] static std::expected<unsigned, std::error_code> current_id()
    {
#if defined(__linux__)
        const int cpu = sched_getcpu();
        if (cpu < 0) {
            return std::unexpected(std::error_code(errno, std::generic_category()));
        }
        if (cpu == std::numeric_limits<int>::max()) {
            return std::unexpected(std::make_error_code(std::errc::value_too_large));
        }
        return static_cast<unsigned>(cpu);
#else
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    /**
     * @brief 读取调用线程的有效 CPU mask，使用动态容量，不受 CPU_SETSIZE 限制。
     */
    [[nodiscard]] static std::expected<std::vector<unsigned>, std::error_code>
    cpu_affinity()
    {
#if defined(__linux__)
        return detail::query_cpu_affinity(0);
#else
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    /**
     * @brief 设置调用线程的 CPU mask，并回读内核实际生效的 mask；回读失败时尽力回滚原掩码。
     */
    [[nodiscard]] static std::expected<std::vector<unsigned>, std::error_code>
    bind_current_thread([[maybe_unused]] std::span<const unsigned> cpus)
    {
#if defined(__linux__)
        if (cpus.empty()) {
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        }
        const auto previous = detail::query_cpu_mask(0);
        if (!previous) {
            return std::unexpected(previous.error());
        }
        const auto set = detail::set_cpu_affinity_with_capacity(0, previous->size, cpus);
        if (!set) {
            return std::unexpected(set.error());
        }
        auto actual = cpu_affinity();
        if (!actual) {
            // 回读失败时尽力回滚原掩码，保留引发失败的回读错误码。
            if (const auto rollback = detail::apply_cpu_mask(0, *previous); !rollback) {
                // Keep primary readback error when best-effort rollback also fails.
            }
            return std::unexpected(actual.error());
        }
        return actual;
#else
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    /**
     * @brief 绑定当前线程到指定 CPU 集合并返回 RAII 守卫；守卫析构时自动恢复原亲和性。
     */
    [[nodiscard]] static std::expected<CpuAffinityGuard, std::error_code>
    bind_scoped([[maybe_unused]] std::span<const unsigned> cpus)
    {
#if defined(__linux__)
        if (cpus.empty()) {
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        }
        auto previous = detail::query_cpu_mask(0);
        if (!previous) {
            return std::unexpected(previous.error());
        }
        const auto set = detail::set_cpu_affinity_with_capacity(0, previous->size, cpus);
        if (!set) {
            return std::unexpected(set.error());
        }
        auto actual = cpu_affinity();
        if (!actual) {
            if (const auto rollback = detail::apply_cpu_mask(0, *previous); !rollback) {
                // Keep primary readback error when best-effort rollback also fails.
            }
            return std::unexpected(actual.error());
        }
        return CpuAffinityGuard{std::this_thread::get_id(), std::move(*previous),
                                std::move(*actual), std::nullopt};
#else
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    /**
     * @brief 在进程内独占认领指定 CPU 并将当前线程严格绑定到该核；冲突返回 device_or_resource_busy。
     */
    [[nodiscard]] static std::expected<CpuAffinityGuard, std::error_code>
    claim_and_bind([[maybe_unused]] unsigned cpu)
    {
#if defined(__linux__)
        if (cpu >= kMaxClaimableCpus) {
            return std::unexpected(std::make_error_code(std::errc::value_too_large));
        }
        if (!try_claim(cpu)) {
            return std::unexpected(std::make_error_code(std::errc::device_or_resource_busy));
        }
        auto previous = detail::query_cpu_mask(0);
        if (!previous) {
            release_claim(cpu);
            return std::unexpected(previous.error());
        }
        const std::span<const unsigned> single{&cpu, 1};
        const auto set = detail::set_cpu_affinity_with_capacity(0, previous->size, single);
        if (!set) {
            release_claim(cpu);
            return std::unexpected(set.error());
        }
        auto actual = cpu_affinity();
        if (!actual || actual->size() != 1 || actual->front() != cpu) {
            const auto rollback = detail::apply_cpu_mask(0, *previous);
            release_claim(cpu);
            if (!actual) {
                return std::unexpected(actual.error());
            }
            return std::unexpected(rollback ? std::make_error_code(std::errc::invalid_argument)
                                            : rollback.error());
        }
        return CpuAffinityGuard{std::this_thread::get_id(), std::move(*previous),
                                std::move(*actual), cpu};
#else
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    /**
     * @brief 查询当前线程允许绑定且尚未被本进程独占认领的可用核列表（升序快照）。
     * @param candidates 候选核列表（为空时取当前线程 cpu_affinity() 允许集合）
     * @param physical_only 为 true 时每物理核仅保留最小逻辑 CPU ID，消除超线程争抢
     */
    [[nodiscard]] static std::expected<std::vector<unsigned>, std::error_code>
    available_cpus([[maybe_unused]] std::span<const unsigned> candidates = {},
                   [[maybe_unused]] bool physical_only = true)
    {
#if defined(__linux__)
        const auto allowed = cpu_affinity();
        if (!allowed) {
            return std::unexpected(allowed.error());
        }
        std::vector<unsigned> pool;
        if (candidates.empty()) {
            pool = *allowed;
        } else {
            std::vector<unsigned> sorted(candidates.begin(), candidates.end());
            std::sort(sorted.begin(), sorted.end());
            sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
            std::set_intersection(allowed->begin(), allowed->end(),
                                  sorted.begin(), sorted.end(),
                                  std::back_inserter(pool));
        }
        if (pool.empty()) {
            return std::vector<unsigned>{};
        }
        if (physical_only) {
            auto primaries = filter_physical_primaries(pool);
            if (!primaries) {
                return std::unexpected(primaries.error());
            }
            pool = std::move(*primaries);
        }
        std::vector<unsigned> result;
        result.reserve(pool.size());
        for (const unsigned cpu : pool) {
            if (cpu < kMaxClaimableCpus && !is_claimed(cpu)) {
                result.push_back(cpu);
            }
        }
        return result;
#else
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    /**
     * @brief 从候选核（为空则取当前线程允许集合）中按升序挑选首个未认领核并绑定；
     *        physical_only=true 时自动剔除同物理核超线程副核。
     */
    [[nodiscard]] static std::expected<CpuAffinityGuard, std::error_code>
    claim_first_available([[maybe_unused]] std::span<const unsigned> candidates = {},
                          [[maybe_unused]] bool physical_only = true)
    {
#if defined(__linux__)
        const auto allowed = cpu_affinity();
        if (!allowed) {
            return std::unexpected(allowed.error());
        }
        std::vector<unsigned> pool;
        if (candidates.empty()) {
            pool = *allowed;
        } else {
            std::vector<unsigned> sorted(candidates.begin(), candidates.end());
            std::sort(sorted.begin(), sorted.end());
            sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
            std::set_intersection(allowed->begin(), allowed->end(),
                                  sorted.begin(), sorted.end(),
                                  std::back_inserter(pool));
        }
        if (pool.empty()) {
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        }
        if (physical_only) {
            auto primaries = filter_physical_primaries(pool);
            if (!primaries) {
                return std::unexpected(primaries.error());
            }
            pool = std::move(*primaries);
        }
        for (const unsigned cpu : pool) {
            if (cpu >= kMaxClaimableCpus) {
                continue;
            }
            auto claimed = claim_and_bind(cpu);
            if (claimed) {
                return claimed;
            }
            if (claimed.error() != std::errc::device_or_resource_busy) {
                return claimed;
            }
        }
        return std::unexpected(std::make_error_code(std::errc::device_or_resource_busy));
#else
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }
};

inline void CpuAffinityGuard::release_claimed_on_destroy() noexcept
{
    if (const auto claimed = std::exchange(m_claimed_cpu, std::nullopt)) {
        CPU::release_claim(*claimed);
    }
    m_bound_cpus.clear();
    m_active = false;
}

inline std::expected<void, std::error_code> CpuAffinityGuard::restore() noexcept
{
    if (!m_active && !m_claimed_cpu.has_value()) {
        return {};
    }
    if (std::this_thread::get_id() != m_owner) {
        return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
    }
#if defined(__linux__)
    if (m_active) {
        const auto status = detail::apply_cpu_mask(0, m_previous);
        if (!status) {
            return status;
        }
        m_active = false;
    }
#else
    m_active = false;
#endif
    if (const auto claimed = std::exchange(m_claimed_cpu, std::nullopt)) {
        CPU::release_claim(*claimed);
    }
    m_bound_cpus.clear();
    return {};
}

} // namespace galay::utils

#endif // GALAY_UTILS_SYSTEM_CPU_HPP
