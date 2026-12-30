#ifndef GALAY_MYSQL_DETAILS_AWAITABLE_H
#define GALAY_MYSQL_DETAILS_AWAITABLE_H

#include "../async/client.h"
#include "../../galay-kernel/core/configured_io_timeout.hpp"

namespace galay::mysql::details
{

using MysqlRowViewCallback =
    std::function<void(std::span<const std::optional<std::string_view>>)>;

inline std::chrono::milliseconds compute_configured_op_timeout(
    const AsyncMysqlConfig& cfg,
    bool expect_response) noexcept
{
    const bool send_en = cfg.is_send_timeout_enabled();
    const bool recv_en = expect_response && cfg.is_recv_timeout_enabled();
    if (send_en && recv_en) {
        return cfg.send_timeout > cfg.recv_timeout ? cfg.send_timeout : cfg.recv_timeout;
    }
    if (send_en) {
        return cfg.send_timeout;
    }
    if (recv_en) {
        return cfg.recv_timeout;
    }
    return std::chrono::milliseconds(-1);
}

// ======================== MysqlConnectAwaitable ========================

class MysqlConnectAwaitable
    : public galay::kernel::TimeoutMethods<MysqlConnectAwaitable>
{
public:
    using Result = AsyncMysqlClient::ConnectResult;

    MysqlConnectAwaitable(AsyncMysqlClient& client, MysqlConfig config);
    MysqlConnectAwaitable(MysqlConnectAwaitable&& other) noexcept;
    MysqlConnectAwaitable& operator=(MysqlConnectAwaitable&& other) noexcept;
    MysqlConnectAwaitable(const MysqlConnectAwaitable&) = delete;
    MysqlConnectAwaitable& operator=(const MysqlConnectAwaitable&) = delete;
    ~MysqlConnectAwaitable() noexcept;

    bool is_invalid() const;

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &&
    {
        m_explicit_timeout = t;
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<MysqlConnectAwaitable>{std::move(*this), t};
    }

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &
    {
        m_explicit_timeout = t;
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<MysqlConnectAwaitable>{std::move(*this), t};
    }

    bool await_ready();

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle);

    Result await_resume();

    void mark_timeout();
    bool owns_io_registration() noexcept;
    galay::kernel::IOController* io_registration_controller() noexcept;
    uint8_t owned_io_slot_mask() noexcept;
    void bind_timeout_timer(const galay::kernel::TimeoutTimer::ptr& timer) noexcept;
    void cancel_bound_timeout_timer() noexcept;

private:
    using AuthStage = protocol::AuthStage;

    enum class Phase {
        Invalid,
        Connect,
        HandshakeRead,
        SslRequestWrite,
        TlsHandshake,
        AuthWrite,
        AuthResultRead,
        Done
    };

    struct SharedState {
        explicit SharedState(AsyncMysqlClient& client, MysqlConfig config);

        AsyncMysqlClient* client = nullptr;
        MysqlConfig config;
        galay::kernel::Host host;
        protocol::HandshakeV10 handshake;
        std::string auth_plugin_name;
        std::string auth_plugin_data;
        std::string auth_packet;
        std::string pending_handshake_response;
        std::array<struct iovec, 2> read_iovecs{};
        std::optional<Result> result;
        size_t sent = 0;
        size_t read_iov_count = 0;
        Phase phase = Phase::Connect;
        AuthStage auth_stage = AuthStage::InitialResponse;
        bool host_resolved = false;
        bool connected = false;
    };

    struct Machine {
        using result_type = Result;
        static constexpr galay::kernel::SequenceOwnerDomain kSequenceOwnerDomain =
            galay::kernel::SequenceOwnerDomain::ReadWrite;

        explicit Machine(SharedState state);
        [[nodiscard]] bool is_invalid() const noexcept { return m_state.phase == Phase::Invalid; }
        void on_await_context(const galay::kernel::AwaitContext& ctx) noexcept
        {
            m_has_io_scheduler =
                (ctx.scheduler != nullptr && ctx.scheduler->type() == galay::kernel::kIOScheduler);
        }

        galay::kernel::MachineAction<result_type> advance();
        void on_connect(std::expected<void, IOError> result);
        void on_read(std::expected<size_t, IOError> result);
        void on_write(std::expected<size_t, IOError> result);

