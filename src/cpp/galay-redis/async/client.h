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
#include "../../galay-kernel/async/async_waiter.h"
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
#include <array>
#include <atomic>
#include <concepts>
#include <coroutine>
#include <expected>
#include <functional>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/uio.h>
#include <unordered_set>
#include <utility>
#include <vector>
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
                                      size_t expected_replies = 1,
                                      uint8_t state_flags = 0) noexcept
            : m_encoded(encoded)
            , m_expected_replies(expected_replies)
            , m_state_flags(state_flags)
        {
        }

        explicit RedisBorrowedCommand(const RedisEncodedCommand& cmd) noexcept
            : m_encoded(cmd.encoded)
            , m_expected_replies(cmd.expected_replies)
            , m_state_flags(cmd.state_flags)
        {
        }

        RedisBorrowedCommand(std::string&&, size_t = 1, uint8_t = 0) = delete;       ///< 禁止右值构造
        RedisBorrowedCommand(std::string_view, size_t = 1, uint8_t = 0) = delete;    ///< 禁止 string_view 构造
        RedisBorrowedCommand(RedisEncodedCommand&&) = delete;                        ///< 禁止临时包借用

        [[nodiscard]] std::string_view encoded() const noexcept { return m_encoded; }
        [[nodiscard]] size_t expected_replies() const noexcept { return m_expected_replies; }
        [[nodiscard]] uint8_t state_flags() const noexcept { return m_state_flags; }

    private:
        std::string_view m_encoded;          ///< 编码后的命令视图
        size_t m_expected_replies = 1;       ///< 期望的回复数量
        uint8_t m_state_flags = 0;           ///< 构建期预计算的状态特征位
    };

    /**
     * @brief Redis 连接选项
     * @details 包含认证和数据库选择等连接参数
     */
    struct RedisConnectOptions
    {
        std::string username;     ///< 认证用户名
        std::string password;     ///< 认证密码
        std::string client_name;  ///< 客户端连接名称（HELLO SETNAME / CLIENT SETNAME）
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
    class RedisClient;
    using RedisRingBuffer =
        galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>;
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
        RedisClientBuilder& scheduler(IOScheduler* scheduler)
        {
            m_scheduler = scheduler;
            return *this;
        }

        RedisClientBuilder& config(AsyncRedisConfig config)
        {
            m_config = std::move(config);
            return *this;
        }

        RedisClientBuilder& send_timeout(std::chrono::milliseconds timeout)
        {
            m_config.send_timeout = timeout;
            return *this;
        }

        RedisClientBuilder& recv_timeout(std::chrono::milliseconds timeout)
        {
            m_config.recv_timeout = timeout;
            return *this;
        }

        RedisClientBuilder& buffer_size(size_t size)
        {
            m_config.buffer_size = size;
            return *this;
        }

        RedisClientBuilder& tcp_no_delay(bool enabled)
        {
            m_config.tcp_no_delay = enabled;
            return *this;
        }

        RedisClient build() const;

        AsyncRedisConfig build_config() const
        {
            return m_config;
        }

    private:
        IOScheduler* m_scheduler = nullptr;
        AsyncRedisConfig m_config = AsyncRedisConfig::no_timeout();
    };

#ifdef GALAY_SSL_FEATURE_ENABLED
    /**
     * @brief Rediss（TLS）客户端构建器
     */
    class RedissClientBuilder
    {
    public:
        RedissClientBuilder& scheduler(IOScheduler* scheduler)
        {
            m_scheduler = scheduler;
            return *this;
        }

        RedissClientBuilder& config(AsyncRedisConfig config)
        {
            m_config = std::move(config);
            return *this;
        }

        RedissClientBuilder& tls_config(RedissClientConfig config)
        {
            m_tls_config = std::move(config);
            return *this;
        }

        RedissClientBuilder& send_timeout(std::chrono::milliseconds timeout)
        {
            m_config.send_timeout = timeout;
            return *this;
        }

        RedissClientBuilder& recv_timeout(std::chrono::milliseconds timeout)
        {
            m_config.recv_timeout = timeout;
            return *this;
        }

        RedissClientBuilder& buffer_size(size_t size)
        {
            m_config.buffer_size = size;
            return *this;
        }

        RedissClientBuilder& tcp_no_delay(bool enabled)
        {
            m_config.tcp_no_delay = enabled;
            return *this;
        }

        RedissClientBuilder& ca_path(std::string path)
        {
            m_tls_config.ca_path = std::move(path);
            return *this;
        }

        RedissClientBuilder& verify_peer(bool verify_peer)
        {
            m_tls_config.verify_peer = verify_peer;
            return *this;
        }

        RedissClientBuilder& verify_depth(int verify_depth)
        {
            m_tls_config.verify_depth = verify_depth;
            return *this;
        }

        RedissClientBuilder& server_name(std::string server_name)
        {
            m_tls_config.server_name = std::move(server_name);
            return *this;
        }

        RedissClient build() const;

        AsyncRedisConfig build_config() const
        {
            return m_config;
        }

        RedissClientConfig build_tls_config() const
        {
            return m_tls_config;
        }

    private:
        IOScheduler* m_scheduler = nullptr;
        AsyncRedisConfig m_config = AsyncRedisConfig::no_timeout();
        RedissClientConfig m_tls_config;
    };
