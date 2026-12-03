/**
 * @file rpc_base.h
 * @brief RPC基础定义
 * @author galay-rpc
 * @version 1.0.0
 *
 * @details 定义RPC协议的基础常量、枚举、字节序转换工具和头部flags编解码函数。
 */

#ifndef GALAY_RPC_BASE_H
#define GALAY_RPC_BASE_H

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <bit>

namespace galay::rpc
{

/**
 * @brief 跨平台字节序转换（使用编译器内置，GCC/Clang/AppleClang 均支持）
 * @param v 值
 * @return 转换为大端表示的 32 位整数
 */
inline uint32_t rpc_bswap32(uint32_t v) {
    if constexpr (std::endian::native == std::endian::big) {
        return v;
    } else {
        return __builtin_bswap32(v);
    }
}

/**
 * @brief 16位字节序交换
 * @param v 需要交换的16位值
 * @return 字节序交换后的值
 */
inline uint16_t rpc_bswap16(uint16_t v) {
    if constexpr (std::endian::native == std::endian::big) {
        return v;
    } else {
        return __builtin_bswap16(v);
    }
}

/// @brief 32位主机字节序转网络字节序
/// @param host 目标主机地址
/// @return 网络字节序的 32 位整数
inline uint32_t rpc_htonl(uint32_t host) { return rpc_bswap32(host); }
/// @brief 32位网络字节序转主机字节序
/// @param net 网络配置
/// @return 主机字节序的 32 位整数
inline uint32_t rpc_ntohl(uint32_t net)  { return rpc_bswap32(net); }
/// @brief 16位主机字节序转网络字节序
/// @param host 目标主机地址
/// @return 网络字节序的 16 位整数
inline uint16_t rpc_htons(uint16_t host) { return rpc_bswap16(host); }
/// @brief 16位网络字节序转主机字节序
/// @param net 网络配置
/// @return 主机字节序的 16 位整数
inline uint16_t rpc_ntohs(uint16_t net)  { return rpc_bswap16(net); }

/**
 * @brief RPC消息类型
 */
enum class RpcMessageType : uint8_t {
    REQUEST = 0x01,          ///< 普通请求
    RESPONSE = 0x02,         ///< 普通响应
    HEARTBEAT = 0x03,        ///< 心跳
    ERROR = 0x04,            ///< 错误
    STREAM_INIT = 0x10,      ///< 流初始化请求
    STREAM_INIT_ACK = 0x11,  ///< 流初始化确认
    STREAM_DATA = 0x12,      ///< 流数据
    STREAM_END = 0x13,       ///< 流结束
    STREAM_CANCEL = 0x14,    ///< 流取消
};

/**
 * @brief RPC调用模式
 */
enum class RpcCallMode : uint8_t {
    UNARY = 0,            ///< 一元调用（1 req -> 1 resp）
    CLIENT_STREAMING = 1, ///< 客户端流（N req-frame -> 1 resp）
    SERVER_STREAMING = 2, ///< 服务端流（1 req -> N resp-frame）
    BIDI_STREAMING = 3,   ///< 双向流（N req-frame <-> N resp-frame）
};

/**
 * @brief 头部 flags 布局
 *
 * @details bit[0..1]: RpcCallMode，bit[2]: END_STREAM
 */
inline constexpr uint8_t RPC_FLAG_MODE_MASK = 0x03;   ///< 调用模式掩码
inline constexpr uint8_t RPC_FLAG_END_STREAM = 0x04;  ///< 流结束标志位
inline constexpr uint8_t RPC_RESERVED_METADATA = 0x01; ///< header reserved位：请求体包含metadata扩展
inline constexpr uint8_t RPC_RESERVED_KNOWN_MASK = RPC_RESERVED_METADATA; ///< 当前协议已定义的reserved位

/**
 * @brief 编码flags字段
 * @param mode 调用模式
 * @param end_stream 是否为流的最后一帧
 * @return 编码后的flags字节
 */
inline uint8_t rpc_encode_flags(RpcCallMode mode, bool end_stream) {
    uint8_t flags = static_cast<uint8_t>(mode) & RPC_FLAG_MODE_MASK;
    if (end_stream) {
        flags |= RPC_FLAG_END_STREAM;
    }
    return flags;
}

/**
 * @brief 从flags字段解码调用模式
 * @param flags 编码后的flags字节
 * @return 调用模式
 */
inline RpcCallMode rpc_decode_call_mode(uint8_t flags) {
    return static_cast<RpcCallMode>(flags & RPC_FLAG_MODE_MASK);
}

/**
 * @brief 判断flags是否标记了流结束
 * @param flags 编码后的flags字节
 * @return 是否为流结束
 */
inline bool rpc_is_end_stream(uint8_t flags) {
    return (flags & RPC_FLAG_END_STREAM) != 0;
}

/**
 * @brief 设置或清除flags中的流结束标志
 * @param flags 原始flags字节
 * @param end_stream 是否设置流结束
 * @return 修改后的flags字节
 */
inline uint8_t rpc_set_end_stream_flag(uint8_t flags, bool end_stream) {
    if (end_stream) {
        return static_cast<uint8_t>(flags | RPC_FLAG_END_STREAM);
    }
    return static_cast<uint8_t>(flags & static_cast<uint8_t>(~RPC_FLAG_END_STREAM));
}

/**
 * @brief RPC错误码
 */
enum class RpcErrorCode : uint16_t {
    kOk = 0,                      ///< 成功
    kUnknownError = 1,           ///< 未知错误
    kServiceNotFound = 2,       ///< 服务未找到
    kMethodNotFound = 3,        ///< 方法未找到
    kInvalidRequest = 4,         ///< 无效请求
    kInvalidResponse = 5,        ///< 无效响应
    kRequestTimeout = 6,         ///< 超时
    kConnectionClosed = 7,       ///< 连接关闭
    kSerializationError = 8,     ///< 序列化错误
    kDeserializationError = 9,   ///< 反序列化错误
    kInternalError = 10,         ///< 内部错误
    kCancelled = 11,              ///< 调用取消
    kDeadlineExceeded = 12,      ///< 调用deadline超时
    kResourceExhausted = 13,     ///< 资源耗尽或限流前置拒绝
    kRateLimited = 14,           ///< 速率限制拒绝
    kCircuitOpen = 15,           ///< 熔断器打开
    kUnauthenticated = 16,        ///< 未认证
    kPermissionDenied = 17,      ///< 无权限
    kUnavailable = 18,            ///< 服务或连接暂不可用
};

/**
 * @brief 获取错误码描述
 * @param code 错误码
 * @return char* 指针
 */
inline const char* rpc_error_code_to_string(RpcErrorCode code) {
    switch (code) {
        case RpcErrorCode::kOk: return "OK";
        case RpcErrorCode::kUnknownError: return "Unknown error";
        case RpcErrorCode::kServiceNotFound: return "Service not found";
        case RpcErrorCode::kMethodNotFound: return "Method not found";
        case RpcErrorCode::kInvalidRequest: return "Invalid request";
        case RpcErrorCode::kInvalidResponse: return "Invalid response";
        case RpcErrorCode::kRequestTimeout: return "Request timeout";
        case RpcErrorCode::kConnectionClosed: return "Connection closed";
        case RpcErrorCode::kSerializationError: return "Serialization error";
        case RpcErrorCode::kDeserializationError: return "Deserialization error";
        case RpcErrorCode::kInternalError: return "Internal error";
        case RpcErrorCode::kCancelled: return "Cancelled";
        case RpcErrorCode::kDeadlineExceeded: return "Deadline exceeded";
        case RpcErrorCode::kResourceExhausted: return "Resource exhausted";
        case RpcErrorCode::kRateLimited: return "Rate limited";
        case RpcErrorCode::kCircuitOpen: return "Circuit open";
        case RpcErrorCode::kUnauthenticated: return "Unauthenticated";
        case RpcErrorCode::kPermissionDenied: return "Permission denied";
        case RpcErrorCode::kUnavailable: return "Unavailable";
        default: return "Unknown";
    }
}

/**
 * @brief RPC协议魔数
 */
inline constexpr uint32_t RPC_MAGIC = 0x47525043;  // "GRPC" in hex

/**
 * @brief RPC协议版本
 */
inline constexpr uint8_t RPC_VERSION = 0x01;

/**
 * @brief RPC消息头大小
 */
inline constexpr size_t RPC_HEADER_SIZE = 16;

/**
 * @brief RPC最大消息体大小 (16MB)
 */
inline constexpr size_t RPC_MAX_BODY_SIZE = 16 * 1024 * 1024;

} // namespace galay::rpc

#endif // GALAY_RPC_BASE_H
