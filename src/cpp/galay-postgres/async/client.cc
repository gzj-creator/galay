#include "client.h"
#include "../details/awaitable.inl"

#include <utility>

namespace galay::postgres
{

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

AsyncPostgresClient<> AsyncPostgresClientBuilder::build() const
{
    return AsyncPostgresClient<>(m_scheduler, m_config);
}

template<RingBufferBackendStrategy Strategy>
AsyncPostgresClient<Strategy>::AsyncPostgresClient(galay::kernel::IOScheduler* scheduler,
                                                   AsyncPostgresConfig config)
    : m_ring_buffer(config.buffer_size)
    , m_active_max_packet_size(config.max_packet_size > 0
                                   ? config.max_packet_size
                                   : protocol::kDefaultMaxPacketSize)
    , m_config(std::move(config))
    , m_scheduler(scheduler)
{
}

template<RingBufferBackendStrategy Strategy>
AsyncPostgresClient<Strategy>::~AsyncPostgresClient() = default;

template<RingBufferBackendStrategy Strategy>
AsyncPostgresClient<Strategy>::AsyncPostgresClient(AsyncPostgresClient&& other) noexcept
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
    , m_backend_key_data(std::move(other.m_backend_key_data))
    , m_scheduler(other.m_scheduler)
    , m_parser(std::move(other.m_parser))
    , m_encoder(std::move(other.m_encoder))
    , m_tls(std::move(other.m_tls))
    , m_socket_ip_type(other.m_socket_ip_type)
    , m_transaction_status(other.m_transaction_status)
    , m_socket_used(other.m_socket_used)
    , m_is_closed(other.m_is_closed)
{
    other.m_scheduler = nullptr;
    other.m_transaction_status = 'I';
    other.m_socket_used = false;
    other.m_is_closed = true;
}

template<RingBufferBackendStrategy Strategy>
AsyncPostgresClient<Strategy>&
AsyncPostgresClient<Strategy>::operator=(AsyncPostgresClient&& other) noexcept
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
    m_backend_key_data = std::move(other.m_backend_key_data);
    m_scheduler = other.m_scheduler;
    m_parser = std::move(other.m_parser);
    m_encoder = std::move(other.m_encoder);
    m_tls = std::move(other.m_tls);
    m_socket_ip_type = other.m_socket_ip_type;
    m_transaction_status = other.m_transaction_status;
    m_socket_used = other.m_socket_used;
    m_is_closed = other.m_is_closed;

    other.m_scheduler = nullptr;
    other.m_transaction_status = 'I';
    other.m_socket_used = false;
    other.m_is_closed = true;
    return *this;
}

template<RingBufferBackendStrategy Strategy>
bool AsyncPostgresClient<Strategy>::has_in_flight_io() noexcept
{
    const auto* ctrl = m_socket.controller();
    return ctrl != nullptr &&
           (ctrl->m_sequence_owner[galay::kernel::IOController::READ] != nullptr ||
            ctrl->m_sequence_owner[galay::kernel::IOController::WRITE] != nullptr ||
            ctrl->m_awaitable[galay::kernel::IOController::READ] != nullptr ||
            ctrl->m_awaitable[galay::kernel::IOController::WRITE] != nullptr);
}

template<RingBufferBackendStrategy Strategy>
bool AsyncPostgresClient<Strategy>::is_closed() const noexcept
{
    return m_is_closed || is_tls_peer_closed();
}

template<RingBufferBackendStrategy Strategy>
bool AsyncPostgresClient<Strategy>::is_tls_active() const noexcept
{
    return m_tls != nullptr && m_tls->active;
}

template<RingBufferBackendStrategy Strategy>
bool AsyncPostgresClient<Strategy>::is_tls_peer_closed() const noexcept
{
    return m_tls != nullptr && m_tls->peer_closed;
}

template<RingBufferBackendStrategy Strategy>
void AsyncPostgresClient<Strategy>::clear_tls() noexcept
{
    m_tls.reset();
}

template<RingBufferBackendStrategy Strategy>
void AsyncPostgresClient<Strategy>::deactivate_tls_without_free() noexcept
{
    if (m_tls != nullptr) {
        m_tls->active = false;
        m_tls->peer_closed = true;
        m_tls->has_pending_plaintext = false;
    }
}

template<RingBufferBackendStrategy Strategy>
std::expected<void, PostgresError>
AsyncPostgresClient<Strategy>::init_tls([[maybe_unused]] const PostgresConfig& config)
{
#if defined(GALAY_SSL_FEATURE_ENABLED)
    auto state = std::make_unique<TlsState>();
    const bool verify_ca = config.ssl_mode == PostgresSslMode::kVerifyCa;
    const bool verify_identity = config.ssl_mode == PostgresSslMode::kVerifyFull;
    const std::string_view target_host = verify_identity
        ? (config.ssl_server_name.empty()
               ? std::string_view(config.host)
               : std::string_view(config.ssl_server_name))
        : std::string_view(config.ssl_server_name);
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
}

