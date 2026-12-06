/**
 * @file client.h
 * @brief Redis 异步客户端核心实现
 * @author galay-redis
 * @version 1.0.0
 *
 * @details 提供 Redis/Rediss 异步客户端与构建器；命令交换和连接状态机等待体
 *          分离在 details/awaitable.h，并由单一实现单元包含 awaitable.inl。
 */

#ifndef GALAY_REDIS_ASYNC_CLIENT_H
#define GALAY_REDIS_ASYNC_CLIENT_H

#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-kernel/core/io_scheduler.hpp"
#include "../../galay-kernel/core/task.h"
#include "../../galay-kernel/core/timeout.hpp"
#include "../../galay-kernel/common/host.hpp"
#include "../../galay-kernel/common/error.h"
#include "../../galay-utils/buffer/ring_buffer.hpp"
#ifdef GALAY_SSL_FEATURE_ENABLED
#include "../../galay-utils/buffer/bytes.hpp"
#include "../../galay-ssl/async/ssl_await.h"
#include "../../galay-ssl/async/ssl_socket.h"
#endif
#include <concepts>
#include <functional>
#include <memory>
#include <string>
#include <expected>
#include <optional>
#include <vector>
#include <coroutine>
#include <utility>
#include <span>
#include <array>
#include <string_view>
#include <sys/uio.h>
#include "../base/redis_error.h"
#include "../base/redis_log.h"
#include "../base/redis_value.h"
#include "../protoc/redis_protocol.h"
#include "../protoc/builder.h"
#include "../base/redis_config.h"

namespace galay::redis
{
    using galay::async::AsyncTcpSocket;
    using galay::kernel::IOScheduler;
    using galay::kernel::Host;
    using galay::kernel::IOError;
    using galay::kernel::IPType;
    using galay::kernel::Task;
    using galay::kernel::TaskRef;


    // 类型别名
    using RedisResult = std::expected<std::vector<RedisValue>, RedisError>; ///< Redis 命令结果类型
    using RedisVoidResult = std::expected<void, RedisError>;               ///< Redis 无返回值结果类型

    /**
     * @brief 零拷贝借用命令包
     * @details 内部快速路径数据包，用于可信调用者的零拷贝发送。
     *          encoded 字符串必须在整个 co_await 期间保持有效，禁止传递临时对象。
     */
    class RedisBorrowedCommand
    {
    public:
        /**
         * @brief 从 const 字符串引用构造借用命令
         * @param encoded 已编码的 RESP 命令字符串
         * @param expected_replies 期望的回复数量
         */
        explicit RedisBorrowedCommand(const std::string& encoded,
                                      size_t expected_replies = 1) noexcept
            : m_encoded(encoded)
            , m_expected_replies(expected_replies)
        {
        }

        RedisBorrowedCommand(std::string&&, size_t = 1) = delete;       ///< 禁止右值构造
        RedisBorrowedCommand(std::string_view, size_t = 1) = delete;    ///< 禁止 string_view 构造

        /**
         * @brief 获取编码后的命令视图
         * @return 处理后的 std::string_view 结果
         */
        [[nodiscard]] std::string_view encoded() const noexcept { return m_encoded; }
        /**
         * @brief 获取期望回复数量
         * @return size_t 操作结果
         */
        [[nodiscard]] size_t expected_replies() const noexcept { return m_expected_replies; }

    private:
        std::string_view m_encoded;          ///< 编码后的命令视图
        size_t m_expected_replies = 1;       ///< 期望的回复数量
    };

    /**
     * @brief Redis 连接选项
     * @details 包含认证和数据库选择等连接参数
     */
    struct RedisConnectOptions
    {
        std::string username;     ///< 认证用户名
        std::string password;     ///< 认证密码
        int32_t db_index = 0;     ///< 数据库索引
        int version = 2;          ///< RESP 协议版本（2 或 3）
    };

#ifdef GALAY_SSL_FEATURE_ENABLED
    /**
     * @brief Rediss（TLS）客户端配置
     * @details 包含 TLS 证书验证相关参数
     */
    struct RedissClientConfig
    {
        std::string ca_path;       ///< CA 证书路径
        std::string server_name;   ///< SNI 服务器名称
        int verify_depth = 4;      ///< 证书链验证深度
        bool verify_peer = false;  ///< 是否验证对端证书
    };
#endif

