/**
 * @file ws_upgrade.cc
 * @brief WebSocket 握手升级处理实现
 */

#include "ws_upgrade.h"
#include "../../galay-utils/crypto/sha1.hpp"
#include "../../galay-utils/encoding/base64.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <string_view>
#include <vector>

namespace galay::websocket
{

using namespace galay::utils;

// 简单的 SHA-1 实现（用于 WebSocket 握手）
namespace {

std::string_view trim_ascii(std::string_view value)
{
    size_t begin = 0;
    size_t end = value.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(value[begin]))) {
        ++begin;
    }
    while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1]))) {
        --end;
    }
    return value.substr(begin, end - begin);
}

bool equals_ascii_ci(std::string_view lhs, std::string_view rhs) noexcept
{
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (size_t i = 0; i < lhs.size(); ++i) {
        const auto a = static_cast<unsigned char>(lhs[i]);
        const auto b = static_cast<unsigned char>(rhs[i]);
        if (std::tolower(a) != std::tolower(b)) {
            return false;
        }
    }
    return true;
}

bool header_contains_token_ci(std::string_view raw, std::string_view expected_token) noexcept
{
    size_t pos = 0;
    while (pos < raw.size()) {
        const size_t comma = raw.find(',', pos);
        const size_t end = (comma == std::string_view::npos) ? raw.size() : comma;
        const std::string_view token = trim_ascii(raw.substr(pos, end - pos));
        if (!token.empty() && equals_ascii_ci(token, expected_token)) {
            return true;
        }
        if (comma == std::string_view::npos) {
            break;
        }
        pos = comma + 1;
    }
    return false;
}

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
    key = trim_ascii(key);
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

std::vector<std::string_view> split_subprotocol_tokens(std::string_view raw)
{
    std::vector<std::string_view> tokens;
    size_t pos = 0;
    while (pos < raw.size()) {
        const size_t comma = raw.find(',', pos);
        const size_t end = (comma == std::string_view::npos) ? raw.size() : comma;
        const std::string_view token = trim_ascii(raw.substr(pos, end - pos));
        if (!token.empty()) {
            tokens.push_back(token);
        }
        if (comma == std::string_view::npos) {
            break;
        }
        pos = comma + 1;
    }
    return tokens;
}

} // namespace

std::string WsUpgrade::generate_accept_key(const std::string& key)
{
    constexpr std::string_view kMagic(WEBSOCKET_MAGIC_STRING, 36);
    std::array<uint8_t, 20> digest{};
    if (key.size() <= 92) {
        std::array<uint8_t, 128> buf{};
        std::memcpy(buf.data(), key.data(), key.size());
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

    // RFC 6455 §4.2.1: 必须携带非空 Host 头
    if (!request.header().header_pairs().has_key("Host") ||
        trim_ascii(request.header().header_pairs().get_value("Host")).empty()) {
        return {false, "Missing Host header"};
    }

    // 检查 Connection 头包含独立 token 'Upgrade'
    if (!request.header().header_pairs().has_key("Connection")) {
        return {false, "Missing Connection header"};
    }
    const std::string connection = request.header().header_pairs().get_value("Connection");
    if (!header_contains_token_ci(connection, "upgrade")) {
        return {false, "Connection header must contain 'Upgrade'"};
    }

    // 检查 Upgrade 头包含独立 token 'websocket'
    if (!request.header().header_pairs().has_key("Upgrade")) {
        return {false, "Missing Upgrade header"};
    }
    const std::string upgrade = request.header().header_pairs().get_value("Upgrade");
    if (!header_contains_token_ci(upgrade, "websocket")) {
        return {false, "Upgrade header must contain 'websocket'"};
    }

    // 检查 Sec-WebSocket-Version
    if (!request.header().header_pairs().has_key("Sec-WebSocket-Version")) {
        return {false, "Missing Sec-WebSocket-Version header"};
    }

    const std::string version = request.header().header_pairs().get_value("Sec-WebSocket-Version");
    if (trim_ascii(version) != "13") {
        return {false, "Only WebSocket version 13 is supported"};
    }

    // 检查 Sec-WebSocket-Key
    if (!request.header().header_pairs().has_key("Sec-WebSocket-Key")) {
        return {false, "Missing Sec-WebSocket-Key header"};
    }

    const std::string key = request.header().header_pairs().get_value("Sec-WebSocket-Key");
    if (key.empty()) {
        return {false, "Sec-WebSocket-Key cannot be empty"};
    }
    if (!is_web_socket_key16_byte_base64(key)) {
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

    // 获取 Sec-WebSocket-Key
    std::string key = request.header().header_pairs().get_value("Sec-WebSocket-Key");
    const std::string_view trimmed_key = trim_ascii(key);

    // 生成 Sec-WebSocket-Accept
    std::string accept_key = generate_accept_key(std::string(trimmed_key));

    // RFC 6455 §4.2.2：绝不能将逗号分隔的多候选子协议原样回显
    std::string subprotocol;
    if (request.header().header_pairs().has_key("Sec-WebSocket-Protocol")) {
        const std::string raw_proto = request.header().header_pairs().get_value("Sec-WebSocket-Protocol");
        const auto candidates = split_subprotocol_tokens(raw_proto);
        if (selector) {
            subprotocol = selector(candidates);
        } else if (!candidates.empty()) {
            subprotocol.assign(candidates.front().data(), candidates.front().size());
        }
    }

    // 创建 101 响应
    result.success = true;
    result.response = create_upgrade_response(accept_key, subprotocol);

    return result;
}

} // namespace galay::websocket
