/**
 * @file rpc_config_loader.h
 * @brief RPC本地配置加载器
 * @author galay-rpc
 * @version 1.0.0
 *
 * @details 提供小型TOML子集加载器，只解析文档化的RPC配置键。
 */

#ifndef GALAY_RPC_CONFIG_LOADER_H
#define GALAY_RPC_CONFIG_LOADER_H

#include "../kernel/rpc_config.h"

#include <cctype>
#include <charconv>
#include <expected>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

namespace galay::rpc
{

enum class RpcConfigErrorCode {
    kMissingFile,
    kMalformed,
    kInvalidValue
};

struct RpcConfigError {
    RpcConfigErrorCode code = RpcConfigErrorCode::kMalformed;
    std::string message;
};

namespace detail {

inline std::string_view trim_view(std::string_view value) noexcept
{
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
        value.remove_prefix(1);
    }
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
        value.remove_suffix(1);
    }
    return value;
}

inline std::expected<std::string, RpcConfigError> parse_string(std::string_view value)
{
    value = trim_view(value);
    if (value.size() < 2 || value.front() != '"' || value.back() != '"') {
        return std::unexpected(RpcConfigError{RpcConfigErrorCode::kMalformed, "expected string"});
    }
    value.remove_prefix(1);
    value.remove_suffix(1);
    std::string out;
    out.reserve(value.size());
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '\\') {
            if (i + 1 >= value.size()) {
                return std::unexpected(RpcConfigError{RpcConfigErrorCode::kMalformed, "dangling escape"});
            }
            ++i;
            switch (value[i]) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                default:
                    return std::unexpected(RpcConfigError{RpcConfigErrorCode::kMalformed, "unsupported escape"});
            }
        } else {
            out.push_back(value[i]);
        }
    }
    return out;
}

inline std::expected<int64_t, RpcConfigError> parse_int(std::string_view value)
{
    value = trim_view(value);
    if (value.empty()) {
        return std::unexpected(RpcConfigError{RpcConfigErrorCode::kMalformed, "empty integer"});
    }
    int64_t parsed = 0;
    const auto [ptr, ec] = std::from_chars(value.data(), value.data() + value.size(), parsed);
    if (ec != std::errc{} || ptr != value.data() + value.size()) {
        return std::unexpected(RpcConfigError{RpcConfigErrorCode::kMalformed, "invalid integer"});
    }
    return parsed;
}

inline std::expected<bool, RpcConfigError> parse_bool(std::string_view value)
{
    value = trim_view(value);
    if (value == "true") {
        return true;
    }
    if (value == "false") {
        return false;
    }
    return std::unexpected(RpcConfigError{RpcConfigErrorCode::kMalformed, "invalid bool"});
}

inline std::string_view strip_comment_view(std::string_view line) noexcept
{
    bool in_string = false;
    for (size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '\\' && in_string) {
            ++i;
            continue;
        }
        if (line[i] == '"') {
            in_string = !in_string;
        } else if (!in_string && line[i] == '#') {
            return line.substr(0, i);
        }
    }
    return line;
}

} // namespace detail

