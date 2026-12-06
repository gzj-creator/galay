#ifndef GALAY_REDIS_DETAILS_AWAITABLE_INL
#define GALAY_REDIS_DETAILS_AWAITABLE_INL

/**
 * @file awaitable.inl
 * @brief Redis 客户端状态机等待体模板实现
 * @details 仅由 async/client.cc 在辅助解析函数定义之后包含。
 */

    template<RingBufferBackendStrategy Strategy>
    detail::RedisExchangeSharedState<Strategy>::RedisExchangeSharedState(RedisClient<Strategy>& client,
                                                                         std::string encoded_command_in,
                                                                         size_t expected_replies_in,
                                                                         bool recv_only_in)
        : encoded_cmd(std::move(encoded_command_in))
        , client(&client)
        , expected_replies(expected_replies_in)
        , recv_only(recv_only_in)
    {
        if (recv_only) {
            encoded_cmd.clear();
        }
        values.reserve(expected_replies);
        if (expected_replies == 0) {
            result = std::optional<std::vector<RedisValue>>(std::vector<RedisValue>{});
            phase = RedisExchangeSharedState<Strategy>::Phase::Done;
        }
    }

    template<RingBufferBackendStrategy Strategy>
    detail::RedisExchangeSharedState<Strategy>::RedisExchangeSharedState(RedisClient<Strategy>& client,
                                                                         std::string_view encoded_command_in,
                                                                         size_t expected_replies_in,
                                                                         bool recv_only_in)
        : encoded_view(recv_only_in ? std::string_view{} : encoded_command_in)
        , client(&client)
        , expected_replies(expected_replies_in)
        , recv_only(recv_only_in)
    {
        values.reserve(expected_replies);
        if (expected_replies == 0) {
            result = std::optional<std::vector<RedisValue>>(std::vector<RedisValue>{});
            phase = RedisExchangeSharedState<Strategy>::Phase::Done;
        }
    }

    template<RingBufferBackendStrategy Strategy>
    detail::RedisExchangeSharedState<Strategy>::RedisExchangeSharedState(
        RedisClient<Strategy>& client,
        std::span<const RedisCommandView> commands)
        : client(&client)
        , expected_replies(commands.size())
    {
        values.reserve(expected_replies);
        if (expected_replies == 0) {
            result = std::optional<std::vector<RedisValue>>(std::vector<RedisValue>{});
            phase = RedisExchangeSharedState<Strategy>::Phase::Done;
            return;
        }

        static thread_local protocol::RespEncoder encoder;
        size_t encoded_bytes = 0;
        for (const auto& cmd_view : commands) {
            encoded_bytes += !cmd_view.encoded.empty()
                                 ? cmd_view.encoded.size()
                                 : detail::estimate_resp_command_bytes(cmd_view.command, cmd_view.args);
        }

        encoded_cmd.reserve(encoded_bytes);
        for (const auto& cmd_view : commands) {
            if (!cmd_view.encoded.empty()) {
                encoded_cmd.append(cmd_view.encoded.data(), cmd_view.encoded.size());
            } else {
                encoder.append_command_fast(encoded_cmd, cmd_view.command, cmd_view.args);
            }
        }
    }

    template<RingBufferBackendStrategy Strategy>
    detail::RedisExchangeMachine<Strategy>::RedisExchangeMachine(
        RedisExchangeSharedState<Strategy> state)
        : m_state(std::move(state))
    {
    }

    template<RingBufferBackendStrategy Strategy>
    void detail::RedisExchangeMachine<Strategy>::set_error(RedisError error) noexcept
    {
        if (m_state.client != nullptr && detail::invalidates_redis_connection(error)) {
            m_state.client->set_closed(true);
        }
        m_state.result = std::unexpected(std::move(error));
        m_state.phase = RedisExchangeSharedState<Strategy>::Phase::Invalid;
    }

    template<RingBufferBackendStrategy Strategy>
    void detail::RedisExchangeMachine<Strategy>::set_send_error(const IOError& io_error) noexcept
    {
        if (m_state.client != nullptr && detail::invalidates_redis_connection(io_error)) {
            m_state.client->set_closed(true);
        }
        set_error(detail::map_io_error_to_redis_error(
            io_error,
            RedisErrorType::kSend));
    }

    template<RingBufferBackendStrategy Strategy>
    void detail::RedisExchangeMachine<Strategy>::set_recv_error(const IOError& io_error) noexcept
    {
        if (m_state.client != nullptr && detail::invalidates_redis_connection(io_error)) {
            m_state.client->set_closed(true);
        }
        set_error(detail::map_io_error_to_redis_error(
            io_error,
            RedisErrorType::kRecv));
    }

    template<RingBufferBackendStrategy Strategy>
    bool detail::RedisExchangeMachine<Strategy>::prepare_read_window()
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

    template<RingBufferBackendStrategy Strategy>
    std::expected<bool, RedisError> detail::RedisExchangeMachine<Strategy>::try_parse_replies()
    {
        bool parse_error = false;
        const bool done = detail::parse_replies_from_ring_buffer(
            m_state.client->ring_buffer(),
            m_state.client->parser(),
            m_state.client->parse_buffer(),
            m_state.expected_replies,
            m_state.values,
            parse_error,
            m_state.recv_only,
            &m_state.client->push_handler());
        if (parse_error) {
            return std::unexpected(RedisError(
                RedisErrorType::kParse,
                "Parse error"));
        }
        return done;
    }

    template<RingBufferBackendStrategy Strategy>
    galay::kernel::MachineAction<typename detail::RedisExchangeMachine<Strategy>::result_type>
    detail::RedisExchangeMachine<Strategy>::advance()
    {
        if (m_state.result.has_value()) {
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
        }

        const std::string_view encoded_view = m_state.active_encoded_view();
        switch (m_state.phase) {
        case RedisExchangeSharedState<Strategy>::Phase::Invalid:
            set_error(RedisError(
                RedisErrorType::kInternal,
                "Redis exchange machine in invalid state"));
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
        case RedisExchangeSharedState<Strategy>::Phase::Start:
            if (m_state.client == nullptr || !m_state.client->is_connected()) {
                set_error(RedisError(
                    RedisErrorType::kConnectionClosed,
                    "Redis client is not connected"));
                return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
            }
            if (m_state.expected_replies == 0) {
                m_state.result = std::optional<std::vector<RedisValue>>(std::vector<RedisValue>{});
                m_state.phase = RedisExchangeSharedState<Strategy>::Phase::Done;
                return galay::kernel::MachineAction<result_type>::continue_();
            }
            m_state.phase = (m_state.recv_only || encoded_view.empty())
                ? RedisExchangeSharedState<Strategy>::Phase::Parse
                : RedisExchangeSharedState<Strategy>::Phase::Send;
            return galay::kernel::MachineAction<result_type>::continue_();
        case RedisExchangeSharedState<Strategy>::Phase::Send:
            if (m_state.sent >= encoded_view.size()) {
                m_state.phase = RedisExchangeSharedState<Strategy>::Phase::Parse;
                return galay::kernel::MachineAction<result_type>::continue_();
            }
            return galay::kernel::MachineAction<result_type>::wait_write(
                encoded_view.data() + m_state.sent,
                encoded_view.size() - m_state.sent);
        case RedisExchangeSharedState<Strategy>::Phase::Parse: {
            auto parsed = try_parse_replies();
            if (!parsed.has_value()) {
                set_error(std::move(parsed.error()));
                return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
            }
            if (parsed.value()) {
                auto values = std::move(m_state.values);
                m_state.result = std::optional<std::vector<RedisValue>>(std::move(values));
                m_state.phase = RedisExchangeSharedState<Strategy>::Phase::Done;
                return galay::kernel::MachineAction<result_type>::continue_();
            }
            if (!prepare_read_window()) {
                return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
            }
            return galay::kernel::MachineAction<result_type>::wait_readv(
                m_state.read_iovecs.data(),
                m_state.read_iov_count);
        }
        case RedisExchangeSharedState<Strategy>::Phase::Done:
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
        }

        set_error(RedisError(
            RedisErrorType::kInternal,
            "Unknown redis exchange machine state"));
        return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
    }

    template<RingBufferBackendStrategy Strategy>
    void detail::RedisExchangeMachine<Strategy>::on_read(std::expected<size_t, IOError> result)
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
        m_state.phase = RedisExchangeSharedState<Strategy>::Phase::Parse;
    }

    template<RingBufferBackendStrategy Strategy>
    void detail::RedisExchangeMachine<Strategy>::on_write(std::expected<size_t, IOError> result)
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
            m_state.phase = RedisExchangeSharedState<Strategy>::Phase::Parse;
        }
    }

    template<RingBufferBackendStrategy Strategy>
    detail::RedisConnectSharedState<Strategy>::RedisConnectSharedState(RedisClient<Strategy>& client,
                                                                       std::string ip_in,
                                                                       int32_t port_in,
                                                                       std::string username_in,
                                                                       std::string password_in,
                                                                       int32_t db_index_in,
                                                                       int version_in)
        : host((version_in == 6 || ip_in.find(':') != std::string::npos) ? IPType::IPV6 : IPType::IPV4, ip_in, port_in)
        , ip(std::move(ip_in))
        , username(std::move(username_in))
        , password(std::move(password_in))
        , client(&client)
        , port(port_in)
        , db_index(db_index_in)
        , version(version_in)
    {
        client.ring_buffer().clear();
        client.parser() = protocol::RespParser();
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
            m_state.client->parse_buffer(),
            1,
            m_state.values,
            parse_error,
            false,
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
            m_state.client->set_closed(false);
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
            m_state.client->set_closed(false);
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

#endif // GALAY_REDIS_DETAILS_AWAITABLE_INL