    // 前向声明
    template<galay::utils::RingBufferBackendStrategy Strategy = galay::utils::RingBufferBackendStrategy::Vector>
    class RedisClient;
#ifdef GALAY_SSL_FEATURE_ENABLED
    class RedissClient;

    namespace detail
    {
        struct RedissClientImpl;
    }
#endif

    /**
     * @brief Redis 客户端构建器
     * @details 使用建造者模式逐步配置并构建 RedisClient 实例
     */
    class RedisClientBuilder
    {
    public:
        /**
         * @brief 设置 IO 调度器
         * @param scheduler IO 调度器指针
         * @return 构建器引用，支持链式调用
         */
        RedisClientBuilder& scheduler(IOScheduler* scheduler)
        {
            m_scheduler = scheduler;
            return *this;
        }

        /**
         * @brief 设置异步配置
         * @param config 异步 Redis 配置
         * @return 构建器引用
         */
        RedisClientBuilder& config(AsyncRedisConfig config)
        {
            m_config = std::move(config);
            return *this;
        }

        /**
         * @brief 设置发送超时
         * @param timeout 发送超时时间
         * @return 构建器引用
         */
        RedisClientBuilder& send_timeout(std::chrono::milliseconds timeout)
        {
            m_config.send_timeout = timeout;
            return *this;
        }

        /**
         * @brief 设置接收超时
         * @param timeout 接收超时时间
         * @return 构建器引用
         */
        RedisClientBuilder& recv_timeout(std::chrono::milliseconds timeout)
        {
            m_config.recv_timeout = timeout;
            return *this;
        }

        /**
         * @brief 设置缓冲区大小
         * @param size 缓冲区大小（字节）
         * @return 构建器引用
         */
        RedisClientBuilder& buffer_size(size_t size)
        {
            m_config.buffer_size = size;
            return *this;
        }

        /**
         * @brief 设置连接 socket 是否启用 TCP_NODELAY
         * @param enabled 是否启用
         * @return 构建器引用
         */
        RedisClientBuilder& tcp_no_delay(bool enabled)
        {
            m_config.tcp_no_delay = enabled;
            return *this;
        }

        /**
         * @brief 构建 RedisClient 实例
         * @return 配置完成的 RedisClient
         */
        RedisClient<> build() const;

        /**
         * @brief 获取当前构建的配置
         * @return 异步 Redis 配置
         */
        AsyncRedisConfig build_config() const
        {
            return m_config;
        }

    private:
        IOScheduler* m_scheduler = nullptr;                                     ///< IO 调度器
        AsyncRedisConfig m_config = AsyncRedisConfig::no_timeout();              ///< 异步配置
    };

#ifdef GALAY_SSL_FEATURE_ENABLED
    /**
     * @brief Rediss（TLS）客户端构建器
     * @details 使用建造者模式逐步配置并构建 RedissClient 实例，
     *          在 RedisClientBuilder 的基础上增加了 TLS 相关配置
     */
    class RedissClientBuilder
    {
    public:
        /**
         * @brief 设置 IO 调度器
         * @param scheduler IO 调度器指针
         * @return 构建器引用
         */
        RedissClientBuilder& scheduler(IOScheduler* scheduler)
        {
            m_scheduler = scheduler;
            return *this;
        }

        /**
         * @brief 设置异步配置
         * @param config 异步 Redis 配置
         * @return 构建器引用
         */
        RedissClientBuilder& config(AsyncRedisConfig config)
        {
            m_config = std::move(config);
            return *this;
        }

        /**
         * @brief 设置 TLS 配置
         * @param config Rediss TLS 配置
         * @return 构建器引用
         */
        RedissClientBuilder& tls_config(RedissClientConfig config)
        {
            m_tls_config = std::move(config);
            return *this;
        }

        /**
         * @brief 设置发送超时
         * @param timeout 发送超时时间
         * @return 构建器引用
         */
        RedissClientBuilder& send_timeout(std::chrono::milliseconds timeout)
        {
            m_config.send_timeout = timeout;
            return *this;
        }

        /**
         * @brief 设置接收超时
         * @param timeout 接收超时时间
         * @return 构建器引用
         */
        RedissClientBuilder& recv_timeout(std::chrono::milliseconds timeout)
        {
            m_config.recv_timeout = timeout;
            return *this;
        }

        /**
         * @brief 设置缓冲区大小
         * @param size 缓冲区大小（字节）
         * @return 构建器引用
         */
        RedissClientBuilder& buffer_size(size_t size)
        {
            m_config.buffer_size = size;
            return *this;
        }

