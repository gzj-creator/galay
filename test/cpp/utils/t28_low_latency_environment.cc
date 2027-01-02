#include <galay/cpp/galay-utils/system/cpu.hpp>
#include <galay/cpp/galay-utils/system/numa.hpp>
#include <galay/cpp/galay-utils/system/memory.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string_view>
#include <thread>
#include <vector>

using galay::utils::CPU;
using galay::utils::CpuAffinityGuard;
using galay::utils::Memory;
using galay::utils::MemoryLockFlag;
using galay::utils::Numa;

namespace {

bool check(bool ok, const char* message)
{
    if (!ok) {
        std::cerr << message << '\n';
    }
    return ok;
}

template <typename T>
bool error_is(const std::expected<T, std::error_code>& result, std::errc code)
{
    return !result && result.error() == code && result.error().category() == std::generic_category();
}

bool test_sysfs_helpers()
{
    using galay::utils::detail::parse_signed_system_int;
    using galay::utils::detail::validate_sysfs_name;

    if (!check(validate_sysfs_name("eth0").has_value() &&
               validate_sysfs_name("0000:3b:00.0").has_value() &&
               error_is(validate_sysfs_name(""), std::errc::invalid_argument) &&
               error_is(validate_sysfs_name("."), std::errc::invalid_argument) &&
               error_is(validate_sysfs_name(".."), std::errc::invalid_argument) &&
               error_is(validate_sysfs_name("../eth0"), std::errc::invalid_argument) &&
               error_is(validate_sysfs_name("a/b"), std::errc::invalid_argument),
               "sysfs name validation failed")) {
        return false;
    }

    const auto minus_one = parse_signed_system_int(" -1 \n");
    const auto zero = parse_signed_system_int("0\n");
    const auto node_two = parse_signed_system_int(" 2 ");
    return check(minus_one && *minus_one == -1 && zero && *zero == 0 && node_two && *node_two == 2 &&
                 error_is(parse_signed_system_int(""), std::errc::invalid_argument) &&
                 error_is(parse_signed_system_int("+1"), std::errc::invalid_argument) &&
                 error_is(parse_signed_system_int("1x"), std::errc::invalid_argument) &&
                 error_is(parse_signed_system_int("999999999999"), std::errc::result_out_of_range),
                 "signed sysfs integer parser failed");
}

bool test_claim_bitmap_and_prefault()
{
    constexpr unsigned kTestCpu = CPU::kMaxClaimableCpus - 1U;
    if (!check(!CPU::is_claimed(kTestCpu) && CPU::try_claim(kTestCpu) &&
               CPU::is_claimed(kTestCpu) && !CPU::try_claim(kTestCpu) &&
               !CPU::try_claim(CPU::kMaxClaimableCpus),
               "CPU claim bitmap exclusivity or bounds check failed")) {
        return false;
    }
    CPU::release_claim(kTestCpu);
    if (!check(!CPU::is_claimed(kTestCpu), "CPU claim bitmap release failed")) {
        return false;
    }

    const auto page = Memory::page_size();
    if (!check(page && *page > 0, "Memory::page_size failed")) {
        return false;
    }
    std::vector<std::byte> buffer(*page * 3 + 37);
    buffer.front() = std::byte{0x5a};
    buffer[*page] = std::byte{0xa5};
    buffer.back() = std::byte{0x3c};
    const auto empty_res = Memory::prefault({});
    const auto full_res = Memory::prefault(buffer);
    CpuAffinityGuard idle_cpu_guard;
    CpuAffinityGuard other_cpu_guard;
    idle_cpu_guard = std::move(other_cpu_guard);
    galay::utils::NumaThreadGuard idle_numa_guard;
    galay::utils::NumaThreadGuard other_numa_guard;
    idle_numa_guard = std::move(other_numa_guard);
    return check(empty_res.has_value() && full_res.has_value() &&
                 idle_cpu_guard.restore().has_value() && !idle_cpu_guard.active() &&
                 idle_numa_guard.restore().has_value() && !idle_numa_guard.active() &&
                 buffer.front() == std::byte{0x5a} &&
                 buffer[*page] == std::byte{0xa5} &&
                 buffer.back() == std::byte{0x3c},
                 "Memory::prefault corrupted buffer or failed");
}

#if defined(__linux__)
bool write_text(const std::filesystem::path& path, std::string_view text)
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
        return false;
    }
    std::ofstream out(path);
    if (!out) {
        return false;
    }
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    out.close();
    return !out.fail();
}

