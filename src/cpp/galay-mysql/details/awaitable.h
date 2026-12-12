#ifndef GALAY_MYSQL_DETAILS_AWAITABLE_H
#define GALAY_MYSQL_DETAILS_AWAITABLE_H

#include "../async/client.h"

namespace galay::mysql::details
{

using MysqlRowViewCallback =
    std::function<void(std::span<const std::optional<std::string_view>>)>;

/**
 * @brief 内建配置超时绑定辅助器（未显式调用 .timeout(...) 时按配置自动挂载 InlineIoTimeoutTimer）
 */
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

template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class MysqlConnectAwaitable
    : public galay::kernel::TimeoutSupport<MysqlConnectAwaitable<Strategy>>
{
public:
    using Result = std::expected<std::optional<bool>, MysqlError>;

    MysqlConnectAwaitable(AsyncMysqlClient<Strategy>& client, MysqlConfig config);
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
        return galay::kernel::WithTimeout<MysqlConnectAwaitable<Strategy>>{std::move(*this), t};
    }

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &
    {
        m_explicit_timeout = t;
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<MysqlConnectAwaitable<Strategy>>{std::move(*this), t};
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
    enum class AuthStage {
        InitialResponse,
        AwaitFastAuthResult,
        AwaitPublicKey,
        AwaitFinalResult
    };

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
        explicit SharedState(AsyncMysqlClient<Strategy>& client, MysqlConfig config);

        AsyncMysqlClient<Strategy>* client = nullptr;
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
        bool tls_handshake_want_read = false;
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
    MysqlConnectAwaitable(AsyncMysqlClient<Strategy>& client,
                          MysqlConfig config,
                          const galay::kernel::Host& pre_resolved,
                          PreResolvedTag);

    struct SlowDnsBridge
    {
        static constexpr uint8_t kPending = 0;
        static constexpr uint8_t kCompleted = 1;
        static constexpr uint8_t kCancelled = 2;

        std::atomic<uint8_t> state{kPending};
        galay::kernel::detail::DeferredWaker waker{};
        std::unique_ptr<AsyncMysqlClient<Strategy>> connected_client;
        std::optional<Result> result;
    };

    static galay::kernel::Task<void> run_slow_dns_connect(
        std::shared_ptr<SlowDnsBridge> bridge,
        IOScheduler* client_scheduler,
        AsyncMysqlConfig client_async_config,
        MysqlConfig config,
        std::chrono::milliseconds timeout_ms);

    void cancel_slow_bridge() noexcept;

    std::optional<InnerAwaitable> m_inner;
    std::optional<SharedState> m_pending_state;
    std::shared_ptr<SlowDnsBridge> m_slow_bridge;
    AsyncMysqlClient<Strategy>* m_slow_target_client = nullptr;
    std::optional<std::chrono::milliseconds> m_explicit_timeout;
    galay::kernel::TimeoutTimer* m_bound_raw_timer = nullptr;
    ConfiguredTimeoutBinder m_cfg_timeout{};
    bool m_timed_out = false;
};

// ============= MysqlQueryAwaitable ========================

template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class MysqlQueryAwaitable
    : public galay::kernel::ForwardingAwaitable<MysqlQueryAwaitable<Strategy>>
    , public galay::kernel::TimeoutSupport<MysqlQueryAwaitable<Strategy>>
{
public:
    static constexpr bool kSupportsPostSuspendTimeoutBind = true;
    friend class galay::kernel::ForwardingAwaitable<MysqlQueryAwaitable<Strategy>>;
    using Result = std::expected<std::optional<MysqlResultSet>, MysqlError>;

    MysqlQueryAwaitable(AsyncMysqlClient<Strategy>& client,
                        std::string_view sql,
                        MysqlRowViewCallback row_view_callback = {});

    static MysqlQueryAwaitable from_encoded(AsyncMysqlClient<Strategy>& client,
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
        return galay::kernel::WithTimeout<MysqlQueryAwaitable<Strategy>>{std::move(*this), t};
    }

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<MysqlQueryAwaitable<Strategy>>{std::move(*this), t};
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

    MysqlQueryAwaitable(AsyncMysqlClient<Strategy>& client,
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
        SharedState(AsyncMysqlClient<Strategy>& client,
                    std::string_view sql,
                    MysqlRowViewCallback row_view_callback = {});
        SharedState(AsyncMysqlClient<Strategy>& client,
                    EncodedCommandTag,
                    std::string encoded_cmd_in,
                    bool expect_response_in);

        AsyncMysqlClient<Strategy>* client = nullptr;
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
    ConfiguredTimeoutBinder m_cfg_timeout{};
};

// ======================== MysqlPrepareAwaitable ========================

template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class MysqlPrepareAwaitable
    : public galay::kernel::ForwardingAwaitable<MysqlPrepareAwaitable<Strategy>>
    , public galay::kernel::TimeoutSupport<MysqlPrepareAwaitable<Strategy>>
{
public:
    static constexpr bool kSupportsPostSuspendTimeoutBind = true;
    friend class galay::kernel::ForwardingAwaitable<MysqlPrepareAwaitable<Strategy>>;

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

    MysqlPrepareAwaitable(AsyncMysqlClient<Strategy>& client, std::string_view sql);
    MysqlPrepareAwaitable(MysqlPrepareAwaitable&&) noexcept = default;
    MysqlPrepareAwaitable& operator=(MysqlPrepareAwaitable&&) noexcept = default;
    MysqlPrepareAwaitable(const MysqlPrepareAwaitable&) = delete;
    MysqlPrepareAwaitable& operator=(const MysqlPrepareAwaitable&) = delete;

    bool is_invalid() const;

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &&
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<MysqlPrepareAwaitable<Strategy>>{std::move(*this), t};
    }

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<MysqlPrepareAwaitable<Strategy>>{std::move(*this), t};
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
        SharedState(AsyncMysqlClient<Strategy>& client, std::string_view sql);

        AsyncMysqlClient<Strategy>* client = nullptr;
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
    ConfiguredTimeoutBinder m_cfg_timeout{};
};

// ======================== MysqlStmtExecuteAwaitable ========================

template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class MysqlStmtExecuteAwaitable
    : public galay::kernel::ForwardingAwaitable<MysqlStmtExecuteAwaitable<Strategy>>
    , public galay::kernel::TimeoutSupport<MysqlStmtExecuteAwaitable<Strategy>>
{
public:
    static constexpr bool kSupportsPostSuspendTimeoutBind = true;
    friend class galay::kernel::ForwardingAwaitable<MysqlStmtExecuteAwaitable<Strategy>>;
    using Result = std::expected<std::optional<MysqlResultSet>, MysqlError>;

    MysqlStmtExecuteAwaitable(AsyncMysqlClient<Strategy>& client, std::string encoded_cmd);
    MysqlStmtExecuteAwaitable(MysqlStmtExecuteAwaitable&&) noexcept = default;
    MysqlStmtExecuteAwaitable& operator=(MysqlStmtExecuteAwaitable&&) noexcept = default;
    MysqlStmtExecuteAwaitable(const MysqlStmtExecuteAwaitable&) = delete;
    MysqlStmtExecuteAwaitable& operator=(const MysqlStmtExecuteAwaitable&) = delete;

    bool is_invalid() const;

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &&
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<MysqlStmtExecuteAwaitable<Strategy>>{std::move(*this), t};
    }

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<MysqlStmtExecuteAwaitable<Strategy>>{std::move(*this), t};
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
        SharedState(AsyncMysqlClient<Strategy>& client, std::string encoded_cmd);

