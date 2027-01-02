#ifndef GALAY_POSTGRES_DETAILS_AWAITABLE_H
#define GALAY_POSTGRES_DETAILS_AWAITABLE_H

#include "../async/client.h"
#include "../../galay-kernel/core/configured_io_timeout.hpp"

#include <array>
#include <atomic>
#include <coroutine>
#include <functional>
#include <memory>
#include <sys/uio.h>

namespace galay::postgres::details
{

using PostgresRowViewCallback =
    std::function<void(std::span<const std::optional<std::string_view>>)>;

inline std::chrono::milliseconds compute_configured_op_timeout(
    const AsyncPostgresConfig& cfg,
    bool expect_response = true) noexcept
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

class PostgresConnectAwaitable
    : public galay::kernel::TimeoutMethods<PostgresConnectAwaitable>
{
public:
    using Result = std::expected<std::optional<bool>, PostgresError>;

    PostgresConnectAwaitable(AsyncPostgresClient& client, PostgresConfig config);
    PostgresConnectAwaitable(PostgresConnectAwaitable&& other) noexcept;
    PostgresConnectAwaitable& operator=(PostgresConnectAwaitable&& other) noexcept;
    PostgresConnectAwaitable(const PostgresConnectAwaitable&) = delete;
    PostgresConnectAwaitable& operator=(const PostgresConnectAwaitable&) = delete;
    ~PostgresConnectAwaitable() noexcept;

    [[nodiscard]] bool is_invalid() const;

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &&
    {
        m_explicit_timeout = t;
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<PostgresConnectAwaitable>{std::move(*this), t};
    }

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &
    {
        m_explicit_timeout = t;
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<PostgresConnectAwaitable>{std::move(*this), t};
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
    friend class galay::postgres::AsyncPostgresClient;
    struct ErrorTag {};
    PostgresConnectAwaitable(AsyncPostgresClient& client,
                             PostgresErrorType error_type,
                             ErrorTag);

    enum class AuthStage
    {
        SendStartup,
        AwaitAuthRequest,
        SendSASLInitial,
        AwaitSASLContinue,
        SendSASLFinal,
        AwaitSASLFinal,
        AwaitAuthOk,
        AwaitReadyForQuery,
    };

    enum class Phase
    {
        Invalid,
        Connect,
        SslRequestWrite,
        SslResponseRead,
        TlsHandshake,
        StartupWrite,
        AuthRead,
        AuthWrite,
        StartupComplete,
        Done,
    };

    struct SharedState
    {
        SharedState(AsyncPostgresClient& client, PostgresConfig config);
        SharedState(AsyncPostgresClient& client,
                    PostgresErrorType error_type,
                    ErrorTag) noexcept;
        SharedState(SharedState&& other) noexcept;
        SharedState& operator=(SharedState&& other) noexcept;
        SharedState(const SharedState&) = delete;
        SharedState& operator=(const SharedState&) = delete;
        ~SharedState() noexcept;

        AsyncPostgresClient* client = nullptr;
        PostgresConfig config;
        galay::kernel::Host host;
        protocol::ScramSha256 scram;
        std::string outgoing;
        std::string client_nonce;
        std::array<struct iovec, 2> read_iovecs{};
        std::optional<Result> result;
        size_t sent = 0;
        size_t read_iov_count = 0;
        Phase phase = Phase::Connect;
        AuthStage auth_stage = AuthStage::SendStartup;
        char ssl_reply_byte = 0;
        bool host_resolved = false;
        bool started = false;
        bool authentication_ok = false;
        bool server_signature_verified = false;
    };

    struct Machine
    {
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
        void on_connect(std::expected<void, galay::kernel::IOError> result);
        void on_read(std::expected<size_t, galay::kernel::IOError> result);
        void on_write(std::expected<size_t, galay::kernel::IOError> result);

    private:
        bool prepare_read_window();
        std::expected<bool, PostgresError> parse_from_ring_buffer();
        void set_error(PostgresError error) noexcept;
        void set_io_error(const galay::kernel::IOError& error, PostgresErrorType fallback) noexcept;
        void complete_success() noexcept;

        SharedState m_state;
        bool m_has_io_scheduler = true;
    };

    using InnerAwaitable = galay::kernel::StateMachineAwaitable<Machine>;

    struct PreResolvedTag {};
    PostgresConnectAwaitable(AsyncPostgresClient& client,
                             PostgresConfig config,
                             const galay::kernel::Host& pre_resolved,
                             PreResolvedTag);

    using SlowDnsBridge =
        galay::kernel::detail::SlowDnsConnectBridge<AsyncPostgresClient, Result>;

    void release_slow_target_client() noexcept;
    void cancel_slow_bridge() noexcept;

    std::optional<InnerAwaitable> m_inner;
    std::optional<SharedState> m_pending_state;
    std::shared_ptr<SlowDnsBridge> m_slow_bridge;
    AsyncPostgresClient* m_slow_target_client = nullptr;
    galay::kernel::TimeoutTimer::ptr m_bound_timeout_timer{};
    std::optional<std::chrono::milliseconds> m_explicit_timeout;
    galay::kernel::detail::ConfiguredTimeoutBinder m_cfg_timeout{};
    bool m_timed_out = false;
};

class PostgresQueryAwaitable
    : public galay::kernel::ForwardingAwaitable<PostgresQueryAwaitable>
    , public galay::kernel::TimeoutSupport<PostgresQueryAwaitable>
{
public:
    static constexpr bool kSupportsPostSuspendTimeoutBind = true;
    friend class galay::kernel::ForwardingAwaitable<PostgresQueryAwaitable>;
    using Result = std::expected<std::optional<PostgresResultSet>, PostgresError>;

    PostgresQueryAwaitable(AsyncPostgresClient& client,
                           std::string_view sql,
                           PostgresRowViewCallback row_view_callback = {},
                           bool is_commit = false);
    static PostgresQueryAwaitable for_commit(AsyncPostgresClient& client)
    {
        return PostgresQueryAwaitable(client, "COMMIT", {}, true);
    }

    PostgresQueryAwaitable(PostgresQueryAwaitable&&) noexcept = default;
    PostgresQueryAwaitable& operator=(PostgresQueryAwaitable&&) noexcept = default;
    PostgresQueryAwaitable(const PostgresQueryAwaitable&) = delete;
    PostgresQueryAwaitable& operator=(const PostgresQueryAwaitable&) = delete;

    [[nodiscard]] bool is_invalid() const;

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &&
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<PostgresQueryAwaitable>{std::move(*this), t};
    }

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<PostgresQueryAwaitable>{std::move(*this), t};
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
    friend class galay::postgres::AsyncPostgresClient;
    struct ErrorTag {};
    PostgresQueryAwaitable(AsyncPostgresClient& client,
                           PostgresErrorType error_type,
                           ErrorTag);

    enum class Phase { Invalid, SendCommand, Receiving, Done };

    struct SharedState
    {
        SharedState(AsyncPostgresClient& client,
                    std::string_view sql,
                    PostgresRowViewCallback row_view_callback = {},
                    bool is_commit_cmd = false);
        SharedState(AsyncPostgresClient& client,
                    PostgresErrorType error_type,
                    ErrorTag) noexcept;
        SharedState(SharedState&& other) noexcept;
        SharedState& operator=(SharedState&& other) noexcept;
        SharedState(const SharedState&) = delete;
        SharedState& operator=(const SharedState&) = delete;
        ~SharedState() noexcept;

        AsyncPostgresClient* client = nullptr;
        std::string encoded_cmd;
        PostgresResultSet result_set;
        PostgresRowViewCallback row_view_callback;
        std::optional<PostgresError> pending_error;
        std::array<struct iovec, 2> read_iovecs{};
        std::optional<Result> result;
        size_t sent = 0;
        size_t read_iov_count = 0;
        Phase phase = Phase::SendCommand;
        bool outbound_ready = false;
        bool command_completed = false;
        bool is_commit = false;
        bool was_failed_tx = false;
    };

    struct Machine
    {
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
        void on_read(std::expected<size_t, galay::kernel::IOError> result);
        void on_write(std::expected<size_t, galay::kernel::IOError> result);

    private:
        bool prepare_read_window();
        std::expected<bool, PostgresError> parse_from_ring_buffer();
        void set_error(PostgresError error) noexcept;
        void set_io_error(const galay::kernel::IOError& error, PostgresErrorType fallback) noexcept;

        SharedState m_state;
        bool m_has_io_scheduler = true;
    };

    using InnerAwaitable = galay::kernel::StateMachineAwaitable<Machine>;

private:
    InnerAwaitable m_inner;
    galay::kernel::detail::ConfiguredTimeoutBinder m_cfg_timeout{};
};

class PostgresPrepareAwaitable
    : public galay::kernel::ForwardingAwaitable<PostgresPrepareAwaitable>
    , public galay::kernel::TimeoutSupport<PostgresPrepareAwaitable>
{
public:
    static constexpr bool kSupportsPostSuspendTimeoutBind = true;
    friend class galay::kernel::ForwardingAwaitable<PostgresPrepareAwaitable>;
    struct PrepareResult
    {
        PrepareResult() = default;
        PrepareResult(PrepareResult&&) noexcept = default;
        PrepareResult& operator=(PrepareResult&&) noexcept = default;
        [[nodiscard]] PrepareResult clone() const;

        std::string statement_name;
        std::vector<uint32_t> parameter_types;
        std::vector<PostgresField> fields;

    private:
        PrepareResult(const PrepareResult&) = delete;
        PrepareResult& operator=(const PrepareResult&) = delete;
    };

    using Result = std::expected<std::optional<PrepareResult>, PostgresError>;

    PostgresPrepareAwaitable(AsyncPostgresClient& client,
                             std::string_view name,
                             std::string_view sql,
                             std::span<const uint32_t> parameter_types);
    PostgresPrepareAwaitable(PostgresPrepareAwaitable&&) noexcept = default;
    PostgresPrepareAwaitable& operator=(PostgresPrepareAwaitable&&) noexcept = default;
    PostgresPrepareAwaitable(const PostgresPrepareAwaitable&) = delete;
    PostgresPrepareAwaitable& operator=(const PostgresPrepareAwaitable&) = delete;

    [[nodiscard]] bool is_invalid() const;

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &&
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<PostgresPrepareAwaitable>{std::move(*this), t};
    }

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<PostgresPrepareAwaitable>{std::move(*this), t};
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
    friend class galay::postgres::AsyncPostgresClient;
    struct ErrorTag {};
    PostgresPrepareAwaitable(AsyncPostgresClient& client,
                             PostgresErrorType error_type,
                             ErrorTag);

