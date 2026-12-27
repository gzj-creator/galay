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
        using RedisBufferExchangeResult =
            std::expected<size_t, RedisError>;

        [[nodiscard]] constexpr bool is_valid_redis_client_name(std::string_view name) noexcept
        {
            for (const unsigned char ch : name) {
                if (ch <= 0x20U || ch == 0x7FU) {
                    return false;
                }
            }
            return true;
        }

        /**
         * @brief 连接级协议与订阅/事务脏状态追踪器
         */
        struct RedisConnectionStateTracker
        {
            std::unordered_set<std::string> subscribed_channels;
            std::unordered_set<std::string> subscribed_patterns;
            std::unordered_set<std::string> subscribed_shard_channels;
            bool in_transaction = false;
            bool watched = false;

            void reset() noexcept
            {
                subscribed_channels.clear();
                subscribed_patterns.clear();
                subscribed_shard_channels.clear();
                in_transaction = false;
                watched = false;
            }

            [[nodiscard]] size_t subscription_count() const noexcept
            {
                return subscribed_channels.size() +
                       subscribed_patterns.size() +
                       subscribed_shard_channels.size();
            }

            [[nodiscard]] bool is_subscribed() const noexcept
            {
                return subscription_count() > 0;
            }

            [[nodiscard]] bool is_dirty() const noexcept
            {
                return is_subscribed() || in_transaction || watched;
            }
        };

        /**
         * @brief 配置级分阶段超时控制器回调接口（仅在 owner IOScheduler 线程串行调用）
         */
        struct ExchangePhaseTimerHook
        {
            void (*on_enter_recv_fn)(void* ctx) noexcept = nullptr;
            void* ctx = nullptr;

            void notify_enter_recv() const noexcept
            {
                if (on_enter_recv_fn != nullptr) {
                    on_enter_recv_fn(ctx);
                }
            }
        };

        /**
         * @brief 非 I/O 握手协议状态（TCP 与 TLS 共享 HELLO 3 / AUTH / SETNAME / SELECT 编解码）
         */
        struct RedisHandshakeProtocolState
        {
            enum class PendingCommand : uint8_t {
                None,    ///< 无
                Hello,   ///< HELLO 命令（RESP3 协商）
                Auth,    ///< AUTH 命令
                SetName, ///< CLIENT SETNAME 命令（RESP2 客户端命名）
                Select   ///< SELECT 命令
            };

            RedisHandshakeProtocolState() = default;
            explicit RedisHandshakeProtocolState(RedisConnectOptions opts) noexcept;

            bool prepare_next_command();

            std::expected<bool, RedisError> try_parse_reply(
                RedisRingBuffer& ring_buffer,
                protocol::RespParser& parser,
                RedisConnectionStateTracker& state_tracker,
                const std::function<void(RedisValue)>& push_handler,
                bool& handshake_complete);

            RedisConnectOptions options;
            std::string encoded_cmd;
            std::vector<RedisValue> values;
            size_t sent = 0;
            PendingCommand pending_command = PendingCommand::None;
            bool hello_sent = false;
            bool auth_sent = false;
            bool setname_sent = false;
            bool select_sent = false;
        };

        /**
         * @brief 命令交换状态阶段枚举（TCP 与 TLS 共享）
         */
        enum class RedisExchangePhase : uint8_t
        {
            Invalid, ///< 无效状态
            Start,   ///< 起始状态
            Send,    ///< 发送中
            Parse,   ///< 解析中
            Done     ///< 完成
        };

        /**
         * @brief 非 I/O 命令交换协议核心（TCP 与 TLS 共享命令分析、状态追踪、RESP3 Push 与回复聚合）
         */
        template<typename ResultT = RedisExchangeResult>
        struct RedisExchangeProtocolCore
        {
            using Phase = RedisExchangePhase;

            RedisExchangeProtocolCore() = default;

            RedisExchangeProtocolCore(const RedisConnectionStateTracker* tracker,
                                      std::string encoded_command,
                                      size_t expected_replies_in,
                                      bool recv_only_in,
                                      std::vector<RedisValue>* external_values_in = nullptr,
                                      uint8_t state_flags = 0);

            RedisExchangeProtocolCore(const RedisConnectionStateTracker* tracker,
                                      std::string_view encoded_command,
                                      size_t expected_replies_in,
                                      bool recv_only_in,
                                      std::vector<RedisValue>* external_values_in = nullptr,
                                      uint8_t state_flags = 0);

            RedisExchangeProtocolCore(const RedisConnectionStateTracker* tracker,
                                      std::span<const RedisCommandView> commands,
                                      std::vector<RedisValue>* external_values_in = nullptr);

            [[nodiscard]] std::string_view active_encoded_view() const noexcept
            {
                return encoded_cmd.empty() ? encoded_view : std::string_view(encoded_cmd);
            }

            [[nodiscard]] std::vector<RedisValue>& target_values() noexcept
            {
                return external_values != nullptr ? *external_values : values;
            }

            void apply_command_state_on_send(RedisConnectionStateTracker& tracker) const noexcept;
            void apply_command_state_on_complete(RedisConnectionStateTracker& tracker) const noexcept;
            void complete_empty() noexcept;
            void complete_values() noexcept;
            void fail(RedisError error) noexcept;
            void enter_initial_phase(RedisConnectionStateTracker& tracker) noexcept;
            bool advance_after_send(size_t bytes_sent,
                                    RedisConnectionStateTracker& tracker) noexcept;

            std::expected<bool, RedisError> try_parse_replies(
                RedisRingBuffer& ring_buffer,
                protocol::RespParser& parser,
                RedisConnectionStateTracker& state_tracker,
                const std::function<void(RedisValue)>& push_handler);

            std::string encoded_cmd;
            std::string_view encoded_view;
            std::vector<RedisValue> values;
            std::vector<RedisValue>* external_values = nullptr;
            std::optional<ResultT> result;
            size_t expected_replies = 0;
            size_t sent = 0;
            Phase phase = Phase::Start;
            bool recv_only = false;
            bool expect_pubsub_reply = false;
            bool sets_transaction = false;
            bool clears_transaction = false;
            bool sets_watch = false;
            bool clears_watch = false;

        private:
            void init_command_metadata(std::string_view wire,
                                       uint8_t state_flags,
                                       const RedisConnectionStateTracker* tracker) noexcept;
            void reserve_output_storage();
        };

        /**
         * @brief Redis 命令交换共享状态
         * @details 保存单次命令发送/接收过程中所有中间状态和缓冲区
         */
        template<typename ResultT = RedisExchangeResult>
        struct RedisExchangeSharedState
        {
            using Phase = RedisExchangePhase;

            RedisExchangeSharedState(RedisClient& client,
                                     std::string encoded_command,
                                     size_t expected_replies,
                                     bool recv_only,
                                     std::vector<RedisValue>* external_values = nullptr,
                                     uint8_t state_flags = 0);

            RedisExchangeSharedState(RedisClient& client,
                                     std::string_view encoded_command,
                                     size_t expected_replies,
                                     bool recv_only,
                                     std::vector<RedisValue>* external_values = nullptr,
                                     uint8_t state_flags = 0);

            RedisExchangeSharedState(RedisClient& client,
                                     std::span<const RedisCommandView> commands,
                                     std::vector<RedisValue>* external_values = nullptr);

            [[nodiscard]] std::string_view active_encoded_view() const noexcept
            {
                return core.active_encoded_view();
            }

            [[nodiscard]] std::vector<RedisValue>& target_values() noexcept
            {
                return core.target_values();
            }

            RedisExchangeProtocolCore<ResultT> core;    ///< 协议交换核心状态
            std::array<struct iovec, 2> read_iovecs{};  ///< 读取 iovec 数组
            RedisClient* client = nullptr;              ///< 关联的客户端
            ExchangePhaseTimerHook phase_timer_hook{};  ///< 配置超时阶段切换钩子
            size_t read_iov_count = 0;                  ///< 读取 iovec 数量
        };

        /**
         * @brief Redis 命令交换状态机
         * @details 驱动命令发送和回复解析的异步状态机
         */
        template<typename ResultT = RedisExchangeResult>
        struct RedisExchangeMachine
        {
            using result_type = ResultT;
            static constexpr galay::kernel::SequenceOwnerDomain kSequenceOwnerDomain =
                galay::kernel::SequenceOwnerDomain::ReadWrite;

            explicit RedisExchangeMachine(RedisExchangeSharedState<ResultT> state);

            galay::kernel::MachineAction<result_type> advance();
            void on_read(std::expected<size_t, IOError> result);
            void on_write(std::expected<size_t, IOError> result);

            [[nodiscard]] bool is_send_phase() const noexcept
            {
                return m_state.core.phase == RedisExchangePhase::Send;
            }

            [[nodiscard]] bool is_parse_phase() const noexcept
            {
                return m_state.core.phase == RedisExchangePhase::Parse;
            }

            void set_phase_timer_hook(ExchangePhaseTimerHook hook) noexcept
            {
                m_state.phase_timer_hook = hook;
            }

            void rebind_phase_timer_hook(const void* old_ctx, void* new_ctx) noexcept
            {
                if (m_state.phase_timer_hook.ctx == old_ctx) {
                    m_state.phase_timer_hook.ctx = new_ctx;
                }
            }

        private:
            bool prepare_read_window();
            void set_error(RedisError error) noexcept;
            void set_send_error(const IOError& io_error) noexcept;
            void set_recv_error(const IOError& io_error) noexcept;

            RedisExchangeSharedState<ResultT> m_state; ///< 内联状态
        };

        /**
         * @brief Redis 连接建立共享状态
         * @details 保存连接、认证和数据库选择过程中的所有中间状态
         */
        struct RedisConnectSharedState
        {
            enum class Phase : uint8_t {
                Invalid, ///< 无效状态
                Connect, ///< 连接中
                Send,    ///< 发送中
                Parse,   ///< 解析中
                Done     ///< 完成
            };

            using PendingCommand = RedisHandshakeProtocolState::PendingCommand;

            RedisConnectSharedState(RedisClient& client,
                                    galay::kernel::Host resolved_host,
                                    std::string ip,
                                    int32_t port,
                                    RedisConnectOptions options);

            galay::kernel::Host host;                   ///< 主机地址
            std::string ip;                             ///< 服务器主机/IP
            RedisHandshakeProtocolState handshake;      ///< 握手协议状态
            std::array<struct iovec, 2> read_iovecs{};  ///< 读取 iovec 数组
            std::optional<RedisVoidResult> result;      ///< 连接结果
            RedisClient* client = nullptr;              ///< 关联的客户端
            size_t read_iov_count = 0;                  ///< 读取 iovec 数量
            int32_t port = 0;                           ///< 服务器端口
            Phase phase = Phase::Connect;               ///< 当前阶段
        };

        /**
         * @brief Redis 连接建立状态机
         * @details 驱动 TCP 连接、认证和数据库选择的异步状态机
         */
        struct RedisConnectMachine
        {
            using result_type = RedisVoidResult;
            static constexpr galay::kernel::SequenceOwnerDomain kSequenceOwnerDomain =
                galay::kernel::SequenceOwnerDomain::ReadWrite;

            explicit RedisConnectMachine(RedisConnectSharedState state);

            galay::kernel::MachineAction<result_type> advance();
            void on_connect(std::expected<void, IOError> result);
            void on_read(std::expected<size_t, IOError> result);
            void on_write(std::expected<size_t, IOError> result);

        private:
            bool prepare_read_window();
            void set_error(RedisError error) noexcept;
            void set_connect_error(const IOError& io_error) noexcept;
            void set_send_error(const IOError& io_error) noexcept;
            void set_recv_error(const IOError& io_error) noexcept;

            RedisConnectSharedState m_state; ///< 内联状态
        };

        /**
         * @brief 支持 AsyncRedisConfig 分阶段 send/recv 超时与零分配 InlineIoTimeoutTimer 的交换等待体
         */
        template<typename ResultT = RedisExchangeResult>
        class RedisExchangeOperation
        {
        public:
            using StateMachineOp =
                galay::kernel::StateMachineAwaitable<RedisExchangeMachine<ResultT>>;
            using result_type = ResultT;
            static constexpr bool kSupportsPostSuspendTimeoutBind = true;

            RedisExchangeOperation(StateMachineOp op,
                                   std::chrono::milliseconds send_timeout = std::chrono::milliseconds(-1),
                                   std::chrono::milliseconds recv_timeout = std::chrono::milliseconds(-1)) noexcept;

            RedisExchangeOperation(const RedisExchangeOperation&) = delete;
            RedisExchangeOperation& operator=(const RedisExchangeOperation&) = delete;
            RedisExchangeOperation(RedisExchangeOperation&& other) noexcept;
            RedisExchangeOperation& operator=(RedisExchangeOperation&& other) noexcept;
            ~RedisExchangeOperation() noexcept;

            [[nodiscard("timeout() moves the awaitable into a returned WithTimeout wrapper")]]
            auto timeout(std::chrono::milliseconds t) &&
            {
                m_use_config_timeout = false;
                return galay::kernel::WithTimeout<RedisExchangeOperation<ResultT>>{
                    std::move(*this), t};
            }

            [[nodiscard("timeout() moves the awaitable into a returned WithTimeout wrapper")]]
            auto timeout(std::chrono::milliseconds t) &
            {
                m_use_config_timeout = false;
                return galay::kernel::WithTimeout<RedisExchangeOperation<ResultT>>{
                    *this, t};
            }

            bool await_ready() { return m_op.await_ready(); }

            template<typename Promise>
            bool await_suspend(std::coroutine_handle<Promise> handle)
            {
                const bool suspended = m_op.await_suspend(handle);
                if (!suspended) {
                    return false;
                }
                if (m_use_config_timeout) {
                    auto* waiter_state = handle.promise().task_ref_view().state();
                    galay::kernel::Scheduler* scheduler =
                        waiter_state != nullptr ? waiter_state->m_scheduler : nullptr;
                    return arm_initial_config_timeout(
                        scheduler,
                        waiter_state,
                        galay::kernel::Waker(handle));
                }
                return true;
            }

            result_type await_resume();

            void mark_timeout() { m_op.mark_timeout(); }

            bool owns_io_registration() noexcept
            {
                return galay::kernel::detail::awaitable_still_owns_io_registration(m_op);
            }

            galay::kernel::IOController* io_registration_controller() noexcept
            {
                return m_op.io_registration_controller();
            }

            uint8_t owned_io_slot_mask() noexcept
            {
                return m_op.owned_io_slot_mask();
            }

            void bind_timeout_timer(galay::kernel::TimeoutTimer* timer) noexcept
            {
                m_op.bind_timeout_timer(timer);
            }

            void bind_inline_timeout_timer(galay::kernel::InlineIoTimeoutTimer* timer) noexcept
            {
                m_op.bind_inline_timeout_timer(timer);
            }

            void cancel_bound_timeout_timer() noexcept
            {
                m_op.cancel_bound_timeout_timer();
            }

        private:
            static void on_enter_recv_trampoline(void* ctx) noexcept;
            void on_enter_recv_phase() noexcept;
            bool arm_initial_config_timeout(galay::kernel::Scheduler* scheduler,
                                            galay::kernel::TaskState* waiter_state,
                                            galay::kernel::Waker fallback_waker);
            bool arm_phase_timeout_on_owner(std::chrono::milliseconds duration);
            void cancel_config_timer() noexcept;

            StateMachineOp m_op;
            galay::kernel::InlineIoTimeoutTimer m_config_inline_timer{};
            galay::kernel::TimeoutTimer::ptr m_config_fallback_timer{};
            galay::kernel::Scheduler* m_config_scheduler = nullptr;
            galay::kernel::TaskState* m_config_waiter_state = nullptr;
            std::chrono::milliseconds m_send_timeout{-1};
            std::chrono::milliseconds m_recv_timeout{-1};
            bool m_use_config_timeout = false;
            bool m_using_config_inline_timer = false;
        };

        /**
         * @brief 支持零分配快路径与非阻塞异步 DNS 回退的连接建立等待体
         */
        class RedisConnectOperation : public galay::kernel::TimeoutTimerBinding,
                                      public galay::kernel::TimeoutMethods<RedisConnectOperation>
        {
        public:
            using StateMachineOp =
                galay::kernel::StateMachineAwaitable<RedisConnectMachine>;
            using result_type = RedisVoidResult;
            static constexpr bool kSupportsPostSuspendTimeoutBind = true;

            struct ColdDnsParams
            {
                RedisClient* client = nullptr;
                std::string host;
                int32_t port = 0;
                RedisConnectOptions options;
            };

            explicit RedisConnectOperation(StateMachineOp op) noexcept;
            explicit RedisConnectOperation(RedisVoidResult ready_result) noexcept;
            explicit RedisConnectOperation(std::unique_ptr<ColdDnsParams> cold_params) noexcept;

            RedisConnectOperation(const RedisConnectOperation&) = delete;
            RedisConnectOperation& operator=(const RedisConnectOperation&) = delete;
            RedisConnectOperation(RedisConnectOperation&& other) noexcept;
            RedisConnectOperation& operator=(RedisConnectOperation&& other) noexcept;
            ~RedisConnectOperation();

            bool await_ready();

            template<typename Promise>
            bool await_suspend(std::coroutine_handle<Promise> handle)
            {
                if (m_op.has_value()) {
                    return m_op->await_suspend(handle);
                }
                if (m_ready_result.has_value()) {
                    return false;
                }
                auto suspend_fn = +[](StateMachineOp& op, void* raw_addr) -> bool {
                    return op.await_suspend(std::coroutine_handle<Promise>::from_address(raw_addr));
                };
                return start_cold_dns(galay::kernel::Waker(handle), handle.address(), suspend_fn);
            }

            result_type await_resume();

            void mark_timeout();
            bool owns_io_registration() noexcept;
            galay::kernel::IOController* io_registration_controller() noexcept;
            uint8_t owned_io_slot_mask() noexcept;
            void bind_timeout_timer(galay::kernel::TimeoutTimer* timer) noexcept;
            void bind_inline_timeout_timer(galay::kernel::InlineIoTimeoutTimer* timer) noexcept;
            void cancel_bound_timeout_timer() noexcept;

            void on_cold_dns_resolved(std::expected<galay::kernel::Host, IOError> resolved) noexcept;

        private:
            using SuspendOpFn = bool (*)(StateMachineOp&, void*);

            bool start_cold_dns(galay::kernel::Waker waker,
                                void* handle_addr,
                                SuspendOpFn suspend_fn);
            void cancel_cold_dns_token() noexcept;

            std::optional<StateMachineOp> m_op;
            std::optional<RedisVoidResult> m_ready_result;
            std::unique_ptr<ColdDnsParams> m_cold_params;
            std::shared_ptr<std::atomic<bool>> m_cold_live_token;
            galay::kernel::Waker m_cold_waker;
            void* m_caller_handle_addr = nullptr;
            SuspendOpFn m_suspend_op_fn = nullptr;
            galay::kernel::InlineIoTimeoutTimer* m_observed_inline_timer = nullptr;
            galay::kernel::TimeoutTimer* m_observed_raw_timer = nullptr;
        };
    } // namespace detail

    using RedisBufferResult = detail::RedisBufferExchangeResult;
    using RedisExchangeOperation = detail::RedisExchangeOperation<detail::RedisExchangeResult>;
    using RedisBufferExchangeOperation = detail::RedisExchangeOperation<detail::RedisBufferExchangeResult>;
    using RedisConnectOperation = detail::RedisConnectOperation;

