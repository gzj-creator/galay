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

Eal::Eal(Eal&& other) noexcept : m_active(std::exchange(other.m_active, false)) {}
Eal::~Eal() { detail::report_cleanup_error(close()); }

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