    enum class Phase { Invalid, SendCommand, Receiving, Done };

    struct SharedState
    {
        SharedState(AsyncPostgresClient& client,
                    std::string_view name,
                    std::string_view sql,
                    std::span<const uint32_t> parameter_types);
        SharedState(AsyncPostgresClient& client,
                    PostgresErrorType error_type,
                    ErrorTag) noexcept;
        SharedState(SharedState&& other) noexcept;
        SharedState& operator=(SharedState&& other) noexcept;
        SharedState(const SharedState&) = delete;
        SharedState& operator=(const SharedState&) = delete;
        ~SharedState() noexcept;

        AsyncPostgresClient* client = nullptr;
        std::string encoded_cmd;
        PrepareResult prepare_result;
        std::optional<PostgresError> pending_error;
        std::array<struct iovec, 2> read_iovecs{};
        std::optional<Result> result;
        size_t sent = 0;
        size_t read_iov_count = 0;
        Phase phase = Phase::SendCommand;
        bool outbound_ready = false;
    };

    struct Machine
    {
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
        void on_read(std::expected<size_t, galay::kernel::IOError> result);
        void on_write(std::expected<size_t, galay::kernel::IOError> result);

    private:
        bool prepare_read_window();
        std::expected<bool, PostgresError> parse_from_ring_buffer();
        void set_error(PostgresError error) noexcept;
        void set_io_error(const galay::kernel::IOError& error, PostgresErrorType fallback) noexcept;

