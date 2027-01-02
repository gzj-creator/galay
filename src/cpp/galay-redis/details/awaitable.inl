#ifndef GALAY_REDIS_DETAILS_AWAITABLE_INL
#define GALAY_REDIS_DETAILS_AWAITABLE_INL

/**
 * @file awaitable.inl
 * @brief Redis 客户端状态机等待体模板实现
 * @details 仅由 async/client.cc 在辅助解析函数定义之后包含。
 */

    // ==================== RedisHandshakeProtocolState ====================

    detail::RedisHandshakeProtocolState::RedisHandshakeProtocolState(
        RedisConnectOptions opts) noexcept
        : options(std::move(opts))
    {
        try {
            values.reserve(1);
        } catch (...) {
        }
    }

    bool detail::RedisHandshakeProtocolState::prepare_next_command()
    {
        RedisCommandBuilder builder;
        if (!hello_sent && options.version == 3) {
            pending_command = PendingCommand::Hello;
            hello_sent = true;
            setname_sent = true;
            const bool has_credentials = !options.username.empty() || !options.password.empty();
            if (has_credentials && !options.client_name.empty()) {
                auth_sent = true;
                const std::string_view user = options.username.empty()
                    ? std::string_view("default")
                    : std::string_view(options.username);
                const std::array<std::string_view, 6> args{
                    "3", "AUTH", user, options.password, "SETNAME", options.client_name};
                encoded_cmd = builder.command("HELLO", args).encoded;
            } else if (has_credentials) {
                auth_sent = true;
                const std::string_view user = options.username.empty()
                    ? std::string_view("default")
                    : std::string_view(options.username);
                const std::array<std::string_view, 4> args{"3", "AUTH", user, options.password};
                encoded_cmd = builder.command("HELLO", args).encoded;
            } else if (!options.client_name.empty()) {
                const std::array<std::string_view, 3> args{"3", "SETNAME", options.client_name};
                encoded_cmd = builder.command("HELLO", args).encoded;
            } else {
                const std::array<std::string_view, 1> args{"3"};
                encoded_cmd = builder.command("HELLO", args).encoded;
            }
            sent = 0;
            return true;
        }

        if (!auth_sent && (!options.username.empty() || !options.password.empty())) {
            pending_command = PendingCommand::Auth;
            auth_sent = true;
            encoded_cmd = options.username.empty()
                ? builder.auth(options.password).encoded
                : builder.auth(options.username, options.password).encoded;
            sent = 0;
            return true;
        }

        if (!setname_sent && !options.client_name.empty()) {
            pending_command = PendingCommand::SetName;
            setname_sent = true;
            const std::array<std::string_view, 2> args{"SETNAME", options.client_name};
            encoded_cmd = builder.command("CLIENT", args).encoded;
            sent = 0;
            return true;
        }

        if (!select_sent && options.db_index != 0) {
            pending_command = PendingCommand::Select;
            select_sent = true;
            encoded_cmd = builder.select(options.db_index).encoded;
            sent = 0;
            return true;
        }

        pending_command = PendingCommand::None;
        encoded_cmd.clear();
        return false;
    }

    std::expected<bool, RedisError> detail::RedisHandshakeProtocolState::try_parse_reply(
        RedisRingBuffer& ring_buffer,
        protocol::RespParser& parser,
        RedisConnectionStateTracker& state_tracker,
        const std::function<void(RedisValue)>& push_handler,
        bool& handshake_complete)
    {
        handshake_complete = false;
        bool parse_error = false;
        const bool done = detail::parse_replies_from_ring_buffer(
            ring_buffer,
            parser,
            1,
            values,
            parse_error,
            false,
            false,
            &state_tracker,
            &push_handler);

        if (parse_error) {
            return std::unexpected(RedisError(RedisErrorType::kParse, "Parse response error"));
        }
        if (!done) {
            return false;
        }
        if (values.empty()) {
            return std::unexpected(RedisError(RedisErrorType::kParse, "Empty response"));
        }

        RedisValue reply = std::move(values.front());
        values.clear();
        if (reply.is_error()) {
            const bool is_auth_error =
                pending_command == PendingCommand::Auth ||
                (pending_command == PendingCommand::Hello &&
                 (!options.username.empty() || !options.password.empty()));
            return std::unexpected(RedisError(
                is_auth_error ? RedisErrorType::kAuth : RedisErrorType::kInvalid,
                reply.to_error()));
        }

        handshake_complete = !prepare_next_command();
        return true;
    }

    // ==================== RedisExchangeProtocolCore ====================

    template<typename ResultT>
    void detail::RedisExchangeProtocolCore<ResultT>::init_command_metadata(
        std::string_view wire,
        uint8_t state_flags,
        const RedisConnectionStateTracker* tracker) noexcept
    {
        if (recv_only || wire.empty() || expected_replies == 0 || tracker == nullptr) {
            return;
        }
        if ((state_flags & kRedisCmdFlagKnown) != 0 &&
            (state_flags & kRedisCmdFlagHasPubSub) == 0) {
            sets_transaction = (state_flags & kRedisCmdFlagSetsTx) != 0;
            clears_transaction = (state_flags & kRedisCmdFlagClearsTx) != 0;
            sets_watch = (state_flags & kRedisCmdFlagSetsWatch) != 0;
            clears_watch = (state_flags & kRedisCmdFlagClearsWatch) != 0;
            return;
        }
        const auto info = detail::inspect_encoded_commands(wire, expected_replies, *tracker);
        expected_replies = info.expected_replies;
        expect_pubsub_reply = info.has_pubsub_command;
        sets_transaction = info.sets_transaction;
        clears_transaction = info.clears_transaction;
        sets_watch = info.sets_watch;
        clears_watch = info.clears_watch;
    }

    template<typename ResultT>
    void detail::RedisExchangeProtocolCore<ResultT>::reserve_output_storage()
    {
        if (external_values != nullptr) {
            external_values->clear();
            if (external_values->capacity() < expected_replies) {
                external_values->reserve(expected_replies);
            }
        } else {
            values.reserve(std::min<size_t>(expected_replies, 256));
        }
    }

    template<typename ResultT>
    detail::RedisExchangeProtocolCore<ResultT>::RedisExchangeProtocolCore(
        const RedisConnectionStateTracker* tracker,
        std::string encoded_command,
        size_t expected_replies_in,
        bool recv_only_in,
        std::vector<RedisValue>* external_values_in,
        uint8_t state_flags)
        : encoded_cmd(std::move(encoded_command))
        , external_values(external_values_in)
        , expected_replies(expected_replies_in)
        , recv_only(recv_only_in)
    {
        if (recv_only) {
            encoded_cmd.clear();
        }
        init_command_metadata(encoded_cmd, state_flags, tracker);
        reserve_output_storage();
        if (expected_replies == 0 && (recv_only || encoded_cmd.empty())) {
            complete_empty();
        }
    }

    template<typename ResultT>
    detail::RedisExchangeProtocolCore<ResultT>::RedisExchangeProtocolCore(
        const RedisConnectionStateTracker* tracker,
        std::string_view encoded_command,
        size_t expected_replies_in,
        bool recv_only_in,
        std::vector<RedisValue>* external_values_in,
        uint8_t state_flags)
        : encoded_view(recv_only_in ? std::string_view{} : encoded_command)
        , external_values(external_values_in)
        , expected_replies(expected_replies_in)
        , recv_only(recv_only_in)
    {
        init_command_metadata(encoded_view, state_flags, tracker);
        reserve_output_storage();
        if (expected_replies == 0 && (recv_only || encoded_view.empty())) {
            complete_empty();
        }
    }

    template<typename ResultT>
    detail::RedisExchangeProtocolCore<ResultT>::RedisExchangeProtocolCore(
        const RedisConnectionStateTracker* tracker,
        std::span<const RedisCommandView> commands,
        std::vector<RedisValue>* external_values_in)
        : external_values(external_values_in)
        , expected_replies(commands.size())
    {
        if (external_values != nullptr) {
            external_values->clear();
        }
        if (expected_replies == 0) {
            complete_empty();
            return;
        }
        auto batch = detail::encode_batch_command(commands);
        encoded_cmd = std::move(batch.encoded);
        init_command_metadata(encoded_cmd, batch.state_flags, tracker);
        if (external_values != nullptr) {
            if (external_values->capacity() < expected_replies) {
                external_values->reserve(expected_replies);
            }
        } else {
            values.reserve(std::min<size_t>(expected_replies, 256));
        }
    }

    template<typename ResultT>
    void detail::RedisExchangeProtocolCore<ResultT>::apply_command_state_on_send(
        RedisConnectionStateTracker& tracker) const noexcept
    {
        if (sets_transaction) {
            tracker.in_transaction = true;
        }
        if (sets_watch) {
            tracker.watched = true;
        }
    }

    template<typename ResultT>
    void detail::RedisExchangeProtocolCore<ResultT>::apply_command_state_on_complete(
        RedisConnectionStateTracker& tracker) const noexcept
    {
        if (clears_transaction) {
            tracker.in_transaction = false;
            tracker.watched = false;
        } else if (clears_watch) {
            tracker.watched = false;
        }
    }

    template<typename ResultT>
    void detail::RedisExchangeProtocolCore<ResultT>::complete_empty() noexcept
    {
        if constexpr (std::is_same_v<ResultT, RedisBufferExchangeResult>) {
            result = size_t{0};
        } else {
            result = std::optional<std::vector<RedisValue>>(std::vector<RedisValue>{});
        }
        phase = Phase::Done;
    }

    template<typename ResultT>
    void detail::RedisExchangeProtocolCore<ResultT>::complete_values() noexcept
    {
        if constexpr (std::is_same_v<ResultT, RedisBufferExchangeResult>) {
            result = target_values().size();
        } else {
            result = std::optional<std::vector<RedisValue>>(std::move(values));
        }
        phase = Phase::Done;
    }

    template<typename ResultT>
    void detail::RedisExchangeProtocolCore<ResultT>::fail(RedisError error) noexcept
    {
        result = std::unexpected(std::move(error));
        phase = Phase::Invalid;
    }

    template<typename ResultT>
    void detail::RedisExchangeProtocolCore<ResultT>::enter_initial_phase(
        RedisConnectionStateTracker& tracker) noexcept
    {
        const std::string_view wire = active_encoded_view();
        if (expected_replies == 0 && (recv_only || wire.empty())) {
            complete_empty();
            return;
        }
        if (!recv_only && !wire.empty()) {
            apply_command_state_on_send(tracker);
            phase = Phase::Send;
        } else {
            phase = Phase::Parse;
        }
    }

    template<typename ResultT>
    bool detail::RedisExchangeProtocolCore<ResultT>::advance_after_send(
        size_t bytes_sent,
        RedisConnectionStateTracker& tracker) noexcept
    {
        sent += bytes_sent;
        if (sent < active_encoded_view().size()) {
            return false;
        }
        if (expected_replies == 0) {
            apply_command_state_on_complete(tracker);
            complete_empty();
            return false;
        }
        phase = Phase::Parse;
        return true;
    }

    template<typename ResultT>
    std::expected<bool, RedisError> detail::RedisExchangeProtocolCore<ResultT>::try_parse_replies(
        RedisRingBuffer& ring_buffer,
        protocol::RespParser& parser,
        RedisConnectionStateTracker& state_tracker,
        const std::function<void(RedisValue)>& push_handler)
    {
        bool parse_error = false;
        const bool done = detail::parse_replies_from_ring_buffer(
            ring_buffer,
            parser,
            expected_replies,
            target_values(),
            parse_error,
            recv_only,
            expect_pubsub_reply,
            &state_tracker,
            &push_handler);
        if (parse_error) {
            return std::unexpected(RedisError(RedisErrorType::kParse, "Parse error"));
        }
        return done;
    }

    // ==================== RedisExchangeSharedState & RedisExchangeMachine ====================

    template<typename ResultT>
    detail::RedisExchangeSharedState<ResultT>::RedisExchangeSharedState(
        RedisClient& client_in,
        std::string encoded_command_in,
        size_t expected_replies_in,
        bool recv_only_in,
        std::vector<RedisValue>* external_values_in,
        uint8_t state_flags_in)
        : core(&client_in.state_tracker(),
               std::move(encoded_command_in),
               expected_replies_in,
               recv_only_in,
               external_values_in,
               state_flags_in)
        , client(&client_in)
    {
    }

    template<typename ResultT>
    detail::RedisExchangeSharedState<ResultT>::RedisExchangeSharedState(
        RedisClient& client_in,
        std::string_view encoded_command_in,
        size_t expected_replies_in,
        bool recv_only_in,
        std::vector<RedisValue>* external_values_in,
        uint8_t state_flags_in)
        : core(&client_in.state_tracker(),
               encoded_command_in,
               expected_replies_in,
               recv_only_in,
               external_values_in,
               state_flags_in)
        , client(&client_in)
    {
    }

    template<typename ResultT>
    detail::RedisExchangeSharedState<ResultT>::RedisExchangeSharedState(
        RedisClient& client_in,
        std::span<const RedisCommandView> commands,
        std::vector<RedisValue>* external_values_in)
        : core(&client_in.state_tracker(), commands, external_values_in)
        , client(&client_in)
    {
    }

    template<typename ResultT>
    detail::RedisExchangeMachine<ResultT>::RedisExchangeMachine(
        RedisExchangeSharedState<ResultT> state)
        : m_state(std::move(state))
    {
    }

    template<typename ResultT>
    void detail::RedisExchangeMachine<ResultT>::set_error(RedisError error) noexcept
    {
        if (m_state.client != nullptr && detail::invalidates_redis_connection(error)) {
            m_state.client->set_closed(true);
        }
        m_state.core.fail(std::move(error));
    }

    template<typename ResultT>
    void detail::RedisExchangeMachine<ResultT>::set_send_error(const IOError& io_error) noexcept
    {
        if (m_state.client != nullptr && detail::invalidates_redis_connection(io_error)) {
            m_state.client->set_closed(true);
        }
        set_error(detail::map_io_error_to_redis_error(io_error, RedisErrorType::kSend));
    }

    template<typename ResultT>
    void detail::RedisExchangeMachine<ResultT>::set_recv_error(const IOError& io_error) noexcept
    {
        if (m_state.client != nullptr && detail::invalidates_redis_connection(io_error)) {
            m_state.client->set_closed(true);
        }
        set_error(detail::map_io_error_to_redis_error(io_error, RedisErrorType::kRecv));
    }

    template<typename ResultT>
    bool detail::RedisExchangeMachine<ResultT>::prepare_read_window()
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

    template<typename ResultT>
    galay::kernel::MachineAction<typename detail::RedisExchangeMachine<ResultT>::result_type>
    detail::RedisExchangeMachine<ResultT>::advance()
    {
        using Action = galay::kernel::MachineAction<result_type>;
        try {
            if (m_state.core.result.has_value()) {
                return Action::complete(std::move(*m_state.core.result));
            }

            const std::string_view encoded_view = m_state.active_encoded_view();
            switch (m_state.core.phase) {
            case RedisExchangePhase::Invalid:
                set_error(RedisError(
                    RedisErrorType::kInternal,
                    "Redis exchange machine in invalid state"));
                return Action::complete(std::move(*m_state.core.result));
            case RedisExchangePhase::Start:
                if (m_state.client == nullptr || !m_state.client->is_connected()) {
                    set_error(RedisError(
                        RedisErrorType::kConnectionClosed,
                        "Redis client is not connected"));
                    return Action::complete(std::move(*m_state.core.result));
                }
                m_state.core.enter_initial_phase(m_state.client->state_tracker());
                return Action::continue_();
            case RedisExchangePhase::Send:
                if (m_state.core.sent >= encoded_view.size()) {
                    (void)m_state.core.advance_after_send(0, m_state.client->state_tracker());
                    return Action::continue_();
                }
                return Action::wait_write(
                    encoded_view.data() + m_state.core.sent,
                    encoded_view.size() - m_state.core.sent);
            case RedisExchangePhase::Parse: {
                auto parsed = m_state.core.try_parse_replies(
                    m_state.client->ring_buffer(),
                    m_state.client->parser(),
                    m_state.client->state_tracker(),
                    m_state.client->push_handler());
                if (!parsed.has_value()) {
                    set_error(std::move(parsed.error()));
                    return Action::complete(std::move(*m_state.core.result));
                }
                if (parsed.value()) {
                    m_state.core.apply_command_state_on_complete(m_state.client->state_tracker());
                    m_state.core.complete_values();
                    return Action::continue_();
                }
                if (!prepare_read_window()) {
                    return Action::complete(std::move(*m_state.core.result));
                }
                return Action::wait_readv(
                    m_state.read_iovecs.data(),
                    m_state.read_iov_count);
            }
            case RedisExchangePhase::Done:
                return Action::complete(std::move(*m_state.core.result));
            }

            set_error(RedisError(
                RedisErrorType::kInternal,
                "Unknown redis exchange machine state"));
            return Action::complete(std::move(*m_state.core.result));
        } catch (...) {
            if (m_state.client != nullptr) {
                m_state.client->set_closed(true);
            }
            set_error(RedisError(RedisErrorType::kInternal));
            return Action::complete(std::move(*m_state.core.result));
        }
    }

    template<typename ResultT>
    void detail::RedisExchangeMachine<ResultT>::on_read(std::expected<size_t, IOError> result)
    {
        if (m_state.core.result.has_value()) {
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
        m_state.core.phase = RedisExchangePhase::Parse;
    }

    template<typename ResultT>
    void detail::RedisExchangeMachine<ResultT>::on_write(std::expected<size_t, IOError> result)
    {
        if (m_state.core.result.has_value()) {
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

        if (m_state.core.advance_after_send(result.value(), m_state.client->state_tracker())) {
            m_state.phase_timer_hook.notify_enter_recv();
        }
    }

    // ==================== RedisConnectSharedState & RedisConnectMachine ====================

    detail::RedisConnectSharedState::RedisConnectSharedState(
        RedisClient& client_in,
        galay::kernel::Host resolved_host,
        std::string ip_in,
        int32_t port_in,
        RedisConnectOptions options_in)
        : host(resolved_host)
        , ip(std::move(ip_in))
        , handshake(std::move(options_in))
        , client(&client_in)
        , port(port_in)
    {
        client_in.ring_buffer().clear();
        client_in.parser().reset();
        client_in.state_tracker().reset();
    }

    detail::RedisConnectMachine::RedisConnectMachine(
        RedisConnectSharedState state)
        : m_state(std::move(state))
    {
    }

    void detail::RedisConnectMachine::set_error(RedisError error) noexcept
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
        m_state.phase = RedisConnectSharedState::Phase::Invalid;
    }

    void detail::RedisConnectMachine::set_connect_error(const IOError& io_error) noexcept
    {
        set_error(detail::map_io_error_to_redis_error(
            io_error,
            RedisErrorType::kConnection));
    }

    void detail::RedisConnectMachine::set_send_error(const IOError& io_error) noexcept
    {
        set_error(detail::map_io_error_to_redis_error(
            io_error,
            RedisErrorType::kSend));
    }

    void detail::RedisConnectMachine::set_recv_error(const IOError& io_error) noexcept
    {
        set_error(detail::map_io_error_to_redis_error(
            io_error,
            RedisErrorType::kRecv));
    }

    bool detail::RedisConnectMachine::prepare_read_window()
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

    galay::kernel::MachineAction<detail::RedisConnectMachine::result_type>
    detail::RedisConnectMachine::advance()
    {
        using Action = galay::kernel::MachineAction<result_type>;
        try {
            if (m_state.result.has_value()) {
                return Action::complete(std::move(*m_state.result));
            }

            switch (m_state.phase) {
            case RedisConnectSharedState::Phase::Invalid:
                set_error(RedisError(
                    RedisErrorType::kInternal,
                    "Redis connect machine in invalid state"));
                return Action::complete(std::move(*m_state.result));
            case RedisConnectSharedState::Phase::Connect:
                return Action::wait_connect(m_state.host);
            case RedisConnectSharedState::Phase::Send:
                if (m_state.handshake.sent >= m_state.handshake.encoded_cmd.size()) {
                    m_state.phase = RedisConnectSharedState::Phase::Parse;
                    return Action::continue_();
                }
                return Action::wait_write(
                    m_state.handshake.encoded_cmd.data() + m_state.handshake.sent,
                    m_state.handshake.encoded_cmd.size() - m_state.handshake.sent);
            case RedisConnectSharedState::Phase::Parse: {
                bool handshake_complete = false;
                auto parsed = m_state.handshake.try_parse_reply(
                    m_state.client->ring_buffer(),
                    m_state.client->parser(),
                    m_state.client->state_tracker(),
                    m_state.client->push_handler(),
                    handshake_complete);
                if (!parsed.has_value()) {
                    set_error(std::move(parsed.error()));
                    return Action::complete(std::move(*m_state.result));
                }
                if (parsed.value()) {
                    if (!handshake_complete) {
                        m_state.phase = RedisConnectSharedState::Phase::Send;
                    } else {
                        m_state.client->set_connected(true);
                        m_state.phase = RedisConnectSharedState::Phase::Done;
                        m_state.result = RedisVoidResult{};
                    }
                    return Action::continue_();
                }
                if (!prepare_read_window()) {
                    return Action::complete(std::move(*m_state.result));
                }
                return Action::wait_readv(
                    m_state.read_iovecs.data(),
                    m_state.read_iov_count);
            }
            case RedisConnectSharedState::Phase::Done:
                if (!m_state.result.has_value()) {
                    m_state.result = RedisVoidResult{};
                }
                return Action::complete(std::move(*m_state.result));
            }

            set_error(RedisError(
                RedisErrorType::kInternal,
                "Unknown redis connect machine state"));
            return Action::complete(std::move(*m_state.result));
        } catch (...) {
            set_error(RedisError(RedisErrorType::kInternal));
            return Action::complete(std::move(*m_state.result));
        }
    }

    void detail::RedisConnectMachine::on_connect(std::expected<void, IOError> result)
    {
        if (m_state.result.has_value()) {
            return;
        }
        if (!result.has_value()) {
            set_connect_error(result.error());
            return;
        }

        m_state.client->set_closed(false);
        if (m_state.handshake.prepare_next_command()) {
            m_state.phase = RedisConnectSharedState::Phase::Send;
        } else {
            m_state.client->set_connected(true);
            m_state.phase = RedisConnectSharedState::Phase::Done;
            m_state.result = RedisVoidResult{};
        }
    }

    void detail::RedisConnectMachine::on_read(std::expected<size_t, IOError> result)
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
        m_state.phase = RedisConnectSharedState::Phase::Parse;
    }

    void detail::RedisConnectMachine::on_write(std::expected<size_t, IOError> result)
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

        m_state.handshake.sent += result.value();
        if (m_state.handshake.sent >= m_state.handshake.encoded_cmd.size()) {
            m_state.phase = RedisConnectSharedState::Phase::Parse;
        }
    }

    // ==================== BasicRedisExchangeOperation ====================

    template<typename Traits>
    detail::BasicRedisExchangeOperation<Traits>::BasicRedisExchangeOperation(
        StateMachineOp op,
        std::chrono::milliseconds send_timeout,
        std::chrono::milliseconds recv_timeout,
        HookState hook_state) noexcept
        : m_op(std::move(op))
        , m_hook_state(std::move(hook_state))
        , m_send_timeout(send_timeout)
        , m_recv_timeout(recv_timeout)
        , m_use_config_timeout(send_timeout >= std::chrono::milliseconds(0) ||
                               recv_timeout >= std::chrono::milliseconds(0))
    {
    }

    template<typename Traits>
    detail::BasicRedisExchangeOperation<Traits>::BasicRedisExchangeOperation(
        result_type ready_result) noexcept
        : m_ready_result(std::move(ready_result))
    {
    }

    template<typename Traits>
    detail::BasicRedisExchangeOperation<Traits>::BasicRedisExchangeOperation(
        BasicRedisExchangeOperation&& other) noexcept
        : m_op([&other]() noexcept -> std::optional<StateMachineOp>&& {
              if (other.m_using_config_inline_timer) {
                  if (other.m_op.has_value()) {
                      other.m_op->cancel_bound_timeout_timer();
                  }
                  other.m_config_inline_timer.cancel_on_owner();
                  other.m_using_config_inline_timer = false;
              }
              return std::move(other.m_op);
          }())
        , m_ready_result(std::move(other.m_ready_result))
        , m_hook_state(std::move(other.m_hook_state))
        , m_config_fallback_timer(std::move(other.m_config_fallback_timer))
        , m_config_scheduler(std::exchange(other.m_config_scheduler, nullptr))
        , m_config_waiter_state(std::exchange(other.m_config_waiter_state, nullptr))
        , m_send_timeout(other.m_send_timeout)
        , m_recv_timeout(other.m_recv_timeout)
        , m_use_config_timeout(std::exchange(other.m_use_config_timeout, false))
        , m_using_config_inline_timer(false)
    {
        if (m_op.has_value()) {
            Traits::rebind_phase_hook(*m_op, m_hook_state, &other, this);
            if (m_config_fallback_timer != nullptr) {
                m_op->bind_timeout_timer(m_config_fallback_timer.get());
            }
        }
    }

    template<typename Traits>
    detail::BasicRedisExchangeOperation<Traits>&
    detail::BasicRedisExchangeOperation<Traits>::operator=(
        BasicRedisExchangeOperation&& other) noexcept
    {
        if (this != &other) {
            cancel_config_timer();
            if (m_op.has_value()) {
                m_op->cancel_bound_timeout_timer();
            }
            if (other.m_using_config_inline_timer) {
                if (other.m_op.has_value()) {
                    other.m_op->cancel_bound_timeout_timer();
                }
                other.m_config_inline_timer.cancel_on_owner();
                other.m_using_config_inline_timer = false;
            }
            m_op = std::move(other.m_op);
            m_ready_result = std::move(other.m_ready_result);
            m_hook_state = std::move(other.m_hook_state);
            m_config_fallback_timer = std::move(other.m_config_fallback_timer);
            m_config_scheduler = std::exchange(other.m_config_scheduler, nullptr);
            m_config_waiter_state = std::exchange(other.m_config_waiter_state, nullptr);
            m_send_timeout = other.m_send_timeout;
            m_recv_timeout = other.m_recv_timeout;
            m_use_config_timeout = std::exchange(other.m_use_config_timeout, false);
            m_using_config_inline_timer = false;
            if (m_op.has_value()) {
                Traits::rebind_phase_hook(*m_op, m_hook_state, &other, this);
                if (m_config_fallback_timer != nullptr) {
                    m_op->bind_timeout_timer(m_config_fallback_timer.get());
                }
            }
        }
        return *this;
    }

    template<typename Traits>
    detail::BasicRedisExchangeOperation<Traits>::~BasicRedisExchangeOperation() noexcept
    {
        cancel_config_timer();
        if (m_op.has_value()) {
            m_op->cancel_bound_timeout_timer();
        }
    }

    template<typename Traits>
    void detail::BasicRedisExchangeOperation<Traits>::on_enter_recv_trampoline(void* ctx) noexcept
    {
        if (ctx != nullptr) {
            static_cast<BasicRedisExchangeOperation<Traits>*>(ctx)->on_enter_recv_phase();
        }
    }

    template<typename Traits>
    bool detail::BasicRedisExchangeOperation<Traits>::arm_phase_timeout_on_owner(
        std::chrono::milliseconds duration)
    {
        if (!m_op.has_value()) {
            return false;
        }
        const auto effective = duration > std::chrono::milliseconds(0)
            ? duration
            : std::chrono::milliseconds(1);
        m_config_inline_timer.arm_on_owner(effective, m_config_waiter_state);
        m_op->bind_inline_timeout_timer(&m_config_inline_timer);
        const bool added = m_config_scheduler->add_raw_timer(&m_config_inline_timer);
        m_config_inline_timer.finish_arming();
        if (!added || m_config_inline_timer.timed_out()) {
            m_op->cancel_bound_timeout_timer();
            m_config_inline_timer.cancel_on_owner();
            m_using_config_inline_timer = false;
            return false;
        }
        m_using_config_inline_timer = true;
        return true;
    }

    template<typename Traits>
    void detail::BasicRedisExchangeOperation<Traits>::on_enter_recv_phase() noexcept
    {
        if (!m_op.has_value() ||
            !m_use_config_timeout ||
            m_config_scheduler == nullptr ||
            m_config_scheduler->type() != galay::kernel::kIOScheduler ||
            galay::kernel::detail::current_scheduler() != m_config_scheduler) {
            return;
        }

        if (m_using_config_inline_timer) {
            m_op->cancel_bound_timeout_timer();
            m_config_inline_timer.cancel_on_owner();
            m_using_config_inline_timer = false;
        }

        if (m_recv_timeout >= std::chrono::milliseconds(0)) {
            const auto effective = m_recv_timeout > std::chrono::milliseconds(0)
                ? m_recv_timeout
                : std::chrono::milliseconds(1);
            m_config_inline_timer.arm_on_owner(effective, m_config_waiter_state);
            m_op->bind_inline_timeout_timer(&m_config_inline_timer);
            const bool added = m_config_scheduler->add_raw_timer(&m_config_inline_timer);
            m_config_inline_timer.finish_arming();
            if (added) {
                m_using_config_inline_timer = true;
            } else {
                m_op->cancel_bound_timeout_timer();
                m_config_inline_timer.cancel_on_owner();
            }
        }
    }

    template<typename Traits>
    bool detail::BasicRedisExchangeOperation<Traits>::arm_initial_config_timeout(
        galay::kernel::Scheduler* scheduler,
        galay::kernel::TaskState* waiter_state,
        galay::kernel::Waker fallback_waker)
    {
        if (!m_op.has_value()) {
            return false;
        }
        if (scheduler == nullptr) {
            if (!owns_io_registration()) {
                return true;
            }
            m_op->mark_timeout();
            return false;
        }

        m_config_scheduler = scheduler;
        m_config_waiter_state = waiter_state;

        const bool in_send = Traits::is_send_phase(*m_op, m_hook_state);
        const std::chrono::milliseconds initial_duration =
            in_send ? m_send_timeout : m_recv_timeout;

        if (scheduler->type() == galay::kernel::kIOScheduler &&
            galay::kernel::detail::current_scheduler() == scheduler) {
            if (in_send) {
                Traits::set_phase_hook(
                    *m_op,
                    m_hook_state,
                    ExchangePhaseTimerHook{&on_enter_recv_trampoline, this});
            }
            if (initial_duration < std::chrono::milliseconds(0)) {
                return true;
            }
            if (initial_duration == std::chrono::milliseconds(0) ||
                !arm_phase_timeout_on_owner(initial_duration)) {
                Traits::detach_phase_hook(*m_op, m_hook_state, this);
                if (!owns_io_registration()) {
                    return true;
                }
                if (auto* ctrl = io_registration_controller(); ctrl != nullptr) {
                    const uint8_t mask = owned_io_slot_mask();
                    if (mask != 0) {
                        (void)galay::kernel::detail::remove_timed_out_io_registration(
                            scheduler, ctrl, mask);
                    }
                }
                m_op->mark_timeout();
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
        galay::kernel::TimeoutTimer::ptr timer;
        try {
            timer = galay::kernel::TimeoutTimer::create(fallback_duration);
        } catch (...) {
            timer.reset();
        }
        if (timer != nullptr) {
            m_config_fallback_timer = timer;
            timer->set_waker(std::move(fallback_waker));
            m_op->bind_timeout_timer(timer.get());
            if (!scheduler->add_timer(timer)) {
                timer->timeout_now();
            }
            if (timer->arm_io_waker()) {
                return true;
            }
            m_op->cancel_bound_timeout_timer();
            timer->clear_waker();
            timer->cancel();
            m_config_fallback_timer.reset();
        }
        if (!owns_io_registration()) {
            return true;
        }
        if (auto* ctrl = io_registration_controller(); ctrl != nullptr) {
            const uint8_t mask = owned_io_slot_mask();
            if (mask != 0) {
                (void)galay::kernel::detail::remove_timed_out_io_registration(
                    scheduler, ctrl, mask);
            }
        }
        m_op->mark_timeout();
        return false;
    }

    template<typename Traits>
    void detail::BasicRedisExchangeOperation<Traits>::cancel_config_timer() noexcept
    {
        if (m_op.has_value()) {
            Traits::detach_phase_hook(*m_op, m_hook_state, this);
        }
        if (m_using_config_inline_timer) {
            m_using_config_inline_timer = false;
            m_config_inline_timer.cancel_on_owner();
        }
        if (m_config_fallback_timer != nullptr) {
            m_config_fallback_timer->clear_waker();
            m_config_fallback_timer->cancel();
            m_config_fallback_timer.reset();
        }
    }

    template<typename Traits>
    typename detail::BasicRedisExchangeOperation<Traits>::result_type
    detail::BasicRedisExchangeOperation<Traits>::await_resume()
    {
        if (!m_op.has_value()) {
            cancel_config_timer();
            if (m_ready_result.has_value()) {
                return std::move(*m_ready_result);
            }
            return std::unexpected(RedisError(RedisErrorType::kInternal));
        }

        Traits::detach_phase_hook(*m_op, m_hook_state, this);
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
                m_op->mark_timeout();
            }
            return m_op->await_resume();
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
                m_op->mark_timeout();
            }
            timer->cancel();
        }

        return m_op->await_resume();
    }

    // ==================== BasicRedisConnectOperation ====================

    bool detail::RedisConnectTraits::is_current(const ColdDnsParams& params) noexcept
    {
        return params.client && params.client->m_close_generation == params.close_generation;
    }

    void detail::RedisConnectTraits::on_cold_dns_error(ColdDnsParams& params) noexcept
    {
        if (params.client != nullptr) {
            params.client->set_closed(true);
        }
    }

    std::expected<detail::RedisConnectTraits::StateMachineOp, RedisError>
    detail::RedisConnectTraits::build_resolved_sm(
        ColdDnsParams& params,
        const galay::kernel::Host& resolved_host)
    {
        try {
            return params.client->build_resolved_connect_sm(
                resolved_host,
                std::move(params.host),
                params.port,
                std::move(params.options));
        } catch (...) {
            return std::unexpected(RedisError(RedisErrorType::kInternal));
        }
    }

    template<typename Traits>
    detail::BasicRedisConnectOperation<Traits>::BasicRedisConnectOperation(
        StateMachineOp op) noexcept
        : m_op(std::move(op))
    {
    }

    template<typename Traits>
    detail::BasicRedisConnectOperation<Traits>::BasicRedisConnectOperation(
        RedisVoidResult ready_result) noexcept
        : m_ready_result(std::move(ready_result))
    {
    }

    template<typename Traits>
    detail::BasicRedisConnectOperation<Traits>::BasicRedisConnectOperation(
        std::unique_ptr<ColdDnsParams> cold_params) noexcept
        : m_cold_params(std::move(cold_params))
    {
    }

    template<typename Traits>
    detail::BasicRedisConnectOperation<Traits>::BasicRedisConnectOperation(
        BasicRedisConnectOperation&& other) noexcept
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

    template<typename Traits>
    detail::BasicRedisConnectOperation<Traits>&
    detail::BasicRedisConnectOperation<Traits>::operator=(
        BasicRedisConnectOperation&& other) noexcept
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

    template<typename Traits>
    detail::BasicRedisConnectOperation<Traits>::~BasicRedisConnectOperation()
    {
        cancel_cold_dns_token();
    }

    template<typename Traits>
    void detail::BasicRedisConnectOperation<Traits>::cancel_cold_dns_token() noexcept
    {
        if (m_cold_live_token) {
            m_cold_live_token->store(false, std::memory_order_release);
            m_cold_live_token.reset();
            // A close releases the old owner itself. A retry may already own this slot.
            if (m_cold_params != nullptr && Traits::is_current(*m_cold_params)) {
                m_cold_params->dns_owner->store(nullptr, std::memory_order_release);
            }
            m_cold_params.reset();
        }
    }

    template<typename Traits>
    bool detail::BasicRedisConnectOperation<Traits>::await_ready()
    {
        if (m_op.has_value()) {
            return m_op->await_ready();
        }
        if (m_ready_result.has_value()) {
            return true;
        }
        if (m_cold_params != nullptr && Traits::is_current(*m_cold_params)) {
            std::expected<galay::kernel::Host, IOError> fast_host{
                std::unexpected(IOError(galay::kernel::kNotReady, 0))};
            if (galay::kernel::detail::try_resolve_host_fast(
                    m_cold_params->host,
                    static_cast<uint16_t>(m_cold_params->port),
                    IPType::AUTO,
                    fast_host)) {
                auto params = std::move(m_cold_params);
                if (!fast_host || !fast_host->valid()) {
                    Traits::on_cold_dns_error(*params);
                    try {
                        m_ready_result = std::unexpected(
                            RedisError(RedisErrorType::kHostInvalid,
                                       "Failed to resolve redis host: " + params->host));
                    } catch (...) {
                        m_ready_result = std::unexpected(RedisError(RedisErrorType::kHostInvalid));
                    }
                    return true;
                }
                auto built_sm = Traits::build_resolved_sm(*params, *fast_host);
                if (!built_sm) {
                    Traits::on_cold_dns_error(*params);
                    m_ready_result = std::unexpected(std::move(built_sm.error()));
                    return true;
                }
                auto& built = m_op.emplace(std::move(*built_sm));
                return built.await_ready();
            }
        }
        return false;
    }

    template<typename Traits>
    bool detail::BasicRedisConnectOperation<Traits>::start_cold_dns(
        galay::kernel::Waker waker,
        void* handle_addr,
        SuspendOpFn suspend_fn)
    {
        if (!m_cold_params) {
            m_ready_result = std::unexpected(
                RedisError(RedisErrorType::kInternal, Traits::kInvalidColdDnsMessage));
            return false;
        }
        if (!Traits::is_current(*m_cold_params)) {
            m_ready_result = std::unexpected(
                RedisError(RedisErrorType::kConnectionClosed, "Redis connection closed during DNS lookup"));
            return false;
        }

        auto* scheduler = waker.get_scheduler();
        if (scheduler == nullptr || scheduler->type() != galay::kernel::kIOScheduler) {
            Traits::on_cold_dns_error(*m_cold_params);
            m_ready_result = std::unexpected(
                RedisError(RedisErrorType::kInternal, Traits::kRequireIoSchedulerMessage));
            return false;
        }

        std::shared_ptr<std::atomic<bool>> live_token;
        std::string host_copy;
        try {
            live_token = std::make_shared<std::atomic<bool>>(true);
            host_copy = m_cold_params->host;
        } catch (...) {
            Traits::on_cold_dns_error(*m_cold_params);
            m_ready_result = std::unexpected(RedisError(RedisErrorType::kInternal));
            return false;
        }

        m_cold_live_token = live_token;
        m_cold_waker = std::move(waker);
        m_caller_handle_addr = handle_addr;
        m_suspend_op_fn = suspend_fn;

        auto* io_scheduler = static_cast<IOScheduler*>(scheduler);
        const uint16_t port_copy = static_cast<uint16_t>(m_cold_params->port);

        // Keep close on the DNS caller until the replacement socket is installed.
        m_cold_params->dns_owner->store(io_scheduler, std::memory_order_release);
        if (!detail::schedule_cold_dns_lookup(io_scheduler, host_copy, port_copy, live_token, this)) {
            Traits::on_cold_dns_error(*m_cold_params);
            cancel_cold_dns_token();
            m_ready_result = std::unexpected(
                RedisError(RedisErrorType::kConnection, "Failed to schedule async DNS resolution"));
            return false;
        }
        return true;
    }

    template<typename Traits>
    void detail::BasicRedisConnectOperation<Traits>::on_cold_dns_resolved(
        std::expected<galay::kernel::Host, IOError> resolved) noexcept
    {
        auto* params = m_cold_params.get();
        if (!params) {
            return;
        }

        try {
            if ((m_observed_inline_timer != nullptr && m_observed_inline_timer->timed_out()) ||
                (m_observed_raw_timer != nullptr && m_observed_raw_timer->timeouted())) {
                if (Traits::is_current(*params)) {
                    Traits::on_cold_dns_error(*params);
                }
                m_ready_result = std::unexpected(
                    RedisError(RedisErrorType::kTimeout, Traits::kTimeoutMessage));
                return;
            }

            if (!Traits::is_current(*params)) {
                m_ready_result = std::unexpected(
                    RedisError(RedisErrorType::kConnectionClosed, "Redis connection closed during DNS lookup"));
                cancel_bound_timeout_timer();
                m_cold_waker.wake_up();
                return;
            }

            if (!resolved || !resolved->valid()) {
                Traits::on_cold_dns_error(*params);
                m_ready_result = std::unexpected(
                    RedisError(RedisErrorType::kHostInvalid,
                               "Failed to resolve redis host: " + params->host));
                cancel_bound_timeout_timer();
                m_cold_waker.wake_up();
                return;
            }

            auto built_sm = Traits::build_resolved_sm(*params, *resolved);
            if (!built_sm) {
                Traits::on_cold_dns_error(*params);
                m_ready_result = std::unexpected(std::move(built_sm.error()));
                cancel_bound_timeout_timer();
                m_cold_waker.wake_up();
                return;
            }

            auto& built = m_op.emplace(std::move(*built_sm));
            this->forward_bound_timeout_timer(built);
            m_observed_inline_timer = nullptr;
            m_observed_raw_timer = nullptr;

            const bool suspended = m_suspend_op_fn != nullptr &&
                                   m_suspend_op_fn(built, m_caller_handle_addr);
            if (!suspended) {
                built.cancel_bound_timeout_timer();
                m_cold_waker.wake_up();
            }
        } catch (...) {
            if ((m_observed_inline_timer != nullptr && m_observed_inline_timer->timed_out()) ||
                (m_observed_raw_timer != nullptr && m_observed_raw_timer->timeouted())) {
                if (Traits::is_current(*params)) {
                    Traits::on_cold_dns_error(*params);
                }
                m_op.reset();
                m_ready_result = std::unexpected(RedisError(RedisErrorType::kTimeout));
                return;
            }
            if (Traits::is_current(*params)) {
                Traits::on_cold_dns_error(*params);
            }
            m_op.reset();
            m_ready_result = std::unexpected(RedisError(RedisErrorType::kInternal));
            cancel_bound_timeout_timer();
            m_cold_waker.wake_up();
        }
    }

    template<typename Traits>
    typename detail::BasicRedisConnectOperation<Traits>::result_type
    detail::BasicRedisConnectOperation<Traits>::await_resume()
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
            RedisError(RedisErrorType::kInternal, Traits::kMissingResultMessage));
    }

    template<typename Traits>
    void detail::BasicRedisConnectOperation<Traits>::mark_timeout()
    {
        if (m_op.has_value()) {
            m_op->mark_timeout();
        } else {
            if (m_cold_params && Traits::is_current(*m_cold_params)) {
                Traits::on_cold_dns_error(*m_cold_params);
            }
            try {
                m_ready_result = std::unexpected(
                    RedisError(RedisErrorType::kTimeout, Traits::kTimeoutMessage));
            } catch (...) {
                m_ready_result = std::unexpected(RedisError(RedisErrorType::kTimeout));
            }
        }
        cancel_cold_dns_token();
    }

    template<typename Traits>
    bool detail::BasicRedisConnectOperation<Traits>::owns_io_registration() noexcept
    {
        if (m_op.has_value()) {
            return galay::kernel::detail::awaitable_still_owns_io_registration(*m_op);
        }
        return !m_ready_result.has_value();
    }

    template<typename Traits>
    galay::kernel::IOController*
    detail::BasicRedisConnectOperation<Traits>::io_registration_controller() noexcept
    {
        return m_op.has_value() ? m_op->io_registration_controller() : nullptr;
    }

    template<typename Traits>
    uint8_t detail::BasicRedisConnectOperation<Traits>::owned_io_slot_mask() noexcept
    {
        return m_op.has_value() ? m_op->owned_io_slot_mask() : uint8_t{0};
    }

    template<typename Traits>
    void detail::BasicRedisConnectOperation<Traits>::bind_timeout_timer(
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

    template<typename Traits>
    void detail::BasicRedisConnectOperation<Traits>::bind_inline_timeout_timer(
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

    template<typename Traits>
    void detail::BasicRedisConnectOperation<Traits>::cancel_bound_timeout_timer() noexcept
    {
        m_observed_inline_timer = nullptr;
        m_observed_raw_timer = nullptr;
        if (m_op.has_value()) {
            m_op->cancel_bound_timeout_timer();
        }
        galay::kernel::TimeoutTimerBinding::cancel_bound_timeout_timer();
    }

#endif // GALAY_REDIS_DETAILS_AWAITABLE_INL