        AsyncMysqlClient<Strategy>* client = nullptr;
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
    ConfiguredTimeoutBinder m_cfg_timeout{};
};

// ======================== MysqlPipelineAwaitable ========================

template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class MysqlPipelineAwaitable
    : public galay::kernel::ForwardingAwaitable<MysqlPipelineAwaitable<Strategy>>
    , public galay::kernel::TimeoutSupport<MysqlPipelineAwaitable<Strategy>>
{
public:
    static constexpr bool kSupportsPostSuspendTimeoutBind = true;
    friend class galay::kernel::ForwardingAwaitable<MysqlPipelineAwaitable<Strategy>>;
    friend class AsyncMysqlClient<Strategy>;
    using Result = std::expected<std::optional<std::vector<MysqlResultSet>>, MysqlError>;

    MysqlPipelineAwaitable(AsyncMysqlClient<Strategy>& client,
                           std::span<const protocol::MysqlCommandView> commands);
    MysqlPipelineAwaitable(AsyncMysqlClient<Strategy>& client,
                           protocol::MysqlEncodedBatch batch);
    MysqlPipelineAwaitable(MysqlPipelineAwaitable&&) noexcept = default;
    MysqlPipelineAwaitable& operator=(MysqlPipelineAwaitable&&) noexcept = default;
    MysqlPipelineAwaitable(const MysqlPipelineAwaitable&) = delete;
    MysqlPipelineAwaitable& operator=(const MysqlPipelineAwaitable&) = delete;

    bool is_invalid() const;

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &&
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<MysqlPipelineAwaitable<Strategy>>{std::move(*this), t};
    }

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<MysqlPipelineAwaitable<Strategy>>{std::move(*this), t};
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
        SharedState(AsyncMysqlClient<Strategy>& client,
                    std::span<const protocol::MysqlCommandView> commands);
        SharedState(AsyncMysqlClient<Strategy>& client,
                    protocol::MysqlEncodedBatch batch);

        AsyncMysqlClient<Strategy>* client = nullptr;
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
    ConfiguredTimeoutBinder m_cfg_timeout{};
};