        SharedState m_state;
        bool m_has_io_scheduler = true;
    };

    using InnerAwaitable = galay::kernel::StateMachineAwaitable<Machine>;

private:
    InnerAwaitable m_inner;
    galay::kernel::detail::ConfiguredTimeoutBinder m_cfg_timeout{};
};

class PostgresExecuteAwaitable
    : public galay::kernel::ForwardingAwaitable<PostgresExecuteAwaitable>
    , public galay::kernel::TimeoutSupport<PostgresExecuteAwaitable>
{
public:
    static constexpr bool kSupportsPostSuspendTimeoutBind = true;
    friend class galay::kernel::ForwardingAwaitable<PostgresExecuteAwaitable>;
    using Result = std::expected<std::optional<PostgresResultSet>, PostgresError>;

    PostgresExecuteAwaitable(AsyncPostgresClient& client,
                             std::string_view name,
                             std::span<const std::optional<std::string_view>> params,
                             PostgresRowViewCallback row_view_callback = {});
    PostgresExecuteAwaitable(PostgresExecuteAwaitable&&) noexcept = default;
    PostgresExecuteAwaitable& operator=(PostgresExecuteAwaitable&&) noexcept = default;
    PostgresExecuteAwaitable(const PostgresExecuteAwaitable&) = delete;
    PostgresExecuteAwaitable& operator=(const PostgresExecuteAwaitable&) = delete;

    [[nodiscard]] bool is_invalid() const;

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &&
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<PostgresExecuteAwaitable>{std::move(*this), t};
    }

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<PostgresExecuteAwaitable>{std::move(*this), t};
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
    friend class galay::postgres::AsyncPostgresClient;
    struct ErrorTag {};
    PostgresExecuteAwaitable(AsyncPostgresClient& client,
                             PostgresErrorType error_type,
                             ErrorTag);

    enum class Phase { Invalid, SendCommand, Receiving, Done };

    struct SharedState
    {
        SharedState(AsyncPostgresClient& client,
                    std::string_view name,
                    std::span<const std::optional<std::string_view>> params,
                    PostgresRowViewCallback row_view_callback = {});
        SharedState(AsyncPostgresClient& client,
                    PostgresErrorType error_type,
                    ErrorTag) noexcept;
        SharedState(SharedState&& other) noexcept;
        SharedState& operator=(SharedState&& other) noexcept;
        SharedState(const SharedState&) = delete;
        SharedState& operator=(const SharedState&) = delete;
        ~SharedState() noexcept;

        AsyncPostgresClient* client = nullptr;
        std::string statement_name;
        std::string encoded_cmd;
        PostgresResultSet result_set;
        PostgresRowViewCallback row_view_callback;
        std::optional<PostgresError> pending_error;
        std::array<struct iovec, 2> read_iovecs{};
        std::optional<Result> result;
        size_t sent = 0;
        size_t read_iov_count = 0;
        Phase phase = Phase::SendCommand;
        bool outbound_ready = false;
        bool command_completed = false;
    };

    struct Machine
    {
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
        void on_read(std::expected<size_t, galay::kernel::IOError> result);
        void on_write(std::expected<size_t, galay::kernel::IOError> result);

    private:
        bool prepare_read_window();
        std::expected<bool, PostgresError> parse_from_ring_buffer();
        void set_error(PostgresError error) noexcept;
        void set_io_error(const galay::kernel::IOError& error, PostgresErrorType fallback) noexcept;

        SharedState m_state;
        bool m_has_io_scheduler = true;
    };

    using InnerAwaitable = galay::kernel::StateMachineAwaitable<Machine>;