template<RingBufferBackendStrategy Strategy>
void AsyncPostgresClient<Strategy>::ensure_socket_for_ip_type(
    galay::kernel::IPType ip_type,
    bool force_recreate)
{
    const galay::kernel::IPType effective =
        (ip_type == galay::kernel::IPType::IPV6)
            ? galay::kernel::IPType::IPV6
            : galay::kernel::IPType::IPV4;
    if (force_recreate ||
        m_socket.handle() == GHandle::invalid() ||
        m_socket_ip_type != effective ||
        m_socket_used ||
        m_socket.peer_addr().has_value()) {
        m_socket = galay::async::AsyncTcpSocket(effective);
        m_socket_ip_type = effective;
        m_socket_used = false;
    }
}

template<RingBufferBackendStrategy Strategy>
typename AsyncPostgresClient<Strategy>::ConnectAwaitable
AsyncPostgresClient<Strategy>::connect(PostgresConfig config)
{
    const bool config_syntactically_valid =
        details::detail::is_syntactically_valid_host(config.host) &&
        !config.username.empty() &&
        config.port != 0;
    if (!has_in_flight_io() && config_syntactically_valid) {
        std::expected<galay::kernel::Host, galay::kernel::IOError> fast_host{
            std::unexpected(galay::kernel::IOError(galay::kernel::kNotReady, 0))};
        if (galay::kernel::detail::try_resolve_host_fast(
                config.host, config.port, galay::kernel::IPType::AUTO, fast_host) &&
            fast_host && fast_host->valid()) {
            ensure_socket_for_ip_type(
                fast_host->is_ipv6()
                    ? galay::kernel::IPType::IPV6
                    : galay::kernel::IPType::IPV4,
                false);
        } else if (m_socket.handle() == GHandle::invalid()) {
            ensure_socket_for_ip_type(galay::kernel::IPType::IPV4, false);
        }
    }
    return ConnectAwaitable(*this, std::move(config));
}

template<RingBufferBackendStrategy Strategy>
typename AsyncPostgresClient<Strategy>::ConnectAwaitable
AsyncPostgresClient<Strategy>::connect(std::string_view host,
                                       uint16_t port,
                                       std::string_view user,
                                       std::string_view password,
                                       std::string_view database)
{
    PostgresConfig config;
    config.host.assign(host);
    config.port = port;
    config.username.assign(user);
    config.password.assign(password);
    config.database.assign(database);
    config.tcp_no_delay = m_config.tcp_no_delay;
    config.max_packet_size = m_config.max_packet_size;
    return connect(std::move(config));
}

template<RingBufferBackendStrategy Strategy>
typename AsyncPostgresClient<Strategy>::QueryAwaitable
AsyncPostgresClient<Strategy>::query(std::string_view sql)
{
    return QueryAwaitable(*this, sql);
}

template<RingBufferBackendStrategy Strategy>
typename AsyncPostgresClient<Strategy>::QueryAwaitable
AsyncPostgresClient<Strategy>::query_view(std::string_view sql, RowViewCallback on_row)
{
    return QueryAwaitable(*this, sql, std::move(on_row));
}

template<RingBufferBackendStrategy Strategy>
typename AsyncPostgresClient<Strategy>::PipelineAwaitable
AsyncPostgresClient<Strategy>::batch(
    std::span<const protocol::PostgresCommandView> commands)
{
    return PipelineAwaitable(*this, commands);
}

template<RingBufferBackendStrategy Strategy>
typename AsyncPostgresClient<Strategy>::PipelineAwaitable
AsyncPostgresClient<Strategy>::pipeline(std::span<const std::string_view> sqls)
{
    if (sqls.empty()) {
        return PipelineAwaitable(*this, protocol::PostgresEncodedBatch{}, true);
    }
    const size_t max_packet = effective_max_packet_size();
    size_t encoded_bytes = 0;
    for (std::string_view sql : sqls) {
        if (sql.size() + 1 > max_packet) {
            return PipelineAwaitable(*this, protocol::PostgresEncodedBatch{}, false);
        }
        encoded_bytes += protocol::kMessageHeaderSize + sql.size() + 1;
    }

    protocol::PostgresCommandBuilder builder;
    builder.reserve(sqls.size(), encoded_bytes);
    for (std::string_view sql : sqls) {
        builder.append_query(sql);
    }
    return PipelineAwaitable(*this, builder.release(), false);
}

