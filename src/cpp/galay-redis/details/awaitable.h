#ifndef GALAY_REDIS_DETAILS_AWAITABLE_H
#define GALAY_REDIS_DETAILS_AWAITABLE_H

/**
 * @file awaitable.h
 * @brief Redis/Rediss 客户端状态机等待体声明
 * @details 仅由 async/client.h 在 galay::redis 命名空间内包含。
 */

    /**
     * @brief 内部实现细节命名空间
     * @details 包含命令交换和连接建立的状态机与共享状态
     */
    namespace detail
    {
        using RedisExchangeResult =
            std::expected<std::optional<std::vector<RedisValue>>, RedisError>;

        /**
         * @brief Redis 命令交换共享状态
         * @details 保存单次命令发送/接收过程中所有中间状态和缓冲区
         */
        template<galay::utils::RingBufferBackendStrategy Strategy>
        struct RedisExchangeSharedState
        {
            /**
             * @brief 交换阶段枚举
             */
            enum class Phase : uint8_t {
                Invalid, ///< 无效状态
                Start,   ///< 起始状态
                Send,    ///< 发送中
                Parse,   ///< 解析中
                Done     ///< 完成
            };

            /**
             * @brief 从已编码字符串构造（移动语义）
             * @param client 客户端对象
             * @param encoded_command 已编码命令
             * @param expected_replies 预期响应数量
             * @param recv_only 是否只接收响应
             */
            RedisExchangeSharedState(RedisClient<Strategy>& client,
                                     std::string encoded_command,
                                     size_t expected_replies,
                                     bool recv_only);
            /**
             * @brief 从字符串视图构造（零拷贝）
             * @param client 客户端对象
             * @param encoded_command 已编码命令
             * @param expected_replies 预期响应数量
             * @param recv_only 是否只接收响应
             */
            RedisExchangeSharedState(RedisClient<Strategy>& client,
                                     std::string_view encoded_command,
                                     size_t expected_replies,
                                     bool recv_only);
            /**
             * @brief 从批量命令视图构造
             * @param client 客户端对象
             * @param commands 批量命令
             */
            RedisExchangeSharedState(RedisClient<Strategy>& client,
                                     std::span<const RedisCommandView> commands);

            [[nodiscard]] std::string_view active_encoded_view() const noexcept
            {
                return encoded_cmd.empty() ? encoded_view : std::string_view(encoded_cmd);
            }

            std::string encoded_cmd;                    ///< 已编码的命令字符串
            std::vector<RedisValue> values;             ///< 解析得到的值
            std::array<struct iovec, 2> read_iovecs{};  ///< 读取 iovec 数组
            std::optional<RedisExchangeResult> result;  ///< 交换结果
            std::string_view encoded_view;              ///< 借用模式下的已编码命令视图
            RedisClient<Strategy>* client = nullptr;    ///< 关联的客户端
            size_t expected_replies = 0;                ///< 期望的回复数量
            size_t sent = 0;                            ///< 已发送字节数
            size_t read_iov_count = 0;                  ///< 读取 iovec 数量
            Phase phase = Phase::Start;                 ///< 当前阶段
            bool recv_only = false;                     ///< 是否仅接收模式
        };

        /**
         * @brief Redis 命令交换状态机
         * @details 驱动命令发送和回复解析的异步状态机
         */
        template<galay::utils::RingBufferBackendStrategy Strategy>
        struct RedisExchangeMachine
        {
            using result_type = RedisExchangeResult;
            static constexpr galay::kernel::SequenceOwnerDomain kSequenceOwnerDomain =
                galay::kernel::SequenceOwnerDomain::ReadWrite;

            /**
             * @brief 构造交换状态机
             * @param state 内联状态对象
             */
            explicit RedisExchangeMachine(RedisExchangeSharedState<Strategy> state);

            /**
             * @brief 推进状态机
             * @return 状态机动作
             */
            galay::kernel::MachineAction<result_type> advance();

            /**
             * @brief 读取完成回调
             * @param result 读取结果
             * @return 无返回值
             */
            void on_read(std::expected<size_t, IOError> result);

            /**
             * @brief 写入完成回调
             * @param result 写入结果
             * @return 无返回值
             */
            void on_write(std::expected<size_t, IOError> result);

        private:
            /**
             * @brief 准备读取窗口
             * @return 操作成功时返回 true，否则返回 false
             */
            bool prepare_read_window();
            /**
             * @brief 尝试解析回复
             * @return 成功时返回 bool，失败时返回 RedisError 错误
             */
            std::expected<bool, RedisError> try_parse_replies();
            /**
             * @brief 设置 Redis 错误
             * @param error 错误信息
             * @return 无返回值
             */
            void set_error(RedisError error) noexcept;
            /**
             * @brief 设置发送错误
             * @param io_error 底层 IO 错误
             * @return 无返回值
             */
            void set_send_error(const IOError& io_error) noexcept;
            /**
             * @brief 设置接收错误
             * @param io_error 底层 IO 错误
             * @return 无返回值
             */
            void set_recv_error(const IOError& io_error) noexcept;

            RedisExchangeSharedState<Strategy> m_state; ///< 内联状态
        };

        /**
         * @brief Redis 连接建立共享状态
         * @details 保存连接、认证和数据库选择过程中的所有中间状态
         */
        template<galay::utils::RingBufferBackendStrategy Strategy>
        struct RedisConnectSharedState
        {
            /**
             * @brief 连接阶段枚举
             */
            enum class Phase : uint8_t {
                Invalid, ///< 无效状态
                Connect, ///< 连接中
                Send,    ///< 发送中
                Parse,   ///< 解析中
                Done     ///< 完成
            };

            /**
             * @brief 待处理命令类型
             */
            enum class PendingCommand : uint8_t {
                None,   ///< 无
                Hello,  ///< HELLO 命令（RESP3 协商）
                Auth,   ///< AUTH 命令
                Select  ///< SELECT 命令
            };

            /**
             * @brief 构造连接共享状态
             * @param client 客户端对象
             * @param ip IP 地址
             * @param port 端口号
             * @param username 用户名
             * @param password 密码
             * @param db_index 数据库索引
             * @param version 版本
             */
            RedisConnectSharedState(RedisClient<Strategy>& client,
                                    std::string ip,
                                    int32_t port,
                                    std::string username,
                                    std::string password,
                                    int32_t db_index,
                                    int version);

            galay::kernel::Host host;                   ///< 主机地址
            std::string ip;                             ///< 服务器 IP
            std::string username;                       ///< 用户名
            std::string password;                       ///< 密码
            std::string encoded_cmd;                    ///< 已编码命令
            std::vector<RedisValue> values;             ///< 解析得到的值
            std::array<struct iovec, 2> read_iovecs{};  ///< 读取 iovec 数组
            std::optional<RedisVoidResult> result;      ///< 连接结果
            RedisClient<Strategy>* client = nullptr;    ///< 关联的客户端
            size_t sent = 0;                            ///< 已发送字节数
            size_t read_iov_count = 0;                  ///< 读取 iovec 数量
            int32_t port = 0;                           ///< 服务器端口
            int32_t db_index = 0;                       ///< 数据库索引
            int version = 2;                            ///< RESP 协议版本
            Phase phase = Phase::Connect;               ///< 当前阶段
            PendingCommand pending_command = PendingCommand::None; ///< 待处理命令
            bool hello_sent = false;                    ///< HELLO 是否已发送
            bool auth_sent = false;                     ///< AUTH 是否已发送
            bool select_sent = false;                   ///< SELECT 是否已发送
        };

        /**
         * @brief Redis 连接建立状态机
         * @details 驱动 TCP 连接、TLS 握手、认证和数据库选择的异步状态机
         */
        template<galay::utils::RingBufferBackendStrategy Strategy>
        struct RedisConnectMachine
        {
            using result_type = RedisVoidResult;
            static constexpr galay::kernel::SequenceOwnerDomain kSequenceOwnerDomain =
                galay::kernel::SequenceOwnerDomain::ReadWrite;

            /**
             * @brief 构造连接状态机
             * @param state 内联状态对象
             */
            explicit RedisConnectMachine(RedisConnectSharedState<Strategy> state);

            /**
             * @brief 推进状态机
             * @return 状态机动作
             */
            galay::kernel::MachineAction<result_type> advance();

            /**
             * @brief 连接完成回调
             * @param result 连接结果
             * @return 无返回值
             */
            void on_connect(std::expected<void, IOError> result);

            /**
             * @brief 读取完成回调
             * @param result 读取结果
             * @return 无返回值
             */
            void on_read(std::expected<size_t, IOError> result);

            /**
             * @brief 写入完成回调
             * @param result 写入结果
             * @return 无返回值
             */
            void on_write(std::expected<size_t, IOError> result);

        private:
            /**
             * @brief 准备读取窗口
             * @return 操作成功时返回 true，否则返回 false
             */
            bool prepare_read_window();
            /**
             * @brief 准备下一条命令
             * @return 下一条 AUTH 或 SELECT 初始化命令已准备好时返回 true；无剩余初始化命令时返回 false
             */
            bool prepare_next_command();
            /**
             * @brief 尝试解析回复
             * @return 成功时返回 bool，失败时返回 RedisError 错误
             */
            std::expected<bool, RedisError> try_parse_reply();
            /**
             * @brief 设置 Redis 错误
             * @param error 错误信息
             * @return 无返回值
             */
            void set_error(RedisError error) noexcept;
            /**
             * @brief 设置连接错误
             * @param io_error 底层 IO 错误
             * @return 无返回值
             */
            void set_connect_error(const IOError& io_error) noexcept;
            /**
             * @brief 设置发送错误
             * @param io_error 底层 IO 错误
             * @return 无返回值
             */
            void set_send_error(const IOError& io_error) noexcept;
            /**
             * @brief 设置接收错误
             * @param io_error 底层 IO 错误
             * @return 无返回值
             */
            void set_recv_error(const IOError& io_error) noexcept;

            RedisConnectSharedState<Strategy> m_state; ///< 内联状态
        };

        template<galay::utils::RingBufferBackendStrategy Strategy>
        using RedisExchangeOperation =
            galay::kernel::StateMachineAwaitable<RedisExchangeMachine<Strategy>>;
        template<galay::utils::RingBufferBackendStrategy Strategy>
        using RedisConnectOperation =
            galay::kernel::StateMachineAwaitable<RedisConnectMachine<Strategy>>;
    } // namespace detail

    template<galay::utils::RingBufferBackendStrategy Strategy = galay::utils::RingBufferBackendStrategy::Vector>
    using RedisExchangeOperationFor = detail::RedisExchangeOperation<Strategy>;
    template<galay::utils::RingBufferBackendStrategy Strategy = galay::utils::RingBufferBackendStrategy::Vector>
    using RedisConnectOperationFor = detail::RedisConnectOperation<Strategy>;
    using RedisExchangeOperation = RedisExchangeOperationFor<>;
    using RedisConnectOperation = RedisConnectOperationFor<>;