bool test_linux_topology_fixtures(const std::filesystem::path& root)
{
    using galay::utils::detail::CpuTopology;
    using galay::utils::detail::NumaTopology;

    const auto cpu_root = root / "cpu";
    const auto node_root = root / "node";
    const auto net_root = root / "net";
    const auto pci_root = root / "pci";

    // Simulate a 4-core / 8-thread SMT host: (0,4), (1,5), (2,6), (3,7)
    if (!write_text(cpu_root / "online", "0-7\n") ||
        !write_text(cpu_root / "isolated", "2-3,6-7\n") ||
        !write_text(cpu_root / "nohz_full", "(null)\n")) {
        return false;
    }
    for (unsigned c = 0; c < 4; ++c) {
        const std::string pair = std::to_string(c) + "," + std::to_string(c + 4) + "\n";
        if (!write_text(cpu_root / ("cpu" + std::to_string(c)) / "topology/thread_siblings_list", pair) ||
            !write_text(cpu_root / ("cpu" + std::to_string(c + 4)) / "topology/thread_siblings_list", pair)) {
            return false;
        }
    }

    const CpuTopology cpu_topo(cpu_root.string());
    const auto sib0 = cpu_topo.thread_siblings(0);
    const auto phys = cpu_topo.physical_cpus();
    const auto isol = cpu_topo.isolated_cpus();
    const auto nohz = cpu_topo.nohz_full_cpus();
    // Subset {4, 5, 1}: core 1 has {1, 5} so 1 wins; core 0 only has 4 in subset so 4 is kept!
    const std::array<unsigned, 3> subset{4, 5, 1};
    const auto filtered = cpu_topo.filter_physical_primaries(subset);
    if (!check(sib0 && *sib0 == std::vector<unsigned>{0, 4} &&
               phys && *phys == std::vector<unsigned>{0, 1, 2, 3} &&
               isol && *isol == std::vector<unsigned>{2, 3, 6, 7} &&
               nohz && nohz->empty() &&
               filtered && *filtered == std::vector<unsigned>{1, 4} &&
               error_is(cpu_topo.thread_siblings(99), std::errc::no_such_device),
               "SMT siblings / physical filter / isolated / (null) nohz_full contract failed")) {
        return false;
    }

    if (!write_text(node_root / "online", "0,2\n") ||
        !write_text(node_root / "node0/cpulist", "0-1,4-5\n") ||
        !write_text(node_root / "node2/cpulist", "2-3,6-7\n") ||
        !write_text(node_root / "node0/distance", "10 21\n") ||
        !write_text(node_root / "node2/distance", "21 10\n") ||
        !write_text(net_root / "eth0/device/numa_node", "2\n") ||
        !write_text(net_root / "lo_uma/device/numa_node", "-1\n") ||
        !write_text(net_root / "bad_offline/device/numa_node", "1\n") ||
        !write_text(pci_root / "0000:3b:00.0/numa_node", "0\n") ||
        !write_text(pci_root / "0000:00:01.0/numa_node", "-1\n")) {
        return false;
    }

    const NumaTopology numa_topo(node_root.string(), net_root.string(), pci_root.string());
    const auto snap = numa_topo.snapshot();
    const auto eth0_node = numa_topo.node_of_netdev("eth0");
    const auto uma_node = numa_topo.node_of_netdev("lo_uma");
    const auto pci0_node = numa_topo.node_of_pci("0000:3b:00.0");
    const auto pci_uma = numa_topo.node_of_pci("0000:00:01.0");
    return check(snap && snap->nodes.size() == 2 &&
                 snap->node_of_cpu(6) == std::optional<unsigned>{2} &&
                 snap->node_of_cpu(99) == std::nullopt &&
                 snap->distance(0, 2) == std::optional<unsigned>{21} &&
                 eth0_node && *eth0_node == std::optional<unsigned>{2} &&
                 uma_node && !uma_node->has_value() &&
                 pci0_node && *pci0_node == std::optional<unsigned>{0} &&
                 pci_uma && !pci_uma->has_value() &&
                 error_is(numa_topo.node_of_netdev("bad_offline"), std::errc::invalid_argument) &&
                 error_is(numa_topo.node_of_netdev("missing0"), std::errc::no_such_file_or_directory) &&
                 error_is(numa_topo.node_of_pci("../eth0"), std::errc::invalid_argument),
                 "NumaSnapshot or netdev/PCI NUMA discovery failed");
}

