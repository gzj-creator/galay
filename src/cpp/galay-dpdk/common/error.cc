/** @file error.cc
 *  @brief DPDK 错误文本及析构清理失败报告。
 */
#include "error.h"

#include <cstdio>
#include <rte_errno.h>

namespace galay::dpdk {
namespace {

/// @brief 查找 Galay 错误码对应的固定文本，未知枚举值使用通用描述。
const char* error_name(DpdkErrorCode code) noexcept {
    constexpr const char* names[]{
        "EAL initialization failed", "EAL cleanup failed", "port not found", "port configuration failed",
        "port start failed", "port stop failed", "port close failed", "queue setup failed",
        "mempool creation failed", "mempool still in use", "symmetric RSS configuration failed",
        "thread registration failed", "CPU affinity failed", "mbuf allocation failed", "mbuf bounds exceeded",
        "TX queue full", "requested offload not supported", "invalid DPDK parameter",
    };
    const auto index = static_cast<uint8_t>(code);
    return index < sizeof(names) / sizeof(names[0]) ? names[index] : "unknown DPDK error";
}

} // namespace

/// @brief 生成面向诊断的错误文本；有 DPDK 错误号时附加其描述。
std::string DpdkError::message() const {
    std::string result = error_name(m_code);
    if (m_errno != 0) {
        result += ": ";
        result += rte_strerror(m_errno);
    }
    return result;
}

/// @brief 仅在清理失败时向标准错误输出 Galay 错误名和底层错误号。
void detail::report_cleanup_error(std::expected<void, DpdkError> result) noexcept {
    if (!result) {
        // 析构路径无返回通道，标准错误不可用时也无法上报。
        static_cast<void>(std::fprintf(stderr, "galay-dpdk: %s (%d)\n", error_name(result.error().code()),
                                      result.error().rte_errno_value()));
    }
}

} // namespace galay::dpdk