#endif

#include "../details/awaitable.h"

    namespace detail
    {
        inline std::shared_ptr<galay::kernel::AsyncWaiter<std::expected<void, IOError>>>
        create_close_waiter() noexcept
        {
            using Waiter = galay::kernel::AsyncWaiter<std::expected<void, IOError>>;
            return std::shared_ptr<Waiter>(new (std::nothrow) Waiter());
        }

        template<typename ClientT>
        class RedisClientCloseAwaitable
            : public galay::kernel::TimeoutMethods<RedisClientCloseAwaitable<ClientT>>
        {
        public:
            using CloseResult = std::expected<void, IOError>;

            explicit RedisClientCloseAwaitable(ClientT* client) noexcept
                : m_client(client)
            {
            }

            RedisClientCloseAwaitable(const RedisClientCloseAwaitable&) = delete;
            RedisClientCloseAwaitable& operator=(const RedisClientCloseAwaitable&) = delete;

            RedisClientCloseAwaitable(RedisClientCloseAwaitable&& other) noexcept
                : m_client(std::exchange(other.m_client, nullptr))
                , m_waiter(std::move(other.m_waiter))
                , m_waitable(std::move(other.m_waitable))
                , m_timeout_timer(std::move(other.m_timeout_timer))
                , m_result(std::move(other.m_result))
                , m_timed_out(std::exchange(other.m_timed_out, false))
            {
            }

            RedisClientCloseAwaitable& operator=(RedisClientCloseAwaitable&& other) noexcept
            {
                if (this != &other) {
                    m_client = std::exchange(other.m_client, nullptr);
                    m_waiter = std::move(other.m_waiter);
                    m_waitable = std::move(other.m_waitable);
                    m_timeout_timer = std::move(other.m_timeout_timer);
                    m_result = std::move(other.m_result);
                    m_timed_out = std::exchange(other.m_timed_out, false);
                }
                return *this;
            }

            ~RedisClientCloseAwaitable() noexcept = default;

            bool await_ready() const noexcept { return m_timed_out; }

            template <typename Promise>
            bool await_suspend(std::coroutine_handle<Promise> handle) noexcept
            {
                if (m_timed_out) {
                    m_timeout_timer.reset();
                    m_result = std::unexpected(IOError(galay::kernel::kTimeout, 0));
                    return false;
                }
                if (m_client == nullptr) {
                    if (m_timeout_timer != nullptr) {
                        (void)m_timeout_timer->try_complete_operation();
                        m_timeout_timer.reset();
                    }
                    m_result = std::unexpected(IOError(galay::kernel::kClosed, 0));
                    return false;
                }

                IOScheduler* owner = m_client->resolve_owner_scheduler();
                auto* cur = galay::kernel::detail::current_scheduler();
                if (owner != nullptr &&
                    cur == static_cast<const galay::kernel::Scheduler*>(owner)) {
                    m_result = m_client->close_on_owner(owner);
                    if (m_timeout_timer != nullptr) {
                        (void)m_timeout_timer->try_complete_operation();
                        m_timeout_timer.reset();
                    }
                    return false;
                }
                if (owner == nullptr) {
                    if (cur != nullptr && cur->type() == galay::kernel::kIOScheduler) {
                        m_result = m_client->close_on_owner(static_cast<IOScheduler*>(cur));
                    } else {
                        m_result = m_client->close_inline_stopped();
                    }
                    if (m_timeout_timer != nullptr) {
                        (void)m_timeout_timer->try_complete_operation();
                        m_timeout_timer.reset();
                    }
                    return false;
                }

                m_waiter = create_close_waiter();
                auto close_on_owner_task =
                    [](ClientT* client,
                       IOScheduler* target,
                       std::shared_ptr<Waiter> waiter) -> galay::kernel::Task<void> {
                    auto res = client->close_on_owner(target);
                    (void)waiter->notify(std::move(res));
                    co_return;
                };
                if (m_waiter == nullptr ||
                    !owner->schedule_resume(
                        galay::kernel::detail::TaskAccess::detach_task(
                            close_on_owner_task(m_client, owner, m_waiter)))) {
                    m_waiter.reset();
                    m_result = m_client->close_inline_stopped();
                    if (m_timeout_timer != nullptr) {
                        (void)m_timeout_timer->try_complete_operation();
                        m_timeout_timer.reset();
                    }
                    return false;
                }

                m_waitable.emplace(m_waiter->wait());
                if (m_timeout_timer != nullptr) {
                    m_waitable->bind_timeout_timer(m_timeout_timer);
                    m_timeout_timer.reset();
                }
                return m_waitable->await_suspend(handle);
            }

            CloseResult await_resume() noexcept
            {
                m_timeout_timer.reset();
                if (m_timed_out) {
                    return std::unexpected(IOError(galay::kernel::kTimeout, 0));
                }
                if (m_waitable.has_value()) {
                    auto outer = m_waitable->await_resume();
                    if (!outer.has_value()) {
                        return std::unexpected(outer.error());
                    }
                    return std::move(*outer);
                }
                return std::move(m_result);
            }

            void bind_timeout_timer(const galay::kernel::TimeoutTimer::ptr& timer) noexcept
            {
                m_timeout_timer = timer;
            }

            void mark_timeout() noexcept
            {
                m_timed_out = true;
                m_timeout_timer.reset();
                if (m_waitable.has_value()) {
                    m_waitable->mark_timeout();
                }
            }

        private:
            using Waiter = galay::kernel::AsyncWaiter<CloseResult>;
            using Waitable = galay::kernel::AsyncWaiterAwaitable<CloseResult>;

            ClientT* m_client = nullptr;
            std::shared_ptr<Waiter> m_waiter;
            std::optional<Waitable> m_waitable;
            galay::kernel::TimeoutTimer::ptr m_timeout_timer{};
            CloseResult m_result{};
            bool m_timed_out = false;
        };
    } // namespace detail

    /**
     * @brief Redis客户端类
     * @details 提供异步Redis客户端功能，采用Awaitable模式
     */
    class RedisClient
    {
    public:
        using RingBufferType = RedisRingBuffer;

        RedisClient(IOScheduler* scheduler,
                    AsyncRedisConfig config = AsyncRedisConfig::no_timeout());

        RedisClient(RedisClient&& other) noexcept;
        RedisClient& operator=(RedisClient&& other) noexcept;

        // 禁止拷贝
        RedisClient(const RedisClient&) = delete;
        RedisClient& operator=(const RedisClient&) = delete;

        // ======================== 连接方法 ========================

        RedisConnectOperation connect(const std::string& url);

        RedisConnectOperation connect(const std::string& ip,
                                      int32_t port,
                                      RedisConnectOptions options = {});

        // ======================== 命令执行 ========================

        RedisExchangeOperation command(RedisEncodedCommand command_packet);
        RedisBufferExchangeOperation command(RedisEncodedCommand command_packet,
                                             std::vector<RedisValue>& out);

        RedisExchangeOperation command(const RedisBorrowedCommand& packet);
        RedisExchangeOperation command(RedisBorrowedCommand&& packet) = delete;
        RedisBufferExchangeOperation command(const RedisBorrowedCommand& packet,
                                             std::vector<RedisValue>& out);
        RedisBufferExchangeOperation command(RedisBorrowedCommand&& packet,
                                             std::vector<RedisValue>& out) = delete;

        RedisExchangeOperation receive(size_t expected_replies = 1);
        RedisBufferExchangeOperation receive(size_t expected_replies,
                                             std::vector<RedisValue>& out);

        // ======================== Pipeline批量操作 ========================

        RedisExchangeOperation batch(std::span<const RedisCommandView> commands);
        RedisBufferExchangeOperation batch(std::span<const RedisCommandView> commands,
                                           std::vector<RedisValue>& out);

        RedisExchangeOperation batch(const std::string& encoded, size_t expected_replies);
        RedisExchangeOperation batch(std::string&& encoded, size_t expected_replies) = delete;
        RedisBufferExchangeOperation batch(const std::string& encoded,
                                           size_t expected_replies,
                                           std::vector<RedisValue>& out);
        RedisBufferExchangeOperation batch(std::string&& encoded,
                                           size_t expected_replies,
                                           std::vector<RedisValue>& out) = delete;

        RedisExchangeOperation make_error_exchange(RedisError error);
        RedisBufferExchangeOperation make_error_buffer_exchange(RedisError error);

        // ======================== 连接与状态管理 ========================

        AsyncTcpSocket& socket() { return m_socket; }
        IOScheduler* scheduler() const noexcept { return m_scheduler; }
        protocol::RespParser& parser() { return m_parser; }
        const protocol::RespParser& parser() const { return m_parser; }
        RingBufferType& ring_buffer() { return m_ring_buffer; }
        const RingBufferType& ring_buffer() const { return m_ring_buffer; }
        const AsyncRedisConfig& async_config() const { return m_config; }
        detail::RedisConnectionStateTracker& state_tracker() noexcept { return m_state_tracker; }
        const detail::RedisConnectionStateTracker& state_tracker() const noexcept { return m_state_tracker; }

        using PushHandler = std::function<void(RedisValue)>;

        void set_push_handler(PushHandler handler) { m_push_handler = std::move(handler); }
        [[nodiscard]] const PushHandler& push_handler() const noexcept { return m_push_handler; }

        [[nodiscard]] size_t subscribed_channel_count() const noexcept
        {
            return m_state_tracker.subscribed_channels.size();
        }

        [[nodiscard]] size_t subscribed_pattern_count() const noexcept
        {
            return m_state_tracker.subscribed_patterns.size();
        }

        [[nodiscard]] size_t subscription_count() const noexcept
        {
            return m_state_tracker.subscription_count();
        }

        [[nodiscard]] bool is_subscribed() const noexcept
        {
            return m_state_tracker.is_subscribed();
        }

        [[nodiscard]] bool is_in_transaction() const noexcept
        {
            return m_state_tracker.in_transaction;
        }

        [[nodiscard]] bool is_dirty() const noexcept
        {
            return m_state_tracker.is_dirty() ||
                   m_ring_buffer.readable() > 0 ||
                   m_parser.has_pending_state();
        }

        void set_closed(bool closed)
        {
            m_state.store(closed ? ConnectionState::kClosed : ConnectionState::kIdle, std::memory_order_release);
            if (closed) {
                m_ring_buffer.clear();
                m_parser.reset();
                m_state_tracker.reset();
            }
        }

        void set_connected(bool connected) noexcept
        {
            m_state.store(connected ? ConnectionState::kConnected : ConnectionState::kIdle, std::memory_order_release);
        }
        [[nodiscard]] bool is_connected() const noexcept
        {
            return m_state.load(std::memory_order_acquire) == ConnectionState::kConnected;
        }

        using CloseAwaitable = detail::RedisClientCloseAwaitable<RedisClient>;

        CloseAwaitable close() noexcept
        {
            return CloseAwaitable(this);
        }

        bool is_closed() const noexcept { return m_state.load(std::memory_order_acquire) == ConnectionState::kClosed; }
        [[nodiscard]] bool has_active_socket() const noexcept
        {
            return m_socket_used && m_socket.handle().fd >= 0;
        }
        void shutdown_socket() noexcept;

        ~RedisClient() = default;

    private:
        friend class detail::RedisConnectOperation;
        friend class detail::RedisClientCloseAwaitable<RedisClient>;

        [[nodiscard]] IOScheduler* resolve_owner_scheduler() noexcept;
        std::expected<void, IOError> close_on_owner(IOScheduler* owner) noexcept;
        std::expected<void, IOError> close_inline_stopped() noexcept;

        detail::RedisConnectOperation::StateMachineOp
        build_resolved_connect_sm(const Host& resolved_host,
                                  std::string ip_or_host,
                                  int32_t port,
                                  RedisConnectOptions options);

        AsyncTcpSocket m_socket;                                               ///< TCP 套接字
        AsyncRedisConfig m_config;                                             ///< 异步配置
        RingBufferType m_ring_buffer;                                          ///< 接收环形缓冲区
        PushHandler m_push_handler;                                            ///< RESP3 主动推送回调
        detail::RedisConnectionStateTracker m_state_tracker;                   ///< 订阅/事务状态追踪
        IOScheduler* m_scheduler;                                              ///< IO 调度器
        IPType m_socket_ip_type = IPType::IPV4;                                ///< 当前套接字地址族
        bool m_socket_used = false;                                            ///< 当前套接字是否已发起过连接
        enum class ConnectionState : uint8_t { kIdle, kConnected, kClosed };
        std::atomic<ConnectionState> m_state{ConnectionState::kIdle};
        protocol::RespParser m_parser;                                         ///< 增量 RESP 协议解析器
    };

