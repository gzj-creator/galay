#ifndef GALAY_UTILS_SYSTEM_NUMA_HPP
#define GALAY_UTILS_SYSTEM_NUMA_HPP

#include "cpu.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <linux/mempolicy.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace galay::utils {

namespace detail {
inline constexpr unsigned kMaxNumaNodes = 1024;
}

/**
 * @brief 单个在线 NUMA 节点的拓扑快照条目。
 */
struct NumaNodeInfo {
    unsigned id = 0;
    std::vector<unsigned> cpus;
    std::vector<unsigned> distances; ///< 按 NumaSnapshot::nodes 的节点顺序排列的相对距离
};

/**
 * @brief 一次性加载的内存态 NUMA 拓扑快照，供启动阶段零系统调用批量查询。
 */
struct NumaSnapshot {
    std::vector<NumaNodeInfo> nodes;

    [[nodiscard]] std::optional<unsigned> node_of_cpu(unsigned cpu) const noexcept
    {
        for (const auto& node : nodes) {
            if (std::binary_search(node.cpus.begin(), node.cpus.end(), cpu)) {
                return node.id;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] std::span<const unsigned> cpus_of_node(unsigned node) const noexcept
    {
        const auto it = std::lower_bound(
            nodes.begin(), nodes.end(), node,
            [](const NumaNodeInfo& info, unsigned target) { return info.id < target; });
        if (it == nodes.end() || it->id != node) {
            return {};
        }
        return it->cpus;
    }

    [[nodiscard]] std::optional<unsigned> distance(unsigned from, unsigned to) const noexcept
    {
        const auto src = std::lower_bound(
            nodes.begin(), nodes.end(), from,
            [](const NumaNodeInfo& info, unsigned target) { return info.id < target; });
        const auto dst = std::lower_bound(
            nodes.begin(), nodes.end(), to,
            [](const NumaNodeInfo& info, unsigned target) { return info.id < target; });
        if (src == nodes.end() || src->id != from || dst == nodes.end() || dst->id != to) {
            return std::nullopt;
        }
        const auto idx = static_cast<std::size_t>(dst - nodes.begin());
        if (idx >= src->distances.size()) {
            return std::nullopt;
        }
        return src->distances[idx];
    }
};

#if defined(__linux__)
namespace detail {

// Internal sysfs reader. Explicit roots let tests exercise missing files,
// sparse node IDs, CPU-less nodes and PCI/netdev -1 UMA semantics hermetically.
class NumaTopology {
public:
    static constexpr unsigned kMaxNodes = kMaxNumaNodes;

    explicit NumaTopology(std::string root = "/sys/devices/system/node",
                          std::string net_root = "/sys/class/net",
                          std::string pci_root = "/sys/bus/pci/devices")
        : m_root(std::move(root)),
          m_net_root(std::move(net_root)),
          m_pci_root(std::move(pci_root)) {}

    [[nodiscard]] std::expected<std::vector<unsigned>, std::error_code> online_nodes() const
    {
        return read_system_ids(m_root + "/online", kMaxNodes);
    }

    [[nodiscard]] std::expected<std::vector<unsigned>, std::error_code>
    cpus_of_node(unsigned node) const
    {
        if (node >= kMaxNodes) {
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        }
        const auto online = online_nodes();
        if (!online) {
            return std::unexpected(online.error());
        }
        if (!std::binary_search(online->begin(), online->end(), node)) {
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        }
        return read_node_cpus(node);
    }

    [[nodiscard]] std::expected<unsigned, std::error_code> node_of_cpu(unsigned cpu) const
    {
        if (cpu >= static_cast<unsigned>(std::numeric_limits<int>::max())) {
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        }
        const auto online = online_nodes();
        if (!online) {
            return std::unexpected(online.error());
        }
        for (const unsigned node : *online) {
            const auto cpus = read_node_cpus(node);
            if (!cpus) {
                return std::unexpected(cpus.error());
            }
            if (std::binary_search(cpus->begin(), cpus->end(), cpu)) {
                return node;
            }
        }
        return std::unexpected(std::make_error_code(std::errc::no_such_device));
    }

    [[nodiscard]] std::expected<unsigned, std::error_code>
    distance(unsigned from, unsigned to) const
    {
        if (from >= kMaxNodes || to >= kMaxNodes) {
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        }
        const auto online = online_nodes();
        if (!online) {
            return std::unexpected(online.error());
        }
        const auto target = std::lower_bound(online->begin(), online->end(), to);
        if (!std::binary_search(online->begin(), online->end(), from) ||
            target == online->end() || *target != to) {
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        }
        const auto distances = read_node_distances(from, online->size());
        if (!distances) {
            return std::unexpected(distances.error());
        }
        return (*distances)[static_cast<std::size_t>(target - online->begin())];
    }

    [[nodiscard]] std::expected<NumaSnapshot, std::error_code> snapshot() const
    {
        const auto online = online_nodes();
        if (!online) {
            return std::unexpected(online.error());
        }
        NumaSnapshot snap;
        snap.nodes.reserve(online->size());
        for (const unsigned node : *online) {
            auto cpus = read_node_cpus(node);
            if (!cpus) {
                return std::unexpected(cpus.error());
            }
            auto distances = read_node_distances(node, online->size());
            if (!distances) {
                return std::unexpected(distances.error());
            }
            snap.nodes.push_back(NumaNodeInfo{node, std::move(*cpus), std::move(*distances)});
        }
        return snap;
    }

    [[nodiscard]] std::expected<std::optional<unsigned>, std::error_code>
    node_of_netdev(std::string_view ifname) const
    {
        if (const auto valid = validate_sysfs_name(ifname); !valid) {
            return std::unexpected(valid.error());
        }
        return read_device_numa_node(m_net_root + "/" + std::string(ifname) + "/device/numa_node");
    }

    [[nodiscard]] std::expected<std::optional<unsigned>, std::error_code>
    node_of_pci(std::string_view pci_address) const
    {
        if (const auto valid = validate_sysfs_name(pci_address); !valid) {
            return std::unexpected(valid.error());
        }
        return read_device_numa_node(m_pci_root + "/" + std::string(pci_address) + "/numa_node");
    }

private:
    std::string node_path(unsigned node) const
    {
        return m_root + "/node" + std::to_string(node);
    }

    [[nodiscard]] std::expected<std::vector<unsigned>, std::error_code>
    read_node_cpus(unsigned node) const
    {
        return read_system_ids(node_path(node) + "/cpulist",
                               std::numeric_limits<int>::max(), true);
    }

    [[nodiscard]] std::expected<std::vector<unsigned>, std::error_code>
    read_node_distances(unsigned from, std::size_t expected_columns) const
    {
        const auto file = read_system_text(node_path(from) + "/distance");
        if (!file) {
            return std::unexpected(file.error());
        }
        auto text = trim_system_text(*file);
        std::vector<unsigned> distances;
        while (!text.empty()) {
            const auto end = text.find_first_of(" \t\n\r\f\v");
            const auto token = text.substr(0, end);
            unsigned value = 0;
            const auto parsed = std::from_chars(token.data(), token.data() + token.size(), value);
            if (parsed.ec != std::errc{}) {
                return std::unexpected(std::make_error_code(parsed.ec));
            }
            if (parsed.ptr != token.data() + token.size() || value == 0) {
                return std::unexpected(std::make_error_code(std::errc::invalid_argument));
            }
            distances.push_back(value);
            text = end == std::string_view::npos ? std::string_view{}
                : trim_system_text(text.substr(end));
        }
        // Linux lists distance columns in online-node order, not at column `node ID`.
        if (distances.size() != expected_columns) {
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        }
        return distances;
    }

    [[nodiscard]] std::expected<std::optional<unsigned>, std::error_code>
    read_device_numa_node(const std::string& path) const
    {
        const auto raw = read_signed_system_int(path);
        if (!raw) {
            return std::unexpected(raw.error());
        }
        if (*raw == -1) {
            return std::optional<unsigned>{std::nullopt};
        }
        if (*raw < -1) {
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        }
        if (static_cast<unsigned>(*raw) >= kMaxNodes) {
            return std::unexpected(std::make_error_code(std::errc::value_too_large));
        }
        const auto online = online_nodes();
        if (!online) {
            return std::unexpected(online.error());
        }
        const auto node = static_cast<unsigned>(*raw);
        if (!std::binary_search(online->begin(), online->end(), node)) {
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        }
        return std::optional<unsigned>{node};
    }

    std::string m_root;
    std::string m_net_root;
    std::string m_pci_root;
};

} // namespace detail
#endif

/**
 * @brief 系统 NUMA 拓扑、设备节点归属、当前线程亲和性交集选核与允许内存节点查询。
 * @details 内存策略的读取、设置、恢复及联合守卫由 Memory 提供。
 */
class Numa {
public:
    static constexpr unsigned kMaxNodes = detail::kMaxNumaNodes;

    /**
     * @brief 读取系统在线 NUMA 节点快照，不等同于当前 cpuset 允许节点。
     */
    [[nodiscard]] static std::expected<std::vector<unsigned>, std::error_code> online_nodes()
    {
#if defined(__linux__)
        return detail::NumaTopology{}.online_nodes();
#else
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    /**
     * @brief 一次性读取全部在线节点的 CPU 列表与距离矩阵快照，消除批量查询时的重复 sysfs I/O。
     */
    [[nodiscard]] static std::expected<NumaSnapshot, std::error_code> snapshot()
    {
#if defined(__linux__)
        return detail::NumaTopology{}.snapshot();
#else
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    /**
     * @brief 返回 sysfs 拓扑中 CPU 所属的在线节点；未找到 CPU 返回 no_such_device。
     */
    [[nodiscard]] static std::expected<unsigned, std::error_code> node_of_cpu(unsigned cpu)
    {
#if defined(__linux__)
        return detail::NumaTopology{}.node_of_cpu(cpu);
#else
        (void)cpu;
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    /**
     * @brief 读取在线节点的在线 CPU 列表；不按 affinity 过滤，无 CPU 的节点返回空集。
     */
    [[nodiscard]] static std::expected<std::vector<unsigned>, std::error_code>
    cpus_of_node(unsigned node)
    {
#if defined(__linux__)
        return detail::NumaTopology{}.cpus_of_node(node);
#else
        (void)node;
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    /**
     * @brief 返回指定在线节点上当前调用线程实际允许绑定的 CPU 列表（cpus_of_node ∩ CPU::cpu_affinity()）；
     *        physical_only=true 时每物理核仅保留首个可用同胞线程。
     */
    [[nodiscard]] static std::expected<std::vector<unsigned>, std::error_code>
    usable_cpus_of_node(unsigned node, bool physical_only = false)
    {
#if defined(__linux__)
        const auto node_cpus = cpus_of_node(node);
        if (!node_cpus) {
            return std::unexpected(node_cpus.error());
        }
        const auto allowed = CPU::cpu_affinity();
        if (!allowed) {
            return std::unexpected(allowed.error());
        }
        std::vector<unsigned> usable;
        std::set_intersection(node_cpus->begin(), node_cpus->end(),
                              allowed->begin(), allowed->end(),
                              std::back_inserter(usable));
        if (physical_only && !usable.empty()) {
            return CPU::filter_physical_primaries(usable);
        }
        return usable;
#else
        (void)node;
        (void)physical_only;
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    /**
     * @brief 查询网卡接口（如 "eth0"）所属 PCI 设备的 NUMA 节点；
     *        单路 UMA 主机或无节点亲和设备（sysfs 为 -1）返回 std::nullopt。
     */
    [[nodiscard]] static std::expected<std::optional<unsigned>, std::error_code>
    node_of_netdev(std::string_view ifname)
    {
#if defined(__linux__)
        return detail::NumaTopology{}.node_of_netdev(ifname);
#else
        (void)ifname;
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    /**
     * @brief 查询 PCI 设备地址（如 "0000:3b:00.0"）所属的 NUMA 节点；报告 -1 时返回 std::nullopt。
     */
    [[nodiscard]] static std::expected<std::optional<unsigned>, std::error_code>
    node_of_pci(std::string_view pci_address)
    {
#if defined(__linux__)
        return detail::NumaTopology{}.node_of_pci(pci_address);
#else
        (void)pci_address;
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    /**
     * @brief 返回 sysfs 的正整数相对距离，无时间/字节单位。
     */
    [[nodiscard]] static std::expected<unsigned, std::error_code>
    distance(unsigned from, unsigned to)
    {
#if defined(__linux__)
        return detail::NumaTopology{}.distance(from, to);
#else
        (void)from;
        (void)to;
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

    /**
     * @brief 读取当前线程所属 cpuset 允许使用的内存节点。
     */
    [[nodiscard]] static std::expected<std::vector<unsigned>, std::error_code>
    allowed_numa_nodes()
    {
#if defined(__linux__)
        NodeMask mask{};
        if (syscall(SYS_get_mempolicy, nullptr, mask.data(),
                    static_cast<unsigned long>(kMaxNodes), nullptr,
                    static_cast<unsigned long>(MPOL_F_MEMS_ALLOWED)) != 0) {
            return std::unexpected(std::error_code(errno, std::generic_category()));
        }
        return nodes_from_mask(mask);
#else
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
#endif
    }

private:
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

} // namespace galay::utils

#endif // GALAY_UTILS_SYSTEM_NUMA_HPP