    private:
        bool prepare_read_window();
        std::expected<bool, MysqlError> parse_handshake_from_ring_buffer();
        std::expected<bool, MysqlError> parse_auth_result_from_ring_buffer();
        void set_error(MysqlError error) noexcept;
        void set_connect_error(const IOError& io_error) noexcept;
        void set_send_error(const IOError& io_error) noexcept;
        void set_recv_error(const std::string& phase, const IOError& io_error) noexcept;
        void complete_success() noexcept;

        SharedState m_state;
        bool m_has_io_scheduler = true;
    };

    using InnerAwaitable = galay::kernel::StateMachineAwaitable<Machine>;

    struct PreResolvedTag {};
    MysqlConnectAwaitable(AsyncMysqlClient& client,
                          MysqlConfig config,
                          const galay::kernel::Host& pre_resolved,
                          PreResolvedTag);

    using SlowDnsBridge = AsyncMysqlClient::SlowDnsBridge;

    void cancel_slow_bridge() noexcept;

    std::optional<InnerAwaitable> m_inner;
    std::optional<SharedState> m_pending_state;
    std::shared_ptr<SlowDnsBridge> m_slow_bridge;
    AsyncMysqlClient* m_slow_target_client = nullptr;
    uint64_t m_slow_close_generation = 0;
    galay::kernel::TimeoutTimer::ptr m_bound_timeout_timer{};
    std::optional<std::chrono::milliseconds> m_explicit_timeout;
    galay::kernel::detail::ConfiguredTimeoutBinder m_cfg_timeout{};
    bool m_timed_out = false;
};

// ============= MysqlQueryAwaitable ========================

class MysqlQueryAwaitable
    : public galay::kernel::ForwardingAwaitable<MysqlQueryAwaitable>
    , public galay::kernel::TimeoutSupport<MysqlQueryAwaitable>
{
public:
    static constexpr bool kSupportsPostSuspendTimeoutBind = true;
    friend class galay::kernel::ForwardingAwaitable<MysqlQueryAwaitable>;
    using Result = std::expected<std::optional<MysqlResultSet>, MysqlError>;

    MysqlQueryAwaitable(AsyncMysqlClient& client,
                        std::string_view sql,
                        MysqlRowViewCallback row_view_callback = {});

    static MysqlQueryAwaitable from_encoded(AsyncMysqlClient& client,
                                            std::string encoded_cmd,
                                            bool expect_response = true);
    MysqlQueryAwaitable(MysqlQueryAwaitable&&) noexcept = default;
    MysqlQueryAwaitable& operator=(MysqlQueryAwaitable&&) noexcept = default;
    MysqlQueryAwaitable(const MysqlQueryAwaitable&) = delete;
    MysqlQueryAwaitable& operator=(const MysqlQueryAwaitable&) = delete;

    bool is_invalid() const;

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &&
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<MysqlQueryAwaitable>{std::move(*this), t};
    }

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<MysqlQueryAwaitable>{std::move(*this), t};
    }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle)
    {
        return m_cfg_timeout.suspend_with_optional_timeout(m_inner, handle);
    }

    Result await_resume()
    {
        m_cfg_timeout.finish_before_resume(m_inner);
        return m_inner.await_resume();
    }

    void bind_timeout_timer(galay::kernel::TimeoutTimer* timer) noexcept
    {
        m_inner.bind_timeout_timer(timer);
    }

    void bind_inline_timeout_timer(galay::kernel::InlineIoTimeoutTimer* timer) noexcept
    {
        m_inner.bind_inline_timeout_timer(timer);
    }

    void cancel_bound_timeout_timer() noexcept
    {
        m_inner.cancel_bound_timeout_timer();
    }