template<RingBufferBackendStrategy Strategy>
typename AsyncPostgresClient<Strategy>::PrepareAwaitable
AsyncPostgresClient<Strategy>::prepare(std::string_view name,
                                       std::string_view sql,
                                       std::span<const uint32_t> parameter_types)
{
    return PrepareAwaitable(*this, name, sql, parameter_types);
}

template<RingBufferBackendStrategy Strategy>
typename AsyncPostgresClient<Strategy>::ExecuteAwaitable
AsyncPostgresClient<Strategy>::execute(
    std::string_view name,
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
    return ExecuteAwaitable(*this, name, views);
}

template<RingBufferBackendStrategy Strategy>
typename AsyncPostgresClient<Strategy>::ExecuteAwaitable
AsyncPostgresClient<Strategy>::execute(
    std::string_view name,
    std::span<const std::optional<std::string_view>> params)
{
    return ExecuteAwaitable(*this, name, params);
}

template<RingBufferBackendStrategy Strategy>
typename AsyncPostgresClient<Strategy>::ExecuteAwaitable
AsyncPostgresClient<Strategy>::execute_view(
    std::string_view name,
    std::span<const std::optional<std::string>> params,
    RowViewCallback on_row)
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
    return ExecuteAwaitable(*this, name, views, std::move(on_row));
}

template<RingBufferBackendStrategy Strategy>
typename AsyncPostgresClient<Strategy>::ExecuteAwaitable
AsyncPostgresClient<Strategy>::execute_view(
    std::string_view name,
    std::span<const std::optional<std::string_view>> params,
    RowViewCallback on_row)
{
    return ExecuteAwaitable(*this, name, params, std::move(on_row));
}

template<RingBufferBackendStrategy Strategy>
typename AsyncPostgresClient<Strategy>::PipelineAwaitable
AsyncPostgresClient<Strategy>::close_prepared(std::string_view name)
{
    erase_prepared_fields(name);
    protocol::PostgresCommandBuilder builder;
    builder.reserve(2, protocol::kMessageHeaderSize + name.size() + 2 + protocol::kMessageHeaderSize);
    builder.append_close_statement(name);
    builder.append_sync();
    return PipelineAwaitable(*this, builder.release(), false);
}

template<RingBufferBackendStrategy Strategy>
void AsyncPostgresClient<Strategy>::cache_prepared_fields(
    std::string_view name,
    std::span<const PostgresField> fields)
{
    if (name.empty()) {
        return;
    }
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
}

template<RingBufferBackendStrategy Strategy>
void AsyncPostgresClient<Strategy>::erase_prepared_fields(std::string_view name) noexcept
{
    if (name.empty()) {
        return;
    }
    if (auto it = m_prepared_fields.find(name); it != m_prepared_fields.end()) {
        m_prepared_fields.erase(it);
    }
}

template<RingBufferBackendStrategy Strategy>
void AsyncPostgresClient<Strategy>::clear_prepared_fields() noexcept
{
    m_prepared_fields.clear();
}

template<RingBufferBackendStrategy Strategy>
const std::vector<PostgresField>* AsyncPostgresClient<Strategy>::find_prepared_fields(
    std::string_view name) const noexcept
{
    if (name.empty()) {
        return nullptr;
    }
    const auto it = m_prepared_fields.find(name);
    return (it == m_prepared_fields.end() || it->second == nullptr) ? nullptr : it->second.get();
}

template<RingBufferBackendStrategy Strategy>
std::shared_ptr<const std::vector<PostgresField>>
AsyncPostgresClient<Strategy>::find_prepared_fields_shared(std::string_view name) const noexcept
{
    if (name.empty()) {
        return nullptr;
    }
    const auto it = m_prepared_fields.find(name);
    return it == m_prepared_fields.end() ? nullptr : it->second;
}

template<RingBufferBackendStrategy Strategy>
typename AsyncPostgresClient<Strategy>::QueryAwaitable
AsyncPostgresClient<Strategy>::begin_transaction()
{
    return query("BEGIN");
}

template<RingBufferBackendStrategy Strategy>
typename AsyncPostgresClient<Strategy>::QueryAwaitable AsyncPostgresClient<Strategy>::commit()
{
    return QueryAwaitable::for_commit(*this);
}

template<RingBufferBackendStrategy Strategy>
typename AsyncPostgresClient<Strategy>::QueryAwaitable AsyncPostgresClient<Strategy>::rollback()
{
    return query("ROLLBACK");
}

template<RingBufferBackendStrategy Strategy>
typename AsyncPostgresClient<Strategy>::QueryAwaitable AsyncPostgresClient<Strategy>::ping()
{
    return query("SELECT 1");
}

