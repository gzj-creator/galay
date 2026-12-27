/**
 * @file ws_frame.h
 * @brief WebSocket 帧解析器与编解码器
 * @author galay-http
 * @version 1.0.0
 *
 * @details 提供 WebSocket 帧解析与编码器（WsFrameParser），支持 iovec 零拷贝解析和掩码处理。
 */

#ifndef GALAY_WEBSOCKET_FRAME_H
#define GALAY_WEBSOCKET_FRAME_H

#include "ws_base.h"
#include "ws_error.h"
#include "../builder/ws_frame_builder.h"
#include <expected>
#include <string_view>
#include <sys/uio.h>
#include <utility>
#include <vector>

namespace galay::websocket
{

/**
 * @brief 增量式 UTF-8 有限状态机校验器（支持跨分片 / 跨 iovec 立即失败检测）
 */
struct WsUtf8Validator
{
    static constexpr uint32_t kAccept = 0;
    static constexpr uint32_t kReject = 12;

    uint32_t state = kAccept;

    void reset() noexcept { state = kAccept; }
    bool accepted() const noexcept { return state == kAccept; }
    bool rejected() const noexcept { return state == kReject; }

    bool feed(const char* data, size_t len) noexcept;
    bool feed_masked(const char* data,
                     size_t len,
                     const uint8_t masking_key[4],
                     size_t mask_offset = 0) noexcept;
};

/**
 * @brief WebSocket 帧解析器
 * @details 提供WebSocket帧的解析和编码功能
 */
class WsFrameParser
{
public:
    /**
     * @brief 仅解析并校验 WebSocket 帧头部（用于超大帧流式分块读取）
     */
    static std::expected<void, WsError>
    parse_header_from_io_vec(const struct iovec* iovecs,
                             size_t iovec_count,
                             WsFrameHeader& header,
                             size_t& header_bytes,
                             bool is_server = true);

    /**
     * @brief 校验 Close 控制帧载荷（长度 0 或 >=2 且 <=125、合法关闭状态码、合法 UTF-8 原因）
     */
    static std::expected<void, WsError> validate_close_payload(std::string_view payload);
    /**
     * @brief 从iovec解析WebSocket帧
     * @param iovecs 输入的iovec数组
     * @param frame 输出的帧数据
     * @param is_server 是否是服务器端（服务器端要求客户端必须使用掩码）
     * @return std::expected<size_t, WsError>
     *         - size_t: 消费的字节数
     *         - WsError: 解析错误或数据不完整
     */
    static std::expected<size_t, WsError>
    from_io_vec(const std::vector<iovec>& iovecs, WsFrame& frame, bool is_server = true);

    /**
     * @brief 从原始 iovec 数组解析 WebSocket 帧（避免临时 vector 分配）
     * @param iovecs 输入 iovec 数组
     * @param iovec_count iovec 数量
     * @param frame 输出的帧数据
     * @param is_server 是否是服务器端（服务器端要求客户端必须使用掩码）
     * @return 成功时返回 size_t，失败时返回 WsError 错误
     */
    static std::expected<size_t, WsError>
    from_io_vec(const struct iovec* iovecs, size_t iovec_count, WsFrame& frame, bool is_server = true);

    /**
     * @brief 将WebSocket帧编码为字节流
     * @param frame 要编码的帧
     * @param use_mask 是否使用掩码（客户端必须使用）
     * @return 编码后的字节流
     */
    static std::string to_bytes(const WsFrame& frame, bool use_mask = false);

    /**
     * @brief 将WebSocket帧编码到复用缓冲区中
     * @param out 输出缓冲区，函数会覆盖其现有内容
     * @param frame 要编码的帧
     * @param use_mask 是否使用掩码（客户端必须使用）
     * @return 无返回值
     */
    static void encode_into(std::string& out, const WsFrame& frame, bool use_mask = false);

    /**
     * @brief 直接按消息语义编码到复用缓冲区中
     * @param out 输出缓冲区，函数会覆盖其现有内容
     * @param opcode 帧类型
     * @param payload 负载内容
     * @param fin 是否是最后一个分片
     * @param use_mask 是否使用掩码（客户端必须使用）
     * @return 无返回值
     */
    static void encode_message_into(std::string& out,
                                  WsOpcode opcode,
                                  std::string_view payload,
                                  bool fin = true,
                                  bool use_mask = false);

