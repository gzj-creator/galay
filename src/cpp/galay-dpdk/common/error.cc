/** @file error.cc
 *  @brief DPDK 错误文本及析构清理失败报告。
 */
#include "error.h"

#include <cstdio>
#include <rte_errno.h>

namespace galay::dpdk {
namespace {

const char* error_name(DpdkErrorCode code) noexcept {
    switch (code) {
    case DpdkErrorCode::kEalInitFailed: return "EAL initialization failed";
    case DpdkErrorCode::kEalCleanupFailed: return "EAL cleanup failed";
    case DpdkErrorCode::kPortNotFound: return "port not found";
    case DpdkErrorCode::kPortConfigureFailed: return "port configuration failed";
    case DpdkErrorCode::kPortStartFailed: return "port start failed";
    case DpdkErrorCode::kPortStopFailed: return "port stop failed";
    case DpdkErrorCode::kPortCloseFailed: return "port close failed";
    case DpdkErrorCode::kQueueSetupFailed: return "queue setup failed";
    case DpdkErrorCode::kMempoolCreateFailed: return "mempool creation failed";
    case DpdkErrorCode::kMempoolInUse: return "mempool still in use";
    case DpdkErrorCode::kRssConfigFailed: return "RSS configuration failed";
    case DpdkErrorCode::kThreadRegisterFailed: return "thread registration failed";
    case DpdkErrorCode::kAffinitySetFailed: return "CPU affinity failed";
    case DpdkErrorCode::kMbufAllocFailed: return "mbuf allocation failed";
    case DpdkErrorCode::kMbufBounds: return "mbuf bounds exceeded";
    case DpdkErrorCode::kTxQueueFull: return "TX queue full";
    case DpdkErrorCode::kUnsupportedOffload: return "requested offload not supported";
    case DpdkErrorCode::kParamInvalid: return "invalid DPDK parameter";
    case DpdkErrorCode::kRingCreateFailed: return "ring creation failed";
    case DpdkErrorCode::kWrongThread: return "operation requires the owner thread";
    case DpdkErrorCode::kSourcePortUnavailable: return "no matching source port available";
    case DpdkErrorCode::kArpPendingFull: return "ARP pending queue full";
    case DpdkErrorCode::kPacketEncodeFailed: return "packet encoding failed";
    case DpdkErrorCode::kMtuInvalid: return "invalid port MTU or mempool data room";
    case DpdkErrorCode::kLinkDown: return "port link did not come up";
    case DpdkErrorCode::kCpuBusy: return "CPU core already bound by another poll thread";
    case DpdkErrorCode::kResourceAllocFailed: return "resource allocation failed";
    case DpdkErrorCode::kMulticastFilterFailed: return "multicast MAC filter configuration failed";
    case DpdkErrorCode::kTxPendingOnStop: return "TX packets still pending at shutdown";
    case DpdkErrorCode::kNetworkUnreachable: return "network unreachable";
    }
    return "unknown DPDK error";
}

} // namespace

std::string DpdkError::message() const {
    std::string result = error_name(m_code);
    if (m_errno != 0) {
        result += ": ";
        result += rte_strerror(m_errno);
    }
    return result;
}

void detail::report_cleanup_error(std::expected<void, DpdkError> result) noexcept {
    if (!result) {
        // 析构路径无返回通道，标准错误不可用时也无法上报。
        static_cast<void>(std::fprintf(stderr, "galay-dpdk: %s (%d)\n", error_name(result.error().code()),
                                      result.error().rte_errno_value()));
    }
}

} // namespace galay::dpdk