private:
    InnerAwaitable m_inner;
    galay::kernel::detail::ConfiguredTimeoutBinder m_cfg_timeout{};
};

class PostgresPipelineAwaitable
    : public galay::kernel::ForwardingAwaitable<PostgresPipelineAwaitable>
    , public galay::kernel::TimeoutSupport<PostgresPipelineAwaitable>
{
public:
    static constexpr bool kSupportsPostSuspendTimeoutBind = true;
    friend class galay::kernel::ForwardingAwaitable<PostgresPipelineAwaitable>;
    using Result = std::expected<std::optional<std::vector<PostgresResultSet>>, PostgresError>;

    PostgresPipelineAwaitable(AsyncPostgresClient& client,
                              std::span<const protocol::PostgresCommandView> commands);
    PostgresPipelineAwaitable(AsyncPostgresClient& client,
                              protocol::PostgresEncodedBatch batch,
                              bool empty_batch_allowed = false);
    PostgresPipelineAwaitable(PostgresPipelineAwaitable&&) noexcept = default;
    PostgresPipelineAwaitable& operator=(PostgresPipelineAwaitable&&) noexcept = default;
    PostgresPipelineAwaitable(const PostgresPipelineAwaitable&) = delete;
    PostgresPipelineAwaitable& operator=(const PostgresPipelineAwaitable&) = delete;

    [[nodiscard]] bool is_invalid() const;

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &&
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<PostgresPipelineAwaitable>{std::move(*this), t};
    }

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<PostgresPipelineAwaitable>{std::move(*this), t};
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
    friend class galay::postgres::AsyncPostgresClient;
    struct ErrorTag {};
    PostgresPipelineAwaitable(AsyncPostgresClient& client,
                              PostgresErrorType error_type,
                              ErrorTag);

    enum class Phase { Invalid, SendCommands, Receiving, Done };

    struct SharedState
    {
        SharedState(AsyncPostgresClient& client,
                    std::span<const protocol::PostgresCommandView> commands);
        SharedState(AsyncPostgresClient& client,
                    protocol::PostgresEncodedBatch batch,
                    bool empty_batch_allowed);
        SharedState(AsyncPostgresClient& client,
                    PostgresErrorType error_type,
                    ErrorTag) noexcept;
        SharedState(SharedState&& other) noexcept;
        SharedState& operator=(SharedState&& other) noexcept;
        SharedState(const SharedState&) = delete;
        SharedState& operator=(const SharedState&) = delete;
        ~SharedState() noexcept;

        AsyncPostgresClient* client = nullptr;
        std::string encoded_commands;
        std::vector<PostgresResultSet> results;
        PostgresResultSet current_result;
        std::optional<PostgresError> first_error;
        std::array<struct iovec, 2> read_iovecs{};
        std::optional<Result> result;
        size_t expected_ready = 0;
        size_t completed_ready = 0;
        size_t sent = 0;
        size_t read_iov_count = 0;
        Phase phase = Phase::SendCommands;
        bool outbound_ready = false;
        bool command_completed = false;
        bool invalidates_prepared_cache = false;
    };

    struct Machine
    {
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
        void on_read(std::expected<size_t, galay::kernel::IOError> result);
        void on_write(std::expected<size_t, galay::kernel::IOError> result);

    private:
        bool prepare_read_window();
        std::expected<bool, PostgresError> parse_from_ring_buffer();
        void set_error(PostgresError error) noexcept;
        void set_io_error(const galay::kernel::IOError& error, PostgresErrorType fallback) noexcept;

        SharedState m_state;
        bool m_has_io_scheduler = true;
    };

    using InnerAwaitable = galay::kernel::StateMachineAwaitable<Machine>;

