/**
 * @file server_rpc_support.h
 * @brief Internal shared JSON-RPC parameter and response helpers for MCP v2 servers.
 */

#ifndef GALAY_MCP_V2_SERVER_RPC_SUPPORT_H
#define GALAY_MCP_V2_SERVER_RPC_SUPPORT_H

#include "../common/protocol.h"

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace galay::mcp::v2::rpc_detail {

inline std::expected<json::Json, McpError> params_object(const json::Json& params) noexcept
{
    try {
        if (!params.is_object()) {
            return std::unexpected(McpError::invalid_params("params must be an object"));
        }
        return params;
    } catch (...) {
        return std::unexpected(McpError::internal_error("failed to inspect params"));
    }
}

inline std::expected<std::string, McpError> required_string(const json::Json& object,
                                                            const char* key) noexcept
{
    try {
        auto value = json::decode_member<std::string>(object, key);
        if (!value) {
            return std::unexpected(McpError::invalid_params(
                std::string("missing or invalid ") + key));
        }
        return std::string(*value);
    } catch (...) {
        return std::unexpected(McpError::internal_error("failed to decode required string"));
    }
}

inline std::expected<json::Json, McpError> request_arguments(const json::Json& object) noexcept
{
    try {
        auto value = json::decode<ArgumentsFields>(object);
        if (!value) {
            return std::unexpected(McpError::invalid_params(value.error()));
        }
        return std::move(value->arguments);
    } catch (...) {
        return std::unexpected(McpError::internal_error("failed to decode arguments"));
    }
}

inline std::expected<std::string, McpError> normalize_prompt_result(std::string_view fields) noexcept
{
    try {
        if (parse_result(fields).has_value()) {
            return std::string(fields);
        }
        auto value = json::merge_objects(fields, {{"resultType", json::RawValue{"\"complete\""}}});
        if (!value) {
            return std::unexpected(McpError::internal_error(value.error()));
        }
        return std::move(*value);
    } catch (...) {
        return std::unexpected(McpError::internal_error("failed to normalize prompt result"));
    }
}

inline std::string infallible_error_envelope(const std::optional<RequestId>& id) noexcept
{
    try {
        if (id.has_value()) {
            if (const auto* num = std::get_if<std::int64_t>(&*id)) {
                return "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(*num) +
                       ",\"error\":{\"code\":-32603,\"message\":\"Internal error\"}}";
            }
            if (const auto* str = std::get_if<std::string>(&*id)) {
                auto serialized_id = json::serialize(*str);
                if (serialized_id) {
                    return "{\"jsonrpc\":\"2.0\",\"id\":" + *serialized_id +
                           ",\"error\":{\"code\":-32603,\"message\":\"Internal error\"}}";
                }
            }
        }
        return R"({"jsonrpc":"2.0","id":null,"error":{"code":-32603,"message":"Internal error"}})";
    } catch (...) {
        try {
            return R"({"jsonrpc":"2.0","id":null,"error":{"code":-32603,"message":"Internal error"}})";
        } catch (...) {
            return {};
        }
    }
}

template <typename Entries>
inline std::expected<std::string, McpError> build_list_cache(std::string_view field_name,
                                                             const Entries& entries) noexcept
{
    try {
        ListResult list{};
        list.field = std::string(field_name);
        list.items.reserve(entries.size());
        for (const auto& [unused, entry] : entries) {
            if (!entry.encoded_json) {
                return std::unexpected(entry.encoded_json.error());
            }
            list.items.push_back(*entry.encoded_json);
        }
        return list.encode();
    } catch (...) {
        return std::unexpected(McpError::internal_error("failed to build list cache"));
    }
}

} // namespace galay::mcp::v2::rpc_detail

#endif // GALAY_MCP_V2_SERVER_RPC_SUPPORT_H