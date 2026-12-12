#ifndef GALAY_POSTGRES_DETAILS_AWAITABLE_H
#define GALAY_POSTGRES_DETAILS_AWAITABLE_H

#include "../async/client.h"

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

struct ConfiguredTimeoutBinder
{
    std::chrono::milliseconds default_timeout{-1};
    galay::kernel::InlineIoTimeoutTimer inline_timer{};
    galay::kernel::TimeoutTimer::ptr fallback_timer{};
    galay::kernel::Scheduler* scheduler = nullptr;
    bool using_inline_timer = false;

    ConfiguredTimeoutBinder() noexcept = default;
    explicit ConfiguredTimeoutBinder(std::chrono::milliseconds d) noexcept
        : default_timeout(d)
    {
    }
    ConfiguredTimeoutBinder(ConfiguredTimeoutBinder&& other) noexcept
        : default_timeout(std::exchange(other.default_timeout, std::chrono::milliseconds(-1)))
        , inline_timer(std::move(other.inline_timer))
        , fallback_timer(std::move(other.fallback_timer))
        , scheduler(std::exchange(other.scheduler, nullptr))
        , using_inline_timer(std::exchange(other.using_inline_timer, false))
    {
    }
    ConfiguredTimeoutBinder& operator=(ConfiguredTimeoutBinder&& other) noexcept
    {
        if (this != &other) {
            default_timeout = std::exchange(other.default_timeout, std::chrono::milliseconds(-1));
            inline_timer = std::move(other.inline_timer);
            fallback_timer = std::move(other.fallback_timer);
            scheduler = std::exchange(other.scheduler, nullptr);
            using_inline_timer = std::exchange(other.using_inline_timer, false);
        }
        return *this;
    }
    ConfiguredTimeoutBinder(const ConfiguredTimeoutBinder&) = delete;
    ConfiguredTimeoutBinder& operator=(const ConfiguredTimeoutBinder&) = delete;

    [[nodiscard]] bool enabled() const noexcept
    {
        return default_timeout >= std::chrono::milliseconds::zero();
    }

    void disable() noexcept
    {
        default_timeout = std::chrono::milliseconds(-1);
    }

    template <typename InnerT, typename Promise>
    bool suspend_with_optional_timeout(InnerT& inner, std::coroutine_handle<Promise> handle)
    {
        if (!enabled()) {
            return inner.await_suspend(handle);
        }
        galay::kernel::TaskState* waiter_state = nullptr;
        if constexpr (requires(const Promise& p) { p.task_ref_view(); }) {
            waiter_state = handle.promise().task_ref_view().state();
        }
        scheduler = waiter_state != nullptr ? waiter_state->m_scheduler : nullptr;
        if (scheduler == nullptr) {
            galay::kernel::Waker waker(handle);
            scheduler = waker.get_scheduler();
        }
        const bool suspended = inner.await_suspend(handle);
        if (!suspended) {
            return false;
        }
        if (scheduler == nullptr) {
            inner.mark_timeout();
            return false;
        }
        if (scheduler->type() == galay::kernel::kIOScheduler &&
            galay::kernel::detail::current_scheduler() == scheduler &&
            waiter_state != nullptr) {
            inline_timer.arm_on_owner(default_timeout, waiter_state);
            inner.bind_inline_timeout_timer(&inline_timer);
            const bool added = scheduler->add_raw_timer(&inline_timer);
            inline_timer.finish_arming();
            if (!added || inline_timer.timed_out()) [[unlikely]] {
                inner.cancel_bound_timeout_timer();
                inline_timer.cancel_on_owner();
                if (galay::kernel::detail::awaitable_still_owns_io_registration(inner)) {
                    auto* ctrl = galay::kernel::detail::io_registration_controller(inner);
                    const uint8_t mask = galay::kernel::detail::owned_io_slot_mask(inner);
                    if (ctrl != nullptr && mask != 0) {
                        const auto rm = galay::kernel::detail::remove_timed_out_io_registration(
                            scheduler, ctrl, mask);
                        if (!rm) {
                            // Registration already cleared; preserve timeout outcome.
                        }
                    }
                    inner.mark_timeout();
                }
                return false;
            }
            using_inline_timer = true;
            return true;
        }

        fallback_timer = galay::kernel::TimeoutTimer::create(default_timeout);
        fallback_timer->set_waker(galay::kernel::Waker(handle));
        inner.bind_timeout_timer(fallback_timer.get());
        if (!scheduler->add_timer(fallback_timer)) {
            fallback_timer->timeout_now();
        }
        return fallback_timer->arm_waker();
    }

