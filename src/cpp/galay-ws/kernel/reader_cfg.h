#ifndef GALAY_WS_READER_SETTING_H
#define GALAY_WS_READER_SETTING_H

#include <chrono>
#include <cstddef>
#include <string>

namespace galay::websocket
{

/**
 * @brief WebSocket读取器配置
 */
struct WsReaderSetting
{
    size_t max_frame_size;       ///< 单个帧的最大大小（默认 10MB）
    size_t max_message_size;     ///< 完整消息的最大大小（默认 100MB）
    bool auto_fragment;          ///< 是否自动处理分片消息（默认 true）

    WsReaderSetting()
        : max_frame_size(10 * 1024 * 1024)      // 10MB
        , max_message_size(100 * 1024 * 1024)   // 100MB
        , auto_fragment(true)
    {
    }
};

/**
 * @brief WebSocket 自动 Ping/Pong 空闲心跳与超时断连配置
 */
struct WsHeartbeatConfig
{
    std::chrono::milliseconds ping_interval{std::chrono::milliseconds::zero()}; ///< 空闲发送 Ping 周期（<=0 禁用主动探活）
    std::chrono::milliseconds pong_timeout{std::chrono::seconds(10)};           ///< 发送 Ping 后等待 Pong 的超时
    bool auto_reply_pong = true;                                                ///< 收到对端 Ping 时自动回复同载荷 Pong
    bool close_on_timeout = true;                                               ///< Pong 超时后自动发送 Close 帧
    std::string ping_payload{};                                                 ///< 主动 Ping 携带的载荷（<=125 字节）
};

} // namespace galay::websocket

#endif // GALAY_WS_READER_SETTING_H
