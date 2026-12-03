/**
 * @file redis_error.h
 * @brief Redis 错误类型定义
 * @author galay-redis
 * @version 1.0.0
 *
 * @details 定义 Redis 操作中所有可能的错误码和错误类，
 *          用于 std::expected 返回值中的错误传递。
 */

#ifndef GALAY_REDIS_ERROR_H
#define GALAY_REDIS_ERROR_H

#include "../../galay-kernel/common/error.h"
#ifdef GALAY_SSL_FEATURE_ENABLED
#include "../../galay-ssl/common/error.h"
#endif
#include <string>

namespace galay::redis
{
    /**
     * @brief Redis 错误类型枚举
     */
    enum class RedisErrorType
    {
        kSuccess,                    ///< 成功
        kUrlInvalid,          ///< URL 无效（不符合正则）
        kHostInvalid,         ///< 主机地址无效
        kPortInvalid,         ///< 端口无效
        kDbIndexInvalid,     ///< 数据库索引无效
        kAddressTypeInvalid, ///< 地址类型无效
        kVersionInvalid,      ///< RESP 协议版本无效
        kConnection,           ///< 连接错误
        kFreeRedisObj,        ///< 释放 redisContext 对象失败

        kCommand,              ///< 命令执行错误
        kTimeout,              ///< 超时错误
        kAuth,                 ///< 认证错误
        kInvalid,              ///< 参数无效错误
        kUnknown,              ///< 未知错误
        kParse,                ///< 协议解析错误
        kSend,                 ///< 发送数据错误
        kRecv,                 ///< 接收数据错误
        kBufferOverflow,      ///< 缓冲区溢出
        kNetwork,              ///< 网络错误
        kConnectionClosed,          ///< 连接已关闭
        kInternal,             ///< 内部错误
    };

    // 为了兼容性，提供别名
    using RedisErrorCode = RedisErrorType; ///< 错误码类型别名

    // 便捷的错误码常量
    inline constexpr RedisErrorType NetworkError = RedisErrorType::kNetwork;           ///< 网络错误常量
    inline constexpr RedisErrorType ConnectionClosed = RedisErrorType::kConnectionClosed;   ///< 连接关闭常量


    /**
     * @brief Redis 错误类
     * @details 封装 Redis 错误类型和附加消息，支持从 IO 错误转换
     */
    class RedisError
    {
    public:
        /**
         * @brief 从错误类型构造
         * @param type 错误类型
         */
        RedisError(RedisErrorType type);

        /**
         * @brief 从错误类型和附加消息构造
         * @param type 错误类型
         * @param extra_msg 附加错误消息
         */
        RedisError(RedisErrorType type, std::string extra_msg);

        /**
         * @brief 从 IO 错误构造
         * @param io_error 内核 IO 错误
         */
        RedisError(const galay::kernel::IOError& io_error);

#ifdef GALAY_SSL_FEATURE_ENABLED
        /**
         * @brief 从 SSL 错误构造 Redis 错误
         * @param ssl_error galay-ssl 返回的 SSL 错误
         */
        RedisError(const galay::ssl::SslError& ssl_error);
#endif

        /**
         * @brief 获取错误类型
         * @return 错误类型枚举值
         */
        RedisErrorType type() const;

        /**
         * @brief 获取错误描述消息
         * @return 错误描述字符串
         */
        std::string message() const;

    private:
        std::string m_extra_msg;   ///< 附加错误消息
        RedisErrorType m_type;     ///< 错误类型
    };

}
#endif
