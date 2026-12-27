/**
 * @file t13_move_only_ownership_surface.cc
 * @brief 锁定 MCP v2 解析拥有状态类型的 move-only 契约与移动后视图可读性。
 */

#include <galay/cpp/galay-mcp/v2/common/protocol.h>

#include <concepts>
#include <iostream>
#include <string>
#include <string_view>
#include <type_traits>

using galay::mcp::v2::InboundKind;
using galay::mcp::v2::InboundMessage;
using galay::mcp::v2::ParsedRequest;
using galay::mcp::v2::ParsedResponse;
using galay::mcp::v2::ParsedResult;
using galay::mcp::v2::RequestId;
using galay::mcp::v2::ResultType;
using galay::mcp::v2::parse_inbound_message;
using galay::mcp::v2::parse_request;
using galay::mcp::v2::parse_response;
using galay::mcp::v2::parse_result;

static_assert(!std::copy_constructible<ParsedRequest>);
static_assert(!std::is_copy_assignable_v<ParsedRequest>);
static_assert(std::movable<ParsedRequest>);
static_assert(std::is_nothrow_move_constructible_v<ParsedRequest>);
static_assert(std::is_nothrow_move_assignable_v<ParsedRequest>);

static_assert(!std::copy_constructible<InboundMessage>);
static_assert(!std::is_copy_assignable_v<InboundMessage>);
static_assert(std::movable<InboundMessage>);
static_assert(std::is_nothrow_move_constructible_v<InboundMessage>);
static_assert(std::is_nothrow_move_assignable_v<InboundMessage>);

static_assert(!std::copy_constructible<ParsedResponse>);
static_assert(!std::is_copy_assignable_v<ParsedResponse>);
static_assert(std::movable<ParsedResponse>);
static_assert(std::is_nothrow_move_constructible_v<ParsedResponse>);
static_assert(std::is_nothrow_move_assignable_v<ParsedResponse>);

static_assert(!std::copy_constructible<ParsedResult>);
static_assert(!std::is_copy_assignable_v<ParsedResult>);
static_assert(std::movable<ParsedResult>);
static_assert(std::is_nothrow_move_constructible_v<ParsedResult>);
static_assert(std::is_nothrow_move_assignable_v<ParsedResult>);

namespace {

bool require(bool condition, std::string_view message)
{
    if (!condition) {
        std::cerr << message << '\n';
        return false;
    }
    return true;
}

bool moved_parsed_request_keeps_views_readable()
{
    auto parsed = parse_request(
        R"({"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":{}},"name":"echo","arguments":{"text":"hello"}}})");
    if (!require(parsed.has_value(), "failed to parse v2 JSON-RPC request")) {
        return false;
    }

    ParsedRequest moved = std::move(parsed.value());
    if (!require(moved.request.method == "tools/call" &&
                     moved.request.id == RequestId{int64_t{7}},
                 "moved request lost method or id")) {
        return false;
    }

    auto name = moved.request.params.at("name").as_string();
    if (!name) {
        std::cerr << "failed to read moved request params name: "
                  << name.error() << '\n';
        return false;
    }
    return require(*name == "echo", "moved request params view changed");
}

bool moved_inbound_notification_keeps_views_readable()
{
    auto inbound = parse_inbound_message(
        R"({"jsonrpc":"2.0","method":"notifications/resources/updated","params":{"uri":"mem://one"}})");
    if (!require(inbound.has_value() && inbound->kind == InboundKind::Notification,
                 "failed to parse v2 inbound notification")) {
        return false;
    }

    InboundMessage moved = std::move(inbound.value());
    auto uri = moved.notification.params.at("uri").as_string();
    return require(moved.notification.hasParams && uri.has_value() && *uri == "mem://one",
                   "moved inbound notification params view changed");
}

bool moved_parsed_response_and_result_keep_views_readable()
{
    auto parsed = parse_response(
        R"({"jsonrpc":"2.0","id":8,"result":{"resultType":"complete","ok":true}})");
    if (!require(parsed.has_value(), "failed to parse v2 JSON-RPC response")) {
        return false;
    }

    ParsedResponse moved = std::move(parsed.value());
    if (!require(moved.response.id == RequestId{int64_t{8}} && moved.response.hasResult,
                 "moved response lost metadata")) {
        return false;
    }

    auto ok = moved.response.result.at("ok").as_bool();
    if (!ok || !*ok) {
        std::cerr << "moved response result view changed\n";
        return false;
    }

    auto result = parse_result(R"({"resultType":"complete","tag":"ok"})");
    if (!require(result.has_value(), "failed to parse v2 result")) {
        return false;
    }
    ParsedResult moved_result = std::move(result.value());
    auto tag = moved_result.result.result.at("tag").as_string();
    return require(moved_result.result.type == ResultType::Complete &&
                       tag.has_value() && *tag == "ok",
                   "moved ParsedResult view changed");
}

} // namespace

int main()
{
    if (!moved_parsed_request_keeps_views_readable()) {
        return 1;
    }
    if (!moved_inbound_notification_keeps_views_readable()) {
        return 1;
    }
    if (!moved_parsed_response_and_result_keep_views_readable()) {
        return 1;
    }

    std::cout << "T13-MoveOnlyOwnershipSurface PASS\n";
    return 0;
}