        /**
         * @brief 设置底层 TCP socket 是否启用 TCP_NODELAY
         * @param enabled 是否启用
         * @return 构建器引用
         */
        RedissClientBuilder& tcp_no_delay(bool enabled)
        {
            m_config.tcp_no_delay = enabled;
            return *this;
        }

        /**
         * @brief 设置 CA 证书路径
         * @param path CA 证书文件路径
         * @return 构建器引用
         */
        RedissClientBuilder& ca_path(std::string path)
        {
            m_tls_config.ca_path = std::move(path);
            return *this;
        }

        /**
         * @brief 设置是否验证对端证书
         * @param verify_peer 是否验证
         * @return 构建器引用
         */
        RedissClientBuilder& verify_peer(bool verify_peer)
        {
            m_tls_config.verify_peer = verify_peer;
            return *this;
        }

        /**
         * @brief 设置证书链验证深度
         * @param verify_depth 验证深度
         * @return 构建器引用
         */
        RedissClientBuilder& verify_depth(int verify_depth)
        {
            m_tls_config.verify_depth = verify_depth;
            return *this;
        }

        /**
         * @brief 设置 SNI 服务器名称
         * @param server_name 服务器名称
         * @return 构建器引用
         */
        RedissClientBuilder& server_name(std::string server_name)
        {
            m_tls_config.server_name = std::move(server_name);
            return *this;
        }

        /**
         * @brief 构建 RedissClient 实例
         * @return 配置完成的 RedissClient
         */
        RedissClient build() const;

        /**
         * @brief 获取当前构建的配置
         * @return 异步 Redis 配置
         */
        AsyncRedisConfig build_config() const
        {
            return m_config;
        }

        /**
         * @brief 获取当前构建的 TLS 配置
         * @return Rediss TLS 配置
         */
        RedissClientConfig build_tls_config() const
        {
            return m_tls_config;
        }

    private:
        IOScheduler* m_scheduler = nullptr;                                     ///< IO 调度器
        AsyncRedisConfig m_config = AsyncRedisConfig::no_timeout();              ///< 异步配置
        RedissClientConfig m_tls_config;                                        ///< TLS 配置
    };
#endif

#include "../details/awaitable.h"

    /**
     * @brief Redis客户端类
     * @details 提供异步Redis客户端功能，采用Awaitable模式
     */
    template<galay::utils::RingBufferBackendStrategy Strategy>
    class RedisClient
    {
    public:
        RedisClient(IOScheduler* scheduler,
                    AsyncRedisConfig config = AsyncRedisConfig::no_timeout());

        /**
         * @brief 移动构造函数
         * @param other 源对象
         * @warning 不要在操作进行中移动 RedisClient
         * @warning 确保所有 awaitable 都处于 Invalid 状态
         */
        RedisClient(RedisClient&& other) noexcept;

        /**
         * @brief 移动赋值运算符
         * @param other 源对象
         * @return RedisClient& 引用
         * @warning 不要在操作进行中移动 RedisClient
         * @warning 确保所有 awaitable 都处于 Invalid 状态
         */
        RedisClient& operator=(RedisClient&& other) noexcept;

        // 禁止拷贝
        RedisClient(const RedisClient&) = delete;
        RedisClient& operator=(const RedisClient&) = delete;

        // ======================== 连接方法 ========================

        /**
         * @brief 通过 URL 连接到 Redis 服务器
         * @param url Redis 连接 URL
         * @return RedisConnectOperation 连接操作
         */
        RedisConnectOperationFor<Strategy> connect(const std::string& url);

        /**
         * @brief 连接到指定地址的 Redis 服务器
         * @param ip 服务器 IP 地址
         * @param port 服务器端口
         * @param options 连接选项（认证、数据库等）
         * @return RedisConnectOperation 连接操作
         */
        RedisConnectOperationFor<Strategy> connect(const std::string& ip,
                                                   int32_t port,
                                                   RedisConnectOptions options = {});

        // ======================== 命令执行 ========================

        /**
         * @brief 执行单条 Redis 命令
         * @param command_packet 已编码的命令包
         * @return 命令交换操作等待体
         */
        RedisExchangeOperationFor<Strategy> command(RedisEncodedCommand command_packet);

