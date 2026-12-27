#ifndef GALAY_WS_WRITER_SETTING_H
#define GALAY_WS_WRITER_SETTING_H

namespace galay::websocket
{

/**
 * @brief WebSocket写入器配置
 */
struct WsWriterSetting
{
    bool use_mask;               ///< 是否使用掩码（客户端必须为true，服务器必须为false）

    /**
     * @brief 构造函数
     * @param is_client 是否为客户端模式
     */
    WsWriterSetting(bool is_client)
        : use_mask(is_client)
    {
    }

    /**
     * @brief 创建客户端写入器配置
     * @return 客户端模式的 WsWriterSetting
     */
    static WsWriterSetting by_client() {
        return WsWriterSetting(true);
    }

    /**
     * @brief 创建服务器端写入器配置
     * @return 服务器端模式的 WsWriterSetting
     */
    static WsWriterSetting by_server() {
        return WsWriterSetting(false);
    }

};

} // namespace galay::websocket

#endif // GALAY_WS_WRITER_SETTING_H
