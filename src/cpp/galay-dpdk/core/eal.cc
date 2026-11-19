/** @file eal.cc
 *  @brief EAL 启动参数转换与进程级清理。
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
std::atomic<bool> eal_initialized{false};
}

/// @brief 补齐程序名和 argv 结束标记，仅在底层初始化成功后交出清理句柄。
std::expected<Eal, DpdkError> Eal::init(const EalConfig& config) {
    if (eal_initialized.load(std::memory_order_acquire)) {
        return std::unexpected(DpdkError{DpdkErrorCode::kEalInitFailed, EALREADY});
    }
    if (config.arguments.size() >= std::numeric_limits<int>::max() - 1) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    auto arguments = config.arguments;
    arguments.insert(arguments.begin(), "galay-dpdk");
    std::vector<char*> argv;
    argv.reserve(arguments.size() + 1);
    for (auto& argument : arguments) {
        argv.push_back(argument.data());
    }
    argv.push_back(nullptr);
    if (rte_eal_init(static_cast<int>(arguments.size()), argv.data()) < 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kEalInitFailed, rte_errno});
    }
    eal_initialized.store(true, std::memory_order_release);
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
