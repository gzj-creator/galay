#include "client.h"
#include "../details/awaitable.inl"
#include "../../galay-kernel/async/async_waiter.h"

#include <algorithm>
#include <limits>
#include <new>
#include <utility>

namespace galay::postgres
{

namespace
{

constexpr size_t kDefaultAsyncRingBufferSize = 16384;

[[nodiscard]] size_t normalize_ring_buffer_size(size_t size) noexcept
{
    if (size == 0) {
        return kDefaultAsyncRingBufferSize;
    }
    return std::max(size, protocol::kMessageHeaderSize);
}

[[nodiscard]] std::vector<std::optional<std::string_view>> build_param_views(
    std::span<const std::optional<std::string>> params)
{
    std::vector<std::optional<std::string_view>> views;
    views.reserve(params.size());
    for (const auto& param : params) {
        if (param.has_value()) {
            views.emplace_back(*param);
        } else {
            views.push_back(std::nullopt);
        }
    }
    return views;
}

} // namespace

AsyncPostgresClientBuilder&
AsyncPostgresClientBuilder::scheduler(galay::kernel::IOScheduler* scheduler) noexcept
{
    m_scheduler = scheduler;
    return *this;
}

AsyncPostgresClientBuilder&
AsyncPostgresClientBuilder::config(AsyncPostgresConfig config) noexcept
{
    m_config = std::move(config);
    return *this;
}

AsyncPostgresClientBuilder&
AsyncPostgresClientBuilder::send_timeout(std::chrono::milliseconds timeout) noexcept
{
    m_config.send_timeout = timeout;
    return *this;
}

AsyncPostgresClientBuilder&
AsyncPostgresClientBuilder::recv_timeout(std::chrono::milliseconds timeout) noexcept
{
    m_config.recv_timeout = timeout;
    return *this;
}

AsyncPostgresClientBuilder& AsyncPostgresClientBuilder::buffer_size(size_t size) noexcept
{
    m_config.buffer_size = size;
    return *this;
}

AsyncPostgresClientBuilder& AsyncPostgresClientBuilder::max_packet_size(size_t size) noexcept
{
    m_config.max_packet_size = size;
    return *this;
}

AsyncPostgresClientBuilder&
AsyncPostgresClientBuilder::result_row_reserve_hint(size_t hint) noexcept
{
    m_config.result_row_reserve_hint = hint;
    return *this;
}

AsyncPostgresClientBuilder& AsyncPostgresClientBuilder::tcp_no_delay(bool enabled) noexcept
{
    m_config.tcp_no_delay = enabled;
    return *this;
}

AsyncPostgresClient AsyncPostgresClientBuilder::build() const
{
    return AsyncPostgresClient(m_scheduler, m_config);
}

AsyncPostgresClient::AsyncPostgresClient(galay::kernel::IOScheduler* scheduler,
                                                   AsyncPostgresConfig config)
    : m_ring_buffer(normalize_ring_buffer_size(config.buffer_size))
    , m_active_max_packet_size(config.max_packet_size > 0
                                   ? config.max_packet_size
                                   : protocol::kDefaultMaxPacketSize)
    , m_config(std::move(config))
    , m_scheduler(scheduler)
{
    if (auto* ctrl = m_socket.controller(); ctrl != nullptr) {
        ctrl->m_track_owner_scheduler = true;
    }
}

AsyncPostgresClient::~AsyncPostgresClient() = default;

AsyncPostgresClient::AsyncPostgresClient(AsyncPostgresClient&& other) noexcept
    : m_socket(std::move(other.m_socket))
    , m_ring_buffer(std::move(other.m_ring_buffer))
    , m_parse_scratch(std::move(other.m_parse_scratch))
    , m_large_frame_buf(std::move(other.m_large_frame_buf))
    , m_large_frame_expected(std::exchange(other.m_large_frame_expected, 0))
    , m_active_max_packet_size(other.m_active_max_packet_size)
    , m_row_view_scratch(std::move(other.m_row_view_scratch))
    , m_server_parameters(std::move(other.m_server_parameters))
    , m_prepared_fields(std::move(other.m_prepared_fields))
    , m_config(std::move(other.m_config))
    , m_backend_key_data(std::exchange(other.m_backend_key_data, std::nullopt))
    , m_scheduler(other.m_scheduler)
    , m_parser(std::move(other.m_parser))
    , m_encoder(std::move(other.m_encoder))
    , m_tls(std::move(other.m_tls))
    , m_socket_ip_type(other.m_socket_ip_type)
    , m_transaction_status(other.m_transaction_status)
    , m_socket_used(other.m_socket_used)
    , m_is_closed(other.m_is_closed.exchange(true, std::memory_order_acq_rel))
    , m_slow_connect_in_flight(
          other.m_slow_connect_in_flight.exchange(false, std::memory_order_acq_rel))
{
    other.m_scheduler = nullptr;
    other.m_transaction_status = 'I';
    other.m_socket_used = false;
}

AsyncPostgresClient&
AsyncPostgresClient::operator=(AsyncPostgresClient&& other) noexcept
{
    if (this == &other) {
        return *this;
    }

    m_socket = std::move(other.m_socket);
    m_ring_buffer = std::move(other.m_ring_buffer);
    m_parse_scratch = std::move(other.m_parse_scratch);
    m_large_frame_buf = std::move(other.m_large_frame_buf);
    m_large_frame_expected = std::exchange(other.m_large_frame_expected, 0);
    m_active_max_packet_size = other.m_active_max_packet_size;
    m_row_view_scratch = std::move(other.m_row_view_scratch);
    m_server_parameters = std::move(other.m_server_parameters);
    m_prepared_fields = std::move(other.m_prepared_fields);
    m_config = std::move(other.m_config);
    m_backend_key_data = std::exchange(other.m_backend_key_data, std::nullopt);
    m_scheduler = other.m_scheduler;
    m_parser = std::move(other.m_parser);
    m_encoder = std::move(other.m_encoder);
    m_tls = std::move(other.m_tls);
    m_socket_ip_type = other.m_socket_ip_type;
    m_transaction_status = other.m_transaction_status;
    m_socket_used = other.m_socket_used;
    m_is_closed.store(other.m_is_closed.exchange(true, std::memory_order_acq_rel),
                      std::memory_order_release);
    m_slow_connect_in_flight.store(
        other.m_slow_connect_in_flight.exchange(false, std::memory_order_acq_rel),
        std::memory_order_release);

    other.m_scheduler = nullptr;
    other.m_transaction_status = 'I';
    other.m_socket_used = false;
    return *this;
}

bool AsyncPostgresClient::has_in_flight_io() noexcept
{
    if (m_slow_connect_in_flight.load(std::memory_order_acquire)) {
        return true;
    }
    const auto* ctrl = m_socket.controller();
    return ctrl != nullptr &&
           (ctrl->m_sequence_owner[galay::kernel::IOController::READ] != nullptr ||
            ctrl->m_sequence_owner[galay::kernel::IOController::WRITE] != nullptr ||
            ctrl->m_awaitable[galay::kernel::IOController::READ] != nullptr ||
            ctrl->m_awaitable[galay::kernel::IOController::WRITE] != nullptr);
}

bool AsyncPostgresClient::is_closed() const noexcept
{
    return m_is_closed.load(std::memory_order_acquire) || is_tls_peer_closed();
}

galay::kernel::IOScheduler* AsyncPostgresClient::resolve_owner_scheduler() noexcept
{
    if (auto* ctrl = m_socket.controller(); ctrl != nullptr) {
        auto* tracked = ctrl->m_owner_scheduler.load(std::memory_order_acquire);
        if (tracked != nullptr && tracked->type() == galay::kernel::kIOScheduler) {
            return static_cast<galay::kernel::IOScheduler*>(tracked);
        }
    }
    return m_scheduler;
}

bool AsyncPostgresClient::is_tls_active() const noexcept
{
    return m_tls != nullptr && m_tls->active;
}

bool AsyncPostgresClient::is_tls_peer_closed() const noexcept
{
    return m_tls != nullptr && m_tls->peer_closed;
}

void AsyncPostgresClient::clear_tls() noexcept
{
    if (!has_in_flight_io()) {
        m_tls.reset();
    } else {
        deactivate_tls_without_free();
    }
}

void AsyncPostgresClient::deactivate_tls_without_free() noexcept
{
    if (m_tls != nullptr) {
        m_tls->active = false;
        m_tls->peer_closed = true;
        m_tls->has_pending_plaintext = false;
    }
}

std::expected<void, PostgresError>
AsyncPostgresClient::init_tls([[maybe_unused]] const PostgresConfig& config)
{
    try {
#if defined(GALAY_SSL_FEATURE_ENABLED)
        auto state = std::make_unique<TlsState>();
        const bool verify_ca = config.ssl_mode == PostgresSslMode::kVerifyCa;
        const bool verify_identity = config.ssl_mode == PostgresSslMode::kVerifyFull;
        std::string_view target_host = config.ssl_server_name.empty()
            ? std::string_view(config.host)
            : std::string_view(config.ssl_server_name);
        if (target_host.size() > 1 && target_host.back() == '.') {
            target_host.remove_suffix(1);
        }
        if (auto configured = state->configure_client_tls(
                config.ssl_ca_path,
                config.ssl_cert_path,
                config.ssl_key_path,
                target_host,
                verify_ca,
                verify_identity);
            !configured) {
            return std::unexpected(PostgresError(
                PostgresErrorType::kConnection,
                "Failed to configure PostgreSQL TLS: " + configured.error().message()));
        }
        m_tls = std::move(state);
        return {};
#else
        return std::unexpected(PostgresError(
            PostgresErrorType::kConnection,
            "PostgreSQL TLS requested but galay-ssl is not enabled in this build"));
#endif
    } catch (...) {
        return std::unexpected(PostgresError(PostgresErrorType::kInternal));
    }
}

void AsyncPostgresClient::ensure_socket_for_ip_type(
    galay::kernel::IPType ip_type,
    bool force_recreate)
{
    const galay::kernel::IPType effective =
        (ip_type == galay::kernel::IPType::IPV6)
            ? galay::kernel::IPType::IPV6
            : galay::kernel::IPType::IPV4;
    if (m_socket.handle() == GHandle::invalid() ||
        (!has_in_flight_io() &&
         (force_recreate ||
          m_socket_ip_type != effective ||
          m_socket_used ||
          m_socket.peer_addr().has_value()))) {
        m_socket = galay::async::AsyncTcpSocket(effective);
        if (auto* ctrl = m_socket.controller(); ctrl != nullptr) {
            ctrl->m_track_owner_scheduler = true;
        }
        m_socket_ip_type = effective;
        m_socket_used = false;
    }
}

AsyncPostgresClient::ConnectAwaitable
AsyncPostgresClient::connect(PostgresConfig config)
{
    try {
        return ConnectAwaitable(*this, std::move(config));
    } catch (...) {
        return ConnectAwaitable(*this, PostgresErrorType::kInternal, ConnectAwaitable::ErrorTag{});
    }
}

AsyncPostgresClient::ConnectAwaitable
AsyncPostgresClient::connect(std::string_view host,
                                       uint16_t port,
                                       std::string_view user,
                                       std::string_view password,
                                       std::string_view database)
{
    try {
        PostgresConfig config;
        config.host.assign(host);
        config.port = port;
        config.username.assign(user);
        config.password.assign(password);
        config.database.assign(database);
        config.tcp_no_delay = m_config.tcp_no_delay;
        config.max_packet_size = m_config.max_packet_size;
        return connect(std::move(config));
    } catch (...) {
        return ConnectAwaitable(*this, PostgresErrorType::kInternal, ConnectAwaitable::ErrorTag{});
    }
}

AsyncPostgresClient::QueryAwaitable
AsyncPostgresClient::query(std::string_view sql)
{
    return QueryAwaitable(*this, sql);
}

AsyncPostgresClient::QueryAwaitable
AsyncPostgresClient::query_view(std::string_view sql, RowViewCallback on_row)
{
    return QueryAwaitable(*this, sql, std::move(on_row));
}

AsyncPostgresClient::PipelineAwaitable
AsyncPostgresClient::batch(
    std::span<const protocol::PostgresCommandView> commands)
{
    return PipelineAwaitable(*this, commands);
}

AsyncPostgresClient::PipelineAwaitable
AsyncPostgresClient::pipeline(std::span<const std::string_view> sqls)
{
    try {
        if (sqls.empty()) {
            return PipelineAwaitable(*this, protocol::PostgresEncodedBatch{}, true);
        }
        const size_t max_packet = effective_max_packet_size();
        size_t encoded_bytes = 0;
        for (std::string_view sql : sqls) {
            if (max_packet == 0 || sql.size() > max_packet - 1) {
                return PipelineAwaitable(*this, protocol::PostgresEncodedBatch{}, false);
            }
            const size_t overhead = protocol::kMessageHeaderSize + 1;
            if (sql.size() > std::numeric_limits<size_t>::max() - overhead) {
                return PipelineAwaitable(*this, protocol::PostgresEncodedBatch{}, false);
            }
            const size_t frame_bytes = sql.size() + overhead;
            if (frame_bytes > std::numeric_limits<size_t>::max() - encoded_bytes) {
                return PipelineAwaitable(*this, protocol::PostgresEncodedBatch{}, false);
            }
            encoded_bytes += frame_bytes;
        }

        protocol::PostgresCommandBuilder builder;
        builder.reserve(sqls.size(), encoded_bytes);
        for (std::string_view sql : sqls) {
            builder.append_query(sql);
        }
        return PipelineAwaitable(*this, builder.release(), false);
    } catch (...) {
        return PipelineAwaitable(*this, PostgresErrorType::kInternal, PipelineAwaitable::ErrorTag{});
    }
}

AsyncPostgresClient::PrepareAwaitable
AsyncPostgresClient::prepare(std::string_view name,
                                       std::string_view sql,
                                       std::span<const uint32_t> parameter_types)
{
    return PrepareAwaitable(*this, name, sql, parameter_types);
}

AsyncPostgresClient::ExecuteAwaitable
AsyncPostgresClient::execute(
    std::string_view name,
    std::span<const std::optional<std::string>> params)
{
    try {
        auto views = build_param_views(params);
        return ExecuteAwaitable(*this, name, views);
    } catch (...) {
        return ExecuteAwaitable(*this, PostgresErrorType::kInternal, ExecuteAwaitable::ErrorTag{});
    }
}

AsyncPostgresClient::ExecuteAwaitable
AsyncPostgresClient::execute(
    std::string_view name,
    std::span<const std::optional<std::string_view>> params)
{
    return ExecuteAwaitable(*this, name, params);
}

AsyncPostgresClient::ExecuteAwaitable
AsyncPostgresClient::execute_view(
    std::string_view name,
    std::span<const std::optional<std::string>> params,
    RowViewCallback on_row)
{
    try {
        auto views = build_param_views(params);
        return ExecuteAwaitable(*this, name, views, std::move(on_row));
    } catch (...) {
        return ExecuteAwaitable(*this, PostgresErrorType::kInternal, ExecuteAwaitable::ErrorTag{});
    }
}

AsyncPostgresClient::ExecuteAwaitable
AsyncPostgresClient::execute_view(
    std::string_view name,
    std::span<const std::optional<std::string_view>> params,
    RowViewCallback on_row)
{
    return ExecuteAwaitable(*this, name, params, std::move(on_row));
}

AsyncPostgresClient::PipelineAwaitable
AsyncPostgresClient::close_prepared(std::string_view name)
{
    erase_prepared_fields(name);
    try {
        protocol::PostgresCommandBuilder builder;
        builder.reserve(2, protocol::kMessageHeaderSize + name.size() + 2 + protocol::kMessageHeaderSize);
        builder.append_close_statement(name);
        builder.append_sync();
        auto batch = builder.release();
        batch.invalidates_prepared_cache = false;
        return PipelineAwaitable(*this, std::move(batch), false);
    } catch (...) {
        return PipelineAwaitable(*this, PostgresErrorType::kInternal, PipelineAwaitable::ErrorTag{});
    }
}

void AsyncPostgresClient::cache_prepared_fields(
    std::string_view name,
    std::span<const PostgresField> fields)
{
    if (name.empty()) {
        return;
    }
    try {
        std::vector<PostgresField> copy;
        copy.reserve(fields.size());
        for (const auto& field : fields) {
            copy.push_back(field.clone());
        }
        auto shared = std::make_shared<const std::vector<PostgresField>>(std::move(copy));
        if (auto it = m_prepared_fields.find(name); it != m_prepared_fields.end()) {
            it->second = std::move(shared);
        } else {
            m_prepared_fields.emplace(std::string(name), std::move(shared));
        }
    } catch (...) {
        erase_prepared_fields(name);
    }
}

void AsyncPostgresClient::erase_prepared_fields(std::string_view name) noexcept
{
    if (name.empty()) {
        return;
    }
    if (auto it = m_prepared_fields.find(name); it != m_prepared_fields.end()) {
        m_prepared_fields.erase(it);
    }
}

void AsyncPostgresClient::clear_prepared_fields() noexcept
{
    m_prepared_fields.clear();
}

const std::vector<PostgresField>* AsyncPostgresClient::find_prepared_fields(
    std::string_view name) const noexcept
{
    if (name.empty()) {
        return nullptr;
    }
    const auto it = m_prepared_fields.find(name);
    return (it == m_prepared_fields.end() || it->second == nullptr) ? nullptr : it->second.get();
}

std::shared_ptr<const std::vector<PostgresField>>
AsyncPostgresClient::find_prepared_fields_shared(std::string_view name) const noexcept
{
    if (name.empty()) {
        return nullptr;
    }
    const auto it = m_prepared_fields.find(name);
    return it == m_prepared_fields.end() ? nullptr : it->second;
}

AsyncPostgresClient::QueryAwaitable
AsyncPostgresClient::begin_transaction()
{
    return query("BEGIN");
}

AsyncPostgresClient::QueryAwaitable AsyncPostgresClient::commit()
{
    return QueryAwaitable::for_commit(*this);
}

AsyncPostgresClient::QueryAwaitable AsyncPostgresClient::rollback()
{
    return query("ROLLBACK");
}

AsyncPostgresClient::QueryAwaitable AsyncPostgresClient::ping()
{
    return query("SELECT 1");
}

galay::kernel::Task<PostgresVoidResult> AsyncPostgresClient::close()
{
    auto* owner = resolve_owner_scheduler();
    if (owner == nullptr ||
        galay::kernel::detail::current_scheduler() ==
            static_cast<const galay::kernel::Scheduler*>(owner)) {
        auto task = close_impl();
        if (owner != nullptr && task.is_valid()) {
            galay::kernel::detail::TaskAccess::task_ref(task).state()->m_scheduler = owner;
        }
        return task;
    }
    return close_off_owner(owner);
}

struct AsyncPostgresClient::OwnerCloseWaiterGuard
{
    using Waiter = galay::kernel::AsyncWaiter<PostgresVoidResult>;