private:
    struct EncodedCommandTag {};

    MysqlQueryAwaitable(AsyncMysqlClient& client,
                        EncodedCommandTag,
                        std::string encoded_cmd,
                        bool expect_response);

    enum class Phase {
        Invalid,
        SendCommand,
        ReceivingHeader,
        ReceivingColumns,
        ReceivingColumnEof,
        ReceivingRows,
        Done
    };

    struct SharedState {
        SharedState(AsyncMysqlClient& client,
                    std::string_view sql,
                    MysqlRowViewCallback row_view_callback = {});
        SharedState(AsyncMysqlClient& client,
                    EncodedCommandTag,
                    std::string encoded_cmd_in,
                    bool expect_response_in);

        AsyncMysqlClient* client = nullptr;
        std::string encoded_cmd;
        MysqlResultSet result_set;
        MysqlResultSet drain_result;
        MysqlRowViewCallback row_view_callback;
        std::array<struct iovec, 2> read_iovecs{};
        std::optional<Result> result;
        uint64_t column_count = 0;
        size_t sent = 0;
        size_t columns_received = 0;
        size_t read_iov_count = 0;
        Phase phase = Phase::SendCommand;
        bool expect_response = true;
        bool outbound_ready = false;
        bool draining_more_results = false;
    };

    struct Machine {
        using result_type = Result;
        static constexpr galay::kernel::SequenceOwnerDomain kSequenceOwnerDomain =
            galay::kernel::SequenceOwnerDomain::ReadWrite;

        explicit Machine(SharedState state);
        [[nodiscard]] bool is_invalid() const noexcept { return m_state.phase == Phase::Invalid; }
        void on_await_context(const galay::kernel::AwaitContext& ctx) noexcept
        {
            m_has_io_scheduler =
                (ctx.scheduler != nullptr && ctx.scheduler->type() == galay::kernel::kIOScheduler);
        }

        galay::kernel::MachineAction<result_type> advance();
        void on_read(std::expected<size_t, IOError> result);
        void on_write(std::expected<size_t, IOError> result);

    private:
        bool prepare_read_window();
        std::expected<bool, MysqlError> try_parse_from_ring_buffer();
        void set_error(MysqlError error) noexcept;
        void set_send_error(const IOError& io_error) noexcept;
        void set_recv_error(const IOError& io_error) noexcept;

        SharedState m_state;
        bool m_has_io_scheduler = true;
    };

    using InnerAwaitable = galay::kernel::StateMachineAwaitable<Machine>;

private:
    InnerAwaitable m_inner;
    galay::kernel::detail::ConfiguredTimeoutBinder m_cfg_timeout{};
};

// ======================== MysqlPrepareAwaitable ========================

class MysqlPrepareAwaitable
    : public galay::kernel::ForwardingAwaitable<MysqlPrepareAwaitable>
    , public galay::kernel::TimeoutSupport<MysqlPrepareAwaitable>
{
public:
    static constexpr bool kSupportsPostSuspendTimeoutBind = true;
    friend class galay::kernel::ForwardingAwaitable<MysqlPrepareAwaitable>;

    struct PrepareResult {
        PrepareResult() = default;
        PrepareResult(uint32_t statement_id_value,
                      uint16_t num_columns_value,
                      uint16_t num_params_value) noexcept
            : statement_id(statement_id_value)
            , num_columns(num_columns_value)
            , num_params(num_params_value)
        {
        }
        PrepareResult(PrepareResult&&) noexcept = default;
        PrepareResult& operator=(PrepareResult&&) noexcept = default;

        [[nodiscard]] PrepareResult clone() const
        {
            PrepareResult copy;
            copy.statement_id = statement_id;
            copy.num_columns = num_columns;
            copy.num_params = num_params;
            copy.param_fields.reserve(param_fields.size());
            for (const auto& field : param_fields) {
                copy.param_fields.push_back(field.clone());
            }
            copy.column_fields.reserve(column_fields.size());
            for (const auto& field : column_fields) {
                copy.column_fields.push_back(field.clone());
            }
            return copy;
        }

        uint32_t statement_id = 0;
        uint16_t num_columns = 0;
        uint16_t num_params = 0;
        std::vector<MysqlField> param_fields;
        std::vector<MysqlField> column_fields;

    private:
        PrepareResult(const PrepareResult&) = delete;
        PrepareResult& operator=(const PrepareResult&) = delete;
    };
    using Result = std::expected<std::optional<PrepareResult>, MysqlError>;

    MysqlPrepareAwaitable(AsyncMysqlClient& client, std::string_view sql);
    MysqlPrepareAwaitable(MysqlPrepareAwaitable&&) noexcept = default;
    MysqlPrepareAwaitable& operator=(MysqlPrepareAwaitable&&) noexcept = default;
    MysqlPrepareAwaitable(const MysqlPrepareAwaitable&) = delete;
    MysqlPrepareAwaitable& operator=(const MysqlPrepareAwaitable&) = delete;

    bool is_invalid() const;

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &&
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<MysqlPrepareAwaitable>{std::move(*this), t};
    }

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<MysqlPrepareAwaitable>{std::move(*this), t};
    }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle)
    {
        return m_cfg_timeout.suspend_with_optional_timeout(m_inner, handle);
    }

    Result await_resume()
    {
        m_cfg_timeout.finish_before_resume(m_inner);
        return m_inner.await_resume();
    }

    void bind_timeout_timer(galay::kernel::TimeoutTimer* timer) noexcept
    {
        m_inner.bind_timeout_timer(timer);
    }

    void bind_inline_timeout_timer(galay::kernel::InlineIoTimeoutTimer* timer) noexcept
    {
        m_inner.bind_inline_timeout_timer(timer);
    }

    void cancel_bound_timeout_timer() noexcept
    {
        m_inner.cancel_bound_timeout_timer();
    }

