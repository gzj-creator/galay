/**
 * @file redis_url.h
 * @brief 零异常、零正则的确定性 Redis/Rediss URL 解析器
 * @author galay-redis
 * @version 1.0.0
 */

#ifndef GALAY_REDIS_URL_H
#define GALAY_REDIS_URL_H

#include "../../galay-kernel/common/host.hpp"
#include "redis_error.h"

#include <charconv>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

namespace galay::redis::detail
{

struct ParsedRedisUrl
{
    std::string scheme;
    std::string host;
    std::string username;
    std::string password;
    std::string client_name;
    int32_t port = 6379;
    int32_t db_index = 0;
    int version = 2;
    bool has_version = false;
    galay::kernel::IPType ip_type = galay::kernel::IPType::AUTO;
};

[[nodiscard]] constexpr char ascii_tolower_url(char ch) noexcept
{
    return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
}

[[nodiscard]] constexpr int hex_nibble_url(char ch) noexcept
{
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'f') {
        return 10 + (ch - 'a');
    }
    if (ch >= 'A' && ch <= 'F') {
        return 10 + (ch - 'A');
    }
    return -1;
}

[[nodiscard]] inline bool percent_decode_url_component(std::string_view sv, std::string& out)
{
    out.clear();
    out.reserve(sv.size());
    for (size_t i = 0; i < sv.size(); ++i) {
        if (sv[i] == '%') {
            if (i + 2 >= sv.size()) {
                return false;
            }
            const int hi = hex_nibble_url(sv[i + 1]);
            const int lo = hex_nibble_url(sv[i + 2]);
            if (hi < 0 || lo < 0) {
                return false;
            }
            out.push_back(static_cast<char>((hi << 4) | lo));
            i += 2;
        } else {
            out.push_back(sv[i]);
        }
    }
    return true;
}

[[nodiscard]] constexpr bool is_all_ascii_digits(std::string_view sv) noexcept
{
    if (sv.empty()) {
        return false;
    }
    for (const char ch : sv) {
        if (ch < '0' || ch > '9') {
            return false;
        }
    }
    return true;
}

