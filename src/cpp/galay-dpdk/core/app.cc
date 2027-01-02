/** @file app.cc
 *  @brief 单队列应用的资源启动、回滚与线程亲和性恢复。
 */
#include "app.h"
#include "eal.h"

#include <galay/cpp/galay-utils/system/cpu.hpp>

#include <atomic>
#include <cerrno>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <utility>
#include <rte_errno.h>
#include <rte_ethdev.h>
#include <rte_lcore.h>
#include <rte_mbuf.h>

namespace galay::dpdk::detail {
namespace {

void keep_first_error(std::expected<void, DpdkError>& result,
                      std::expected<void, DpdkError> cleanup) noexcept {
    if (result) {
        result = cleanup;
    } else {
        report_cleanup_error(cleanup);
    }
}

EalConfig app_eal_config(const AppConfig& config) {
    EalConfig eal = config.eal;
    for (const auto& argument : eal.arguments) {
        if (argument == "--") {
            break;
        }
        if (argument.starts_with("-l") || argument.starts_with("-c") || argument.starts_with("-S") ||
            argument == "--lcores" || argument.starts_with("--lcores=") ||
            argument == "--main-lcore" || argument.starts_with("--main-lcore=") ||
            argument == "--service-lcores" || argument.starts_with("--service-lcores=")) {
            return eal;
        }
    }
    eal.arguments.insert(eal.arguments.begin(), "--lcores=0@" + std::to_string(config.cpu));
    return eal;
}

struct AppResources {
    std::optional<Eal> eal;
    std::optional<PollThread> thread;
    std::optional<Mempool> pool;
    std::optional<Port> port;
    std::optional<QueueContext> queue;

    std::expected<void, DpdkError> start(const AppConfig& config) {
        auto runtime = Eal::init(app_eal_config(config));
        if (!runtime) {
            return std::unexpected(runtime.error());
        }
        // RAII 句柄由 AppResources 保管，关闭时直接使用对应的 optional。
        static_cast<void>(eal.emplace(std::move(*runtime)));

        const auto main_lcore = rte_get_main_lcore();
        for (unsigned lcore = 0; lcore < RTE_MAX_LCORE; ++lcore) {
            if (lcore == main_lcore || rte_lcore_has_role(lcore, ROLE_OFF)) {
                continue;
            }
            const auto worker_cpus = rte_lcore_cpuset(lcore);
            if (CPU_ISSET(config.cpu, &worker_cpus)) {
                return std::unexpected(DpdkError{DpdkErrorCode::kCpuBusy, EBUSY});
            }
        }
        auto bound = PollThread::bind(config.cpu);
        if (!bound) {
            return std::unexpected(bound.error());
        }
        // 当前线程已绑定，句柄仅在关闭时使用。
        static_cast<void>(thread.emplace(std::move(*bound)));

        rte_errno = 0;
        const auto socket = rte_eth_dev_socket_id(config.port.port_id);
        if (socket < 0 && rte_errno != 0) {
            return std::unexpected(DpdkError{DpdkErrorCode::kPortNotFound, rte_errno});
        }
        MempoolConfig pool_config = config.pool;
        if (pool_config.socket_id == -1) {
            pool_config.socket_id = socket;
        }
        auto allocated = Mempool::create(pool_config);
        if (!allocated) {
            return std::unexpected(allocated.error());
        }
        auto& packet_pool = pool.emplace(std::move(*allocated));

        auto started = Port::start(config.port, packet_pool);
        if (!started) {
            return std::unexpected(started.error());
        }
        auto& running_port = port.emplace(std::move(*started));

        auto context = QueueContext::create(running_port, 0, config.tx_burst);
        if (!context) {
            return std::unexpected(context.error());
        }
        // 启动完成后由 run_app_resources 通过 queue 使用该对象。
        static_cast<void>(queue.emplace(std::move(*context)));
        return {};
    }

