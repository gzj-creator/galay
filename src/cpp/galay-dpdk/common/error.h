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

/// @brief EAL、端口、队列、内存池和 mbuf 操作的失败分类。
enum class DpdkErrorCode : uint8_t {
    kEalInitFailed, kEalCleanupFailed, kPortNotFound, kPortConfigureFailed, kPortStartFailed,
    kPortStopFailed, kPortCloseFailed, kQueueSetupFailed, kMempoolCreateFailed, kMempoolInUse,
    kRssConfigFailed, kThreadRegisterFailed, kAffinitySetFailed, kMbufAllocFailed, kMbufBounds,
    kTxQueueFull, kUnsupportedOffload, kParamInvalid,
    kRingCreateFailed, kWrongThread, kSourcePortUnavailable, kArpPendingFull, kPacketEncodeFailed,
    kMtuInvalid, kLinkDown, kCpuBusy,
    kResourceAllocFailed, kMulticastFilterFailed, kTxPendingOnStop, kNetworkUnreachable,
};

/// @brief 保留模块错误分类与底层原始错误号，便于程序处理和诊断。
class DpdkError {
public:
    /// @brief 构造错误；底层未提供错误号时传 0。
    constexpr DpdkError(DpdkErrorCode code, int rte_errno_value = 0) noexcept
        : m_code(code), m_errno(rte_errno_value) {}

    /// @brief 返回供程序分支使用的模块错误分类。
    constexpr DpdkErrorCode code() const noexcept { return m_code; }
    /// @brief 返回底层错误号；0 表示没有附带错误号。
    constexpr int rte_errno_value() const noexcept { return m_errno; }
    /// @brief 返回用于诊断的描述，有底层错误号时附加对应文本。
    std::string message() const;

private:
    DpdkErrorCode m_code;
    int m_errno;
};

namespace detail {
/// @brief 在析构等无法返回错误的路径上报告清理失败。
void report_cleanup_error(std::expected<void, DpdkError> result) noexcept;
}

} // namespace galay::dpdk

#endif