inline std::expected<RpcConfig, RpcConfigError> load_rpc_config(const std::filesystem::path& path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input.is_open()) {
        return std::unexpected(RpcConfigError{RpcConfigErrorCode::kMissingFile, "config file missing"});
    }
    const std::string content((std::istreambuf_iterator<char>(input)),
                              std::istreambuf_iterator<char>());

    RpcConfig config;
    std::string_view section;
    std::string_view remaining(content);
    size_t line_no = 0;
    while (!remaining.empty()) {
        ++line_no;
        const size_t nl = remaining.find('\n');
        std::string_view raw_line = nl == std::string_view::npos ? remaining : remaining.substr(0, nl);
        remaining = nl == std::string_view::npos ? std::string_view{} : remaining.substr(nl + 1);
        if (!raw_line.empty() && raw_line.back() == '\r') {
            raw_line.remove_suffix(1);
        }

        const std::string_view line = detail::trim_view(detail::strip_comment_view(raw_line));
        if (line.empty()) {
            continue;
        }
        if (line.front() == '[') {
            if (line.size() < 3 || line.back() != ']') {
                return std::unexpected(RpcConfigError{RpcConfigErrorCode::kMalformed, "malformed section"});
            }
            section = detail::trim_view(line.substr(1, line.size() - 2));
            continue;
        }

        const auto equals = line.find('=');
        if (equals == std::string_view::npos) {
            return std::unexpected(RpcConfigError{RpcConfigErrorCode::kMalformed, "missing equals"});
        }
        const std::string_view key = detail::trim_view(line.substr(0, equals));
        const std::string_view value = line.substr(equals + 1);

        auto parse_positive = [&](const char* name) -> std::expected<int64_t, RpcConfigError> {
            auto parsed = detail::parse_int(value);
            if (!parsed.has_value()) {
                return parsed;
            }
            if (*parsed <= 0) {
                return std::unexpected(RpcConfigError{RpcConfigErrorCode::kInvalidValue, name});
            }
            return parsed;
        };

        if (section == "server" && key == "host") {
            auto parsed = detail::parse_string(value);
            if (!parsed.has_value()) return std::unexpected(parsed.error());
            config.server.host = std::move(*parsed);
        } else if (section == "server" && key == "port") {
            auto parsed = parse_positive("server.port");
            if (!parsed.has_value()) return std::unexpected(parsed.error());
            if (*parsed > 65535) {
                return std::unexpected(RpcConfigError{RpcConfigErrorCode::kInvalidValue, "server.port"});
            }
            config.server.port = static_cast<uint16_t>(*parsed);
        } else if (section == "server" && key == "max_in_flight_per_connection") {
            auto parsed = parse_positive("server.max_in_flight_per_connection");
            if (!parsed.has_value()) return std::unexpected(parsed.error());
            config.server.max_in_flight_per_connection = static_cast<size_t>(*parsed);
        } else if (section == "client" && key == "default_timeout_ms") {
            auto parsed = parse_positive("client.default_timeout_ms");
            if (!parsed.has_value()) return std::unexpected(parsed.error());
            config.client.default_timeout = std::chrono::milliseconds(*parsed);
        } else if (section == "pool" && key == "max_connections_per_endpoint") {
            auto parsed = parse_positive("pool.max_connections_per_endpoint");
            if (!parsed.has_value()) return std::unexpected(parsed.error());
            config.pool.max_connections_per_endpoint = static_cast<size_t>(*parsed);
        } else if (section == "pool" && key == "max_in_flight_per_connection") {
            auto parsed = parse_positive("pool.max_in_flight_per_connection");
            if (!parsed.has_value()) return std::unexpected(parsed.error());
            config.pool.max_in_flight_per_connection = static_cast<size_t>(*parsed);
        } else if (section == "retry" && key == "max_attempts") {
            auto parsed = parse_positive("retry.max_attempts");
            if (!parsed.has_value()) return std::unexpected(parsed.error());
            config.retry.max_attempts = static_cast<uint32_t>(*parsed);
        } else if (section == "retry" && key == "require_idempotent") {
            auto parsed = detail::parse_bool(value);
            if (!parsed.has_value()) return std::unexpected(parsed.error());
            config.retry.require_idempotent = *parsed;
        } else if (section == "governance.rate_limit" && key == "enabled") {
            auto parsed = detail::parse_bool(value);
            if (!parsed.has_value()) return std::unexpected(parsed.error());
            config.governance.rate_limit.enabled = *parsed;
        } else if (section == "governance.rate_limit" && key == "capacity") {
            auto parsed = parse_positive("governance.rate_limit.capacity");
            if (!parsed.has_value()) return std::unexpected(parsed.error());
            config.governance.rate_limit.capacity = static_cast<size_t>(*parsed);
        } else if (section == "discovery" && key == "kind") {
            auto parsed = detail::parse_string(value);
            if (!parsed.has_value()) return std::unexpected(parsed.error());
            if (*parsed == "local") {
                config.discovery.kind = RpcDiscoveryKind::Local;
            } else if (*parsed == "etcd") {
                config.discovery.kind = RpcDiscoveryKind::Etcd;
            } else {
                return std::unexpected(RpcConfigError{RpcConfigErrorCode::kInvalidValue, "discovery.kind"});
            }
        } else if (section == "discovery" && key == "prefix") {
            auto parsed = detail::parse_string(value);
            if (!parsed.has_value()) return std::unexpected(parsed.error());
            config.discovery.prefix = std::move(*parsed);
        } else if (section == "stream" && key == "max_frame_bytes") {
            auto parsed = parse_positive("stream.max_frame_bytes");
            if (!parsed.has_value()) return std::unexpected(parsed.error());
            config.stream.max_frame_bytes = static_cast<size_t>(*parsed);
        } else if (section == "benchmark" && key == "requests") {
            auto parsed = parse_positive("benchmark.requests");
            if (!parsed.has_value()) return std::unexpected(parsed.error());
            config.benchmark.requests = static_cast<size_t>(*parsed);
        } else {
            return std::unexpected(RpcConfigError{RpcConfigErrorCode::kMalformed,
                                                 "unknown key at line " + std::to_string(line_no)});
        }
    }

    return config;
}

} // namespace galay::rpc

#endif // GALAY_RPC_CONFIG_LOADER_H
