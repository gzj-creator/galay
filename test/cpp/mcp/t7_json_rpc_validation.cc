/**
 * @file t7_json_rpc_validation.cc
 * @brief 锁定 MCP v2 JSON-RPC 2.0 envelope 的请求/通知/响应边界校验。
 */

#include <galay/cpp/galay-mcp/v2/common/protocol.h>

#include <iostream>
#include <string_view>

using galay::mcp::v2::InboundKind;
using galay::mcp::v2::JsonRpcError;
using galay::mcp::v2::RequestId;
using galay::mcp::v2::parse_inbound_message;
using galay::mcp::v2::parse_request;
using galay::mcp::v2::parse_response;

namespace {

bool require(bool condition, std::string_view message)
{
    if (!condition) {
        std::cerr << message << '\n';
        return false;
    }
    return true;
}

bool rejects_inbound(std::string_view body)
{
    return !parse_inbound_message(body).has_value();
}

bool rejects_response(std::string_view body)
{
    return !parse_response(body).has_value();
}

} // namespace

int main()
{
    if (!require(rejects_response(R"({"jsonrpc":"2.0","id":1,"result":{"resultType":"complete"},"error":null})"),
                 "response with null error and result was accepted")) {
        return 1;
    }
    if (!require(rejects_response(R"({"jsonrpc":"2.0","id":1,"result":null})"),
                 "v2 response with null result (missing resultType) was accepted")) {
        return 1;
    }
    if (!require(rejects_inbound(R"({"id":1,"method":"tools/list","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":{}}}})"),
                 "request without jsonrpc version was accepted")) {
        return 1;
    }
    if (!require(rejects_inbound(R"({"jsonrpc":"1.0","id":1,"method":"tools/list","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":{}}}})"),
                 "request with wrong jsonrpc version was accepted")) {
        return 1;
    }
    if (!require(rejects_inbound(R"({"jsonrpc":"2.0","id":null,"method":"tools/list","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":{}}}})"),
                 "request with null id was accepted")) {
        return 1;
    }
    if (!require(rejects_inbound(R"({"jsonrpc":"2.0","id":1.5,"method":"tools/list","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":{}}}})"),
                 "request with fractional id was accepted")) {
        return 1;
    }

    auto notification = parse_inbound_message(
        R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":1}})");
    if (!require(notification.has_value() &&
                     notification->kind == InboundKind::Notification &&
                     notification->notification.method == "notifications/cancelled" &&
                     notification->notification.hasParams,
                 "valid notification without id was not parsed as a notification")) {
        return 1;
    }
    if (!require(!parse_request(R"({"jsonrpc":"2.0","method":"notifications/cancelled"})").has_value(),
                 "parse_request accepted a notification without request id")) {
        return 1;
    }
    if (!require(rejects_inbound(R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":42})"),
                 "notification with non-structured primitive params was accepted")) {
        return 1;
    }

    if (!require(rejects_response(R"({"id":1,"result":{"resultType":"complete"}})"),
                 "response without jsonrpc version was accepted")) {
        return 1;
    }
    if (!require(rejects_response(R"({"jsonrpc":"2.0","id":1})"),
                 "response without result/error was accepted")) {
        return 1;
    }
    if (!require(rejects_response(R"({"jsonrpc":"2.0","id":1,"result":{"resultType":"complete"},"error":{"code":-32603,"message":"x"}})"),
                 "response with both result and error was accepted")) {
        return 1;
    }
    if (!require(rejects_response(R"({"jsonrpc":"2.0","id":1,"error":{}})"),
                 "response with malformed error object was accepted")) {
        return 1;
    }

    auto response = parse_response(R"({"jsonrpc":"2.0","id":7,"result":{"resultType":"complete","ok":true}})");
    if (!require(response.has_value() &&
                     response->response.id == RequestId{int64_t{7}} &&
                     response->response.hasResult &&
                     !response->response.hasError &&
                     !response->response.hasNullId,
                 "valid v2 result response was rejected")) {
        return 1;
    }

    auto null_id_error = parse_response(
        R"({"jsonrpc":"2.0","id":null,"error":{"code":-32700,"message":"Parse error"}})");
    if (!require(null_id_error.has_value() &&
                     null_id_error->response.hasError &&
                     null_id_error->response.hasNullId &&
                     !null_id_error->response.hasResult,
                 "valid error response with null id was rejected")) {
        return 1;
    }
    auto decoded_error = JsonRpcError::decode(null_id_error->response.error);
    if (!require(decoded_error.has_value() &&
                     decoded_error->code == -32700 &&
                     decoded_error->message == "Parse error",
                 "failed to decode JsonRpcError from parsed error response")) {
        return 1;
    }

    if (!require(rejects_response(R"({"jsonrpc":"2.0","id":null,"result":{"resultType":"complete"}})"),
                 "result response with null id was accepted")) {
        return 1;
    }

    std::cout << "T7-JsonRpcValidation PASS\n";
    return 0;
}