private:
    enum class Phase {
        Invalid,
        SendCommand,
        ReceivingPrepareOk,
        ReceivingParamDefs,
        ReceivingParamEof,
        ReceivingColumnDefs,
        ReceivingColumnEof,
        Done
    };

    struct SharedState {
        SharedState(AsyncMysqlClient& client, std::string_view sql);

        AsyncMysqlClient* client = nullptr;
        std::string encoded_cmd;
        PrepareResult prepare_result;
        std::array<struct iovec, 2> read_iovecs{};
        std::optional<Result> result;
        size_t sent = 0;
        size_t params_received = 0;
        size_t columns_received = 0;
        size_t read_iov_count = 0;
        Phase phase = Phase::SendCommand;
        bool outbound_ready = false;
    };

    struct Machine {
        using result_type = Result;
        static constexpr galay::kernel::SequenceOwnerDomain kSequenceOwnerDomain =
            galay::kernel::SequenceOwnerDomain::ReadWrite;

        explicit Machine(SharedState state);
        [[nodiscard]] bool is_invalid() const noexcept { return m_state.phase == Phase::Invalid; }
        void on_await_context(const galay::kernel::AwaitContext& ctx) noexcept
        {
            m_has_io_scheduler =
                (ctx.scheduler != nullptr && ctx.scheduler->type() == galay::kernel::kIOScheduler);
        }

        galay::kernel::MachineAction<result_type> advance();
        void on_read(std::expected<size_t, IOError> result);
        void on_write(std::expected<size_t, IOError> result);

    private:
        bool prepare_read_window();
        std::expected<bool, MysqlError> try_parse_from_ring_buffer();
        void set_error(MysqlError error) noexcept;
        void set_send_error(const IOError& io_error) noexcept;
        void set_recv_error(const IOError& io_error) noexcept;

        SharedState m_state;
        bool m_has_io_scheduler = true;
    };

    using InnerAwaitable = galay::kernel::StateMachineAwaitable<Machine>;

private:
    InnerAwaitable m_inner;
    galay::kernel::detail::ConfiguredTimeoutBinder m_cfg_timeout{};
};

// ======================== MysqlStmtExecuteAwaitable ========================