private:
    InnerAwaitable m_inner;
    galay::kernel::detail::ConfiguredTimeoutBinder m_cfg_timeout{};
};

template<typename Promise>
bool PostgresConnectAwaitable::await_suspend(std::coroutine_handle<Promise> handle)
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

    galay::kernel::Waker waker(handle);
    auto* sched = waker.get_scheduler();
    if (sched == nullptr || sched->type() != galay::kernel::kIOScheduler) {
        m_bound_timeout_timer.reset();
        m_pending_state->result = std::unexpected(
            PostgresError(PostgresErrorType::kInternal,
                          galay::kernel::IOError(
                              galay::kernel::kNotRunningOnIOScheduler, 0).message()));
        m_pending_state->phase = Phase::Invalid;
        return false;
    }

    if (m_pending_state->client->has_in_flight_io()) {
        m_bound_timeout_timer.reset();
        m_pending_state->result = std::unexpected(
            PostgresError(PostgresErrorType::kInternal,
                          galay::kernel::IOError(galay::kernel::kNotReady, 0).message()));
        m_pending_state->phase = Phase::Invalid;
        return false;
    }

    AsyncPostgresClient* client_ptr = m_pending_state->client;
    try {
        auto bridge = std::make_shared<SlowDnsBridge>();
        bridge->timeout_timer = std::move(m_bound_timeout_timer);
        if (bridge->timeout_timer == nullptr) {
            bridge->waker.set_waker(std::move(waker));
        }
        m_slow_bridge = bridge;

        const auto timeout_ms = m_explicit_timeout.has_value()
            ? *m_explicit_timeout
            : (m_cfg_timeout.enabled() ? m_cfg_timeout.default_timeout : std::chrono::milliseconds(-1));
        m_slow_target_client = client_ptr;
        client_ptr->m_slow_connect_in_flight.store(true, std::memory_order_release);
        auto* io_sched = static_cast<galay::kernel::IOScheduler*>(sched);
        galay::kernel::IOScheduler* client_sched =
            client_ptr->scheduler() != nullptr ? client_ptr->scheduler() : io_sched;
        AsyncPostgresConfig client_async_cfg = client_ptr->async_config();
        PostgresConfig cfg_copy = std::move(m_pending_state->config);
        m_pending_state.reset();

        auto make_dns_err = [](const galay::kernel::IOError& io_err) {
            const PostgresErrorType err_type =
                galay::kernel::IOError::contains(io_err.code(), galay::kernel::kTimeout)
                    ? PostgresErrorType::kTimeout
                    : PostgresErrorType::kConnection;
            try {
                return PostgresError(err_type, "PostgreSQL DNS resolve failed: " + io_err.message());
            } catch (...) {
                return PostgresError(err_type);
            }
        };
        auto make_fast_connect = [](AsyncPostgresClient& tmp,
                                    PostgresConfig cfg,
                                    const galay::kernel::Host& resolved_host) {
            return PostgresConnectAwaitable(
                tmp, std::move(cfg), resolved_host, PreResolvedTag{});
        };

        if (!galay::kernel::schedule_task(
                client_sched,
                galay::kernel::detail::run_slow_dns_connect<AsyncPostgresClient, Result>(
                    bridge,
                    client_sched,
                    std::move(client_async_cfg),
                    std::move(cfg_copy),
                    timeout_ms,
                    make_dns_err,
                    make_fast_connect))) {
            bridge->timeout_timer.reset();
            bridge->waker.clear_waker();
            release_slow_target_client();
            m_slow_bridge.reset();
            m_pending_state.emplace(*client_ptr, PostgresErrorType::kInternal, ErrorTag{});
            return false;
        }
        return bridge->arm_suspend();
    } catch (...) {
        m_bound_timeout_timer.reset();
        if (m_slow_bridge != nullptr) {
            m_slow_bridge->timeout_timer.reset();
            m_slow_bridge->waker.clear_waker();
        }
        release_slow_target_client();
        m_slow_bridge.reset();
        m_pending_state.emplace(*client_ptr, PostgresErrorType::kInternal, ErrorTag{});
        return false;
    }
}

} // namespace galay::postgres::details

#endif // GALAY_POSTGRES_DETAILS_AWAITABLE_H
