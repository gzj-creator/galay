#ifndef GALAY_REDIS_DETAILS_AWAITABLE_INL
#define GALAY_REDIS_DETAILS_AWAITABLE_INL

/**
 * @file awaitable.inl
 * @brief Redis 客户端状态机等待体模板实现
 * @details 仅由 async/client.cc 在辅助解析函数定义之后包含。
 */

    template<RingBufferBackendStrategy Strategy, typename ResultT>
    detail::RedisExchangeSharedState<Strategy, ResultT>::RedisExchangeSharedState(
        RedisClient<Strategy>& client,
        std::string encoded_command_in,
        size_t expected_replies_in,
        bool recv_only_in,
        std::vector<RedisValue>* external_values_in,
        uint8_t state_flags_in)
        : encoded_cmd(std::move(encoded_command_in))
        , external_values(external_values_in)
        , client(&client)
        , expected_replies(expected_replies_in)
        , recv_only(recv_only_in)
    {
        if (recv_only) {
            encoded_cmd.clear();
        } else if (!encoded_cmd.empty() && expected_replies > 0) {
            if ((state_flags_in & kRedisCmdFlagKnown) != 0 &&
                (state_flags_in & kRedisCmdFlagHasPubSub) == 0) {
                sets_transaction = (state_flags_in & kRedisCmdFlagSetsTx) != 0;
                clears_transaction = (state_flags_in & kRedisCmdFlagClearsTx) != 0;
                sets_watch = (state_flags_in & kRedisCmdFlagSetsWatch) != 0;
                clears_watch = (state_flags_in & kRedisCmdFlagClearsWatch) != 0;
            } else {
                const auto info = detail::inspect_encoded_commands(
                    encoded_cmd, expected_replies, client.state_tracker());
                expected_replies = info.expected_replies;
                expect_pubsub_reply = info.has_pubsub_command;
                sets_transaction = info.sets_transaction;
                clears_transaction = info.clears_transaction;
                sets_watch = info.sets_watch;
                clears_watch = info.clears_watch;
            }
        }
        if (external_values != nullptr) {
            external_values->clear();
            if (external_values->capacity() < expected_replies) {
                external_values->reserve(expected_replies);
            }
        } else {
            values.reserve(std::min<size_t>(expected_replies, 256));
        }
        if (expected_replies == 0 && (recv_only || encoded_cmd.empty())) {
            if constexpr (std::is_same_v<ResultT, RedisBufferExchangeResult>) {
                result = size_t{0};
            } else {
                result = std::optional<std::vector<RedisValue>>(std::vector<RedisValue>{});
            }
            phase = RedisExchangeSharedState<Strategy, ResultT>::Phase::Done;
        }
    }

    template<RingBufferBackendStrategy Strategy, typename ResultT>
    detail::RedisExchangeSharedState<Strategy, ResultT>::RedisExchangeSharedState(
        RedisClient<Strategy>& client,
        std::string_view encoded_command_in,
        size_t expected_replies_in,
        bool recv_only_in,
        std::vector<RedisValue>* external_values_in,
        uint8_t state_flags_in)
        : external_values(external_values_in)
        , encoded_view(recv_only_in ? std::string_view{} : encoded_command_in)
        , client(&client)
        , expected_replies(expected_replies_in)
        , recv_only(recv_only_in)
    {
        if (!recv_only && !encoded_view.empty() && expected_replies > 0) {
            if ((state_flags_in & kRedisCmdFlagKnown) != 0 &&
                (state_flags_in & kRedisCmdFlagHasPubSub) == 0) {
                sets_transaction = (state_flags_in & kRedisCmdFlagSetsTx) != 0;
                clears_transaction = (state_flags_in & kRedisCmdFlagClearsTx) != 0;
                sets_watch = (state_flags_in & kRedisCmdFlagSetsWatch) != 0;
                clears_watch = (state_flags_in & kRedisCmdFlagClearsWatch) != 0;
            } else {
                const auto info = detail::inspect_encoded_commands(
                    encoded_view, expected_replies, client.state_tracker());
                expected_replies = info.expected_replies;
                expect_pubsub_reply = info.has_pubsub_command;
                sets_transaction = info.sets_transaction;
                clears_transaction = info.clears_transaction;
                sets_watch = info.sets_watch;
                clears_watch = info.clears_watch;
            }
        }
        if (external_values != nullptr) {
            external_values->clear();
            if (external_values->capacity() < expected_replies) {
                external_values->reserve(expected_replies);
            }
        } else {
            values.reserve(std::min<size_t>(expected_replies, 256));
        }
        if (expected_replies == 0 && (recv_only || encoded_view.empty())) {
            if constexpr (std::is_same_v<ResultT, RedisBufferExchangeResult>) {
                result = size_t{0};
            } else {
                result = std::optional<std::vector<RedisValue>>(std::vector<RedisValue>{});
            }
            phase = RedisExchangeSharedState<Strategy, ResultT>::Phase::Done;
        }
    }

    template<RingBufferBackendStrategy Strategy, typename ResultT>
    detail::RedisExchangeSharedState<Strategy, ResultT>::RedisExchangeSharedState(
        RedisClient<Strategy>& client,
        std::span<const RedisCommandView> commands,
        std::vector<RedisValue>* external_values_in)
        : external_values(external_values_in)
        , client(&client)
        , expected_replies(commands.size())
    {
        if (external_values != nullptr) {
            external_values->clear();
        }
        if (expected_replies == 0) {
            if constexpr (std::is_same_v<ResultT, RedisBufferExchangeResult>) {
                result = size_t{0};
            } else {
                result = std::optional<std::vector<RedisValue>>(std::vector<RedisValue>{});
            }
            phase = RedisExchangeSharedState<Strategy, ResultT>::Phase::Done;
            return;
        }

        static thread_local protocol::RespEncoder encoder;
        size_t encoded_bytes = 0;
        for (const auto& cmd_view : commands) {
            encoded_bytes += !cmd_view.encoded.empty()
                                 ? cmd_view.encoded.size()
                                 : detail::estimate_resp_command_bytes(cmd_view.command, cmd_view.args);
        }

        uint8_t batch_flags = kRedisCmdFlagKnown;
        bool all_commands_named = true;
        encoded_cmd.reserve(encoded_bytes);
        for (const auto& cmd_view : commands) {
            if (!cmd_view.command.empty()) {
                batch_flags = detail::advance_redis_command_state_flags(batch_flags, cmd_view.command);
            } else {
                all_commands_named = false;
            }
            if (!cmd_view.encoded.empty()) {
                encoded_cmd.append(cmd_view.encoded.data(), cmd_view.encoded.size());
            } else {
                encoder.append_command_fast(encoded_cmd, cmd_view.command, cmd_view.args);
            }
        }

        if (all_commands_named && (batch_flags & kRedisCmdFlagHasPubSub) == 0) {
            sets_transaction = (batch_flags & kRedisCmdFlagSetsTx) != 0;
            clears_transaction = (batch_flags & kRedisCmdFlagClearsTx) != 0;
            sets_watch = (batch_flags & kRedisCmdFlagSetsWatch) != 0;
            clears_watch = (batch_flags & kRedisCmdFlagClearsWatch) != 0;
        } else {
            const auto info = detail::inspect_encoded_commands(
                encoded_cmd, expected_replies, client.state_tracker());
            expected_replies = info.expected_replies;
            expect_pubsub_reply = info.has_pubsub_command;
            sets_transaction = info.sets_transaction;
            clears_transaction = info.clears_transaction;
            sets_watch = info.sets_watch;
            clears_watch = info.clears_watch;
        }
        if (external_values != nullptr) {
            if (external_values->capacity() < expected_replies) {
                external_values->reserve(expected_replies);
            }
        } else {
            values.reserve(std::min<size_t>(expected_replies, 256));
        }
    }

    template<RingBufferBackendStrategy Strategy, typename ResultT>
    detail::RedisExchangeMachine<Strategy, ResultT>::RedisExchangeMachine(
        RedisExchangeSharedState<Strategy, ResultT> state)
        : m_state(std::move(state))
    {
    }

    template<RingBufferBackendStrategy Strategy, typename ResultT>
    void detail::RedisExchangeMachine<Strategy, ResultT>::apply_command_state_on_send() noexcept
    {
        if (m_state.client == nullptr) {
            return;
        }
        auto& tracker = m_state.client->state_tracker();
        if (m_state.sets_transaction) {
            tracker.in_transaction = true;
        }
        if (m_state.sets_watch) {
            tracker.watched = true;
        }
    }

    template<RingBufferBackendStrategy Strategy, typename ResultT>
    void detail::RedisExchangeMachine<Strategy, ResultT>::apply_command_state_on_complete() noexcept
    {
        if (m_state.client == nullptr) {
            return;
        }
        auto& tracker = m_state.client->state_tracker();
        if (m_state.clears_transaction) {
            tracker.in_transaction = false;
            tracker.watched = false;
        } else if (m_state.clears_watch) {
            tracker.watched = false;
        }
    }

    template<RingBufferBackendStrategy Strategy, typename ResultT>
    void detail::RedisExchangeMachine<Strategy, ResultT>::complete_empty() noexcept
    {
        if constexpr (std::is_same_v<ResultT, RedisBufferExchangeResult>) {
            m_state.result = size_t{0};
        } else {
            m_state.result = std::optional<std::vector<RedisValue>>(std::vector<RedisValue>{});
        }
        m_state.phase = RedisExchangeSharedState<Strategy, ResultT>::Phase::Done;
    }

    template<RingBufferBackendStrategy Strategy, typename ResultT>
    void detail::RedisExchangeMachine<Strategy, ResultT>::complete_values() noexcept
    {
        if constexpr (std::is_same_v<ResultT, RedisBufferExchangeResult>) {
            m_state.result = m_state.target_values().size();
        } else {
            auto values = std::move(m_state.values);
            m_state.result = std::optional<std::vector<RedisValue>>(std::move(values));
        }
        m_state.phase = RedisExchangeSharedState<Strategy, ResultT>::Phase::Done;
    }

    template<RingBufferBackendStrategy Strategy, typename ResultT>
    void detail::RedisExchangeMachine<Strategy, ResultT>::set_error(RedisError error) noexcept
    {
        if (m_state.client != nullptr && detail::invalidates_redis_connection(error)) {
            m_state.client->set_closed(true);
        }
        m_state.result = std::unexpected(std::move(error));
        m_state.phase = RedisExchangeSharedState<Strategy, ResultT>::Phase::Invalid;
    }

    template<RingBufferBackendStrategy Strategy, typename ResultT>
    void detail::RedisExchangeMachine<Strategy, ResultT>::set_send_error(const IOError& io_error) noexcept
    {
        if (m_state.client != nullptr && detail::invalidates_redis_connection(io_error)) {
            m_state.client->set_closed(true);
        }
        set_error(detail::map_io_error_to_redis_error(
            io_error,
            RedisErrorType::kSend));
    }

    template<RingBufferBackendStrategy Strategy, typename ResultT>
    void detail::RedisExchangeMachine<Strategy, ResultT>::set_recv_error(const IOError& io_error) noexcept
    {
        if (m_state.client != nullptr && detail::invalidates_redis_connection(io_error)) {
            m_state.client->set_closed(true);
        }
        set_error(detail::map_io_error_to_redis_error(
            io_error,
            RedisErrorType::kRecv));
    }

    template<RingBufferBackendStrategy Strategy, typename ResultT>
    bool detail::RedisExchangeMachine<Strategy, ResultT>::prepare_read_window()
    {
        m_state.read_iov_count = m_state.client->ring_buffer().get_write_iovecs(
            m_state.read_iovecs.data(),
            m_state.read_iovecs.size());
        if (m_state.read_iov_count == 0) {
            set_error(RedisError(
                RedisErrorType::kBufferOverflow,
                "Ring buffer exhausted before parsing complete response"));
            return false;
        }
        return true;
    }

    template<RingBufferBackendStrategy Strategy, typename ResultT>
    std::expected<bool, RedisError> detail::RedisExchangeMachine<Strategy, ResultT>::try_parse_replies()
    {
        bool parse_error = false;
        const bool done = detail::parse_replies_from_ring_buffer(
            m_state.client->ring_buffer(),
            m_state.client->parser(),
            m_state.expected_replies,
            m_state.target_values(),
            parse_error,
            m_state.recv_only,
            m_state.expect_pubsub_reply,
            &m_state.client->state_tracker(),
            &m_state.client->push_handler());
        if (parse_error) {
            return std::unexpected(RedisError(
                RedisErrorType::kParse,
                "Parse error"));
        }
        return done;
    }

    template<RingBufferBackendStrategy Strategy, typename ResultT>
    galay::kernel::MachineAction<typename detail::RedisExchangeMachine<Strategy, ResultT>::result_type>
    detail::RedisExchangeMachine<Strategy, ResultT>::advance()
    {
        if (m_state.result.has_value()) {
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
        }

        const std::string_view encoded_view = m_state.active_encoded_view();
        switch (m_state.phase) {
        case RedisExchangeSharedState<Strategy, ResultT>::Phase::Invalid:
            set_error(RedisError(
                RedisErrorType::kInternal,
                "Redis exchange machine in invalid state"));
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
        case RedisExchangeSharedState<Strategy, ResultT>::Phase::Start:
            if (m_state.client == nullptr || !m_state.client->is_connected()) {
                set_error(RedisError(
                    RedisErrorType::kConnectionClosed,
                    "Redis client is not connected"));
                return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
            }
            if (m_state.expected_replies == 0 && (m_state.recv_only || encoded_view.empty())) {
                complete_empty();
                return galay::kernel::MachineAction<result_type>::continue_();
            }
            if (!m_state.recv_only && !encoded_view.empty()) {
                apply_command_state_on_send();
                m_state.phase = RedisExchangeSharedState<Strategy, ResultT>::Phase::Send;
            } else {
                m_state.phase = RedisExchangeSharedState<Strategy, ResultT>::Phase::Parse;
            }
            return galay::kernel::MachineAction<result_type>::continue_();
        case RedisExchangeSharedState<Strategy, ResultT>::Phase::Send:
            if (m_state.sent >= encoded_view.size()) {
                if (m_state.expected_replies == 0) {
                    apply_command_state_on_complete();
                    complete_empty();
                    return galay::kernel::MachineAction<result_type>::continue_();
                }
                m_state.phase = RedisExchangeSharedState<Strategy, ResultT>::Phase::Parse;
                return galay::kernel::MachineAction<result_type>::continue_();
            }
            return galay::kernel::MachineAction<result_type>::wait_write(
                encoded_view.data() + m_state.sent,
                encoded_view.size() - m_state.sent);
        case RedisExchangeSharedState<Strategy, ResultT>::Phase::Parse: {
            auto parsed = try_parse_replies();
            if (!parsed.has_value()) {
                set_error(std::move(parsed.error()));
                return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
            }
            if (parsed.value()) {
                apply_command_state_on_complete();
                complete_values();
                return galay::kernel::MachineAction<result_type>::continue_();
            }
            if (!prepare_read_window()) {
                return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
            }
            return galay::kernel::MachineAction<result_type>::wait_readv(
                m_state.read_iovecs.data(),
                m_state.read_iov_count);
        }
        case RedisExchangeSharedState<Strategy, ResultT>::Phase::Done:
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
        }

        set_error(RedisError(
            RedisErrorType::kInternal,
            "Unknown redis exchange machine state"));
        return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
    }

    template<RingBufferBackendStrategy Strategy, typename ResultT>
    void detail::RedisExchangeMachine<Strategy, ResultT>::on_read(std::expected<size_t, IOError> result)
    {
        if (m_state.result.has_value()) {
            return;
        }
        if (!result.has_value()) {
            set_recv_error(result.error());
            return;
        }
        if (result.value() == 0) {
            set_error(RedisError(
                RedisErrorType::kConnectionClosed,
                "Connection closed"));
            return;
        }

        m_state.client->ring_buffer().produce(result.value());
        m_state.phase = RedisExchangeSharedState<Strategy, ResultT>::Phase::Parse;
    }

    template<RingBufferBackendStrategy Strategy, typename ResultT>
    void detail::RedisExchangeMachine<Strategy, ResultT>::on_write(std::expected<size_t, IOError> result)
    {
        if (m_state.result.has_value()) {
            return;
        }
        if (!result.has_value()) {
            set_send_error(result.error());
            return;
        }
        if (result.value() == 0) {
            set_error(RedisError(
                RedisErrorType::kSend,
                "Send returned 0"));
            return;
        }

        m_state.sent += result.value();
        if (m_state.sent >= m_state.active_encoded_view().size()) {
            if (m_state.expected_replies == 0) {
                apply_command_state_on_complete();
                complete_empty();
            } else {
                m_state.phase = RedisExchangeSharedState<Strategy, ResultT>::Phase::Parse;
                m_state.phase_timer_hook.notify_enter_recv();
            }
        }
    }

    template<RingBufferBackendStrategy Strategy>
    detail::RedisConnectSharedState<Strategy>::RedisConnectSharedState(RedisClient<Strategy>& client,
                                                                       galay::kernel::Host resolved_host,
                                                                       std::string ip_in,
                                                                       int32_t port_in,
                                                                       std::string username_in,
                                                                       std::string password_in,
                                                                       int32_t db_index_in,
                                                                       int version_in)
        : host(resolved_host)
        , ip(std::move(ip_in))
        , username(std::move(username_in))
        , password(std::move(password_in))
        , client(&client)
        , port(port_in)
        , db_index(db_index_in)
        , version(version_in)
    {
        client.ring_buffer().clear();
        client.parser().reset();
        client.state_tracker().reset();
    }

    template<RingBufferBackendStrategy Strategy>
    detail::RedisConnectMachine<Strategy>::RedisConnectMachine(
        RedisConnectSharedState<Strategy> state)
        : m_state(std::move(state))
    {
    }

    template<RingBufferBackendStrategy Strategy>
    void detail::RedisConnectMachine<Strategy>::set_error(RedisError error) noexcept
    {
        if (m_state.client != nullptr) {
            const int fd = m_state.client->socket().handle().fd;
            if (fd >= 0) {
                // Best-effort socket shutdown so failed AUTH/SELECT/HELLO never leaves socket open.
                (void)::shutdown(fd, SHUT_RDWR);
            }
            m_state.client->set_closed(true);
        }
        m_state.result = std::unexpected(std::move(error));
        m_state.phase = RedisConnectSharedState<Strategy>::Phase::Invalid;
    }

    template<RingBufferBackendStrategy Strategy>
    void detail::RedisConnectMachine<Strategy>::set_connect_error(const IOError& io_error) noexcept
    {
        set_error(detail::map_io_error_to_redis_error(
            io_error,
            RedisErrorType::kConnection));
    }

    template<RingBufferBackendStrategy Strategy>
    void detail::RedisConnectMachine<Strategy>::set_send_error(const IOError& io_error) noexcept
    {
        set_error(detail::map_io_error_to_redis_error(
            io_error,
            RedisErrorType::kSend));
    }

    template<RingBufferBackendStrategy Strategy>
    void detail::RedisConnectMachine<Strategy>::set_recv_error(const IOError& io_error) noexcept
    {
        set_error(detail::map_io_error_to_redis_error(
            io_error,
            RedisErrorType::kRecv));
    }

    template<RingBufferBackendStrategy Strategy>
    bool detail::RedisConnectMachine<Strategy>::prepare_read_window()
    {
        m_state.read_iov_count = m_state.client->ring_buffer().get_write_iovecs(
            m_state.read_iovecs.data(),
            m_state.read_iovecs.size());
        if (m_state.read_iov_count == 0) {
            set_error(RedisError(
                RedisErrorType::kBufferOverflow,
                "No writable iovec for response"));
            return false;
        }
        return true;
    }

    template<RingBufferBackendStrategy Strategy>
    bool detail::RedisConnectMachine<Strategy>::prepare_next_command()
    {
        RedisCommandBuilder builder;
        if (!m_state.hello_sent && m_state.version == 3) {
            m_state.pending_command = RedisConnectSharedState<Strategy>::PendingCommand::Hello;
            m_state.hello_sent = true;
            if (!m_state.username.empty() || !m_state.password.empty()) {
                m_state.auth_sent = true;
                const std::string_view user = m_state.username.empty()
                    ? std::string_view("default")
                    : std::string_view(m_state.username);
                const std::array<std::string_view, 4> args{"3", "AUTH", user, m_state.password};
                m_state.encoded_cmd = builder.command("HELLO", args).encoded;
            } else {
                const std::array<std::string_view, 1> args{"3"};
                m_state.encoded_cmd = builder.command("HELLO", args).encoded;
            }
            m_state.sent = 0;
            return true;
        }

        if (!m_state.auth_sent && (!m_state.username.empty() || !m_state.password.empty())) {
            m_state.pending_command = RedisConnectSharedState<Strategy>::PendingCommand::Auth;
            m_state.auth_sent = true;
            m_state.encoded_cmd = m_state.username.empty()
                ? builder.auth(m_state.password).encoded
                : builder.auth(m_state.username, m_state.password).encoded;
            m_state.sent = 0;
            return true;
        }

        if (!m_state.select_sent && m_state.db_index != 0) {
            m_state.pending_command = RedisConnectSharedState<Strategy>::PendingCommand::Select;
            m_state.select_sent = true;
            m_state.encoded_cmd = builder.select(m_state.db_index).encoded;
            m_state.sent = 0;
            return true;
        }

        m_state.pending_command = RedisConnectSharedState<Strategy>::PendingCommand::None;
        m_state.encoded_cmd.clear();
        return false;
    }

    template<RingBufferBackendStrategy Strategy>
    std::expected<bool, RedisError> detail::RedisConnectMachine<Strategy>::try_parse_reply()
    {
        bool parse_error = false;
        const bool done = detail::parse_replies_from_ring_buffer(
            m_state.client->ring_buffer(),
            m_state.client->parser(),
            1,
            m_state.values,
            parse_error,
            false,
            false,
            &m_state.client->state_tracker(),
            &m_state.client->push_handler());

        if (parse_error) {
            return std::unexpected(RedisError(
                RedisErrorType::kParse,
                "Parse response error"));
        }
        if (!done) {
            return false;
        }
        if (m_state.values.empty()) {
            return std::unexpected(RedisError(
                RedisErrorType::kParse,
                "Empty response"));
        }

        RedisValue reply = std::move(m_state.values.front());
        m_state.values.clear();
        if (reply.is_error()) {
            const bool is_auth_error =
                m_state.pending_command == RedisConnectSharedState<Strategy>::PendingCommand::Auth ||
                (m_state.pending_command == RedisConnectSharedState<Strategy>::PendingCommand::Hello &&
                 (!m_state.username.empty() || !m_state.password.empty()));
            const auto error_type = is_auth_error
                ? RedisErrorType::kAuth
                : RedisErrorType::kInvalid;
            return std::unexpected(RedisError(error_type, reply.to_error()));
        }

        if (prepare_next_command()) {
            m_state.phase = RedisConnectSharedState<Strategy>::Phase::Send;
        } else {
            m_state.client->set_connected(true);
            m_state.phase = RedisConnectSharedState<Strategy>::Phase::Done;
            m_state.result = RedisVoidResult{};
        }
        return true;
    }

    template<RingBufferBackendStrategy Strategy>
    galay::kernel::MachineAction<typename detail::RedisConnectMachine<Strategy>::result_type>
    detail::RedisConnectMachine<Strategy>::advance()
    {
        if (m_state.result.has_value()) {
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
        }

        switch (m_state.phase) {
        case RedisConnectSharedState<Strategy>::Phase::Invalid:
            set_error(RedisError(
                RedisErrorType::kInternal,
                "Redis connect machine in invalid state"));
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
        case RedisConnectSharedState<Strategy>::Phase::Connect:
            return galay::kernel::MachineAction<result_type>::wait_connect(m_state.host);
        case RedisConnectSharedState<Strategy>::Phase::Send:
            if (m_state.sent >= m_state.encoded_cmd.size()) {
                m_state.phase = RedisConnectSharedState<Strategy>::Phase::Parse;
                return galay::kernel::MachineAction<result_type>::continue_();
            }
            return galay::kernel::MachineAction<result_type>::wait_write(
                m_state.encoded_cmd.data() + m_state.sent,
                m_state.encoded_cmd.size() - m_state.sent);
        case RedisConnectSharedState<Strategy>::Phase::Parse: {
            auto parsed = try_parse_reply();
            if (!parsed.has_value()) {
                set_error(std::move(parsed.error()));
                return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
            }
            if (parsed.value()) {
                return galay::kernel::MachineAction<result_type>::continue_();
            }
            if (!prepare_read_window()) {
                return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
            }
            return galay::kernel::MachineAction<result_type>::wait_readv(
                m_state.read_iovecs.data(),
                m_state.read_iov_count);
        }
        case RedisConnectSharedState<Strategy>::Phase::Done:
            if (!m_state.result.has_value()) {
                m_state.result = RedisVoidResult{};
            }
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
        }

        set_error(RedisError(
            RedisErrorType::kInternal,
            "Unknown redis connect machine state"));
        return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
    }

    template<RingBufferBackendStrategy Strategy>
    void detail::RedisConnectMachine<Strategy>::on_connect(std::expected<void, IOError> result)
    {
        if (m_state.result.has_value()) {
            return;
        }
        if (!result.has_value()) {
            set_connect_error(result.error());
            return;
        }

        m_state.client->set_closed(false);
        if (prepare_next_command()) {
            m_state.phase = RedisConnectSharedState<Strategy>::Phase::Send;
        } else {
            m_state.client->set_connected(true);
            m_state.phase = RedisConnectSharedState<Strategy>::Phase::Done;
            m_state.result = RedisVoidResult{};
        }
    }

    template<RingBufferBackendStrategy Strategy>
    void detail::RedisConnectMachine<Strategy>::on_read(std::expected<size_t, IOError> result)
    {
        if (m_state.result.has_value()) {
            return;
        }
        if (!result.has_value()) {
            set_recv_error(result.error());
            return;
        }
        if (result.value() == 0) {
            set_error(RedisError(
                RedisErrorType::kConnectionClosed,
                "Connection closed"));
            return;
        }

        m_state.client->ring_buffer().produce(result.value());
        m_state.phase = RedisConnectSharedState<Strategy>::Phase::Parse;
    }

    template<RingBufferBackendStrategy Strategy>
    void detail::RedisConnectMachine<Strategy>::on_write(std::expected<size_t, IOError> result)
    {
        if (m_state.result.has_value()) {
            return;
        }
        if (!result.has_value()) {
            set_send_error(result.error());
            return;
        }
        if (result.value() == 0) {
            set_error(RedisError(
                RedisErrorType::kSend,
                "Send returned 0"));
            return;
        }

        m_state.sent += result.value();
        if (m_state.sent >= m_state.encoded_cmd.size()) {
            m_state.phase = RedisConnectSharedState<Strategy>::Phase::Parse;
        }
    }

    // ==================== RedisExchangeOperation ====================

    template<RingBufferBackendStrategy Strategy, typename ResultT>
    detail::RedisExchangeOperation<Strategy, ResultT>::RedisExchangeOperation(
        StateMachineOp op,
        std::chrono::milliseconds send_timeout,
        std::chrono::milliseconds recv_timeout) noexcept
        : m_op(std::move(op))
        , m_send_timeout(send_timeout)
        , m_recv_timeout(recv_timeout)
        , m_use_config_timeout(send_timeout >= std::chrono::milliseconds(0) ||
                               recv_timeout >= std::chrono::milliseconds(0))
    {
    }

    template<RingBufferBackendStrategy Strategy, typename ResultT>
    detail::RedisExchangeOperation<Strategy, ResultT>::RedisExchangeOperation(
        RedisExchangeOperation&& other) noexcept
        : m_op([&other]() noexcept -> StateMachineOp&& {
              if (other.m_using_config_inline_timer) {
                  other.m_op.cancel_bound_timeout_timer();
                  other.m_config_inline_timer.cancel_on_owner();
                  other.m_using_config_inline_timer = false;
              }
              return std::move(other.m_op);
          }())
        , m_config_fallback_timer(std::move(other.m_config_fallback_timer))
        , m_config_scheduler(std::exchange(other.m_config_scheduler, nullptr))
        , m_config_waiter_state(std::exchange(other.m_config_waiter_state, nullptr))
        , m_send_timeout(other.m_send_timeout)
        , m_recv_timeout(other.m_recv_timeout)
        , m_use_config_timeout(std::exchange(other.m_use_config_timeout, false))
        , m_using_config_inline_timer(false)
    {
        m_op.machine().rebind_phase_timer_hook(&other, this);
        if (m_config_fallback_timer != nullptr) {
            m_op.bind_timeout_timer(m_config_fallback_timer.get());
        }
    }

    template<RingBufferBackendStrategy Strategy, typename ResultT>
    detail::RedisExchangeOperation<Strategy, ResultT>&
    detail::RedisExchangeOperation<Strategy, ResultT>::operator=(
        RedisExchangeOperation&& other) noexcept
    {
        if (this != &other) {
            cancel_config_timer();
            m_op.cancel_bound_timeout_timer();
            if (other.m_using_config_inline_timer) {
                other.m_op.cancel_bound_timeout_timer();
                other.m_config_inline_timer.cancel_on_owner();
                other.m_using_config_inline_timer = false;
            }
            m_op = std::move(other.m_op);
            m_config_fallback_timer = std::move(other.m_config_fallback_timer);
            m_config_scheduler = std::exchange(other.m_config_scheduler, nullptr);
            m_config_waiter_state = std::exchange(other.m_config_waiter_state, nullptr);
            m_send_timeout = other.m_send_timeout;
            m_recv_timeout = other.m_recv_timeout;
            m_use_config_timeout = std::exchange(other.m_use_config_timeout, false);
            m_using_config_inline_timer = false;
            m_op.machine().rebind_phase_timer_hook(&other, this);
            if (m_config_fallback_timer != nullptr) {
                m_op.bind_timeout_timer(m_config_fallback_timer.get());
            }
        }
        return *this;
    }

    template<RingBufferBackendStrategy Strategy, typename ResultT>
    detail::RedisExchangeOperation<Strategy, ResultT>::~RedisExchangeOperation() noexcept
    {
        cancel_config_timer();
        m_op.cancel_bound_timeout_timer();
    }

    template<RingBufferBackendStrategy Strategy, typename ResultT>
    void detail::RedisExchangeOperation<Strategy, ResultT>::on_enter_recv_trampoline(void* ctx) noexcept
    {
        if (ctx != nullptr) {
            static_cast<RedisExchangeOperation<Strategy, ResultT>*>(ctx)->on_enter_recv_phase();
        }
    }

    template<RingBufferBackendStrategy Strategy, typename ResultT>
    bool detail::RedisExchangeOperation<Strategy, ResultT>::arm_phase_timeout_on_owner(
        std::chrono::milliseconds duration)
    {
        const auto effective = duration > std::chrono::milliseconds(0)
            ? duration
            : std::chrono::milliseconds(1);
        m_config_inline_timer.arm_on_owner(effective, m_config_waiter_state);
        m_op.bind_inline_timeout_timer(&m_config_inline_timer);
        const bool added = m_config_scheduler->add_raw_timer(&m_config_inline_timer);
        m_config_inline_timer.finish_arming();
        if (!added || m_config_inline_timer.timed_out()) {
            m_op.cancel_bound_timeout_timer();
            m_config_inline_timer.cancel_on_owner();
            m_using_config_inline_timer = false;
            return false;
        }
        m_using_config_inline_timer = true;
        return true;
    }

    template<RingBufferBackendStrategy Strategy, typename ResultT>
    void detail::RedisExchangeOperation<Strategy, ResultT>::on_enter_recv_phase() noexcept
    {
        if (!m_use_config_timeout ||
            m_config_scheduler == nullptr ||
            m_config_scheduler->type() != galay::kernel::kIOScheduler ||
            galay::kernel::detail::current_scheduler() != m_config_scheduler) {
            return;
        }

        if (m_using_config_inline_timer) {
            m_op.cancel_bound_timeout_timer();
            m_config_inline_timer.cancel_on_owner();
            m_using_config_inline_timer = false;
        }

        if (m_recv_timeout >= std::chrono::milliseconds(0)) {
            const auto effective = m_recv_timeout > std::chrono::milliseconds(0)
                ? m_recv_timeout
                : std::chrono::milliseconds(1);
            m_config_inline_timer.arm_on_owner(effective, m_config_waiter_state);
            m_op.bind_inline_timeout_timer(&m_config_inline_timer);
            const bool added = m_config_scheduler->add_raw_timer(&m_config_inline_timer);
            m_config_inline_timer.finish_arming();
            if (added) {
                m_using_config_inline_timer = true;
            } else {
                m_op.cancel_bound_timeout_timer();
                m_config_inline_timer.cancel_on_owner();
            }
        }
    }

    template<RingBufferBackendStrategy Strategy, typename ResultT>
    bool detail::RedisExchangeOperation<Strategy, ResultT>::arm_initial_config_timeout(
        galay::kernel::Scheduler* scheduler,
        galay::kernel::TaskState* waiter_state,
        galay::kernel::Waker fallback_waker)
    {
        if (scheduler == nullptr) {
            if (owns_io_registration()) {
                m_op.mark_timeout();
            }
            return false;
        }

        m_config_scheduler = scheduler;
        m_config_waiter_state = waiter_state;

        const bool in_send = m_op.machine().is_send_phase();
        const std::chrono::milliseconds initial_duration =
            in_send ? m_send_timeout : m_recv_timeout;

        if (scheduler->type() == galay::kernel::kIOScheduler &&
            galay::kernel::detail::current_scheduler() == scheduler) {
            if (in_send) {
                m_op.machine().set_phase_timer_hook(
                    ExchangePhaseTimerHook{&on_enter_recv_trampoline, this});
            }
            if (initial_duration < std::chrono::milliseconds(0)) {
                return true;
            }
            if (initial_duration == std::chrono::milliseconds(0)) {
                if (owns_io_registration()) {
                    if (auto* ctrl = io_registration_controller(); ctrl != nullptr) {
                        const uint8_t mask = owned_io_slot_mask();
                        if (mask != 0) {
                            (void)galay::kernel::detail::remove_timed_out_io_registration(
                                scheduler, ctrl, mask);
                        }
                    }
                    m_op.mark_timeout();
                }
                m_op.machine().set_phase_timer_hook({});
                return false;
            }
            if (!arm_phase_timeout_on_owner(initial_duration)) {
                if (owns_io_registration()) {
                    if (auto* ctrl = io_registration_controller(); ctrl != nullptr) {
                        const uint8_t mask = owned_io_slot_mask();
                        if (mask != 0) {
                            (void)galay::kernel::detail::remove_timed_out_io_registration(
                                scheduler, ctrl, mask);
                        }
                    }
                    m_op.mark_timeout();
                }
                m_op.machine().set_phase_timer_hook({});
                return false;
            }
            return true;
        }

        // Cross-scheduler fallback timer
        const std::chrono::milliseconds fallback_duration =
            initial_duration >= std::chrono::milliseconds(0) ? initial_duration : m_recv_timeout;
        if (fallback_duration < std::chrono::milliseconds(0)) {
            return true;
        }
        m_config_fallback_timer = galay::kernel::TimeoutTimer::create(fallback_duration);
        m_config_fallback_timer->set_waker(std::move(fallback_waker));
        m_op.bind_timeout_timer(m_config_fallback_timer.get());
        if (!scheduler->add_timer(m_config_fallback_timer)) {
            m_config_fallback_timer->timeout_now();
        }
        return m_config_fallback_timer->arm_waker();
    }

    template<RingBufferBackendStrategy Strategy, typename ResultT>
    void detail::RedisExchangeOperation<Strategy, ResultT>::cancel_config_timer() noexcept
    {
        m_op.machine().set_phase_timer_hook({});
        if (m_using_config_inline_timer) {
            m_using_config_inline_timer = false;
            m_config_inline_timer.cancel_on_owner();
        }
        if (m_config_fallback_timer) {
            m_config_fallback_timer->clear_waker();
            m_config_fallback_timer->cancel();
            m_config_fallback_timer.reset();
        }
    }

    template<RingBufferBackendStrategy Strategy, typename ResultT>
    typename detail::RedisExchangeOperation<Strategy, ResultT>::result_type
    detail::RedisExchangeOperation<Strategy, ResultT>::await_resume()
    {
        m_op.machine().set_phase_timer_hook({});
        if (m_using_config_inline_timer) {
            m_using_config_inline_timer = false;
            const bool timed_out = m_config_inline_timer.timed_out();
            m_config_inline_timer.cancel_on_owner();
            if (timed_out && owns_io_registration()) {
                if (auto* ctrl = io_registration_controller(); ctrl != nullptr) {
                    const uint8_t mask = owned_io_slot_mask();
                    if (mask != 0) {
                        (void)galay::kernel::detail::remove_timed_out_io_registration(
                            m_config_scheduler, ctrl, mask);
                    }
                }
                m_op.mark_timeout();
            }
            return m_op.await_resume();
        }

        if (auto timer = std::move(m_config_fallback_timer)) {
            const bool timed_out = timer->timeouted();
            timer->clear_waker();
            if (timed_out && owns_io_registration()) {
                if (auto* ctrl = io_registration_controller(); ctrl != nullptr) {
                    const uint8_t mask = owned_io_slot_mask();
                    if (mask != 0) {
                        (void)galay::kernel::detail::remove_timed_out_io_registration(
                            m_config_scheduler, ctrl, mask);
                    }
                }
                m_op.mark_timeout();
            }
            timer->cancel();
        }

        return m_op.await_resume();
    }

    // ==================== RedisConnectOperation ====================

    template<RingBufferBackendStrategy Strategy>
    detail::RedisConnectOperation<Strategy>::RedisConnectOperation(StateMachineOp op) noexcept
        : m_op(std::move(op))
    {
    }

    template<RingBufferBackendStrategy Strategy>
    detail::RedisConnectOperation<Strategy>::RedisConnectOperation(RedisVoidResult ready_result) noexcept
        : m_ready_result(std::move(ready_result))
    {
    }

    template<RingBufferBackendStrategy Strategy>
    detail::RedisConnectOperation<Strategy>::RedisConnectOperation(
        std::unique_ptr<ColdDnsParams> cold_params) noexcept
        : m_cold_params(std::move(cold_params))
    {
    }

    template<RingBufferBackendStrategy Strategy>
    detail::RedisConnectOperation<Strategy>::RedisConnectOperation(
        RedisConnectOperation&& other) noexcept
        : galay::kernel::TimeoutTimerBinding(std::move(other))
        , m_op(std::move(other.m_op))
        , m_ready_result(std::move(other.m_ready_result))
        , m_cold_params(std::move(other.m_cold_params))
        , m_cold_live_token(std::move(other.m_cold_live_token))
        , m_cold_waker(std::move(other.m_cold_waker))
        , m_caller_handle_addr(std::exchange(other.m_caller_handle_addr, nullptr))
        , m_suspend_op_fn(std::exchange(other.m_suspend_op_fn, nullptr))
        , m_observed_inline_timer(std::exchange(other.m_observed_inline_timer, nullptr))
        , m_observed_raw_timer(std::exchange(other.m_observed_raw_timer, nullptr))
    {
    }

    template<RingBufferBackendStrategy Strategy>
    detail::RedisConnectOperation<Strategy>&
    detail::RedisConnectOperation<Strategy>::operator=(RedisConnectOperation&& other) noexcept
    {
        if (this != &other) {
            cancel_cold_dns_token();
            galay::kernel::TimeoutTimerBinding::operator=(std::move(other));
            m_op = std::move(other.m_op);
            m_ready_result = std::move(other.m_ready_result);
            m_cold_params = std::move(other.m_cold_params);
            m_cold_live_token = std::move(other.m_cold_live_token);
            m_cold_waker = std::move(other.m_cold_waker);
            m_caller_handle_addr = std::exchange(other.m_caller_handle_addr, nullptr);
            m_suspend_op_fn = std::exchange(other.m_suspend_op_fn, nullptr);
            m_observed_inline_timer = std::exchange(other.m_observed_inline_timer, nullptr);
            m_observed_raw_timer = std::exchange(other.m_observed_raw_timer, nullptr);
        }
        return *this;
    }

    template<RingBufferBackendStrategy Strategy>
    detail::RedisConnectOperation<Strategy>::~RedisConnectOperation()
    {
        cancel_cold_dns_token();
    }

    template<RingBufferBackendStrategy Strategy>
    void detail::RedisConnectOperation<Strategy>::cancel_cold_dns_token() noexcept
    {
        if (m_cold_live_token) {
            m_cold_live_token->store(false, std::memory_order_release);
            m_cold_live_token.reset();
        }
    }

    template<RingBufferBackendStrategy Strategy>
    bool detail::RedisConnectOperation<Strategy>::await_ready()
    {
        if (m_op.has_value()) {
            return m_op->await_ready();
        }
        if (m_ready_result.has_value()) {
            return true;
        }
        if (m_cold_params != nullptr && m_cold_params->client != nullptr) {
            std::expected<galay::kernel::Host, IOError> fast_host{
                std::unexpected(IOError(galay::kernel::kNotReady, 0))};
            if (galay::kernel::detail::try_resolve_host_fast(
                    m_cold_params->host,
                    static_cast<uint16_t>(m_cold_params->port),
                    IPType::AUTO,
                    fast_host)) {
                auto params = std::move(m_cold_params);
                if (!fast_host || !fast_host->valid()) {
                    params->client->set_closed(true);
                    m_ready_result = std::unexpected(
                        RedisError(RedisErrorType::kHostInvalid,
                                   "Failed to resolve redis host: " + params->host));
                    return true;
                }
                auto& built = m_op.emplace(params->client->build_resolved_connect_sm(
                    *fast_host,
                    std::move(params->host),
                    params->port,
                    std::move(params->options)));
                return built.await_ready();
            }
        }
        return false;
    }

    template<RingBufferBackendStrategy Strategy>
    bool detail::RedisConnectOperation<Strategy>::start_cold_dns(
        galay::kernel::Waker waker,
        void* handle_addr,
        SuspendOpFn suspend_fn)
    {
        if (!m_cold_params || !m_cold_params->client) {
            m_ready_result = std::unexpected(
                RedisError(RedisErrorType::kInternal, "Invalid cold DNS connect state"));
            return false;
        }

        auto* scheduler = waker.get_scheduler();
        if (scheduler == nullptr || scheduler->type() != galay::kernel::kIOScheduler) {
            m_cold_params->client->set_closed(true);
            m_ready_result = std::unexpected(
                RedisError(RedisErrorType::kInternal, "Redis connect requires an IOScheduler"));
            return false;
        }

        auto live_token = std::shared_ptr<std::atomic<bool>>(new (std::nothrow) std::atomic<bool>(true));
        if (!live_token) {
            m_cold_params->client->set_closed(true);
            m_ready_result = std::unexpected(
                RedisError(RedisErrorType::kInternal, "Out of memory starting async DNS"));
            return false;
        }

        m_cold_live_token = live_token;
        m_cold_waker = std::move(waker);
        m_caller_handle_addr = handle_addr;
        m_suspend_op_fn = suspend_fn;

        auto* io_scheduler = static_cast<IOScheduler*>(scheduler);
        const std::string host_copy = m_cold_params->host;
        const uint16_t port_copy = static_cast<uint16_t>(m_cold_params->port);

        if (!detail::schedule_cold_dns_lookup(io_scheduler, host_copy, port_copy, live_token, this)) {
            cancel_cold_dns_token();
            m_cold_params->client->set_closed(true);
            m_ready_result = std::unexpected(
                RedisError(RedisErrorType::kConnection, "Failed to schedule async DNS resolution"));
            return false;
        }
        return true;
    }

    template<RingBufferBackendStrategy Strategy>
    void detail::RedisConnectOperation<Strategy>::on_cold_dns_resolved(
        std::expected<galay::kernel::Host, IOError> resolved) noexcept
    {
        cancel_cold_dns_token();
        auto params = std::move(m_cold_params);
        if (!params || !params->client) {
            return;
        }

        if ((m_observed_inline_timer != nullptr && m_observed_inline_timer->timed_out()) ||
            (m_observed_raw_timer != nullptr && m_observed_raw_timer->timeouted())) {
            params->client->set_closed(true);
            m_ready_result = std::unexpected(
                RedisError(RedisErrorType::kTimeout, "Redis connect timed out"));
            return;
        }

        if (!resolved || !resolved->valid()) {
            params->client->set_closed(true);
            m_ready_result = std::unexpected(
                RedisError(RedisErrorType::kHostInvalid,
                           "Failed to resolve redis host: " + params->host));
            cancel_bound_timeout_timer();
            m_cold_waker.wake_up();
            return;
        }

        auto& built = m_op.emplace(params->client->build_resolved_connect_sm(
            *resolved,
            std::move(params->host),
            params->port,
            std::move(params->options)));
        this->forward_bound_timeout_timer(built);
        m_observed_inline_timer = nullptr;
        m_observed_raw_timer = nullptr;

        const bool suspended = m_suspend_op_fn != nullptr &&
                               m_suspend_op_fn(built, m_caller_handle_addr);
        if (!suspended) {
            built.cancel_bound_timeout_timer();
            m_cold_waker.wake_up();
        }
    }

    template<RingBufferBackendStrategy Strategy>
    typename detail::RedisConnectOperation<Strategy>::result_type
    detail::RedisConnectOperation<Strategy>::await_resume()
    {
        cancel_cold_dns_token();
        cancel_bound_timeout_timer();
        if (m_op.has_value()) {
            return m_op->await_resume();
        }
        if (m_ready_result.has_value()) {
            return std::move(*m_ready_result);
        }
        return std::unexpected(
            RedisError(RedisErrorType::kInternal, "Redis connect completed without result"));
    }

    template<RingBufferBackendStrategy Strategy>
    void detail::RedisConnectOperation<Strategy>::mark_timeout()
    {
        cancel_cold_dns_token();
        if (m_op.has_value()) {
            m_op->mark_timeout();
            return;
        }
        if (m_cold_params && m_cold_params->client) {
            m_cold_params->client->set_closed(true);
            m_cold_params.reset();
        }
        m_ready_result = std::unexpected(
            RedisError(RedisErrorType::kTimeout, "Redis connect timed out"));
    }

    template<RingBufferBackendStrategy Strategy>
    bool detail::RedisConnectOperation<Strategy>::owns_io_registration() noexcept
    {
        if (m_op.has_value()) {
            return galay::kernel::detail::awaitable_still_owns_io_registration(*m_op);
        }
        return !m_ready_result.has_value();
    }

    template<RingBufferBackendStrategy Strategy>
    galay::kernel::IOController*
    detail::RedisConnectOperation<Strategy>::io_registration_controller() noexcept
    {
        return m_op.has_value() ? m_op->io_registration_controller() : nullptr;
    }

    template<RingBufferBackendStrategy Strategy>
    uint8_t detail::RedisConnectOperation<Strategy>::owned_io_slot_mask() noexcept
    {
        return m_op.has_value() ? m_op->owned_io_slot_mask() : uint8_t{0};
    }

    template<RingBufferBackendStrategy Strategy>
    void detail::RedisConnectOperation<Strategy>::bind_timeout_timer(
        galay::kernel::TimeoutTimer* timer) noexcept
    {
        if (m_op.has_value()) {
            m_op->bind_timeout_timer(timer);
            return;
        }
        m_observed_raw_timer = timer;
        m_observed_inline_timer = nullptr;
        galay::kernel::TimeoutTimerBinding::bind_timeout_timer(timer);
    }

    template<RingBufferBackendStrategy Strategy>
    void detail::RedisConnectOperation<Strategy>::bind_inline_timeout_timer(
        galay::kernel::InlineIoTimeoutTimer* timer) noexcept
    {
        if (m_op.has_value()) {
            m_op->bind_inline_timeout_timer(timer);
            return;
        }
        m_observed_inline_timer = timer;
        m_observed_raw_timer = nullptr;
        galay::kernel::TimeoutTimerBinding::bind_inline_timeout_timer(timer);
    }

    template<RingBufferBackendStrategy Strategy>
    void detail::RedisConnectOperation<Strategy>::cancel_bound_timeout_timer() noexcept
    {
        m_observed_inline_timer = nullptr;
        m_observed_raw_timer = nullptr;
        if (m_op.has_value()) {
            m_op->cancel_bound_timeout_timer();
        }
        galay::kernel::TimeoutTimerBinding::cancel_bound_timeout_timer();
    }

#endif // GALAY_REDIS_DETAILS_AWAITABLE_INL
