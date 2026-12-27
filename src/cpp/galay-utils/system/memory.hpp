#ifndef GALAY_UTILS_SYSTEM_MEMORY_HPP
#define GALAY_UTILS_SYSTEM_MEMORY_HPP

#include "numa.hpp"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <linux/mempolicy.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#elif defined(__APPLE__)
#include <sys/mman.h>
#include <unistd.h>
#elif defined(_WIN32)
#include <windows.h>
#endif

namespace galay::utils {

/**
 * @brief 进程级虚拟内存页锁定标志（对应 POSIX mlockall 与 Linux MCL_ONFAULT）。
 */
enum class MemoryLockFlag : std::uint32_t {
    kNone    = 0,
    kCurrent = 1U << 0, ///< 锁定进程当前已映射的所有地址空间页（MCL_CURRENT）
    kFuture  = 1U << 1, ///< 锁定进程后续新映射的所有地址空间页（MCL_FUTURE）
    kOnFault = 1U << 2, ///< Linux 4.4+：首次缺页分配物理页后再锁定，不预先物化稀疏映射（MCL_ONFAULT）
};

[[nodiscard]] constexpr MemoryLockFlag operator|(MemoryLockFlag lhs, MemoryLockFlag rhs) noexcept
{
    return static_cast<MemoryLockFlag>(static_cast<std::uint32_t>(lhs) | static_cast<std::uint32_t>(rhs));
}

[[nodiscard]] constexpr MemoryLockFlag operator&(MemoryLockFlag lhs, MemoryLockFlag rhs) noexcept
{
    return static_cast<MemoryLockFlag>(static_cast<std::uint32_t>(lhs) & static_cast<std::uint32_t>(rhs));
}

constexpr MemoryLockFlag& operator|=(MemoryLockFlag& lhs, MemoryLockFlag rhs) noexcept
{
    lhs = lhs | rhs;
    return lhs;
}

[[nodiscard]] constexpr bool has_memory_lock_flag(MemoryLockFlag flags, MemoryLockFlag bit) noexcept
{
    return (static_cast<std::uint32_t>(flags) & static_cast<std::uint32_t>(bit)) != 0;
}

class NumaThreadGuard;

/**
 * @brief 系统基础页大小、内存锁定、透明大页开关、页预热以及当前线程的默认 NUMA 内存策略控制。
 */
class Memory {
public:
    static constexpr unsigned kMaxNodes = Numa::kMaxNodes;

    enum class Policy { Default = 0, Bind = 2, Interleave = 3 };

    struct PolicyState {
        // 保留 Linux 原生 mode 和 nodemask；RELATIVE_NODES 时 nodes 为相对
        // cpuset 的索引，而不是物理节点 ID。恢复时不得重新解释这个集合。
        int native_mode = 0;
        std::vector<unsigned> nodes;
    };