#ifdef GALAY_SSL_FEATURE_ENABLED
    /**
     * @brief Rediss（TLS）客户端类
     */
    class RedissClient
    {
    public:
        RedissClient(IOScheduler* scheduler,
                     AsyncRedisConfig config = AsyncRedisConfig::no_timeout(),
                     RedissClientConfig tls_config = {});
        RedissClient(RedissClient&& other) noexcept;
        RedissClient& operator=(RedissClient&& other) noexcept;
        RedissClient(const RedissClient&) = delete;
        RedissClient& operator=(const RedissClient&) = delete;
        ~RedissClient();

        detail::RedissConnectOperation connect(const std::string& url);

        detail::RedissConnectOperation connect(const std::string& ip,
                                              int32_t port,
                                              RedisConnectOptions options = {});

        detail::RedissExchangeOperation command(RedisEncodedCommand command_packet);
        detail::RedissBufferExchangeOperation command(RedisEncodedCommand command_packet,
                                                      std::vector<RedisValue>& out);
        detail::RedissExchangeOperation command(const RedisBorrowedCommand& packet);
        detail::RedissExchangeOperation command(RedisBorrowedCommand&& packet) = delete;
        detail::RedissBufferExchangeOperation command(const RedisBorrowedCommand& packet,
                                                      std::vector<RedisValue>& out);
        detail::RedissBufferExchangeOperation command(RedisBorrowedCommand&& packet,
                                                      std::vector<RedisValue>& out) = delete;

        detail::RedissExchangeOperation receive(size_t expected_replies = 1);
        detail::RedissBufferExchangeOperation receive(size_t expected_replies,
                                                      std::vector<RedisValue>& out);

        detail::RedissExchangeOperation batch(std::span<const RedisCommandView> commands);
        detail::RedissBufferExchangeOperation batch(std::span<const RedisCommandView> commands,
                                                    std::vector<RedisValue>& out);
        detail::RedissExchangeOperation batch(const std::string& encoded, size_t expected_replies);
        detail::RedissExchangeOperation batch(std::string&& encoded, size_t expected_replies) = delete;
        detail::RedissBufferExchangeOperation batch(const std::string& encoded,
                                                    size_t expected_replies,
                                                    std::vector<RedisValue>& out);
        detail::RedissBufferExchangeOperation batch(std::string&& encoded,
                                                    size_t expected_replies,
                                                    std::vector<RedisValue>& out) = delete;

        detail::RedissExchangeOperation make_error_exchange(RedisError error);
        detail::RedissBufferExchangeOperation make_error_buffer_exchange(RedisError error);
        void set_push_handler(std::function<void(RedisValue)> handler);
        [[nodiscard]] bool is_connected() const;

        [[nodiscard]] size_t subscribed_channel_count() const noexcept;
        [[nodiscard]] size_t subscribed_pattern_count() const noexcept;
        [[nodiscard]] size_t subscription_count() const noexcept;
        [[nodiscard]] bool is_subscribed() const noexcept;
        [[nodiscard]] bool is_in_transaction() const noexcept;
        [[nodiscard]] bool is_dirty() const noexcept;

        using CloseAwaitable = detail::RedisClientCloseAwaitable<RedissClient>;

        const AsyncRedisConfig& async_config() const;
        const RedissClientConfig& tls_config() const;
        bool is_closed() const;
        [[nodiscard]] bool has_active_socket() const noexcept;
        void shutdown_socket() noexcept;
        void set_closed(bool closed);
        CloseAwaitable close() noexcept;

    private:
        friend class detail::RedisClientCloseAwaitable<RedissClient>;

        [[nodiscard]] IOScheduler* resolve_owner_scheduler() noexcept;
        std::expected<void, IOError> close_on_owner(IOScheduler* owner) noexcept;
        std::expected<void, IOError> close_inline_stopped() noexcept;

        std::unique_ptr<detail::RedissClientImpl> m_impl;
    };
#endif

    inline galay::redis::RedisClient galay::redis::RedisClientBuilder::build() const
    {
        return RedisClient(m_scheduler, m_config);
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    inline galay::redis::RedissClient galay::redis::RedissClientBuilder::build() const
    {
        return RedissClient(m_scheduler, m_config, m_tls_config);
    }
#endif

}

#endif // GALAY_REDIS_ASYNC_CLIENT_H
