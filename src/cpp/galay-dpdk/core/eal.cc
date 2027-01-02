/** @file eal.cc
 *  @brief EAL 启动参数转换、无锁防并发初始化与进程级清理。
 */
#include "eal.h"

#include <atomic>
#include <cerrno>
#include <limits>
#include <utility>
#include <rte_eal.h>
#include <rte_errno.h>

namespace galay::dpdk {
namespace {

enum class EalState : uint8_t { kIdle = 0, kInitializing = 1, kInitialized = 2 };

std::atomic<uint8_t> g_eal_state{static_cast<uint8_t>(EalState::kIdle)};

} // namespace

/// @brief 原子互斥保护 EAL 初始化，补齐程序名和 argv 结束标记，仅在底层成功后交出清理句柄。
std::expected<Eal, DpdkError> Eal::init(const EalConfig& config) {
    if (config.arguments.size() >= std::numeric_limits<int>::max() - 1) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    uint8_t expected = static_cast<uint8_t>(EalState::kIdle);
    if (!g_eal_state.compare_exchange_strong(expected, static_cast<uint8_t>(EalState::kInitializing),
                                             std::memory_order_acq_rel, std::memory_order_acquire)) {
        return std::unexpected(DpdkError{DpdkErrorCode::kEalInitFailed, EALREADY});
    }

    std::vector<std::string> arguments;
    std::vector<char*> argv;
    try {
        arguments.reserve(config.arguments.size() + 1);
        arguments.emplace_back("galay-dpdk");
        arguments.insert(arguments.end(), config.arguments.begin(), config.arguments.end());
        argv.reserve(arguments.size() + 1);
        for (auto& argument : arguments) {
            argv.push_back(argument.data());
        }
        argv.push_back(nullptr);
    } catch (...) {
        g_eal_state.store(static_cast<uint8_t>(EalState::kIdle), std::memory_order_release);
        return std::unexpected(DpdkError{DpdkErrorCode::kResourceAllocFailed, ENOMEM});
    }
    if (rte_eal_init(static_cast<int>(arguments.size()), argv.data()) < 0) {
        const int err = rte_errno;
        g_eal_state.store(static_cast<uint8_t>(EalState::kIdle), std::memory_order_release);
        return std::unexpected(DpdkError{DpdkErrorCode::kEalInitFailed, err});
    }
    g_eal_state.store(static_cast<uint8_t>(EalState::kInitialized), std::memory_order_release);
    return Eal{true};
}

/// @brief 接管源对象的活动标志并将其清除，避免重复清理。
Eal::Eal(Eal&& other) noexcept : m_active(std::exchange(other.m_active, false)) {}

/// @brief 清理尚未关闭的 EAL，析构期间无法返回的错误只作诊断报告。
Eal::~Eal() { detail::report_cleanup_error(close()); }

/// @brief 先清除清理责任再调用 rte_eal_cleanup，不论结果如何都不重试。
std::expected<void, DpdkError> Eal::close() noexcept {
    if (std::exchange(m_active, false)) {
        const int status = rte_eal_cleanup();
        if (status < 0) {
            return std::unexpected(DpdkError{DpdkErrorCode::kEalCleanupFailed, -status});
        }
    }
    return {};
}

} // namespace galay::dpdk
