/**
 * @file t2_jrpc.cc
 * @brief 锁定 JSON-RPC 请求体构造 helper 的输出格式与 std::expected 错误传播。
 */

#include <galay/cpp/galay-mcp/common/protocol_utils.h>

#include <iostream>
#include <optional>
#include <string_view>

using galay::mcp::RequestId;
using galay::mcp::protocol::make_json_rpc_request_body;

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
    const auto no_params = make_json_rpc_request_body(int64_t{7}, "tools/list", std::nullopt);
    if (!require(no_params.has_value(), "failed to build request without params")) {
        return 1;
    }
    const auto parsed_no_params = json::deserialize<galay::mcp::JsonRpcRequest>(*no_params);
    if (!require(parsed_no_params &&
                     parsed_no_params->id == RequestId{int64_t{7}} &&
                     parsed_no_params->method == "tools/list" &&
                     !parsed_no_params->params,
                 "unexpected JSON-RPC body for request without params")) {
        return 1;
    }

    const auto with_params =
        make_json_rpc_request_body(std::string("req-9"), "tools/call", std::optional<std::string_view>(R"({"name":"echo"})"));
    if (!require(with_params.has_value(), "failed to build request with params")) {
        return 1;
    }
    const auto parsed_with_params = json::deserialize<galay::mcp::JsonRpcRequest>(*with_params);
    if (!require(parsed_with_params &&
                     parsed_with_params->id == RequestId{std::string("req-9")} &&
                     parsed_with_params->method == "tools/call" &&
                     parsed_with_params->params == R"({"name":"echo"})",
                 "unexpected JSON-RPC body for request with params")) {
        return 1;
    }

    const auto bad_utf8 = make_json_rpc_request_body(int64_t{1}, std::string_view("\xFF\xFE", 2), std::nullopt);
    if (!require(!bad_utf8.has_value(), "invalid UTF-8 method did not propagate encode error")) {
        return 1;
    }

    std::cout << "T2-JsonRpcRequestBodySurface PASS\n";
    return 0;
}
