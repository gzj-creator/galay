/**
 * @file connection.h
 * @brief Redis 同步 TCP 连接封装
 * @author galay-redis
 * @version 1.0.0
 *
 * @details 提供简单的 TCP 连接封装，用于同步 Redis 操作，
 *          包含连接建立、数据收发和 RESP 响应解析功能。
 */

#ifndef GALAY_REDIS_PROTOCOL_CONNECTION_H
#define GALAY_REDIS_PROTOCOL_CONNECTION_H

#include "redis_protocol.h"
#include "../base/redis_error.h"
#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace galay::redis::protocol
{
    /**
     * @brief 简单的 TCP 连接封装，用于同步 Redis 操作
     * @details 提供连接、发送、接收和执行命令的同步接口，并在多次 receive_reply 之间保留未消费的 TCP 字节。
     */
    class Connection
    {
    public:
        Connection();
    private:
        Connection(const Connection&) = delete;
        Connection& operator=(const Connection&) = delete;
    public:
        Connection(Connection&& other) noexcept;
        Connection& operator=(Connection&& other) noexcept;
        ~Connection();

        /**
         * @brief 连接到 Redis 服务器
         * @param host 服务器地址（支持 IPv4、IPv6、[IPv6]、localhost 与域名）
         * @param port 服务器端口
         * @param timeout_ms 连接及默认收发超时时间（毫秒），默认 5000
         * @param tcp_no_delay 是否为连接 socket 启用 TCP_NODELAY
         * @return 成功或错误
         */
        std::expected<void, RedisError> connect(const std::string& host,
                                                int port,
                                                uint32_t timeout_ms = 5000,
                                                bool tcp_no_delay = true);

        /**
         * @brief 配置已连接 socket 的发送与接收超时（毫秒）
         * @param send_timeout_ms 发送超时（0 表示保持不变）
         * @param recv_timeout_ms 接收超时（0 表示保持不变）
         * @return 成功或错误
         */
        std::expected<void, RedisError> set_io_timeouts(uint32_t send_timeout_ms,
                                                        uint32_t recv_timeout_ms);

        /**
         * @brief 断开连接并清理缓冲区与解析器状态
         */
        void disconnect() noexcept;

        /**
         * @brief 检查连接状态
         * @return 已连接返回 true
         */
        bool is_connected() const noexcept { return m_connected; }

        /**
         * @brief 检查本地接收缓冲或增量解析器中是否仍有未消费字节
         */
        bool has_buffered_data() const noexcept
        {
            return m_recv_offset < m_recv_size || m_parser.has_pending_state();
        }

        /**
         * @brief 发送数据
         * @param data 要发送的字符串数据
         * @return 成功或错误
         */
        std::expected<void, RedisError> send(std::string_view data);

        std::expected<void, RedisError> send(const std::string& data)
        {
            return send(std::string_view(data));
        }

        /**
         * @brief 接收并解析单个 Redis 响应帧（保留同一 TCP 读块中的后续帧）
         * @return 解析后的 RedisReply 或错误
         */
        std::expected<RedisReply, RedisError> receive_reply();

        /**
         * @brief 发送命令并接收响应（便捷方法）
         * @param encoded_command 已编码的命令字符串
         * @return 解析后的 RedisReply 或错误
         */
        std::expected<RedisReply, RedisError> execute(const std::string& encoded_command);

    private:
        std::vector<char> m_recv_buffer;    ///< 持久接收缓冲区（保留跨帧未读字节）
        size_t m_recv_offset = 0;           ///< 当前未消费字节起始偏移
        size_t m_recv_size = 0;             ///< 当前缓冲区有效字节末尾偏移
        int m_socket_fd;                    ///< 套接字文件描述符
        bool m_connected;                   ///< 连接状态
        RespParser m_parser;                ///< 增量 RESP 协议解析器
        static constexpr size_t BUFFER_SIZE = 16384; ///< 单次 recv 缓冲区大小
    };
}

#endif