    /**
     * @brief 返回以字节计的系统基础页大小（非 huge page 大小），必须为正数。
     */
    [[nodiscard]] static std::expected<std::size_t, std::error_code> page_size()
    {
#if defined(__linux__) || defined(__APPLE__)
        errno = 0;
        const long size = sysconf(_SC_PAGESIZE);
        if (size <= 0) {
            return std::unexpected(errno != 0
                ? std::error_code(errno, std::generic_category())
                : std::make_error_code(std::errc::io_error));
        }
        return static_cast<std::size_t>(size);
#elif defined(_WIN32)
        SYSTEM_INFO info{};
        GetSystemInfo(&info);
        if (info.dwPageSize == 0) {
            return std::unexpected(std::make_error_code(std::errc::io_error));
        }
        return static_cast<std::size_t>(info.dwPageSize);
#else
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    /**
     * @brief 锁定当前进程虚拟内存页（mlockall），防止运行期触发 Swap 换出或重复缺页。
     * @details flags 必须至少包含 kCurrent 或 kFuture；macOS 不支持 kOnFault，传入时返回 operation_not_supported。
     */
    [[nodiscard]] static std::expected<void, std::error_code>
    lock_all([[maybe_unused]] MemoryLockFlag flags)
    {
#if defined(__linux__) || defined(__APPLE__)
        constexpr std::uint32_t kAllKnownFlags =
            static_cast<std::uint32_t>(MemoryLockFlag::kCurrent) |
            static_cast<std::uint32_t>(MemoryLockFlag::kFuture) |
            static_cast<std::uint32_t>(MemoryLockFlag::kOnFault);
        const auto raw = static_cast<std::uint32_t>(flags);
        if ((raw & ~kAllKnownFlags) != 0 ||
            (!has_memory_lock_flag(flags, MemoryLockFlag::kCurrent) &&
             !has_memory_lock_flag(flags, MemoryLockFlag::kFuture))) {
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        }
        int native_flags = 0;
        if (has_memory_lock_flag(flags, MemoryLockFlag::kCurrent)) {
            native_flags |= MCL_CURRENT;
        }
        if (has_memory_lock_flag(flags, MemoryLockFlag::kFuture)) {
            native_flags |= MCL_FUTURE;
        }
        if (has_memory_lock_flag(flags, MemoryLockFlag::kOnFault)) {
#if defined(__linux__) && defined(MCL_ONFAULT)
            native_flags |= MCL_ONFAULT;
#else
            return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
        }
        if (::mlockall(native_flags) != 0) {
            return std::unexpected(std::error_code(errno, std::generic_category()));
        }
        return {};
#else
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    /**
     * @brief 解除当前进程的所有虚拟内存锁定（munlockall）。
     */
    [[nodiscard]] static std::expected<void, std::error_code> unlock_all()
    {
#if defined(__linux__) || defined(__APPLE__)
        if (::munlockall() != 0) {
            return std::unexpected(std::error_code(errno, std::generic_category()));
        }
        return {};
#else
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    /**
     * @brief 在进程级禁用或恢复透明大页（Linux prctl PR_SET_THP_DISABLE），防止 khugepaged 合并阻塞。
     * @details 只影响调用后新建的匿名映射，不影响显式 hugetlbfs 大页。
     */
    [[nodiscard]] static std::expected<void, std::error_code>
    set_thp_disabled([[maybe_unused]] bool disabled = true)
    {
#if defined(__linux__) && defined(PR_SET_THP_DISABLE)
        if (::prctl(PR_SET_THP_DISABLE, disabled ? 1UL : 0UL, 0UL, 0UL, 0UL) != 0) {
            return std::unexpected(std::error_code(errno, std::generic_category()));
        }
        return {};
#else
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    /**
     * @brief 查询当前进程是否已禁用透明大页（Linux prctl PR_GET_THP_DISABLE）。
     */
    [[nodiscard]] static std::expected<bool, std::error_code> thp_disabled()
    {
#if defined(__linux__) && defined(PR_GET_THP_DISABLE)
        const int result = ::prctl(PR_GET_THP_DISABLE, 0UL, 0UL, 0UL, 0UL);
        if (result < 0) {
            return std::unexpected(std::error_code(errno, std::generic_category()));
        }
        return result != 0;
#else
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    /**
     * @brief 按系统基础页步长对给定可写区间执行无损原位原子触碰，提前消除首次写缺页（Minor Page Fault）。
     */
    [[nodiscard]] static std::expected<void, std::error_code> prefault(std::span<std::byte> region)
    {
        const auto page = page_size();
        if (!page) {
            return std::unexpected(page.error());
        }
        if (region.empty()) {
            return {};
        }
        auto* raw = reinterpret_cast<volatile unsigned char*>(region.data());
        for (std::size_t offset = 0; offset < region.size(); offset += *page) {
            const unsigned char byte = raw[offset];
            raw[offset] = byte;
        }
        const std::size_t last = region.size() - 1;
        const unsigned char tail = raw[last];
        raw[last] = tail;
        return {};
    }

    /**
     * @brief 读取调用线程当前的默认内存策略。
     */
    [[nodiscard]] static std::expected<PolicyState, std::error_code> numa_policy()
    {
#if defined(__linux__)
        NodeMask mask{};
        PolicyState state;
        if (syscall(SYS_get_mempolicy, &state.native_mode, mask.data(),
                    static_cast<unsigned long>(kMaxNodes), nullptr, 0UL) != 0) {
            return std::unexpected(std::error_code(errno, std::generic_category()));
        }
        state.nodes = nodes_from_mask(mask);
        return state;
#else
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    /**
     * @brief 设置调用线程后续内存分配的默认策略。
     */
    [[nodiscard]] static std::expected<void, std::error_code>
    set_numa_policy(Policy policy, std::span<const unsigned> nodes)
    {
#if defined(__linux__)
        if ((policy != Policy::Default && policy != Policy::Bind &&
             policy != Policy::Interleave) ||
            (policy == Policy::Default ? !nodes.empty() : nodes.empty())) {
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        }
#endif
        return set_native_numa_policy(static_cast<int>(policy), nodes);
    }

    /**
     * @brief 恢复保存的原生 mode（包括 flags）和节点集合，不降级为 Policy 枚举。
     */
    [[nodiscard]] static std::expected<void, std::error_code>
    restore_numa_policy(const PolicyState& state)
    {
        return set_native_numa_policy(state.native_mode, state.nodes);
    }

    /**
     * @brief 原子认领指定 NUMA 节点（nullopt 时不限节点）的可用核并同时将该线程内存策略绑定至该节点；
     *        若内存策略设置失败，自动回滚已生效的线程亲和性与核占用。
     */
    [[nodiscard]] static std::expected<NumaThreadGuard, std::error_code>
    bind_current_thread_to_node(std::optional<unsigned> node, bool physical_only = true);

private:
    [[nodiscard]] static std::expected<void, std::error_code>
    set_native_numa_policy([[maybe_unused]] int native_mode,
                           [[maybe_unused]] std::span<const unsigned> nodes)
    {
#if defined(__linux__)
        const int mode = native_mode & ~MPOL_MODE_FLAGS;
        const int flags = native_mode & MPOL_MODE_FLAGS;
        if (mode < MPOL_DEFAULT || mode >= MPOL_MAX ||
            ((mode == MPOL_DEFAULT || mode == MPOL_LOCAL) && !nodes.empty()) ||
            (mode != MPOL_DEFAULT && mode != MPOL_LOCAL && mode != MPOL_PREFERRED && nodes.empty()) ||
            ((flags & MPOL_F_STATIC_NODES) && (flags & MPOL_F_RELATIVE_NODES))) {
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        }
        if (((mode == MPOL_LOCAL) || (mode == MPOL_PREFERRED && nodes.empty())) &&
            (flags & (MPOL_F_STATIC_NODES | MPOL_F_RELATIVE_NODES))) {
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        }
        for (const unsigned node : nodes) {
            if (node >= kMaxNodes) {
                return std::unexpected(std::make_error_code(std::errc::invalid_argument));
            }
        }
        NodeMask mask{};
        for (const unsigned node : nodes) {
            mask[node / kWordBits] |= 1UL << (node % kWordBits);
        }
        if (syscall(SYS_set_mempolicy, native_mode,
                    nodes.empty() ? nullptr : mask.data(),
                    // Linux get_nodes() decrements maxnode before copying and
                    // clears the unused final bits; retain ID kMaxNodes - 1.
                    nodes.empty() ? 0UL : static_cast<unsigned long>(kMaxNodes) + 1UL) != 0) {
            return std::unexpected(std::error_code(errno, std::generic_category()));
        }
        return {};
#else
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    static constexpr unsigned kWordBits = sizeof(unsigned long) * 8;
    using NodeMask = std::array<unsigned long, kMaxNodes / kWordBits>;

    static std::vector<unsigned> nodes_from_mask(const NodeMask& mask)
    {
        std::vector<unsigned> nodes;
        for (unsigned node = 0; node < kMaxNodes; ++node) {
            if ((mask[node / kWordBits] & (1UL << (node % kWordBits))) != 0) {
                nodes.push_back(node);
            }
        }
        return nodes;
    }
};

/**
 * @brief 线程 CPU 独占绑定与 NUMA 内存策略的联合事务 RAII 守卫。
 */
class NumaThreadGuard {
public:
    NumaThreadGuard() noexcept = default;
    NumaThreadGuard(const NumaThreadGuard&) = delete;
    NumaThreadGuard& operator=(const NumaThreadGuard&) = delete;

    NumaThreadGuard(NumaThreadGuard&& other) noexcept
        : m_owner(other.m_owner),
          m_cpu_guard(std::move(other.m_cpu_guard)),
          m_previous_policy(std::move(other.m_previous_policy)),
          m_node(std::exchange(other.m_node, std::nullopt)),
          m_policy_active(std::exchange(other.m_policy_active, false)) {}

    NumaThreadGuard& operator=(NumaThreadGuard&& other) noexcept
    {
        if (this != &other) {
            if (const auto res = restore(); !res) {
                // Best-effort RAII move-assignment rollback; explicit callers inspect restore().
            }
            m_owner = other.m_owner;
            m_cpu_guard = std::move(other.m_cpu_guard);
            m_previous_policy = std::move(other.m_previous_policy);
            m_node = std::exchange(other.m_node, std::nullopt);
            m_policy_active = std::exchange(other.m_policy_active, false);
        }
        return *this;
    }

    ~NumaThreadGuard()
    {
        if (const auto res = restore(); !res) {
            // Best-effort RAII destructor rollback; explicit callers inspect restore().
        }
    }

    [[nodiscard]] bool active() const noexcept { return m_cpu_guard.active() || m_policy_active; }
    [[nodiscard]] std::optional<unsigned> cpu() const noexcept { return m_cpu_guard.claimed_cpu(); }
    [[nodiscard]] std::optional<unsigned> node() const noexcept { return m_node; }

    [[nodiscard]] std::expected<void, std::error_code> restore() noexcept
    {
        if (!active() && !m_cpu_guard.claimed_cpu().has_value()) {
            return {};
        }
        if (std::this_thread::get_id() != m_owner) {
            return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
        }
        std::error_code first_error;
        if (m_policy_active) {
            const auto pol = Memory::restore_numa_policy(m_previous_policy);
            if (!pol) {
                first_error = pol.error();
            } else {
                m_policy_active = false;
            }
        }
        const auto cpu_res = m_cpu_guard.restore();
        if (!cpu_res && !first_error) {
            first_error = cpu_res.error();
        }
        if (first_error) {
            return std::unexpected(first_error);
        }
        m_node.reset();
        return {};
    }

private:
    friend class Memory;

    NumaThreadGuard(std::thread::id owner, CpuAffinityGuard cpu_guard,
                    Memory::PolicyState previous_policy,
                    std::optional<unsigned> node, bool policy_active) noexcept
        : m_owner(owner),
          m_cpu_guard(std::move(cpu_guard)),
          m_previous_policy(std::move(previous_policy)),
          m_node(node),
          m_policy_active(policy_active) {}

    std::thread::id m_owner{};
    CpuAffinityGuard m_cpu_guard{};
    Memory::PolicyState m_previous_policy{};
    std::optional<unsigned> m_node{};
    bool m_policy_active = false;
};

inline std::expected<NumaThreadGuard, std::error_code>
Memory::bind_current_thread_to_node([[maybe_unused]] std::optional<unsigned> node,
                                    [[maybe_unused]] bool physical_only)
{
#if defined(__linux__)
    if (!node.has_value()) {
        auto cpu_guard = CPU::claim_first_available({}, physical_only);
        if (!cpu_guard) {
            return std::unexpected(cpu_guard.error());
        }
        return NumaThreadGuard{std::this_thread::get_id(), std::move(*cpu_guard), {}, std::nullopt, false};
    }
    const auto usable = Numa::usable_cpus_of_node(*node, physical_only);
    if (!usable) {
        return std::unexpected(usable.error());
    }
    if (usable->empty()) {
        return std::unexpected(std::make_error_code(std::errc::no_such_device));
    }
    auto saved_policy = numa_policy();
    if (!saved_policy) {
        return std::unexpected(saved_policy.error());
    }
    auto cpu_guard = CPU::claim_first_available(*usable, false);
    if (!cpu_guard) {
        return std::unexpected(cpu_guard.error());
    }
    const unsigned target_node = *node;
    const auto applied = set_numa_policy(Policy::Bind, std::span{&target_node, 1});
    if (!applied) {
        // 内存策略绑定失败时立即回滚 CPU 绑定与核认领，保证事务原子性。
        const auto rollback = cpu_guard->restore();
        return std::unexpected(applied ? rollback.error() : applied.error());
    }
    return NumaThreadGuard{std::this_thread::get_id(), std::move(*cpu_guard),
                           std::move(*saved_policy), target_node, true};
#else
    return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
}

} // namespace galay::utils

#endif // GALAY_UTILS_SYSTEM_MEMORY_HPP
