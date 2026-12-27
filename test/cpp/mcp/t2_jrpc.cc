/**
 * @file t2_jrpc.cc
 * @brief 锁定 MCP v2 JSON-RPC 请求/错误对象编码输出格式与 std::expected 错误传播。
 */

#include <galay/cpp/galay-mcp/v2/common/protocol.h>

#include <iostream>
#include <optional>
#include <string>
#include <string_view>

using galay::mcp::v2::JsonRpcError;
using galay::mcp::v2::JsonRpcRequest;
using galay::mcp::v2::RequestId;
using galay::mcp::v2::RequestMeta;
using galay::mcp::v2::make_request_params;
using galay::mcp::v2::parse_request;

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
    JsonRpcRequest no_params_req;
    no_params_req.id = int64_t{7};
    no_params_req.method = "tools/list";
    const auto no_params = no_params_req.encode();
    if (!require(no_params.has_value(), "failed to build request without params")) {
        return 1;
    }
    const auto no_params_doc = json::parse(*no_params);
    if (!require(no_params_doc.has_value() &&
                     no_params_doc->at("jsonrpc").as_string() == "2.0" &&
                     no_params_doc->at("id").as_int64() == 7 &&
                     no_params_doc->at("method").as_string() == "tools/list" &&
                     !no_params_doc->contains("params"),
                 "unexpected JSON-RPC body for request without params")) {
        return 1;
    }

    const auto params = make_request_params(RequestMeta{}, R"({"name":"echo"})");
    if (!require(params.has_value(), "failed to build v2 request params")) {
        return 1;
    }
    JsonRpcRequest with_params_req;
    with_params_req.id = std::string("req-9");
    with_params_req.method = "tools/call";
    with_params_req.params = *params;
    const auto with_params = with_params_req.encode();
    if (!require(with_params.has_value(), "failed to build request with params")) {
        return 1;
    }
    const auto parsed_with_params = parse_request(*with_params);
    if (!require(parsed_with_params.has_value() &&
                     parsed_with_params->request.id == RequestId{std::string("req-9")} &&
                     parsed_with_params->request.method == "tools/call" &&
                     parsed_with_params->request.params.at("name").as_string() == "echo",
                 "unexpected JSON-RPC body for request with params")) {
        return 1;
    }

    JsonRpcRequest bad_req;
    bad_req.id = int64_t{1};
    bad_req.method = std::string("\xFF\xFE", 2);
    const auto bad_utf8 = bad_req.encode();
    if (!require(!bad_utf8.has_value(), "invalid UTF-8 method did not propagate encode error")) {
        return 1;
    }

    JsonRpcError err;
    err.code = galay::mcp::v2::ErrorCodes::INVALID_PARAMS;
    err.message = "bad param";
    err.data = R"({"field":"x"})";
    const auto err_wire = err.encode();
    if (!require(err_wire.has_value(), "failed to encode JsonRpcError")) {
        return 1;
    }
    const auto err_doc = json::parse(*err_wire);
    const auto err_decoded = err_doc
        ? JsonRpcError::decode(*err_doc)
        : std::expected<JsonRpcError, galay::mcp::McpError>(
              std::unexpected(galay::mcp::McpError::parse_error(err_doc.error())));
    if (!require(err_decoded.has_value() &&
                     err_decoded->code == galay::mcp::v2::ErrorCodes::INVALID_PARAMS &&
                     err_decoded->message == "bad param" &&
                     err_decoded->data == R"({"field":"x"})",
                 "JsonRpcError did not round-trip")) {
        return 1;
    }

    JsonRpcError bad_err;
    bad_err.code = -32603;
    bad_err.message = std::string("\xFF\xFE", 2);
    if (!require(!bad_err.encode().has_value(),
                 "invalid UTF-8 JsonRpcError did not propagate encode error")) {
        return 1;
    }

    std::cout << "T2-JsonRpcRequestBodySurface PASS\n";
    return 0;
}