class MysqlStmtExecuteAwaitable
    : public galay::kernel::ForwardingAwaitable<MysqlStmtExecuteAwaitable>
    , public galay::kernel::TimeoutSupport<MysqlStmtExecuteAwaitable>
{
public:
    static constexpr bool kSupportsPostSuspendTimeoutBind = true;
    friend class galay::kernel::ForwardingAwaitable<MysqlStmtExecuteAwaitable>;
    using Result = std::expected<std::optional<MysqlResultSet>, MysqlError>;

    MysqlStmtExecuteAwaitable(AsyncMysqlClient& client, std::string encoded_cmd);
    MysqlStmtExecuteAwaitable(MysqlStmtExecuteAwaitable&&) noexcept = default;
    MysqlStmtExecuteAwaitable& operator=(MysqlStmtExecuteAwaitable&&) noexcept = default;
    MysqlStmtExecuteAwaitable(const MysqlStmtExecuteAwaitable&) = delete;
    MysqlStmtExecuteAwaitable& operator=(const MysqlStmtExecuteAwaitable&) = delete;

    bool is_invalid() const;

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &&
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<MysqlStmtExecuteAwaitable>{std::move(*this), t};
    }

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<MysqlStmtExecuteAwaitable>{std::move(*this), t};
    }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle)
    {
        return m_cfg_timeout.suspend_with_optional_timeout(m_inner, handle);
    }

    Result await_resume()
    {
        m_cfg_timeout.finish_before_resume(m_inner);
        return m_inner.await_resume();
    }

    void bind_timeout_timer(galay::kernel::TimeoutTimer* timer) noexcept
    {
        m_inner.bind_timeout_timer(timer);
    }

    void bind_inline_timeout_timer(galay::kernel::InlineIoTimeoutTimer* timer) noexcept
    {
        m_inner.bind_inline_timeout_timer(timer);
    }

    void cancel_bound_timeout_timer() noexcept
    {
        m_inner.cancel_bound_timeout_timer();
    }

private:
    enum class Phase {
        Invalid,
        SendCommand,
        ReceivingHeader,
        ReceivingColumns,
        ReceivingColumnEof,
        ReceivingRows,
        Done
    };

    struct SharedState {
        SharedState(AsyncMysqlClient& client, std::string encoded_cmd);

        AsyncMysqlClient* client = nullptr;
        std::string encoded_cmd;
        MysqlResultSet result_set;
        MysqlResultSet drain_result;
        std::array<struct iovec, 2> read_iovecs{};
        std::optional<Result> result;
        uint64_t column_count = 0;
        size_t sent = 0;
        size_t columns_received = 0;
        size_t read_iov_count = 0;
        Phase phase = Phase::SendCommand;
        bool outbound_ready = false;
        bool draining_more_results = false;
    };

    struct Machine {
        using result_type = Result;
        static constexpr galay::kernel::SequenceOwnerDomain kSequenceOwnerDomain =
            galay::kernel::SequenceOwnerDomain::ReadWrite;

        explicit Machine(SharedState state);
        [[nodiscard]] bool is_invalid() const noexcept { return m_state.phase == Phase::Invalid; }
        void on_await_context(const galay::kernel::AwaitContext& ctx) noexcept
        {
            m_has_io_scheduler =
                (ctx.scheduler != nullptr && ctx.scheduler->type() == galay::kernel::kIOScheduler);
        }

        galay::kernel::MachineAction<result_type> advance();
        void on_read(std::expected<size_t, IOError> result);
        void on_write(std::expected<size_t, IOError> result);

    private:
        bool prepare_read_window();
        std::expected<bool, MysqlError> try_parse_from_ring_buffer();
        void set_error(MysqlError error) noexcept;
        void set_send_error(const IOError& io_error) noexcept;
        void set_recv_error(const IOError& io_error) noexcept;

        SharedState m_state;
        bool m_has_io_scheduler = true;
    };

    using InnerAwaitable = galay::kernel::StateMachineAwaitable<Machine>;

private:
    InnerAwaitable m_inner;
    galay::kernel::detail::ConfiguredTimeoutBinder m_cfg_timeout{};
};

// ======================== MysqlPipelineAwaitable ========================