    template <typename InnerT>
    void finish_before_resume(InnerT& inner)
    {
        if (using_inline_timer) {
            using_inline_timer = false;
            const bool timed_out = inline_timer.timed_out();
            inline_timer.cancel_on_owner();
            if (timed_out) [[unlikely]] {
                if (galay::kernel::detail::awaitable_still_owns_io_registration(inner)) {
                    auto* ctrl = galay::kernel::detail::io_registration_controller(inner);
                    const uint8_t mask = galay::kernel::detail::owned_io_slot_mask(inner);
                    if (ctrl != nullptr && mask != 0) {
                        const auto rm = galay::kernel::detail::remove_timed_out_io_registration(
                            scheduler, ctrl, mask);
                        if (!rm) {
                            // Registration already cleared; preserve timeout outcome.
                        }
                    }
                    inner.mark_timeout();
                }
            }
            return;
        }
        if (auto timer = std::move(fallback_timer)) {
            const bool timed_out = timer->timeouted();
            timer->clear_waker();
            if (timed_out) [[unlikely]] {
                if (galay::kernel::detail::awaitable_still_owns_io_registration(inner)) {
                    auto* ctrl = galay::kernel::detail::io_registration_controller(inner);
                    const uint8_t mask = galay::kernel::detail::owned_io_slot_mask(inner);
                    if (ctrl != nullptr && mask != 0) {
                        const auto rm = galay::kernel::detail::remove_timed_out_io_registration(
                            scheduler, ctrl, mask);
                        if (!rm) {
                            // Registration already cleared; preserve timeout outcome.
                        }
                    }
                    inner.mark_timeout();
                }
            }
            timer->cancel();
        }
    }
};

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

template<RingBufferBackendStrategy Strategy>
class PostgresConnectAwaitable
    : public galay::kernel::TimeoutSupport<PostgresConnectAwaitable<Strategy>>
{
public:
    using Result = std::expected<std::optional<bool>, PostgresError>;

    PostgresConnectAwaitable(AsyncPostgresClient<Strategy>& client, PostgresConfig config);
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
        return galay::kernel::WithTimeout<PostgresConnectAwaitable<Strategy>>{std::move(*this), t};
    }

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &
    {
        m_explicit_timeout = t;
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<PostgresConnectAwaitable<Strategy>>{std::move(*this), t};
    }

    bool await_ready();

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle);

    Result await_resume();

    void mark_timeout();
    bool owns_io_registration() noexcept;
    galay::kernel::IOController* io_registration_controller() noexcept;
    uint8_t owned_io_slot_mask() noexcept;
    void bind_timeout_timer(galay::kernel::TimeoutTimer* timer) noexcept;
    void bind_inline_timeout_timer(galay::kernel::InlineIoTimeoutTimer* timer) noexcept;
    void cancel_bound_timeout_timer() noexcept;

private:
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
        SharedState(AsyncPostgresClient<Strategy>& client, PostgresConfig config);

        AsyncPostgresClient<Strategy>* client = nullptr;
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
        bool tls_handshake_want_read = false;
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
    PostgresConnectAwaitable(AsyncPostgresClient<Strategy>& client,
                             PostgresConfig config,
                             const galay::kernel::Host& pre_resolved,
                             PreResolvedTag);

    struct SlowDnsBridge
    {
        static constexpr uint8_t kPending = 0;
        static constexpr uint8_t kCompleted = 1;
        static constexpr uint8_t kCancelled = 2;

        std::atomic<uint8_t> state{kPending};
        galay::kernel::detail::DeferredWaker waker{};
        std::unique_ptr<AsyncPostgresClient<Strategy>> connected_client;
        std::optional<Result> result;
    };

    static galay::kernel::Task<void> run_slow_dns_connect(
        std::shared_ptr<SlowDnsBridge> bridge,
        galay::kernel::IOScheduler* client_scheduler,
        AsyncPostgresConfig client_async_config,
        PostgresConfig config,
        std::chrono::milliseconds timeout_ms);

    void cancel_slow_bridge() noexcept;

    std::optional<InnerAwaitable> m_inner;
    std::optional<SharedState> m_pending_state;
    std::shared_ptr<SlowDnsBridge> m_slow_bridge;
    AsyncPostgresClient<Strategy>* m_slow_target_client = nullptr;
    std::optional<std::chrono::milliseconds> m_explicit_timeout;
    galay::kernel::TimeoutTimer* m_bound_raw_timer = nullptr;
    ConfiguredTimeoutBinder m_cfg_timeout{};
    bool m_timed_out = false;
};