bool test_live_linux_guards_and_thp()
{
    const auto initial_affinity = CPU::cpu_affinity();
    if (!check(initial_affinity && !initial_affinity->empty(), "initial affinity query failed")) {
        return false;
    }
    const unsigned target_cpu = initial_affinity->front();

    // Scoped claim + contention + cross-thread restore rejection + automatic rollback
    {
        auto guard = CPU::claim_and_bind(target_cpu);
        if (!check(guard && guard->active() && guard->claimed_cpu() == std::optional<unsigned>{target_cpu} &&
                   CPU::is_claimed(target_cpu),
                   "claim_and_bind failed")) {
            return false;
        }
        const auto duplicate = CPU::claim_and_bind(target_cpu);
        if (!check(error_is(duplicate, std::errc::device_or_resource_busy),
                   "duplicate claim_and_bind must return EBUSY")) {
            return false;
        }
        bool wrong_thread_rejected = false;
        std::thread other([&] {
            const auto res = guard->restore();
            wrong_thread_rejected = error_is(res, std::errc::operation_not_permitted);
        });
        other.join();
        if (!check(wrong_thread_rejected && guard->active(), "foreign thread restore must fail with EPERM")) {
            return false;
        }
        CpuAffinityGuard moved = std::move(*guard);
        if (!check(!guard->active() && moved.active(), "CpuAffinityGuard move semantics failed")) {
            return false;
        }
    }
    if (!check(!CPU::is_claimed(target_cpu) && CPU::cpu_affinity() == initial_affinity,
               "CpuAffinityGuard destructor did not restore affinity and release claim")) {
        return false;
    }

    // CPU::available_cpus filtering of claimed CPUs and candidate intersections
    {
        const auto base_avail = CPU::available_cpus({}, false);
        if (!check(base_avail && !base_avail->empty() &&
                   std::binary_search(base_avail->begin(), base_avail->end(), target_cpu),
                   "CPU::available_cpus initial snapshot failed")) {
            return false;
        }
        if (!check(CPU::try_claim(target_cpu), "try_claim target_cpu for available_cpus test failed")) {
            return false;
        }
        const auto after_claim = CPU::available_cpus({}, false);
        const std::array<unsigned, 1> single_cand{target_cpu};
        const auto single_claimed_avail = CPU::available_cpus(single_cand, false);
        const std::array<unsigned, 1> bogus_cand{CPU::kMaxClaimableCpus - 1U};
        const bool target_excluded = after_claim &&
            !std::binary_search(after_claim->begin(), after_claim->end(), target_cpu);
        const bool single_empty = single_claimed_avail && single_claimed_avail->empty();
        CPU::release_claim(target_cpu);
        const auto after_release = CPU::available_cpus(single_cand, false);
        const auto phys_avail = CPU::available_cpus({}, true);
        (void)bogus_cand;
        if (!check(target_excluded && single_empty &&
                   after_release && *after_release == std::vector<unsigned>{target_cpu} &&
                   phys_avail.has_value(),
                   "CPU::available_cpus claim exclusion or candidate intersection failed")) {
            return false;
        }
    }

    // Usable CPUs of online node + NumaThreadGuard roundtrip
    const auto nodes = Numa::online_nodes();
    if (nodes && !nodes->empty()) {
        const auto usable = Numa::usable_cpus_of_node(nodes->front(), true);
        if (!check(usable.has_value(), "usable_cpus_of_node failed")) {
            return false;
        }
        if (!usable->empty()) {
            auto numa_guard = Memory::bind_current_thread_to_node(nodes->front(), true);
            if (numa_guard) {
                if (!check(numa_guard->active() && numa_guard->node() == std::optional<unsigned>{nodes->front()},
                           "NumaThreadGuard active state mismatch")) {
                    return false;
                }
                if (!check(numa_guard->restore().has_value(), "NumaThreadGuard::restore failed")) {
                    return false;
                }
            } else if (numa_guard.error() != std::errc::operation_not_permitted &&
                       numa_guard.error() != std::errc::permission_denied &&
                       numa_guard.error() != std::errc::function_not_supported) {
                std::cerr << "unexpected bind_current_thread_to_node failure: "
                          << numa_guard.error().message() << '\n';
                return false;
            }
        }
    }

    // THP disable / query / restore roundtrip
    const auto before_thp = Memory::thp_disabled();
    if (!check(before_thp.has_value(), "Memory::thp_disabled query failed")) {
        return false;
    }
    const auto disable_res = Memory::set_thp_disabled(true);
    const auto disabled_now = Memory::thp_disabled();
    const auto restore_res = Memory::set_thp_disabled(*before_thp);
    const auto restored_now = Memory::thp_disabled();
    return check(disable_res.has_value() && disabled_now && *disabled_now &&
                 restore_res.has_value() && restored_now && *restored_now == *before_thp,
                 "PR_SET_THP_DISABLE / PR_GET_THP_DISABLE roundtrip failed");
}
#endif