[[nodiscard]] constexpr bool is_valid_hostname_text(std::string_view host) noexcept
{
    if (host.empty() || host.size() > 255 || host.front() == '.' || host.front() == '-' ||
        host.back() == '-') {
        return false;
    }
    bool prev_dot = false;
    for (const char ch : host) {
        if (ch == '.') {
            if (prev_dot) {
                return false;
            }
            prev_dot = true;
            continue;
        }
        prev_dot = false;
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                        (ch >= '0' && ch <= '9') || ch == '-' || ch == '_';
        if (!ok) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline std::expected<ParsedRedisUrl, RedisError> parse_redis_url(
    std::string_view url,
    std::string_view expected_scheme = {},
    int32_t default_port = 0) noexcept
{
    try {
    if (url.empty()) {
        return std::unexpected(RedisError(RedisErrorType::kUrlInvalid, "Empty redis url"));
    }
    for (const unsigned char ch : url) {
        if (ch <= 0x20U || ch == 0x7FU || ch == '#') {
            return std::unexpected(RedisError(RedisErrorType::kUrlInvalid, "Invalid character in redis url"));
        }
    }

    const size_t scheme_sep = url.find("://");
    if (scheme_sep == std::string_view::npos || scheme_sep == 0) {
        return std::unexpected(RedisError(RedisErrorType::kUrlInvalid, "Missing scheme in redis url"));
    }
    if (scheme_sep > 6) {
        return std::unexpected(RedisError(RedisErrorType::kUrlInvalid, "Unsupported redis url scheme"));
    }

    std::string scheme;
    scheme.reserve(scheme_sep);
    for (const char ch : url.substr(0, scheme_sep)) {
        scheme.push_back(ascii_tolower_url(ch));
    }
    if (scheme != "redis" && scheme != "rediss") {
        return std::unexpected(RedisError(RedisErrorType::kUrlInvalid, "Unsupported redis url scheme"));
    }
    if (!expected_scheme.empty() && scheme != expected_scheme) {
        return std::unexpected(RedisError(RedisErrorType::kUrlInvalid, "Unexpected redis url scheme"));
    }

    ParsedRedisUrl parsed;
    parsed.scheme = std::move(scheme);
    parsed.port = default_port > 0 ? default_port : (parsed.scheme == "rediss" ? 6380 : 6379);

    const std::string_view rest = url.substr(scheme_sep + 3);
    const size_t tail_sep = rest.find_first_of("/?");
    const std::string_view authority =
        (tail_sep == std::string_view::npos) ? rest : rest.substr(0, tail_sep);
    const std::string_view tail =
        (tail_sep == std::string_view::npos) ? std::string_view{} : rest.substr(tail_sep);

    if (authority.empty()) {
        return std::unexpected(RedisError(RedisErrorType::kUrlInvalid, "Missing authority in redis url"));
    }

    std::string_view hostport = authority;
    const size_t at_pos = authority.rfind('@');
    if (at_pos != std::string_view::npos) {
        const std::string_view userinfo = authority.substr(0, at_pos);
        hostport = authority.substr(at_pos + 1);
        const size_t colon_pos = userinfo.find(':');
        if (colon_pos != std::string_view::npos) {
            if (!percent_decode_url_component(userinfo.substr(0, colon_pos), parsed.username) ||
                !percent_decode_url_component(userinfo.substr(colon_pos + 1), parsed.password)) {
                return std::unexpected(
                    RedisError(RedisErrorType::kUrlInvalid, "Invalid percent-encoding in redis url userinfo"));
            }
        } else {
            if (!percent_decode_url_component(userinfo, parsed.username)) {
                return std::unexpected(
                    RedisError(RedisErrorType::kUrlInvalid, "Invalid percent-encoding in redis url username"));
            }
        }
    }

    if (hostport.empty()) {
        return std::unexpected(RedisError(RedisErrorType::kUrlInvalid, "Missing host in redis url"));
    }

    std::string_view port_str;
    if (hostport.front() == '[') {
        const size_t close_bracket = hostport.find(']');
        if (close_bracket == std::string_view::npos || close_bracket <= 1) {
            return std::unexpected(RedisError(RedisErrorType::kUrlInvalid, "Malformed IPv6 host in redis url"));
        }
        const std::string_view ipv6_view = hostport.substr(1, close_bracket - 1);
        if (ipv6_view.find('[') != std::string_view::npos ||
            !galay::kernel::Host(galay::kernel::IPType::IPV6, ipv6_view, 0).valid()) {
            return std::unexpected(RedisError(RedisErrorType::kUrlInvalid, "Invalid IPv6 address in redis url"));
        }
        parsed.host.assign(ipv6_view);
        parsed.ip_type = galay::kernel::IPType::IPV6;

        if (close_bracket + 1 < hostport.size()) {
            if (hostport[close_bracket + 1] != ':') {
                return std::unexpected(RedisError(RedisErrorType::kUrlInvalid, "Invalid port separator after IPv6 host"));
            }
            port_str = hostport.substr(close_bracket + 2);
            if (port_str.empty()) {
                return std::unexpected(RedisError(RedisErrorType::kUrlInvalid, "Empty port in redis url"));
            }
        }
    } else {
        if (hostport.find('[') != std::string_view::npos ||
            hostport.find(']') != std::string_view::npos) {
            return std::unexpected(RedisError(RedisErrorType::kUrlInvalid, "Unexpected bracket in redis url host"));
        }
        const size_t first_colon = hostport.find(':');
        if (first_colon != std::string_view::npos) {
            if (hostport.find(':', first_colon + 1) != std::string_view::npos) {
                return std::unexpected(
                    RedisError(RedisErrorType::kUrlInvalid, "Unbracketed IPv6 literal in redis url"));
            }
            const std::string_view host_view = hostport.substr(0, first_colon);
            port_str = hostport.substr(first_colon + 1);
            if (host_view.empty() || port_str.empty()) {
                return std::unexpected(RedisError(RedisErrorType::kUrlInvalid, "Malformed host:port in redis url"));
            }
            if (!is_valid_hostname_text(host_view)) {
                return std::unexpected(RedisError(RedisErrorType::kUrlInvalid, "Invalid host in redis url"));
            }
            parsed.host.assign(host_view);
        } else {
            if (!is_valid_hostname_text(hostport)) {
                return std::unexpected(RedisError(RedisErrorType::kUrlInvalid, "Invalid host in redis url"));
            }
            parsed.host.assign(hostport);
        }

        if (galay::kernel::Host(galay::kernel::IPType::IPV4, parsed.host, 0).valid()) {
            parsed.ip_type = galay::kernel::IPType::IPV4;
        } else {
            parsed.ip_type = galay::kernel::IPType::AUTO;
        }
    }

    if (!port_str.empty()) {
        if (!is_all_ascii_digits(port_str)) {
            return std::unexpected(RedisError(RedisErrorType::kUrlInvalid, "Non-numeric port in redis url"));
        }
        int32_t port_val = 0;
        const auto [ptr, ec] =
            std::from_chars(port_str.data(), port_str.data() + port_str.size(), port_val);
        if (ec != std::errc{} || ptr != port_str.data() + port_str.size() ||
            port_val <= 0 || port_val > 65535) {
            return std::unexpected(RedisError(RedisErrorType::kPortInvalid, "Invalid redis port"));
        }
        parsed.port = port_val;
    }

    std::string_view query_str;
    bool has_query = false;
    if (!tail.empty()) {
        if (tail.front() == '/') {
            const size_t q_pos = tail.find('?');
            const std::string_view path =
                (q_pos == std::string_view::npos) ? tail.substr(1) : tail.substr(1, q_pos - 1);
            if (q_pos != std::string_view::npos) {
                has_query = true;
                query_str = tail.substr(q_pos + 1);
            }
            if (!path.empty()) {
                if (path.find('/') != std::string_view::npos || !is_all_ascii_digits(path)) {
                    return std::unexpected(RedisError(RedisErrorType::kUrlInvalid, "Invalid db path in redis url"));
                }
                int32_t db_val = 0;
                const auto [ptr, ec] =
                    std::from_chars(path.data(), path.data() + path.size(), db_val);
                if (ec != std::errc{} || ptr != path.data() + path.size() || db_val < 0) {
                    return std::unexpected(RedisError(RedisErrorType::kDbIndexInvalid, "Invalid redis db index"));
                }
                parsed.db_index = db_val;
            }
        } else if (tail.front() == '?') {
            has_query = true;
            query_str = tail.substr(1);
        } else {
            return std::unexpected(RedisError(RedisErrorType::kUrlInvalid, "Invalid path in redis url"));
        }
    }

    if (has_query && !query_str.empty()) {
        size_t pos = 0;
        while (pos <= query_str.size()) {
            const size_t amp = query_str.find('&', pos);
            const std::string_view pair = (amp == std::string_view::npos)
                ? query_str.substr(pos)
                : query_str.substr(pos, amp - pos);
            if (pair.empty()) {
                return std::unexpected(RedisError(RedisErrorType::kUrlInvalid, "Empty query parameter in redis url"));
            }
            const size_t eq = pair.find('=');
            if (eq == std::string_view::npos || eq == 0) {
                return std::unexpected(RedisError(RedisErrorType::kUrlInvalid, "Malformed query parameter in redis url"));
            }
            const std::string_view key = pair.substr(0, eq);
            const std::string_view val = pair.substr(eq + 1);

            if (key == "version" || key == "protocol" || key == "resp") {
                if (!is_all_ascii_digits(val)) {
                    return std::unexpected(RedisError(RedisErrorType::kVersionInvalid, "Invalid RESP version in url"));
                }
                int ver = 0;
                const auto [ptr, ec] = std::from_chars(val.data(), val.data() + val.size(), ver);
                if (ec != std::errc{} || ptr != val.data() + val.size() || (ver != 2 && ver != 3)) {
                    return std::unexpected(RedisError(RedisErrorType::kVersionInvalid, "Unsupported RESP version in url"));
                }
                parsed.version = ver;
                parsed.has_version = true;
            } else if (key == "db" || key == "db_index") {
                if (!is_all_ascii_digits(val)) {
                    return std::unexpected(RedisError(RedisErrorType::kDbIndexInvalid, "Invalid db index in url query"));
                }
                int32_t db_val = 0;
                const auto [ptr, ec] = std::from_chars(val.data(), val.data() + val.size(), db_val);
                if (ec != std::errc{} || ptr != val.data() + val.size() || db_val < 0) {
                    return std::unexpected(RedisError(RedisErrorType::kDbIndexInvalid, "Invalid db index in url query"));
                }
                parsed.db_index = db_val;
            } else if (key == "username" || key == "user") {
                if (!percent_decode_url_component(val, parsed.username)) {
                    return std::unexpected(
                        RedisError(RedisErrorType::kUrlInvalid, "Invalid percent-encoding in redis url username"));
                }
            } else if (key == "password" || key == "pass") {
                if (!percent_decode_url_component(val, parsed.password)) {
                    return std::unexpected(
                        RedisError(RedisErrorType::kUrlInvalid, "Invalid percent-encoding in redis url password"));
                }
            } else if (key == "client_name") {
                if (!percent_decode_url_component(val, parsed.client_name)) {
                    return std::unexpected(
                        RedisError(RedisErrorType::kUrlInvalid, "Invalid percent-encoding in redis url client_name"));
                }
            }

            if (amp == std::string_view::npos) {
                break;
            }
            pos = amp + 1;
        }
    }

    return parsed;
    } catch (...) {
        return std::unexpected(RedisError(RedisErrorType::kInternal));
    }
}

} // namespace galay::redis::detail

#endif // GALAY_REDIS_URL_H
