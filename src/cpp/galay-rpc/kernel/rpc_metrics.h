/**
 * @file rpc_metrics.h
 * @brief RPC观测指标hook
 * @author galay-rpc
 * @version 1.0.0
 *
 * @details 提供轻量指标回调，不引入外部metrics依赖。
 */

#ifndef GALAY_RPC_METRICS_H
#define GALAY_RPC_METRICS_H

#include "../protoc/rpc_error.h"

#include <chrono>
#include <functional>
#include <string>

namespace galay::rpc
{

struct RpcMetricEvent {
    std::string service;
    std::string method;
    RpcErrorCode status = RpcErrorCode::kOk;
    std::chrono::nanoseconds latency{0};
    size_t pending_calls = 0;
};

using RpcMetricCallback = std::function<void(const RpcMetricEvent&)>;

class RpcMetricsSink {
public:
    explicit RpcMetricsSink(RpcMetricCallback callback = {})
        : m_callback(std::move(callback))
    {
    }

    bool enabled() const noexcept {
        return static_cast<bool>(m_callback);
    }

    void emit(const RpcMetricEvent& event) const {
        if (m_callback) {
            m_callback(event);
        }
    }

private:
    RpcMetricCallback m_callback;
};

} // namespace galay::rpc

#endif // GALAY_RPC_METRICS_H