template<RingBufferBackendStrategy Strategy>
class PostgresQueryAwaitable
    : public galay::kernel::ForwardingAwaitable<PostgresQueryAwaitable<Strategy>>
    , public galay::kernel::TimeoutSupport<PostgresQueryAwaitable<Strategy>>
{
public:
    static constexpr bool kSupportsPostSuspendTimeoutBind = true;
    friend class galay::kernel::ForwardingAwaitable<PostgresQueryAwaitable<Strategy>>;
    using Result = std::expected<std::optional<PostgresResultSet>, PostgresError>;

    PostgresQueryAwaitable(AsyncPostgresClient<Strategy>& client,
                           std::string_view sql,
                           PostgresRowViewCallback row_view_callback = {},
                           bool is_commit = false);
    static PostgresQueryAwaitable for_commit(AsyncPostgresClient<Strategy>& client)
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
        return galay::kernel::WithTimeout<PostgresQueryAwaitable<Strategy>>{std::move(*this), t};
    }

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<PostgresQueryAwaitable<Strategy>>{std::move(*this), t};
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
    enum class Phase { Invalid, SendCommand, Receiving, Done };

    struct SharedState
    {
        SharedState(AsyncPostgresClient<Strategy>& client,
                    std::string_view sql,
                    PostgresRowViewCallback row_view_callback = {},
                    bool is_commit_cmd = false);

        AsyncPostgresClient<Strategy>* client = nullptr;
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
    ConfiguredTimeoutBinder m_cfg_timeout{};
};

