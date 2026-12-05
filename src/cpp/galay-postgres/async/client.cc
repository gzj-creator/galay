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
    , m_row_view_scratch(std::move(other.m_row_view_scratch))
    , m_server_parameters(std::move(other.m_server_parameters))
    , m_prepared_fields(std::move(other.m_prepared_fields))
    , m_config(std::move(other.m_config))
    , m_backend_key_data(std::move(other.m_backend_key_data))
    , m_scheduler(other.m_scheduler)
    , m_parser(std::move(other.m_parser))
    , m_encoder(std::move(other.m_encoder))
    , m_tls(std::move(other.m_tls))
    , m_transaction_status(other.m_transaction_status)
    , m_is_closed(other.m_is_closed)
{
    other.m_scheduler = nullptr;
    other.m_transaction_status = 'I';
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
    m_row_view_scratch = std::move(other.m_row_view_scratch);
    m_server_parameters = std::move(other.m_server_parameters);
    m_prepared_fields = std::move(other.m_prepared_fields);
    m_config = std::move(other.m_config);
    m_backend_key_data = std::move(other.m_backend_key_data);
    m_scheduler = other.m_scheduler;
    m_parser = std::move(other.m_parser);
    m_encoder = std::move(other.m_encoder);
    m_tls = std::move(other.m_tls);
    m_transaction_status = other.m_transaction_status;
    m_is_closed = other.m_is_closed;

    other.m_scheduler = nullptr;
    other.m_transaction_status = 'I';
    other.m_is_closed = true;
    return *this;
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
std::expected<void, PostgresError>
AsyncPostgresClient<Strategy>::init_tls([[maybe_unused]] const PostgresConfig& config)
{
#if defined(GALAY_SSL_FEATURE_ENABLED)
    auto state = std::make_unique<TlsState>();
    if (!state->ctx.is_valid()) {
        return std::unexpected(PostgresError(
            PostgresErrorType::kConnection,
            "Failed to create PostgreSQL SSL context: " + state->ctx.error().message()));
    }
    const bool verify_peer =
        config.ssl_mode == PostgresSslMode::kVerifyCa ||
        config.ssl_mode == PostgresSslMode::kVerifyFull;
    if (!config.ssl_ca_path.empty()) {
        if (auto r = state->ctx.load_ca_certificate(config.ssl_ca_path); !r) {
            return std::unexpected(PostgresError(
                PostgresErrorType::kConnection,
                "Failed to load PostgreSQL SSL CA: " + r.error().message()));
        }
    } else if (verify_peer) {
        if (auto r = state->ctx.use_default_ca(); !r) {
            return std::unexpected(PostgresError(
                PostgresErrorType::kConnection,
                "Failed to load default SSL CA: " + r.error().message()));
        }
    }
    if (!config.ssl_cert_path.empty()) {
        if (auto r = state->ctx.load_certificate(config.ssl_cert_path); !r) {
            return std::unexpected(PostgresError(
                PostgresErrorType::kConnection,
                "Failed to load PostgreSQL client cert: " + r.error().message()));
        }
    }
    if (!config.ssl_key_path.empty()) {
        if (auto r = state->ctx.load_private_key(config.ssl_key_path); !r) {
            return std::unexpected(PostgresError(
                PostgresErrorType::kConnection,
                "Failed to load PostgreSQL client key: " + r.error().message()));
        }
    }
    state->ctx.set_verify_mode(verify_peer ? galay::ssl::SslVerifyMode::Peer
                                           : galay::ssl::SslVerifyMode::None);

    // 必须在配置完 SslContext 后重新构造 SslEngine 以继承 CA/verify 策略
    state->engine = galay::ssl::SslEngine(&state->ctx);
    if (!state->engine.is_valid()) {
        return std::unexpected(PostgresError(PostgresErrorType::kConnection,
                                             "Failed to initialize PostgreSQL SSL engine"));
    }
    if (auto bio = state->engine.init_memory_bio(); !bio) {
        return std::unexpected(PostgresError(
            PostgresErrorType::kConnection,
            "Failed to initialize PostgreSQL SSL memory BIO: " + bio.error().message()));
    }
    state->engine.set_connect_state();

    if (config.ssl_mode == PostgresSslMode::kVerifyFull) {
        const std::string& server_name =
            config.ssl_server_name.empty() ? config.host : config.ssl_server_name;
        if (!server_name.empty()) {
            if (auto sni = state->engine.set_hostname(server_name); !sni) {
                return std::unexpected(PostgresError(
                    PostgresErrorType::kConnection,
                    "Failed to set PostgreSQL TLS hostname: " + sni.error().message()));
            }
        }
    } else if (!config.ssl_server_name.empty()) {
        if (auto sni = state->engine.set_sni_hostname(config.ssl_server_name); !sni) {
            return std::unexpected(PostgresError(
                PostgresErrorType::kConnection,
                "Failed to set PostgreSQL TLS SNI: " + sni.error().message()));
        }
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
typename AsyncPostgresClient<Strategy>::ConnectAwaitable
AsyncPostgresClient<Strategy>::connect(PostgresConfig config)
{
    if (m_socket.handle() == GHandle::invalid()) {
        m_socket = galay::async::AsyncTcpSocket(galay::kernel::IPType::IPV4);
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
    size_t encoded_bytes = 0;
    for (std::string_view sql : sqls) {
        encoded_bytes += protocol::kMessageHeaderSize + sql.size() + 1;
    }

    protocol::PostgresCommandBuilder builder;
    builder.reserve(sqls.size(), encoded_bytes);
    for (std::string_view sql : sqls) {
        builder.append_query(sql);
    }
    return batch(builder.commands());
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
    return batch(builder.commands());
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
    if (auto it = m_prepared_fields.find(name); it != m_prepared_fields.end()) {
        it->second = std::move(copy);
    } else {
        m_prepared_fields.emplace(std::string(name), std::move(copy));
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
const std::vector<PostgresField>* AsyncPostgresClient<Strategy>::find_prepared_fields(
    std::string_view name) const noexcept
{
    if (name.empty()) {
        return nullptr;
    }
    const auto it = m_prepared_fields.find(name);
    return it == m_prepared_fields.end() ? nullptr : &it->second;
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
    return query("COMMIT");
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
    if (m_is_closed) {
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

    auto close_result = co_await m_socket.close();
    set_closed(true);
    if (!close_result && !first_error.has_value()) {
        first_error.emplace(PostgresErrorType::kConnection, close_result.error().message());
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