template<RingBufferBackendStrategy Strategy>
template<typename Promise>
bool MysqlConnectAwaitable<Strategy>::await_suspend(std::coroutine_handle<Promise> handle)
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
            MysqlError(MysqlErrorType::kInternal,
                       IOError(galay::kernel::kNotRunningOnIOScheduler, 0).message()));
        m_pending_state->phase = Phase::Invalid;
        return false;
    }

    if (m_pending_state->client->has_in_flight_io()) {
        m_pending_state->result = std::unexpected(
            MysqlError(MysqlErrorType::kInternal,
                       IOError(galay::kernel::kNotReady, 0).message()));
        m_pending_state->phase = Phase::Invalid;
        return false;
    }

    auto bridge = std::make_shared<SlowDnsBridge>();
    bridge->waker.set_waker(std::move(waker));
    m_slow_bridge = bridge;

    const auto timeout_ms = m_explicit_timeout.has_value()
        ? *m_explicit_timeout
        : (m_cfg_timeout.enabled() ? m_cfg_timeout.default_timeout : std::chrono::milliseconds(-1));
    AsyncMysqlClient<Strategy>* client_ptr = m_pending_state->client;
    m_slow_target_client = client_ptr;
    auto* io_sched = static_cast<IOScheduler*>(sched);
    IOScheduler* client_sched =
        client_ptr->scheduler() != nullptr ? client_ptr->scheduler() : io_sched;
    AsyncMysqlConfig client_async_cfg = client_ptr->async_config();
    MysqlConfig cfg_copy = std::move(m_pending_state->config);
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
        m_pending_state.emplace(*client_ptr, MysqlConfig{});
        m_pending_state->result = std::unexpected(
            MysqlError(MysqlErrorType::kInternal, "Failed to schedule async DNS connect task"));
        m_pending_state->phase = Phase::Invalid;
        return false;
    }
    return bridge->waker.arm();
}

} // namespace galay::mysql::details

#endif // GALAY_MYSQL_DETAILS_AWAITABLE_H