template<RingBufferBackendStrategy Strategy>
class PostgresPrepareAwaitable
    : public galay::kernel::ForwardingAwaitable<PostgresPrepareAwaitable<Strategy>>
    , public galay::kernel::TimeoutSupport<PostgresPrepareAwaitable<Strategy>>
{
public:
    static constexpr bool kSupportsPostSuspendTimeoutBind = true;
    friend class galay::kernel::ForwardingAwaitable<PostgresPrepareAwaitable<Strategy>>;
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

    PostgresPrepareAwaitable(AsyncPostgresClient<Strategy>& client,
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
        return galay::kernel::WithTimeout<PostgresPrepareAwaitable<Strategy>>{std::move(*this), t};
    }

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<PostgresPrepareAwaitable<Strategy>>{std::move(*this), t};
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
    enum class Phase { Invalid, SendCommand, Receiving, Done };

    struct SharedState
    {
        SharedState(AsyncPostgresClient<Strategy>& client,
                    std::string_view name,
                    std::string_view sql,
                    std::span<const uint32_t> parameter_types);

        AsyncPostgresClient<Strategy>* client = nullptr;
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
    ConfiguredTimeoutBinder m_cfg_timeout{};
};

template<RingBufferBackendStrategy Strategy>
class PostgresExecuteAwaitable
    : public galay::kernel::ForwardingAwaitable<PostgresExecuteAwaitable<Strategy>>
    , public galay::kernel::TimeoutSupport<PostgresExecuteAwaitable<Strategy>>
{
public:
    static constexpr bool kSupportsPostSuspendTimeoutBind = true;
    friend class galay::kernel::ForwardingAwaitable<PostgresExecuteAwaitable<Strategy>>;
    using Result = std::expected<std::optional<PostgresResultSet>, PostgresError>;

    PostgresExecuteAwaitable(AsyncPostgresClient<Strategy>& client,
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
        return galay::kernel::WithTimeout<PostgresExecuteAwaitable<Strategy>>{std::move(*this), t};
    }

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<PostgresExecuteAwaitable<Strategy>>{std::move(*this), t};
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
    enum class Phase { Invalid, SendCommand, Receiving, Done };

    struct SharedState
    {
        SharedState(AsyncPostgresClient<Strategy>& client,
                    std::string_view name,
                    std::span<const std::optional<std::string_view>> params,
                    PostgresRowViewCallback row_view_callback = {});

        AsyncPostgresClient<Strategy>* client = nullptr;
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
    ConfiguredTimeoutBinder m_cfg_timeout{};
};

template<RingBufferBackendStrategy Strategy>
class PostgresPipelineAwaitable
    : public galay::kernel::ForwardingAwaitable<PostgresPipelineAwaitable<Strategy>>
    , public galay::kernel::TimeoutSupport<PostgresPipelineAwaitable<Strategy>>
{
public:
    static constexpr bool kSupportsPostSuspendTimeoutBind = true;
    friend class galay::kernel::ForwardingAwaitable<PostgresPipelineAwaitable<Strategy>>;
    using Result = std::expected<std::optional<std::vector<PostgresResultSet>>, PostgresError>;

    PostgresPipelineAwaitable(AsyncPostgresClient<Strategy>& client,
                              std::span<const protocol::PostgresCommandView> commands);
    PostgresPipelineAwaitable(AsyncPostgresClient<Strategy>& client,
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
        return galay::kernel::WithTimeout<PostgresPipelineAwaitable<Strategy>>{std::move(*this), t};
    }

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<PostgresPipelineAwaitable<Strategy>>{std::move(*this), t};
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
    enum class Phase { Invalid, SendCommands, Receiving, Done };

    struct SharedState
    {
        SharedState(AsyncPostgresClient<Strategy>& client,
                    std::span<const protocol::PostgresCommandView> commands);
        SharedState(AsyncPostgresClient<Strategy>& client,
                    protocol::PostgresEncodedBatch batch,
                    bool empty_batch_allowed);

        AsyncPostgresClient<Strategy>* client = nullptr;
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
    ConfiguredTimeoutBinder m_cfg_timeout{};
};

template<RingBufferBackendStrategy Strategy>
template<typename Promise>
bool PostgresConnectAwaitable<Strategy>::await_suspend(std::coroutine_handle<Promise> handle)
{
    if (m_timed_out) {
        return false;
    }
    if (m_inner.has_value()) {
        return m_cfg_timeout.suspend_with_optional_timeout(*m_inner, handle);
    }
    if (!m_pending_state.has_value()) {
        return false;
    }
    if (m_pending_state->result.has_value()) {
        return false;
    }

    galay::kernel::Waker waker(handle);
    auto* sched = waker.get_scheduler();
    if (sched == nullptr || sched->type() != galay::kernel::kIOScheduler) {
        m_pending_state->result = std::unexpected(
            PostgresError(PostgresErrorType::kInternal,
                          galay::kernel::IOError(
                              galay::kernel::kNotRunningOnIOScheduler, 0).message()));
        m_pending_state->phase = Phase::Invalid;
        return false;
    }

    if (m_pending_state->client->has_in_flight_io()) {
        m_pending_state->result = std::unexpected(
            PostgresError(PostgresErrorType::kInternal,
                          galay::kernel::IOError(galay::kernel::kNotReady, 0).message()));
        m_pending_state->phase = Phase::Invalid;
        return false;
    }

    auto bridge = std::make_shared<SlowDnsBridge>();
    bridge->waker.set_waker(std::move(waker));
    m_slow_bridge = bridge;

    const auto timeout_ms = m_explicit_timeout.has_value()
        ? *m_explicit_timeout
        : (m_cfg_timeout.enabled() ? m_cfg_timeout.default_timeout : std::chrono::milliseconds(-1));
    AsyncPostgresClient<Strategy>* client_ptr = m_pending_state->client;
    m_slow_target_client = client_ptr;
    auto* io_sched = static_cast<galay::kernel::IOScheduler*>(sched);
    galay::kernel::IOScheduler* client_sched =
        client_ptr->scheduler() != nullptr ? client_ptr->scheduler() : io_sched;
    AsyncPostgresConfig client_async_cfg = client_ptr->async_config();
    PostgresConfig cfg_copy = std::move(m_pending_state->config);
    m_pending_state.reset();

    if (!galay::kernel::schedule_task(
            io_sched,
            run_slow_dns_connect(bridge,
                                 client_sched,
                                 std::move(client_async_cfg),
                                 std::move(cfg_copy),
                                 timeout_ms))) {
        m_slow_bridge.reset();
        m_slow_target_client = nullptr;
        m_pending_state.emplace(*client_ptr, PostgresConfig{});
        m_pending_state->result = std::unexpected(
            PostgresError(PostgresErrorType::kInternal, "Failed to schedule async DNS connect task"));
        m_pending_state->phase = Phase::Invalid;
        return false;
    }
    return bridge->waker.arm();
}

} // namespace galay::postgres::details

#endif // GALAY_POSTGRES_DETAILS_AWAITABLE_H