    /**
     * @brief 直接按消息语义编码到复用缓冲区中，并尽量复用右值 payload 的底层存储
     * @param out 输出缓冲区，函数会覆盖其现有内容
     * @param opcode 帧类型
     * @param payload 可被消费的负载内容
     * @param fin 是否是最后一个分片
     * @param use_mask 是否使用掩码（客户端必须使用）
     * @return 无返回值
     */
    static void encode_message_into(std::string& out,
                                  WsOpcode opcode,
                                  std::string&& payload,
                                  bool fin = true,
                                  bool use_mask = false);

    /**
     * @brief 生成WebSocket帧的header部分（用于writev优化）
     * @param frame 要编码的帧
     * @param use_mask 是否使用掩码
     * @param masking_key 输出的掩码密钥（如果use_mask为true）
     * @return header字节流
     */
    static std::string to_bytes_header(const WsFrame& frame, bool use_mask, uint8_t masking_key[4]);

    /**
     * @brief 创建文本帧
     * @param text 文本数据
     * @param fin 是否是最后一个分片
     * @return WsFrame
     */
    static WsFrame create_text_frame(const std::string& text, bool fin = true)
    {
        return WsFrameBuilder().text(text, fin).build_move();
    }

    static WsFrame create_text_frame(std::string&& text, bool fin = true)
    {
        return WsFrameBuilder().text(std::move(text), fin).build_move();
    }

    /**
     * @brief 创建二进制帧
     * @param data 二进制数据
     * @param fin 是否是最后一个分片
     * @return WsFrame
     */
    static WsFrame create_binary_frame(const std::string& data, bool fin = true)
    {
        return WsFrameBuilder().binary(data, fin).build_move();
    }

    static WsFrame create_binary_frame(std::string&& data, bool fin = true)
    {
        return WsFrameBuilder().binary(std::move(data), fin).build_move();
    }

    /**
     * @brief 创建关闭帧
     * @param code 关闭状态码
     * @param reason 关闭原因
     * @return WsFrame
     */
    static WsFrame create_close_frame(WsCloseCode code = WsCloseCode::Normal,
                                   const std::string& reason = "");

    /**
     * @brief 创建Ping帧
     * @param data Ping数据（可选）
     * @return WsFrame
     */
    static WsFrame create_ping_frame(const std::string& data = "")
    {
        return WsFrameBuilder().ping(data).build_move();
    }

    /**
     * @brief 创建Pong帧
     * @param data Pong数据（通常是Ping的数据）
     * @return WsFrame
     */
    static WsFrame create_pong_frame(const std::string& data = "")
    {
        return WsFrameBuilder().pong(data).build_move();
    }

    /**
     * @brief 对原始字节区应用 WebSocket 掩码
     * @param data 输入数据
     * @param len 数据字节数
     * @param masking_key 四字节掩码密钥
     * @return 无返回值
     */
    static void apply_mask_bytes(char* data, size_t len, const uint8_t masking_key[4]);

    /**
     * @brief 应用掩码
     * @param data 要掩码的数据
     * @param masking_key 掩码密钥
     * @return 无返回值
     */
    static void apply_mask(std::string& data, const uint8_t masking_key[4]);

    /**
     * @brief 验证原始字节区是否是有效 UTF-8
     * @param data 输入数据
     * @param len 数据字节数
     * @return 满足所检查条件时返回 true，否则返回 false
     */
    static bool is_valid_utf8_bytes(const char* data, size_t len);

    /**
     * @brief 验证带掩码的原始字节区在解掩码后是否是有效 UTF-8
     * @param data 输入数据
     * @param len 数据字节数
     * @param masking_key 四字节掩码密钥
     * @return 满足所检查条件时返回 true，否则返回 false
     */
    static bool is_valid_utf8_masked_bytes(const char* data, size_t len, const uint8_t masking_key[4]);

    /**
     * @brief 验证UTF-8编码
     * @param data 要验证的数据
     * @return true表示有效的UTF-8
     */
    static bool is_valid_utf8(const std::string& data);

private:
    /**
     * @brief 计算iovec总长度
     * @param iovecs 分散缓冲区数组
     * @return 对应的大小或数量
     */
    static size_t get_total_length(const std::vector<iovec>& iovecs);
    static size_t get_total_length(const struct iovec* iovecs, size_t iovec_count);
};

} // namespace galay::websocket

#endif // GALAY_WEBSOCKET_FRAME_H