        /**
         * @brief 零拷贝执行单条 Redis 命令
         * @param packet 借用命令包，必须在整个 co_await 期间保持有效
         * @return 命令交换操作等待体
         */
        RedisExchangeOperationFor<Strategy> command_borrowed(const RedisBorrowedCommand& packet);
        /**
         * @brief 禁止右值
         * @param packet 数据包
         * @return 该操作已禁用，不可调用
         */
        RedisExchangeOperationFor<Strategy> command_borrowed(RedisBorrowedCommand&& packet) = delete;

        /**
         * @brief 仅接收指定数量的回复（不发送命令）
         * @param expected_replies 期望的回复数量
         * @return 命令交换操作等待体
         */
        RedisExchangeOperationFor<Strategy> receive(size_t expected_replies = 1);

        // ======================== Pipeline批量操作 ========================

        /**
         * @brief 批量执行多条 Redis 命令（Pipeline）
         * @param commands 命令视图数组
         * @return 命令交换操作等待体
         */
        RedisExchangeOperationFor<Strategy> batch(std::span<const RedisCommandView> commands);

        /**
         * @brief 零拷贝批量执行预编码的 Pipeline
         * @param encoded 已编码的 Pipeline 数据
         * @param expected_replies 期望的回复数量
         * @return 命令交换操作等待体
         */
        RedisExchangeOperationFor<Strategy> batch_borrowed(const std::string& encoded, size_t expected_replies);
        /**
         * @brief 禁止右值
         * @param encoded 已编码数据
         * @param expected_replies 预期响应数量
         * @return 该操作已禁用，不可调用
         */
        RedisExchangeOperationFor<Strategy> batch_borrowed(std::string&& encoded, size_t expected_replies) = delete;
        RedisExchangeOperationFor<Strategy> make_error_exchange(RedisError error);

        // ======================== 连接管理 ========================

        /**
         * @brief 获取底层 TCP 套接字
         * @return AsyncTcpSocket& 引用
         */
        AsyncTcpSocket& socket() { return m_socket; }
        /**
         * @brief 获取 RESP 解析器
         * @return protocol::RespParser& 引用
         */
        protocol::RespParser& parser() { return m_parser; }
        /**
         * @brief 获取接收环形缓冲区
         * @return galay::utils::RingBuffer<Strategy, std::dynamic_extent>& 引用
         */
        galay::utils::RingBuffer<Strategy, std::dynamic_extent>& ring_buffer() { return m_ring_buffer; }
        /**
         * @brief 获取接收环形缓冲区
         * @return const galay::utils::RingBuffer<Strategy, std::dynamic_extent>& 引用
         */
        const galay::utils::RingBuffer<Strategy, std::dynamic_extent>& ring_buffer() const { return m_ring_buffer; }
        /**
         * @brief 获取可复用的跨边界拼接解析缓冲
         * @return std::string& 引用
         */
        std::string& parse_buffer() noexcept { return m_parse_buffer; }
        /**
         * @brief 获取异步配置
         * @return const AsyncRedisConfig& 引用
         */
        const AsyncRedisConfig& async_config() const { return m_config; }
        using PushHandler = std::function<void(RedisValue)>;

        void set_push_handler(PushHandler handler) { m_push_handler = std::move(handler); }
        [[nodiscard]] const PushHandler& push_handler() const noexcept { return m_push_handler; }

        /**
         * @brief 设置关闭状态
         * @param closed 是否已关闭
         * @return 无返回值
         */
        void set_closed(bool closed)
        {
            m_is_closed = closed;
            if (closed) {
                m_is_connected = false;
                m_ring_buffer.clear();
                m_parse_buffer.clear();
            }
        }

        void set_connected(bool connected) noexcept { m_is_connected = connected; }
        [[nodiscard]] bool is_connected() const noexcept { return m_is_connected && !m_is_closed; }

        /**
         * @brief 关闭连接
         * @return 关闭操作等待体
         */
        auto close() {
            m_is_closed = true;
            m_is_connected = false;
            m_ring_buffer.clear();
            m_parse_buffer.clear();
            return m_socket.close();
        }

        /**
         * @brief 检查连接是否已关闭
         * @return 满足所检查条件时返回 true，否则返回 false
         */
        bool is_closed() const { return m_is_closed; }

        ~RedisClient() = default;

