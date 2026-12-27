/**
 * @file ws_upgrade.h
 * @brief WebSocket 握手升级处理
 */

#ifndef GALAY_WS_UPGRADE_H
#define GALAY_WS_UPGRADE_H

#include "../../galay-http/protoc/http_request.h"
#include "../../galay-http/protoc/http_response.h"
#include "../../galay-http/builder/http_builder.h"
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace galay::websocket
{

/**
 * @brief WebSocket 握手升级结果
 */
struct WsUpgradeResult
{
    galay::http::HttpResponse response;
    std::string error_message;
    bool success = false;
};

/**
 * @brief WebSocket 握手升级处理器
 * @details 处理 HTTP 到 WebSocket 的协议升级
 */
class WsUpgrade
{
public:
    using SubprotocolSelector = std::function<std::string(std::span<const std::string_view>)>;

    /**
     * @brief 验证并处理 WebSocket 升级请求
     * @param request HTTP 请求
     * @param selector 可选的子协议协商回调；传入空回调时若客户端请求多个逗号分隔子协议则按 RFC 6455 仅选取首个非空项
     * @return WsUpgradeResult 升级结果
     */
    static WsUpgradeResult handle_upgrade(galay::http::HttpRequest& request,
                                         const SubprotocolSelector& selector = {});

    /**
     * @brief 生成 Sec-WebSocket-Accept 值
     * @param key Sec-WebSocket-Key 值
     * @return 计算后的 Accept 值
     *
     * @details 算法：
     * 1. 将 key 与魔术字符串 "258EAFA5-E914-47DA-95CA-C5AB0DC85B11" 拼接
     * 2. 计算 SHA-1 哈希
     * 3. Base64 编码
     */
    static std::string generate_accept_key(std::string_view key);

    /**
     * @brief 验证请求头是否包含必需的 WebSocket 升级字段
     * @param request HTTP 请求
     * @return 验证结果和错误信息
     */
    static std::pair<bool, std::string> validate_upgrade_request(galay::http::HttpRequest& request);

    /**
     * @brief 创建 101 Switching Protocols 响应
     * @param accept_key Sec-WebSocket-Accept 值
     * @param subprotocol 可选的子协议
     * @return HTTP 响应
     */
    static galay::http::HttpResponse create_upgrade_response(
        const std::string& accept_key,
        const std::string& subprotocol = "");

private:
    static constexpr const char* WEBSOCKET_MAGIC_STRING =
        "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
};

} // namespace galay::websocket

#endif // GALAY_WS_UPGRADE_H