#ifdef GALAY_SSL_FEATURE_ENABLED
    namespace detail
    {
        using RedissCommandResult =
            std::expected<std::optional<std::vector<RedisValue>>, RedisError>;

        template<typename ResultT = RedissCommandResult>
        struct RedissExchangeSharedStateT
        {
            using Phase = RedisExchangePhase;

            RedissExchangeSharedStateT(RedissClientImpl* impl,
                                       std::string encoded_command,
                                       size_t expected_replies,
                                       bool recv_only,
                                       std::vector<RedisValue>* external_values = nullptr,
                                       uint8_t state_flags = 0);

            RedissExchangeSharedStateT(RedissClientImpl* impl,
                                       std::string_view encoded_command,
                                       size_t expected_replies,
                                       bool recv_only,
                                       std::vector<RedisValue>* external_values = nullptr,
                                       uint8_t state_flags = 0);

            RedissExchangeSharedStateT(RedissClientImpl* impl,
                                       std::span<const RedisCommandView> commands,
                                       std::vector<RedisValue>* external_values = nullptr);

            [[nodiscard]] std::string_view active_encoded_view() const noexcept
            {
                return core.active_encoded_view();
            }

            [[nodiscard]] std::vector<RedisValue>& target_values() noexcept
            {
                return core.target_values();
            }

            RedisExchangeProtocolCore<ResultT> core;
            std::array<struct iovec, 2> read_iovecs{};
            RedissClientImpl* impl = nullptr;
            char* read_buffer = nullptr;
            size_t read_iov_count = 0;
            size_t read_length = 0;
        };

        using RedissExchangeSharedState = RedissExchangeSharedStateT<RedissCommandResult>;
        using RedissBufferExchangeSharedState = RedissExchangeSharedStateT<RedisBufferExchangeResult>;

        template<typename ResultT = RedissCommandResult>
        struct RedissExchangeMachineT
        {
            using result_type = ResultT;

            explicit RedissExchangeMachineT(RedissExchangeSharedStateT<ResultT> state);

            galay::ssl::SslMachineAction<result_type> advance();
            void on_handshake(std::expected<void, galay::ssl::SslError> result);
            void on_recv(std::expected<size_t, galay::ssl::SslError> result);
            void on_send(std::expected<size_t, galay::ssl::SslError> result);
            void on_shutdown(std::expected<void, galay::ssl::SslError> result);

        private:
            bool prepare_read_window();
            void set_error(RedisError error) noexcept;
            void set_send_error(const galay::ssl::SslError& ssl_error) noexcept;
            void set_recv_error(const galay::ssl::SslError& ssl_error) noexcept;

            RedissExchangeSharedStateT<ResultT> m_state;
        };

        using RedissExchangeMachine = RedissExchangeMachineT<RedissCommandResult>;
        using RedissBufferExchangeMachine = RedissExchangeMachineT<RedisBufferExchangeResult>;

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

            using PendingCommand = RedisHandshakeProtocolState::PendingCommand;

            RedissConnectSharedState(RedissClientImpl* impl,
                                     galay::kernel::Host resolved_host,
                                     std::string ip,
                                     int32_t port,
                                     RedisConnectOptions options);

            galay::kernel::Host host;
            std::string ip;
            RedisHandshakeProtocolState handshake;
            std::array<struct iovec, 2> read_iovecs{};
            std::optional<RedisVoidResult> result;
            RedissClientImpl* impl = nullptr;
            char* read_buffer = nullptr;
            size_t read_iov_count = 0;
            size_t read_length = 0;
            int32_t port = 0;
            Phase phase = Phase::Connect;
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

        template<typename ResultT = RedissCommandResult>
        class RedissExchangeOperationT
        {
        public:
            using StateMachineOp =
                galay::ssl::SslStateMachineAwaitable<RedissExchangeMachineT<ResultT>>;
            using result_type = ResultT;
            static constexpr bool kSupportsPostSuspendTimeoutBind = true;

            RedissExchangeOperationT(StateMachineOp op,
                                     RedissClientImpl* impl = nullptr,
                                     std::chrono::milliseconds send_timeout = std::chrono::milliseconds(-1),
                                     std::chrono::milliseconds recv_timeout = std::chrono::milliseconds(-1),
                                     bool has_send_payload = false) noexcept;

            RedissExchangeOperationT(const RedissExchangeOperationT&) = delete;
            RedissExchangeOperationT& operator=(const RedissExchangeOperationT&) = delete;
            RedissExchangeOperationT(RedissExchangeOperationT&& other) noexcept;
            RedissExchangeOperationT& operator=(RedissExchangeOperationT&& other) noexcept;
            ~RedissExchangeOperationT() noexcept;

            [[nodiscard("timeout() moves the awaitable into a returned WithTimeout wrapper")]]
            auto timeout(std::chrono::milliseconds t) &&
            {
                m_use_config_timeout = false;
                return galay::kernel::WithTimeout<RedissExchangeOperationT<ResultT>>{std::move(*this), t};
            }

            [[nodiscard("timeout() moves the awaitable into a returned WithTimeout wrapper")]]
            auto timeout(std::chrono::milliseconds t) &
            {
                m_use_config_timeout = false;
                return galay::kernel::WithTimeout<RedissExchangeOperationT<ResultT>>{*this, t};
            }

            bool await_ready() { return m_op.await_ready(); }

            template<typename Promise>
            bool await_suspend(std::coroutine_handle<Promise> handle)
            {
                const bool suspended = m_op.await_suspend(handle);
                if (!suspended) {
                    return false;
                }
                if (m_use_config_timeout) {
                    auto* waiter_state = handle.promise().task_ref_view().state();
                    galay::kernel::Scheduler* scheduler =
                        waiter_state != nullptr ? waiter_state->m_scheduler : nullptr;
                    return arm_initial_config_timeout(
                        scheduler,
                        waiter_state,
                        galay::kernel::Waker(handle));
                }
                return true;
            }

            result_type await_resume();

            void mark_timeout() { m_op.mark_timeout(); }
            bool owns_io_registration() noexcept
            {
                return galay::kernel::detail::awaitable_still_owns_io_registration(m_op);
            }
            galay::kernel::IOController* io_registration_controller() noexcept
            {
                return m_op.io_registration_controller();
            }
            uint8_t owned_io_slot_mask() noexcept
            {
                return m_op.owned_io_slot_mask();
            }
            void bind_timeout_timer(galay::kernel::TimeoutTimer* timer) noexcept
            {
                m_op.bind_timeout_timer(timer);
            }
            void bind_inline_timeout_timer(galay::kernel::InlineIoTimeoutTimer* timer) noexcept
            {
                m_op.bind_inline_timeout_timer(timer);
            }
            void cancel_bound_timeout_timer() noexcept
            {
                m_op.cancel_bound_timeout_timer();
            }

        private:
            static void on_enter_recv_trampoline(void* ctx) noexcept;
            void on_enter_recv_phase() noexcept;
            bool arm_initial_config_timeout(galay::kernel::Scheduler* scheduler,
                                            galay::kernel::TaskState* waiter_state,
                                            galay::kernel::Waker fallback_waker);
            bool arm_phase_timeout_on_owner(std::chrono::milliseconds duration);
            void cancel_config_timer() noexcept;
            void detach_impl_hook() noexcept;

            StateMachineOp m_op;
            RedissClientImpl* m_impl = nullptr;
            galay::kernel::InlineIoTimeoutTimer m_config_inline_timer{};
            galay::kernel::TimeoutTimer::ptr m_config_fallback_timer{};
            galay::kernel::Scheduler* m_config_scheduler = nullptr;
            galay::kernel::TaskState* m_config_waiter_state = nullptr;
            std::chrono::milliseconds m_send_timeout{-1};
            std::chrono::milliseconds m_recv_timeout{-1};
            bool m_has_send_payload = false;
            bool m_use_config_timeout = false;
            bool m_using_config_inline_timer = false;
        };

        using RedissExchangeOperation = RedissExchangeOperationT<RedissCommandResult>;
        using RedissBufferExchangeOperation = RedissExchangeOperationT<RedisBufferExchangeResult>;

        class RedissConnectOperation : public galay::kernel::TimeoutTimerBinding,
                                       public galay::kernel::TimeoutMethods<RedissConnectOperation>
        {
        public:
            using StateMachineOp =
                galay::kernel::StateMachineAwaitable<RedissConnectMachine>;
            using result_type = RedisVoidResult;
            static constexpr bool kSupportsPostSuspendTimeoutBind = true;

            struct ColdDnsParams
            {
                RedissClientImpl* impl = nullptr;
                std::string host;
                std::string server_name;
                int32_t port = 0;
                RedisConnectOptions options;
            };

            explicit RedissConnectOperation(StateMachineOp op) noexcept;
            explicit RedissConnectOperation(RedisVoidResult ready_result) noexcept;
            explicit RedissConnectOperation(std::unique_ptr<ColdDnsParams> cold_params) noexcept;

            RedissConnectOperation(const RedissConnectOperation&) = delete;
            RedissConnectOperation& operator=(const RedissConnectOperation&) = delete;
            RedissConnectOperation(RedissConnectOperation&& other) noexcept;
            RedissConnectOperation& operator=(RedissConnectOperation&& other) noexcept;
            ~RedissConnectOperation();

            bool await_ready();

            template<typename Promise>
            bool await_suspend(std::coroutine_handle<Promise> handle)
            {
                if (m_op.has_value()) {
                    return m_op->await_suspend(handle);
                }
                if (m_ready_result.has_value()) {
                    return false;
                }
                auto suspend_fn = +[](StateMachineOp& op, void* raw_addr) -> bool {
                    return op.await_suspend(std::coroutine_handle<Promise>::from_address(raw_addr));
                };
                return start_cold_dns(galay::kernel::Waker(handle), handle.address(), suspend_fn);
            }

            result_type await_resume();

            void mark_timeout();
            bool owns_io_registration() noexcept;
            galay::kernel::IOController* io_registration_controller() noexcept;
            uint8_t owned_io_slot_mask() noexcept;
            void bind_timeout_timer(galay::kernel::TimeoutTimer* timer) noexcept;
            void bind_inline_timeout_timer(galay::kernel::InlineIoTimeoutTimer* timer) noexcept;
            void cancel_bound_timeout_timer() noexcept;

            void on_cold_dns_resolved(std::expected<galay::kernel::Host, IOError> resolved) noexcept;

        private:
            using SuspendOpFn = bool (*)(StateMachineOp&, void*);

            bool start_cold_dns(galay::kernel::Waker waker,
                                void* handle_addr,
                                SuspendOpFn suspend_fn);
            void cancel_cold_dns_token() noexcept;

            std::optional<StateMachineOp> m_op;
            std::optional<RedisVoidResult> m_ready_result;
            std::unique_ptr<ColdDnsParams> m_cold_params;
            std::shared_ptr<std::atomic<bool>> m_cold_live_token;
            galay::kernel::Waker m_cold_waker;
            void* m_caller_handle_addr = nullptr;
            SuspendOpFn m_suspend_op_fn = nullptr;
            galay::kernel::InlineIoTimeoutTimer* m_observed_inline_timer = nullptr;
            galay::kernel::TimeoutTimer* m_observed_raw_timer = nullptr;
        };
    } // namespace detail
#endif

#endif // GALAY_REDIS_DETAILS_AWAITABLE_H