class MysqlPipelineAwaitable
    : public galay::kernel::ForwardingAwaitable<MysqlPipelineAwaitable>
    , public galay::kernel::TimeoutSupport<MysqlPipelineAwaitable>
{
public:
    static constexpr bool kSupportsPostSuspendTimeoutBind = true;
    friend class galay::kernel::ForwardingAwaitable<MysqlPipelineAwaitable>;
    friend class AsyncMysqlClient;
    using Result = std::expected<std::optional<std::vector<MysqlResultSet>>, MysqlError>;

    MysqlPipelineAwaitable(AsyncMysqlClient& client,
                           std::span<const protocol::MysqlCommandView> commands);
    MysqlPipelineAwaitable(AsyncMysqlClient& client,
                           protocol::MysqlEncodedBatch batch);
    MysqlPipelineAwaitable(MysqlPipelineAwaitable&&) noexcept = default;
    MysqlPipelineAwaitable& operator=(MysqlPipelineAwaitable&&) noexcept = default;
    MysqlPipelineAwaitable(const MysqlPipelineAwaitable&) = delete;
    MysqlPipelineAwaitable& operator=(const MysqlPipelineAwaitable&) = delete;

    bool is_invalid() const;

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &&
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<MysqlPipelineAwaitable>{std::move(*this), t};
    }

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<MysqlPipelineAwaitable>{std::move(*this), t};
    }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle)
    {
        return m_cfg_timeout.suspend_with_optional_timeout(m_inner, handle);
    }

    Result await_resume()
    {
        m_cfg_timeout.finish_before_resume(m_inner);
        return m_inner.await_resume();
    }

    void bind_timeout_timer(galay::kernel::TimeoutTimer* timer) noexcept
    {
        m_inner.bind_timeout_timer(timer);
    }

    void bind_inline_timeout_timer(galay::kernel::InlineIoTimeoutTimer* timer) noexcept
    {
        m_inner.bind_inline_timeout_timer(timer);
    }

    void cancel_bound_timeout_timer() noexcept
    {
        m_inner.cancel_bound_timeout_timer();
    }

private:
    enum class Phase {
        Invalid,
        SendCommands,
        ReceivingHeader,
        ReceivingColumns,
        ReceivingColumnEof,
        ReceivingRows,
        Done
    };

    struct EncodedSlice {
        size_t offset = 0;
        size_t length = 0;
    };

    struct SharedState {
        SharedState(AsyncMysqlClient& client,
                    std::span<const protocol::MysqlCommandView> commands);
        SharedState(AsyncMysqlClient& client,
                    protocol::MysqlEncodedBatch batch);

        AsyncMysqlClient* client = nullptr;
        size_t expected_results = 0;
        std::string encoded_buffer;
        std::vector<EncodedSlice> encoded_slices;
        std::vector<struct iovec> write_iovecs;
        size_t write_iov_cursor = 0;
        size_t next_command_index = 0;
        std::vector<MysqlResultSet> results;
        MysqlResultSet current_result;
        MysqlResultSet drain_result;
        std::optional<MysqlError> first_error;
        std::array<struct iovec, 2> read_iovecs{};
        std::optional<Result> result;
        uint64_t column_count = 0;
        size_t columns_received = 0;
        size_t completed_results = 0;
        size_t read_iov_count = 0;
        Phase phase = Phase::SendCommands;
        bool outbound_ready = false;
        bool draining_more_results = false;
    };

    struct Machine {
        using result_type = Result;
        static constexpr galay::kernel::SequenceOwnerDomain kSequenceOwnerDomain =
            galay::kernel::SequenceOwnerDomain::ReadWrite;

        explicit Machine(SharedState state);
        [[nodiscard]] bool is_invalid() const noexcept { return m_state.phase == Phase::Invalid; }
        void on_await_context(const galay::kernel::AwaitContext& ctx) noexcept
        {
            m_has_io_scheduler =
                (ctx.scheduler != nullptr && ctx.scheduler->type() == galay::kernel::kIOScheduler);
        }

        galay::kernel::MachineAction<result_type> advance();
        void on_read(std::expected<size_t, IOError> result);
        void on_write(std::expected<size_t, IOError> result);

    private:
        bool prepare_read_window();
        size_t pending_write_iov_count();
        bool advance_after_write(size_t sent_bytes);
        void refill_write_iov_window();
        void reset_current_result();
        void finalize_current_result();
        std::expected<bool, MysqlError> try_parse_from_ring_buffer();
        void set_error(MysqlError error) noexcept;
        void set_send_error(const IOError& io_error) noexcept;
        void set_recv_error(const IOError& io_error) noexcept;

        SharedState m_state;
        bool m_has_io_scheduler = true;
    };

    using InnerAwaitable = galay::kernel::StateMachineAwaitable<Machine>;

private:
    InnerAwaitable m_inner;
    galay::kernel::detail::ConfiguredTimeoutBinder m_cfg_timeout{};
};

