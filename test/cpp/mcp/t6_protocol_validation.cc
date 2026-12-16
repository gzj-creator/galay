/**
 * @file t10_protocol_validation.cc
 * @brief 锁定 MCP 生产策略默认值与生产级错误码 surface。
 */

#include <galay/cpp/galay-mcp/common/mcp_error.h>
#include <galay/cpp/galay-mcp/common/mcp_policy.h>
#include <galay/cpp/galay-mcp/common/http_server_support.h>

#include <chrono>
#include <cstddef>
#include <iostream>
#include <string_view>

using galay::mcp::McpError;
using galay::mcp::McpErrorCode;
using galay::mcp::McpHttpAuthPolicy;
using galay::mcp::McpProductionPolicy;

namespace {

bool require(bool condition, std::string_view message)
{
    if (!condition) {
        std::cerr << message << '\n';
        return false;
    }
    return true;
}

} // namespace

int main()
{
    const McpProductionPolicy policy;
    for (const auto limit : {1024U, 64U * 1024U * 1024U}) {
        auto configured = policy;
        configured.transport.max_http_body_bytes = limit;
        configured.transport.max_response_bytes = limit + 1;
        galay::http::HttpServerPolicy http;
        galay::mcp::detail::apply_http_server_policy(http, configured, false);
        if (!require(http.request_limits.max_body_size == limit &&
                     http.response_limits.max_response_size == limit + 1,
                     "HTTP transport must apply both smaller and larger MCP limits")) {
            return 1;
        }
    }

    if (!require(policy.transport.max_stdio_line_bytes >= 1024U * 1024U,
                 "default stdio line limit is too small for existing examples")) {
        return 1;
    }
    if (!require(policy.transport.max_http_body_bytes >= 8U * 1024U * 1024U,
                 "default HTTP body limit is too small for existing examples")) {
        return 1;
    }
    if (!require(policy.transport.max_response_bytes >= 8U * 1024U * 1024U,
                 "default response limit is too small for existing examples")) {
        return 1;
    }
    if (!require(policy.transport.max_in_flight_requests > 0,
                 "default in-flight request limit must be bounded and non-zero")) {
        return 1;
    }
    if (!require(policy.transport.max_keep_alive_requests > 0,
                 "default keep-alive request cap must be bounded and non-zero")) {
        return 1;
    }
    if (!require(policy.timeouts.request_timeout == std::chrono::milliseconds::zero(),
                 "default request timeout should be disabled for backward compatibility")) {
        return 1;
    }
    if (!require(policy.timeouts.initialize_timeout == std::chrono::milliseconds::zero(),
                 "default initialize timeout should be disabled for backward compatibility")) {
        return 1;
    }
    if (!require(!policy.timeouts.request_timeout_enabled(),
                 "request timeout helper disagrees with default disabled timeout")) {
        return 1;
    }
    if (!require(!policy.timeouts.initialize_timeout_enabled(),
                 "initialize timeout helper disagrees with default disabled timeout")) {
        return 1;
    }
    if (!require(policy.http_auth.mode == McpHttpAuthPolicy::Mode::Disabled,
                 "HTTP auth must be disabled by default for backward compatibility")) {
        return 1;
    }
    if (!require(!policy.http_auth.enabled(),
                 "HTTP auth enabled helper disagrees with default disabled mode")) {
        return 1;
    }
    if (!require(!policy.session.strict_http_sessions,
                 "HTTP sessions must remain loose by default for backward compatibility")) {
        return 1;
    }

    if (!require(McpError::timeout().code() == McpErrorCode::kTimeout,
                 "timeout error factory returned wrong code")) {
        return 1;
    }
    if (!require(McpError::cancelled().code() == McpErrorCode::kCancelled,
                 "cancelled error factory returned wrong code")) {
        return 1;
    }
    if (!require(McpError::overload().code() == McpErrorCode::kOverload,
                 "overload error factory returned wrong code")) {
        return 1;
    }
    if (!require(McpError::unauthorized().code() == McpErrorCode::kUnauthorized,
                 "unauthorized error factory returned wrong code")) {
        return 1;
    }
    if (!require(McpError::payload_too_large().code() == McpErrorCode::kPayloadTooLarge,
                 "payload-too-large error factory returned wrong code")) {
        return 1;
    }

    std::cout << "T10-ProtocolValidationPolicySurface PASS\n";
    return 0;
}