template<RingBufferBackendStrategy Strategy>
galay::kernel::Task<PostgresVoidResult> AsyncPostgresClient<Strategy>::close()
{
    if (has_in_flight_io()) {
        co_return std::unexpected(PostgresError(
            PostgresErrorType::kInternal,
            "PostgreSQL close conflicts with an in-flight operation"));
    }

    if (m_is_closed) {
        if (m_socket.handle() != GHandle::invalid()) {
            auto close_result = co_await m_socket.close();
            if (!close_result) {
                co_return std::unexpected(details::detail::map_io_error(
                    close_result.error(), PostgresErrorType::kConnection));
            }
        }
        set_closed(true);
        if (!has_in_flight_io()) {
            clear_tls();
        }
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
    size_t sent = 0;
    while (sent < terminate.size()) {
        std::expected<size_t, galay::kernel::IOError> send_result =
            std::unexpected(galay::kernel::IOError(galay::kernel::kNotReady, 0));
        if (m_config.is_send_timeout_enabled()) {
            send_result = co_await m_socket.send(terminate.data() + sent,
                                                 terminate.size() - sent)
                              .timeout(m_config.send_timeout);
        } else {
            send_result = co_await m_socket.send(terminate.data() + sent,
                                                 terminate.size() - sent);
        }

        if (!send_result) {
            if (galay::kernel::IOError::contains(send_result.error().code(),
                                                 galay::kernel::kNotReady) ||
                galay::kernel::IOError::contains(
                    send_result.error().code(), galay::kernel::kNotRunningOnIOScheduler)) {
                co_return std::unexpected(PostgresError(
                    PostgresErrorType::kInternal,
                    "PostgreSQL close conflicts with an in-flight operation"));
            }
            const PostgresErrorType type = galay::kernel::IOError::contains(
                send_result.error().code(), galay::kernel::kTimeout)
                ? PostgresErrorType::kTimeout
                : PostgresErrorType::kSend;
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
        auto close_result = co_await m_socket.close();
        if (close_result) {
            socket_closed = true;
        } else if (!first_error.has_value()) {
            first_error.emplace(details::detail::map_io_error(
                close_result.error(), PostgresErrorType::kConnection));
        }
    }
    set_closed(true);
    if (!has_in_flight_io()) {
        clear_tls();
    }
    if (socket_closed) {
        m_socket_used = false;
    }
    if (first_error.has_value()) {
        co_return std::unexpected(std::move(*first_error));
    }
    co_return PostgresVoidResult{};
}

template<RingBufferBackendStrategy Strategy>
void AsyncPostgresClient<Strategy>::set_server_parameter(std::string name, std::string value)
{
    m_server_parameters.insert_or_assign(std::move(name), std::move(value));
}

template<RingBufferBackendStrategy Strategy>
void AsyncPostgresClient<Strategy>::set_backend_key_data(
    protocol::BackendKeyDataInfo data) noexcept
{
    m_backend_key_data = data;
}

template class details::PostgresConnectAwaitable<RingBufferBackendStrategy::Mmap>;
template class details::PostgresConnectAwaitable<RingBufferBackendStrategy::Vector>;
template class details::PostgresConnectAwaitable<RingBufferBackendStrategy::Auto>;
template class details::PostgresQueryAwaitable<RingBufferBackendStrategy::Mmap>;
template class details::PostgresQueryAwaitable<RingBufferBackendStrategy::Vector>;
template class details::PostgresQueryAwaitable<RingBufferBackendStrategy::Auto>;
template class details::PostgresPrepareAwaitable<RingBufferBackendStrategy::Mmap>;
template class details::PostgresPrepareAwaitable<RingBufferBackendStrategy::Vector>;
template class details::PostgresPrepareAwaitable<RingBufferBackendStrategy::Auto>;
template class details::PostgresExecuteAwaitable<RingBufferBackendStrategy::Mmap>;
template class details::PostgresExecuteAwaitable<RingBufferBackendStrategy::Vector>;
template class details::PostgresExecuteAwaitable<RingBufferBackendStrategy::Auto>;
template class details::PostgresPipelineAwaitable<RingBufferBackendStrategy::Mmap>;
template class details::PostgresPipelineAwaitable<RingBufferBackendStrategy::Vector>;
template class details::PostgresPipelineAwaitable<RingBufferBackendStrategy::Auto>;
template class AsyncPostgresClient<RingBufferBackendStrategy::Mmap>;
template class AsyncPostgresClient<RingBufferBackendStrategy::Vector>;
template class AsyncPostgresClient<RingBufferBackendStrategy::Auto>;

} // namespace galay::postgres
