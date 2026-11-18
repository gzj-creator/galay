/** @file error.h
 *  @brief DPDK 资源和 I/O 错误。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 附带 DPDK 或系统返回的原始错误编号。
 */
#ifndef GALAY_DPDK_COMMON_ERROR_H
#define GALAY_DPDK_COMMON_ERROR_H

#include <cstdint>
#include <expected>
#include <string>

namespace galay::dpdk {

enum class DpdkErrorCode : uint8_t {
    kEalInitFailed, kEalCleanupFailed, kPortNotFound, kPortConfigureFailed, kPortStartFailed,
    kPortStopFailed, kPortCloseFailed, kQueueSetupFailed, kMempoolCreateFailed, kMempoolInUse,
    kRssConfigFailed, kThreadRegisterFailed, kAffinitySetFailed, kMbufAllocFailed, kMbufBounds,
    kTxQueueFull, kUnsupportedOffload, kParamInvalid,
};

class DpdkError {
public:
    constexpr DpdkError(DpdkErrorCode code, int rte_errno_value = 0) noexcept
        : m_code(code), m_errno(rte_errno_value) {}

    constexpr DpdkErrorCode code() const noexcept { return m_code; }
    constexpr int rte_errno_value() const noexcept { return m_errno; }
    std::string message() const;

private:
    DpdkErrorCode m_code;
    int m_errno;
};

namespace detail {
void report_cleanup_error(std::expected<void, DpdkError> result) noexcept;
}

} // namespace galay::dpdk

#endif
