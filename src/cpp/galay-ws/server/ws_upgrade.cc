/**
 * @file ws_upgrade.cc
 * @brief WebSocket 握手升级处理实现
 */

#include "ws_upgrade.h"
#include "../../galay-http/protoc/parse_utils.h"
#include "../utils/ws_helper.h"
#include "../../galay-utils/crypto/sha1.hpp"
#include "../../galay-utils/encoding/base64.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <exception>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace galay::websocket
{

using namespace galay::http;
using namespace galay::utils;

namespace {

bool is_base64_char(char ch)
{
    return (ch >= 'A' && ch <= 'Z') ||
           (ch >= 'a' && ch <= 'z') ||
           (ch >= '0' && ch <= '9') ||
           ch == '+' ||
           ch == '/';
}

bool is_web_socket_key16_byte_base64(std::string_view key)
{
    key = detail::trim_ws_header_ascii(key);
    if (key.size() != 24 || key[22] != '=' || key[23] != '=') {
        return false;
    }

    for (size_t i = 0; i < 22; ++i) {
        if (!is_base64_char(key[i])) {
            return false;
        }
    }
    // 16 字节输入共 128 bit，22 个 Base64 字符提供 132 bit，最低 4 bit 必须为 0（'A', 'Q', 'g', 'w'）。
    const char tail = key[21];
    return tail == 'A' || tail == 'Q' || tail == 'g' || tail == 'w';
}

bool parse_subprotocols(const HeaderPair& headers, std::vector<std::string_view>& tokens)
{
    std::unordered_set<std::string_view> seen;
    for (auto raw : headers.get_values("Sec-WebSocket-Protocol")) {
        while (true) {
            const auto comma = raw.find(',');
            const auto token = detail::trim_ws_header_ascii(raw.substr(0, comma));
            if (token.empty() || !std::ranges::all_of(token, [](char ch) {
                    return galay::http::detail::is_tchar(ch);
                }) || !seen.insert(token).second) {
                return false;
            }
            tokens.push_back(token);
            if (comma == std::string_view::npos) {
                break;
            }
            raw.remove_prefix(comma + 1);
        }
    }
    return true;
}

} // namespace

std::string WsUpgrade::generate_accept_key(std::string_view key)
{
    constexpr std::string_view kMagic(WEBSOCKET_MAGIC_STRING, 36);
    std::array<uint8_t, 20> digest{};
    if (key.size() <= 92) {
        std::array<uint8_t, 128> buf{};
        if (!key.empty()) {
            std::memcpy(buf.data(), key.data(), key.size());
        }
        std::memcpy(buf.data() + key.size(), kMagic.data(), kMagic.size());
        digest = SHA1::hash(buf.data(), key.size() + kMagic.size());
    } else {
        std::string combined;
        combined.reserve(key.size() + kMagic.size());
        combined.append(key);
        combined.append(kMagic);
        digest = SHA1::hash(reinterpret_cast<const uint8_t*>(combined.data()), combined.size());
    }
    return Base64Util::base64_encode(digest.data(), digest.size());
}

std::pair<bool, std::string> WsUpgrade::validate_upgrade_request(HttpRequest& request)
{
    // 检查 HTTP 方法必须是 GET
    if (request.header().method() != HttpMethod::GET) {
        return {false, "WebSocket upgrade requires GET method"};
    }

    // RFC 6455 §4.2.1: HTTP 版本必须至少为 HTTP/1.1
    if (request.header().version() != HttpVersion::HttpVersion_1_1) {
        return {false, "WebSocket upgrade requires HTTP/1.1"};
    }

    const auto& headers = request.header().header_pairs();

    // RFC 6455 §4.2.1: 必须携带非空 Host 头
    const auto* host = headers.get_value_ptr("Host");
    if (host == nullptr || detail::trim_ws_header_ascii(*host).empty()) {
        return {false, "Missing Host header"};
    }

    // 检查 Connection 头包含独立 token 'Upgrade'
    const auto* connection = headers.get_value_ptr("Connection");
    if (connection == nullptr) {
        return {false, "Missing Connection header"};
    }
    if (!detail::ws_header_contains_token_ci(*connection, "upgrade")) {
        return {false, "Connection header must contain 'Upgrade'"};
    }

    // 检查 Upgrade 头包含独立 token 'websocket'
    const auto* upgrade = headers.get_value_ptr("Upgrade");
    if (upgrade == nullptr) {
        return {false, "Missing Upgrade header"};
    }
    if (!detail::ws_header_contains_token_ci(*upgrade, "websocket")) {
        return {false, "Upgrade header must contain 'websocket'"};
    }

    // 检查 Sec-WebSocket-Version
    const auto* version = headers.get_value_ptr("Sec-WebSocket-Version");
    if (version == nullptr) {
        return {false, "Missing Sec-WebSocket-Version header"};
    }
    if (detail::trim_ws_header_ascii(*version) != "13") {
        return {false, "Only WebSocket version 13 is supported"};
    }

    // 检查 Sec-WebSocket-Key
    const auto* key = headers.get_value_ptr("Sec-WebSocket-Key");
    if (key == nullptr) {
        return {false, "Missing Sec-WebSocket-Key header"};
    }
    if (key->empty()) {
        return {false, "Sec-WebSocket-Key cannot be empty"};
    }
    if (!is_web_socket_key16_byte_base64(*key)) {
        return {false, "Sec-WebSocket-Key must decode to 16 bytes"};
    }

    return {true, ""};
}

HttpResponse WsUpgrade::create_upgrade_response(
    const std::string& accept_key,
    const std::string& subprotocol)
{
    auto response = Http1_1ResponseBuilder()
        .status(HttpStatusCode::SwitchingProtocol_101)
        .header("Upgrade", "websocket")
        .header("Connection", "Upgrade")
        .header("Sec-WebSocket-Accept", accept_key)
        .build_move();

    if (!subprotocol.empty()) {
        // 已校验的响应头键值在有效构造响应上追加不会失败。
        (void)response.header().header_pairs().add_header_pair("Sec-WebSocket-Protocol", subprotocol);
    }

    return response;
}

WsUpgradeResult WsUpgrade::handle_upgrade(HttpRequest& request,
                                         const SubprotocolSelector& selector)
{
    WsUpgradeResult result;

    try {
        // 验证请求
        auto [valid, error_msg] = validate_upgrade_request(request);
        if (!valid) {
            result.success = false;
            result.error_message = error_msg;

            if (error_msg == "Only WebSocket version 13 is supported") {
                result.response = Http1_1ResponseBuilder()
                    .status(HttpStatusCode::UpgradeRequired_426)
                    .header("Sec-WebSocket-Version", "13")
                    .text("WebSocket upgrade failed: " + error_msg)
                    .build_move();
            } else {
                result.response = Http1_1ResponseBuilder::bad_request()
                    .text("WebSocket upgrade failed: " + error_msg)
                    .build_move();
            }

            return result;
        }

        const auto& headers = request.header().header_pairs();
        const auto* raw_key = headers.get_value_ptr("Sec-WebSocket-Key");
        const std::string_view trimmed_key =
            raw_key != nullptr ? detail::trim_ws_header_ascii(*raw_key) : std::string_view{};

        // 生成 Sec-WebSocket-Accept
        std::string accept_key = generate_accept_key(trimmed_key);

        // RFC 6455 §4.2.2：绝不能将逗号分隔的多候选子协议原样回显
        std::string subprotocol;
        std::vector<std::string_view> candidates;
        if (!parse_subprotocols(headers, candidates)) {
            result.error_message = "Invalid Sec-WebSocket-Protocol list";
            result.response = Http1_1ResponseBuilder::bad_request().text(result.error_message).build_move();
            return result;
        }
        if (!candidates.empty()) {
            subprotocol = selector ? selector(candidates) : std::string(candidates.front());
            if (!subprotocol.empty() && std::ranges::find(candidates, subprotocol) == candidates.end()) {
                result.error_message = "Selected WebSocket subprotocol was not offered";
                result.response = Http1_1ResponseBuilder::bad_request().text(result.error_message).build_move();
                return result;
            }
        }

        // 创建 101 响应
        result.success = true;
        result.response = create_upgrade_response(accept_key, subprotocol);
    } catch (const std::exception& e) {
        result.success = false;
        try {
            const char* what = e.what();
            result.error_message = (what != nullptr && what[0] != '\0')
                ? std::string(what)
                : std::string("WebSocket upgrade failed: internal error");
            result.response = Http1_1ResponseBuilder::internal_server_error()
                .text("WebSocket upgrade failed: " + result.error_message)
                .build_move();
        } catch (...) {
            result.success = false;
        }
    } catch (...) {
        result.success = false;
        try {
            result.error_message = "WebSocket upgrade failed: unknown internal error";
            result.response = Http1_1ResponseBuilder::internal_server_error()
                .text(result.error_message)
                .build_move();
        } catch (...) {
            result.success = false;
        }
    }

    return result;
}

} // namespace galay::websocket