template<typename Promise>
bool MysqlConnectAwaitable::await_suspend(std::coroutine_handle<Promise> handle)
{
    if (m_timed_out) {
        m_bound_timeout_timer.reset();
        return false;
    }
    if (m_inner.has_value()) {
        m_bound_timeout_timer.reset();
        return m_cfg_timeout.suspend_with_optional_timeout(*m_inner, handle);
    }
    if (!m_pending_state.has_value()) {
        m_bound_timeout_timer.reset();
        return false;
    }
    if (m_pending_state->result.has_value()) {
        m_bound_timeout_timer.reset();
        return false;
    }
    if (m_pending_state->client->m_close_generation != m_slow_close_generation) {
        m_bound_timeout_timer.reset();
        m_pending_state->result = std::unexpected(
            MysqlError(MysqlErrorType::kConnectionClosed, "MySQL connection closed before DNS connect"));
        m_pending_state->phase = Phase::Invalid;
        return false;
    }

    galay::kernel::Waker waker(handle);
    auto* sched = waker.get_scheduler();
    if (sched == nullptr || sched->type() != galay::kernel::kIOScheduler) {
        m_bound_timeout_timer.reset();
        m_pending_state->result = std::unexpected(
            MysqlError(MysqlErrorType::kInternal,
                       IOError(galay::kernel::kNotRunningOnIOScheduler, 0).message()));
        m_pending_state->phase = Phase::Invalid;
        return false;
    }

    if (m_pending_state->client->has_in_flight_io()) {
        m_bound_timeout_timer.reset();
        m_pending_state->result = std::unexpected(
            MysqlError(MysqlErrorType::kInternal,
                       IOError(galay::kernel::kNotReady, 0).message()));
        m_pending_state->phase = Phase::Invalid;
        return false;
    }

    auto bridge = std::make_shared<SlowDnsBridge>();
    bridge->timeout_timer = std::move(m_bound_timeout_timer);
    if (bridge->timeout_timer == nullptr) {
        bridge->waker.set_waker(std::move(waker));
    }
    m_slow_bridge = bridge;

    const auto timeout_ms = m_explicit_timeout.has_value()
        ? *m_explicit_timeout
        : (m_cfg_timeout.enabled() ? m_cfg_timeout.default_timeout : std::chrono::milliseconds(-1));
    AsyncMysqlClient* client_ptr = m_pending_state->client;
    m_slow_target_client = client_ptr;
    auto* io_sched = static_cast<IOScheduler*>(sched);
    IOScheduler* client_sched =
        client_ptr->scheduler() != nullptr ? client_ptr->scheduler() : io_sched;
    AsyncMysqlConfig client_async_cfg = client_ptr->async_config();
    MysqlConfig cfg_copy = std::move(m_pending_state->config);
    m_pending_state.reset();

    auto make_dns_err = [](const IOError& io_err) {
        const MysqlErrorType err_type =
            IOError::contains(io_err.code(), galay::kernel::kTimeout)
                ? MysqlErrorType::kTimeout
                : MysqlErrorType::kConnection;
        return MysqlError(err_type, "MySQL DNS resolve failed: " + io_err.message());
    };
    auto make_fast_connect = [](AsyncMysqlClient& tmp,
                                MysqlConfig cfg,
                                const galay::kernel::Host& resolved_host) {
        return MysqlConnectAwaitable(
            tmp, std::move(cfg), resolved_host, PreResolvedTag{});
    };

    client_ptr->m_dns_bridge = bridge;
    client_ptr->m_dns_owner.store(io_sched, std::memory_order_release);
    if (!galay::kernel::schedule_task(
            io_sched,
            galay::kernel::detail::run_slow_dns_connect<AsyncMysqlClient, Result>(
                bridge,
                client_sched,
                std::move(client_async_cfg),
                std::move(cfg_copy),
                timeout_ms,
                make_dns_err,
                make_fast_connect))) {
        m_pending_state.emplace(*client_ptr, MysqlConfig{});
        cancel_slow_bridge();
        m_pending_state->result = std::unexpected(
            MysqlError(MysqlErrorType::kInternal, "Failed to schedule async DNS connect task"));
        m_pending_state->phase = Phase::Invalid;
        return false;
    }
    return bridge->arm_suspend();
}

} // namespace galay::mysql::details

#endif // GALAY_MYSQL_DETAILS_AWAITABLE_H