    private:
        // 成员变量
        AsyncTcpSocket m_socket;                                   ///< TCP 套接字
        AsyncRedisConfig m_config;                            ///< 异步配置
        galay::utils::RingBuffer<Strategy, std::dynamic_extent> m_ring_buffer; ///< 接收环形缓冲区
        std::string m_parse_buffer;                           ///< 可复用的解析拼接缓冲区
        PushHandler m_push_handler;                           ///< RESP3 主动推送回调
        IOScheduler* m_scheduler;                             ///< IO 调度器
        IPType m_socket_ip_type = IPType::IPV4;               ///< 当前套接字地址族
        bool m_socket_used = false;                           ///< 当前套接字是否已发起过连接
        bool m_is_connected = false;                          ///< 是否已完成建连握手
        bool m_is_closed = false;                             ///< 连接关闭标志
        protocol::RespParser m_parser;                        ///< RESP 协议解析器
    };

#ifdef GALAY_SSL_FEATURE_ENABLED
    /**
     * @brief Rediss（TLS）客户端类
     * @details 提供基于 TLS 加密的异步 Redis 客户端功能，采用 Pimpl 模式隐藏实现细节
     */
    class RedissClient
    {
    public:
        /**
         * @brief 构造 RedissClient
         * @param scheduler IO 调度器
         * @param config 异步 Redis 配置
         * @param tls_config TLS 配置
         */
        RedissClient(IOScheduler* scheduler,
                     AsyncRedisConfig config = AsyncRedisConfig::no_timeout(),
                     RedissClientConfig tls_config = {});
        /**
         * @brief 移动构造
         * @param other 源对象
         */
        RedissClient(RedissClient&& other) noexcept;
        /**
         * @brief 移动赋值
         * @param other 源对象
         * @return 当前对象引用
         */
        RedissClient& operator=(RedissClient&& other) noexcept;
        RedissClient(const RedissClient&) = delete;                           ///< 禁止拷贝
        /**
         * @brief 禁止拷贝赋值
         * @return 该操作已禁用，不可调用
         */
        RedissClient& operator=(const RedissClient&) = delete;
        ~RedissClient();

        /**
         * @brief 通过 URL 连接到 Redis 服务器
         * @param url Redis 连接 URL
         * @return 连接操作等待体
         */
        detail::RedissConnectOperation connect(const std::string& url);

        /**
         * @brief 连接到指定地址的 Redis 服务器
         * @param ip 服务器 IP 地址
         * @param port 服务器端口
         * @param options 连接选项
         * @return 连接操作等待体
         */
        detail::RedissConnectOperation connect(const std::string& ip,
                                              int32_t port,
                                              RedisConnectOptions options = {});

        /**
         * @brief 执行单条 Redis 命令
         * @param command_packet 已编码的命令
         * @return 命令交换操作等待体
         */
        detail::RedissExchangeOperation command(RedisEncodedCommand command_packet);

        /**
         * @brief 仅接收指定数量的回复
         * @param expected_replies 期望的回复数量
         * @return 命令交换操作等待体
         */
        detail::RedissExchangeOperation receive(size_t expected_replies = 1);

        /**
         * @brief 批量执行多条 Redis 命令
         * @param commands 命令视图数组
         * @return 命令交换操作等待体
         */
        detail::RedissExchangeOperation batch(std::span<const RedisCommandView> commands);
        detail::RedissExchangeOperation make_error_exchange(RedisError error);
        void set_push_handler(std::function<void(RedisValue)> handler);
        [[nodiscard]] bool is_connected() const;

        /**
         * @brief 获取异步配置
         * @return const AsyncRedisConfig& 引用
         */
        const AsyncRedisConfig& async_config() const;
        /**
         * @brief 获取 TLS 配置
         * @return const RedissClientConfig& 引用
         */
        const RedissClientConfig& tls_config() const;
        /**
         * @brief 检查连接是否已关闭
         * @return 满足所检查条件时返回 true，否则返回 false
         */
        bool is_closed() const;
        /**
         * @brief 设置关闭状态
         * @param closed 是否已关闭
         * @return 无返回值
         */
        void set_closed(bool closed);
        /**
         * @brief 关闭连接
         * @return galay::kernel::CloseAwaitable 等待体，通过 co_await 执行并取得操作结果
         */
        galay::kernel::CloseAwaitable close();

    private:
        std::unique_ptr<detail::RedissClientImpl> m_impl; ///< Pimpl 实现指针
    };
#endif

    inline galay::redis::RedisClient<> galay::redis::RedisClientBuilder::build() const
    {
        return RedisClient<>(m_scheduler, m_config);
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    inline galay::redis::RedissClient galay::redis::RedissClientBuilder::build() const
    {
        return RedissClient(m_scheduler, m_config, m_tls_config);
    }
#endif

}

#endif // GALAY_REDIS_ASYNC_CLIENT_H