#ifdef GALAY_SSL_FEATURE_ENABLED
    namespace detail
    {
        using RedissCommandResult =
            std::expected<std::optional<std::vector<RedisValue>>, RedisError>;

        struct RedissExchangeSharedState
        {
            enum class Phase : uint8_t {
                Invalid,
                Start,
                Send,
                Parse,
                Done
            };

            RedissExchangeSharedState(RedissClientImpl* impl,
                                      std::string encoded_command,
                                      size_t expected_replies,
                                      bool recv_only);

            std::string encoded_cmd;
            std::vector<RedisValue> values;
            std::array<struct iovec, 2> read_iovecs{};
            std::optional<RedissCommandResult> result;
            RedissClientImpl* impl = nullptr;
            char* read_buffer = nullptr;
            size_t expected_replies = 0;
            size_t sent = 0;
            size_t read_iov_count = 0;
            size_t read_length = 0;
            Phase phase = Phase::Start;
            bool recv_only = false;
        };

        struct RedissExchangeMachine
        {
            using result_type = RedissCommandResult;

            explicit RedissExchangeMachine(RedissExchangeSharedState state);

            galay::ssl::SslMachineAction<result_type> advance();
            void on_handshake(std::expected<void, galay::ssl::SslError> result);
            void on_recv(std::expected<size_t, galay::ssl::SslError> result);
            void on_send(std::expected<size_t, galay::ssl::SslError> result);
            void on_shutdown(std::expected<void, galay::ssl::SslError> result);

        private:
            bool prepare_read_window();
            std::expected<bool, RedisError> try_parse_replies();
            void set_error(RedisError error) noexcept;
            void set_send_error(const galay::ssl::SslError& ssl_error) noexcept;
            void set_recv_error(const galay::ssl::SslError& ssl_error) noexcept;

            RedissExchangeSharedState m_state;
        };

        struct RedissConnectSharedState
        {
            enum class Phase : uint8_t {
                Invalid,
                Connect,
                Handshake,
                Send,
                Parse,
                Done
            };

            enum class PendingCommand : uint8_t {
                None,
                Hello,
                Auth,
                Select
            };

            RedissConnectSharedState(RedissClientImpl* impl,
                                     std::string ip,
                                     int32_t port,
                                     RedisConnectOptions options);

            galay::kernel::Host host;
            RedisConnectOptions options;
            std::string ip;
            std::string encoded_cmd;
            std::vector<RedisValue> values;
            std::array<struct iovec, 2> read_iovecs{};
            std::optional<RedisVoidResult> result;
            RedissClientImpl* impl = nullptr;
            char* read_buffer = nullptr;
            size_t sent = 0;
            size_t read_iov_count = 0;
            size_t read_length = 0;
            int32_t port = 0;
            Phase phase = Phase::Connect;
            PendingCommand pending_command = PendingCommand::None;
            bool hello_sent = false;
            bool auth_sent = false;
            bool select_sent = false;
        };

        struct RedissConnectMachine
        {
            using result_type = RedisVoidResult;
            static constexpr galay::kernel::SequenceOwnerDomain kSequenceOwnerDomain =
                galay::kernel::SequenceOwnerDomain::ReadWrite;

            explicit RedissConnectMachine(RedissConnectSharedState state);

            galay::kernel::MachineAction<result_type> advance();
            void on_connect(std::expected<void, IOError> result);
            void on_read(std::expected<size_t, IOError> result);
            void on_write(std::expected<size_t, IOError> result);

        private:
            bool prepare_read_window();
            bool prepare_next_command();
            std::expected<bool, RedisError> try_parse_reply();
            galay::kernel::MachineAction<result_type> advance_ssl();
            void set_error(RedisError error) noexcept;
            void set_connect_error(const IOError& io_error) noexcept;
            void set_send_error(const galay::ssl::SslError& ssl_error) noexcept;
            void set_recv_error(const galay::ssl::SslError& ssl_error) noexcept;
            void handle_handshake_result(std::expected<void, galay::ssl::SslError> result);
            void handle_send_result(std::expected<size_t, galay::ssl::SslError> result);
            void handle_recv_result(std::expected<size_t, galay::ssl::SslError> result);

            RedissConnectSharedState m_state;
            galay::ssl::SslOperationDriver m_driver;
            bool m_ssl_active = false;
        };
        using RedissExchangeOperation =
            galay::ssl::SslStateMachineAwaitable<RedissExchangeMachine>;
        using RedissConnectOperation =
            galay::kernel::StateMachineAwaitable<RedissConnectMachine>;
    } // namespace detail
#endif

#endif // GALAY_REDIS_DETAILS_AWAITABLE_H