    explicit OwnerCloseWaiterGuard(std::shared_ptr<Waiter> waiter) noexcept
        : m_waiter(std::move(waiter))
    {
    }
    OwnerCloseWaiterGuard(OwnerCloseWaiterGuard&& other) noexcept
        : m_waiter(std::exchange(other.m_waiter, nullptr))
    {
    }
    OwnerCloseWaiterGuard& operator=(OwnerCloseWaiterGuard&& other) noexcept
    {
        if (this != &other) {
            notify(std::unexpected(PostgresError(PostgresErrorType::kConnectionClosed)));
            m_waiter = std::exchange(other.m_waiter, nullptr);
        }
        return *this;
    }
    OwnerCloseWaiterGuard(const OwnerCloseWaiterGuard&) = delete;
    OwnerCloseWaiterGuard& operator=(const OwnerCloseWaiterGuard&) = delete;
    ~OwnerCloseWaiterGuard() noexcept
    {
        notify(std::unexpected(PostgresError(PostgresErrorType::kConnectionClosed)));
    }

    void notify(PostgresVoidResult&& result) noexcept
    {
        auto waiter = std::exchange(m_waiter, nullptr);
        if (waiter == nullptr) {
            return;
        }
        try {
            (void)waiter->notify(std::move(result));
        } catch (...) {
        }
    }

private:
    std::shared_ptr<Waiter> m_waiter;
};

galay::kernel::Task<void> AsyncPostgresClient::run_close_on_owner(
    AsyncPostgresClient* self,
    OwnerCloseWaiterGuard guard)
{
    auto res = co_await self->close_impl();
    if (res.has_value()) {
        guard.notify(std::move(*res));
    } else {
        guard.notify(std::unexpected(PostgresError(
            PostgresErrorType::kConnectionClosed,
            "PostgreSQL owner close task failed")));
    }
    co_return;
}

galay::kernel::Task<PostgresVoidResult>
AsyncPostgresClient::close_off_owner(galay::kernel::IOScheduler* owner)
{
    using Waiter = galay::kernel::AsyncWaiter<PostgresVoidResult>;
    std::shared_ptr<Waiter> waiter;
    try {
        waiter = std::make_shared<Waiter>();
    } catch (...) {
        co_return std::unexpected(PostgresError(
            PostgresErrorType::kInternal,
            "Failed to allocate waiter for off-owner PostgreSQL close"));
    }

    auto task = run_close_on_owner(this, OwnerCloseWaiterGuard(waiter));
    if (!task.is_valid()) {
        co_return std::unexpected(PostgresError(
            PostgresErrorType::kInternal,
            "Failed to allocate off-owner PostgreSQL close task"));
    }
    auto ref = galay::kernel::detail::TaskAccess::detach_task(std::move(task));
    ref.state()->m_scheduler = owner;
    if (!owner->schedule_resume(std::move(ref))) {
        co_return std::unexpected(PostgresError(
            PostgresErrorType::kConnectionClosed,
            "PostgreSQL owner scheduler is stopped"));
    }

    auto waited = co_await waiter->wait();
    if (!waited.has_value()) {
        co_return std::unexpected(PostgresError(
            PostgresErrorType::kConnectionClosed,
            waited.error().message()));
    }
    co_return std::move(*waited);
}

galay::kernel::Task<PostgresVoidResult> AsyncPostgresClient::close_socket_handle()
{
    if (m_socket.handle() == GHandle::invalid()) {
        co_return PostgresVoidResult{};
    }
    auto* cur = galay::kernel::detail::current_scheduler();
    if (cur == nullptr || cur->type() != galay::kernel::kIOScheduler) {
        if (resolve_owner_scheduler() == nullptr && !has_in_flight_io()) {
            galay::async::AsyncTcpSocket released(std::move(m_socket));
            co_return PostgresVoidResult{};
        }
    }
    auto close_result = co_await m_socket.close();
    if (!close_result) {
        co_return std::unexpected(details::detail::map_io_error(
            close_result.error(), PostgresErrorType::kConnection));
    }
    co_return PostgresVoidResult{};
}

galay::kernel::Task<PostgresVoidResult> AsyncPostgresClient::close_impl()
{
    if (has_in_flight_io()) {
        co_return std::unexpected(PostgresError(
            PostgresErrorType::kInternal,
            "PostgreSQL close conflicts with an in-flight operation"));
    }

    if (m_is_closed.load(std::memory_order_acquire)) {
        auto sock_closed = co_await close_socket_handle();
        if (!sock_closed || !sock_closed->has_value()) {
            co_return !sock_closed
                ? std::unexpected(PostgresError(PostgresErrorType::kInternal,
                                                std::string(sock_closed.error().message())))
                : std::move(*sock_closed);
        }
        set_closed(true);
        clear_tls();
        m_socket_used = false;
        co_return PostgresVoidResult{};
    }

    std::optional<PostgresError> first_error;
    std::string terminate;
    if (!is_tls_peer_closed()) {
        terminate = m_encoder.encode_terminate();
        if (auto enc = details::detail::encrypt_outbound(*this, terminate); !enc) {
            first_error.emplace(std::move(enc.error()));
            terminate.clear();
        }
    }
    set_closed(true);

    const bool explicit_send_timeout = m_config.is_send_timeout_enabled();
    const auto send_budget = explicit_send_timeout
        ? m_config.send_timeout
        : std::chrono::milliseconds(1000);
    const auto send_deadline = std::chrono::steady_clock::now() + send_budget;

    size_t sent = 0;
    while (sent < terminate.size()) {
        const auto now = std::chrono::steady_clock::now();
        const auto remaining = now < send_deadline
            ? std::chrono::duration_cast<std::chrono::milliseconds>(send_deadline - now)
            : std::chrono::milliseconds::zero();
        auto send_result = co_await m_socket.send(terminate.data() + sent,
                                                  terminate.size() - sent)
                               .timeout(remaining);

        if (!send_result) {
            if (galay::kernel::IOError::contains(send_result.error().code(),
                                                 galay::kernel::kNotReady)) {
                co_return std::unexpected(PostgresError(
                    PostgresErrorType::kInternal,
                    "PostgreSQL close conflicts with an in-flight operation"));
            }
            if (galay::kernel::IOError::contains(
                    send_result.error().code(), galay::kernel::kNotRunningOnIOScheduler)) {
                first_error.emplace(PostgresErrorType::kInternal, send_result.error().message());
                break;
            }
            if (!explicit_send_timeout &&
                galay::kernel::IOError::contains(send_result.error().code(),
                                                 galay::kernel::kTimeout)) {
                // Default 1s Terminate drain budget expired; still close socket cleanly.
                break;
            }
            const PostgresErrorType type = galay::kernel::IOError::contains(
                send_result.error().code(), galay::kernel::kTimeout)
                ? PostgresErrorType::kTimeout
                : (galay::kernel::IOError::contains(send_result.error().code(),
                                                    galay::kernel::kClosed)
                       ? PostgresErrorType::kConnectionClosed
                       : PostgresErrorType::kSend);
            first_error.emplace(type, send_result.error().message());
            break;
        }
        if (*send_result == 0) {
            first_error.emplace(PostgresErrorType::kConnectionClosed,
                                "Connection closed while sending Terminate");
            break;
        }
        sent += *send_result;
    }

    bool socket_closed = (m_socket.handle() == GHandle::invalid());
    if (!socket_closed) {
        auto sock_closed = co_await close_socket_handle();
        if (sock_closed && sock_closed->has_value()) {
            socket_closed = true;
        } else if (!first_error.has_value()) {
            first_error.emplace(!sock_closed
                                    ? PostgresError(PostgresErrorType::kInternal,
                                                    std::string(sock_closed.error().message()))
                                    : std::move(sock_closed->error()));
        }
    }
    set_closed(true);
    clear_tls();
    m_ring_buffer.clear();
    if (socket_closed) {
        m_socket_used = false;
    }
    if (first_error.has_value()) {
        co_return std::unexpected(std::move(*first_error));
    }
    co_return PostgresVoidResult{};
}

void AsyncPostgresClient::set_server_parameter(std::string name, std::string value)
{
    try {
        m_server_parameters.insert_or_assign(std::move(name), std::move(value));
    } catch (...) {
    }
}

void AsyncPostgresClient::set_backend_key_data(
    protocol::BackendKeyDataInfo data) noexcept
{
    m_backend_key_data = data;
}


} // namespace galay::postgres