    bool close(std::expected<void, DpdkError>& result) noexcept {
        queue.reset();
        bool dpdk_resources_released = true;
        if (port) {
            const auto closed = port->close();
            keep_first_error(result, closed);
            dpdk_resources_released = closed.has_value();
            if (closed) {
                port.reset();
            }
        }
        if (dpdk_resources_released && pool) {
            const auto closed = pool->close();
            keep_first_error(result, closed);
            dpdk_resources_released = closed.has_value();
            if (closed) {
                pool.reset();
            }
        }
        bool thread_released = true;
        if (thread) {
            const auto closed = thread->close();
            keep_first_error(result, closed);
            thread_released = closed.has_value();
            if (closed) {
                thread.reset();
            }
        }
        if (dpdk_resources_released && thread_released && eal) {
            keep_first_error(result, eal->close());
            eal.reset();
        }
        return dpdk_resources_released && thread_released;
    }
};

} // namespace

std::expected<void, DpdkError> run_app_resources(const AppConfig& config, std::stop_token stop,
                                               void* app_run, AppRun run) {
    if (stop.stop_requested()) {
        return {};
    }
    if (config.cpu < 0 || config.cpu >= CPU_SETSIZE ||
        static_cast<unsigned>(config.cpu) >= utils::CPU::kMaxClaimableCpus ||
        config.port.queue_count != 1 || config.port.rx_descriptors == 0 || config.port.tx_descriptors == 0 ||
        config.pool.name.empty() || config.pool.capacity == 0 ||
        (config.pool.data_room_size != 0 && config.pool.data_room_size <= RTE_PKTMBUF_HEADROOM) ||
        config.rx_burst == 0 || config.rx_burst > kMaxBurst ||
        config.tx_burst == 0 || config.tx_burst > kMaxBurst || config.rx_prefetch > kMaxBurst ||
        config.pool.socket_id < -1) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    if (config.port.mtu < 576) {
        return std::unexpected(DpdkError{DpdkErrorCode::kMtuInvalid, EINVAL});
    }

    const auto owner = rte_thread_self();
    rte_cpuset_t original_cpus;
    if (const auto error = rte_thread_get_affinity_by_id(owner, &original_cpus); error != 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kAffinitySetFailed, error});
    }
    if (!CPU_ISSET(config.cpu, &original_cpus)) {
        return std::unexpected(DpdkError{DpdkErrorCode::kAffinitySetFailed, EINVAL});
    }

    auto resources = std::unique_ptr<AppResources>{new (std::nothrow) AppResources};
    if (!resources) {
        return std::unexpected(DpdkError{DpdkErrorCode::kResourceAllocFailed, ENOMEM});
    }
    std::expected<void, DpdkError> result{};
    try {
        result = resources->start(config);
        if (result) {
            std::atomic<bool> stopping{false};
            std::stop_callback stop_callback{stop, [&stopping]() noexcept {
                stopping.store(true, std::memory_order_relaxed);
            }};
            result = run(app_run, *resources->port, *resources->queue, stopping);
        }
    } catch (...) {
        result = std::unexpected(DpdkError{DpdkErrorCode::kResourceAllocFailed, ENOMEM});
    }
    if (!resources->close(result)) {
        // EAL 清理会使未归还的 mbuf 以及仍活跃的 PMD 指针失效，保留资源直到进程退出。
        // EAL 成功启动后不能在同一进程重启，因此进程最多保留一次。
        static std::atomic<AppResources*> retained_resources{nullptr};
        retained_resources.store(resources.release(), std::memory_order_relaxed);
    }
    // EAL 本身也会修改 Linux 亲和性，在全部 EAL 资源清理完毕后恢复调用者的原始掩码。
    if (const auto error = rte_thread_set_affinity_by_id(owner, &original_cpus); error != 0) {
        keep_first_error(result, std::unexpected(DpdkError{DpdkErrorCode::kAffinitySetFailed, error}));
    }
    return result;
}

} // namespace galay::dpdk::detail
