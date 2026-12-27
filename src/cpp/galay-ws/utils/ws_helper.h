/**
 * @file ws_helper.h
 * @brief WebSocket frame byte helper utilities
 * @author galay-http
 * @version 1.0.0
 */

#ifndef GALAY_WS_HELPER_H
#define GALAY_WS_HELPER_H

#include "../protoc/ws_base.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace galay::websocket
{

namespace detail
{

constexpr bool is_ws_header_ascii_space(unsigned char ch) noexcept
{
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\f' || ch == '\v';
}

constexpr unsigned char to_ws_ascii_lower(unsigned char ch) noexcept
{
    return (ch >= 'A' && ch <= 'Z') ? static_cast<unsigned char>(ch + ('a' - 'A')) : ch;
}

inline std::string_view trim_ws_header_ascii(std::string_view value) noexcept
{
    size_t begin = 0;
    size_t end = value.size();
    while (begin < end && is_ws_header_ascii_space(static_cast<unsigned char>(value[begin]))) {
        ++begin;
    }
    while (end > begin && is_ws_header_ascii_space(static_cast<unsigned char>(value[end - 1]))) {
        --end;
    }
    return value.substr(begin, end - begin);
}

inline bool equals_ws_ascii_ci(std::string_view lhs, std::string_view rhs) noexcept
{
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (size_t i = 0; i < lhs.size(); ++i) {
        if (to_ws_ascii_lower(static_cast<unsigned char>(lhs[i])) !=
            to_ws_ascii_lower(static_cast<unsigned char>(rhs[i]))) {
            return false;
        }
    }
    return true;
}

inline bool ws_header_contains_token_ci(std::string_view raw,
                                        std::string_view expected_token) noexcept
{
    size_t pos = 0;
    while (pos < raw.size()) {
        const size_t comma = raw.find(',', pos);
        const size_t end = (comma == std::string_view::npos) ? raw.size() : comma;
        const std::string_view token = trim_ws_header_ascii(raw.substr(pos, end - pos));
        if (!token.empty() && equals_ws_ascii_ci(token, expected_token)) {
            return true;
        }
        if (comma == std::string_view::npos) {
            break;
        }
        pos = comma + 1;
    }
    return false;
}

} // namespace detail

/**
 * @brief Compute the encoded WebSocket frame header length.
 * @param payload_len Frame payload length.
 * @param use_mask Whether the encoded frame includes a masking key.
 * @return Header length in bytes.
 */
size_t ws_frame_header_length(uint64_t payload_len, bool use_mask);

/**
 * @brief Append a serialized WebSocket frame header.
 * @param out Destination buffer; header bytes are appended.
 * @param opcode WebSocket opcode.
 * @param fin FIN bit.
 * @param rsv1 RSV1 bit.
 * @param rsv2 RSV2 bit.
 * @param rsv3 RSV3 bit.
 * @param payload_len Frame payload length.
 * @param use_mask Whether to set MASK and append a generated masking key.
 * @param masking_key Output masking key when use_mask is true.
 * @return 无返回值
 */
void append_ws_frame_header(std::string& out,
                         WsOpcode opcode,
                         bool fin,
                         bool rsv1,
                         bool rsv2,
                         bool rsv3,
                         uint64_t payload_len,
                         bool use_mask,
                         uint8_t masking_key[4]);

/**
 * @brief Append a serialized WebSocket frame header from a WsFrame.
 * @param out 追加序列化 WebSocket 帧头的输出字符串
 * @param frame 帧对象
 * @param payload_len 消息负载字节数
 * @param use_mask 是否对负载应用掩码
 * @param masking_key 四字节掩码密钥
 * @return 无返回值
 */
void append_ws_frame_header(std::string& out,
                         const WsFrame& frame,
                         uint64_t payload_len,
                         bool use_mask,
                         uint8_t masking_key[4]);

/**
 * @brief Fill destination buffer with cryptographically secure random bytes.
 * @param dst Destination byte buffer.
 * @param len Number of random bytes to generate.
 */
void fill_ws_random_bytes(void* dst, size_t len) noexcept;

/**
 * @brief Build the payload bytes for a WebSocket close frame.
 * @param code Close code encoded in network byte order.
 * @param reason Optional close reason appended after the code.
 * @return Close frame payload bytes.
 */
std::string build_ws_close_payload(WsCloseCode code, const std::string& reason);

} // namespace galay::websocket

#endif // GALAY_WS_HELPER_H