bool test_non_linux_contracts()
{
#if !defined(__linux__)
    const std::array<unsigned, 1> sample{0};
    if (!check(error_is(CPU::thread_siblings(0), std::errc::operation_not_supported) &&
               error_is(CPU::physical_cpus(), std::errc::operation_not_supported) &&
               error_is(CPU::filter_physical_primaries(sample), std::errc::operation_not_supported) &&
               error_is(CPU::isolated_cpus(), std::errc::operation_not_supported) &&
               error_is(CPU::nohz_full_cpus(), std::errc::operation_not_supported) &&
               error_is(CPU::bind_scoped(sample), std::errc::operation_not_supported) &&
               error_is(CPU::claim_and_bind(0), std::errc::operation_not_supported) &&
               error_is(CPU::claim_first_available(), std::errc::operation_not_supported) &&
               error_is(CPU::available_cpus(), std::errc::operation_not_supported) &&
               error_is(Numa::snapshot(), std::errc::operation_not_supported) &&
               error_is(Numa::usable_cpus_of_node(0), std::errc::operation_not_supported) &&
               error_is(Numa::node_of_netdev("en0"), std::errc::operation_not_supported) &&
               error_is(Numa::node_of_pci("0000:00:00.0"), std::errc::operation_not_supported) &&
               error_is(Memory::set_thp_disabled(true), std::errc::operation_not_supported) &&
               error_is(Memory::thp_disabled(), std::errc::operation_not_supported) &&
               error_is(Memory::bind_current_thread_to_node(0), std::errc::operation_not_supported),
               "non-Linux unsupported error contract failed")) {
        return false;
    }
#if defined(__APPLE__)
    if (!check(error_is(Memory::lock_all(MemoryLockFlag::kNone), std::errc::invalid_argument) &&
               error_is(Memory::lock_all(MemoryLockFlag::kOnFault), std::errc::invalid_argument) &&
               error_is(Memory::lock_all(MemoryLockFlag::kCurrent | MemoryLockFlag::kOnFault),
                        std::errc::operation_not_supported),
               "macOS Memory::lock_all validation contract failed")) {
        return false;
    }
#endif
#endif
    return true;
}

} // namespace

int main()
{
    if (!test_sysfs_helpers() || !test_claim_bitmap_and_prefault() || !test_non_linux_contracts()) {
        return 1;
    }
#if defined(__linux__)
    char temp_dir[] = "/tmp/galay-lowlat-XXXXXX";
    if (!mkdtemp(temp_dir)) {
        return 1;
    }
    const std::filesystem::path root(temp_dir);
    const bool ok = test_linux_topology_fixtures(root) && test_live_linux_guards_and_thp();
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    if (!ok || ec) {
        return 1;
    }
#endif
    std::cout << "[PASS] low-latency CPU/NUMA/Memory contracts\n";
    return 0;
}
