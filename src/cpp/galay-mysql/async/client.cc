#include "client.h"
#include "../details/awaitable.inl"

namespace galay::mysql
{

// ======================== AsyncMysqlClient<Strategy> 实现 ========================

template<RingBufferBackendStrategy Strategy>
AsyncMysqlClient<Strategy>::AsyncMysqlClient(IOScheduler* scheduler,
                                   AsyncMysqlConfig config)
    : m_scheduler(scheduler)
    , m_config(std::move(config))
    , m_ring_buffer(m_config.buffer_size)
{
}

template<RingBufferBackendStrategy Strategy>
AsyncMysqlClient<Strategy>::~AsyncMysqlClient() = default;

template<RingBufferBackendStrategy Strategy>
AsyncMysqlClient<Strategy>::AsyncMysqlClient(AsyncMysqlClient<Strategy>&& other) noexcept
    : m_socket(std::move(other.m_socket))
    , m_scheduler(other.m_scheduler)
    , m_config(std::move(other.m_config))
    , m_ring_buffer(std::move(other.m_ring_buffer))
    , m_parse_scratch(std::move(other.m_parse_scratch))
    , m_server_capabilities(other.m_server_capabilities)
    , m_parser(std::move(other.m_parser))
    , m_encoder(std::move(other.m_encoder))
    , m_tls(std::move(other.m_tls))
    , m_in_transaction(other.m_in_transaction)
    , m_is_closed(other.m_is_closed)
{
    other.m_in_transaction = false;
    other.m_is_closed = true;
}

template<RingBufferBackendStrategy Strategy>
AsyncMysqlClient<Strategy>& AsyncMysqlClient<Strategy>::operator=(AsyncMysqlClient<Strategy>&& other) noexcept
{
    if (this != &other) {
        m_socket = std::move(other.m_socket);
        m_scheduler = other.m_scheduler;
        m_config = std::move(other.m_config);
        m_ring_buffer = std::move(other.m_ring_buffer);
        m_parse_scratch = std::move(other.m_parse_scratch);
        m_server_capabilities = other.m_server_capabilities;
        m_parser = std::move(other.m_parser);
        m_encoder = std::move(other.m_encoder);
        m_tls = std::move(other.m_tls);
        m_in_transaction = other.m_in_transaction;
        m_is_closed = other.m_is_closed;
        other.m_in_transaction = false;
        other.m_is_closed = true;
    }
    return *this;
}

template<RingBufferBackendStrategy Strategy>
bool AsyncMysqlClient<Strategy>::is_closed() const noexcept
{
    return m_is_closed || is_tls_peer_closed();
}

template<RingBufferBackendStrategy Strategy>
bool AsyncMysqlClient<Strategy>::is_tls_active() const noexcept
{
    return m_tls != nullptr && m_tls->active;
}

template<RingBufferBackendStrategy Strategy>
bool AsyncMysqlClient<Strategy>::is_tls_peer_closed() const noexcept
{
    return m_tls != nullptr && m_tls->peer_closed;
}

template<RingBufferBackendStrategy Strategy>
void AsyncMysqlClient<Strategy>::clear_tls() noexcept
{
    m_tls.reset();
}

template<RingBufferBackendStrategy Strategy>
std::expected<void, MysqlError>
AsyncMysqlClient<Strategy>::init_tls([[maybe_unused]] const MysqlConfig& config)
{
#if defined(GALAY_SSL_FEATURE_ENABLED)
    auto state = std::make_unique<TlsState>();
    if (!state->ctx.is_valid()) {
        return std::unexpected(MysqlError(
            MysqlErrorType::kConnection,
            "Failed to create MySQL SSL context: " + state->ctx.error().message()));
    }
    const bool verify_peer =
        config.ssl_mode == MysqlSslMode::kVerifyCa ||
        config.ssl_mode == MysqlSslMode::kVerifyIdentity;
    if (!config.ssl_ca_path.empty()) {
        if (auto r = state->ctx.load_ca_certificate(config.ssl_ca_path); !r) {
            return std::unexpected(MysqlError(
                MysqlErrorType::kConnection,
                "Failed to load MySQL SSL CA: " + r.error().message()));
        }
    } else if (verify_peer) {
        if (auto r = state->ctx.use_default_ca(); !r) {
            return std::unexpected(MysqlError(
                MysqlErrorType::kConnection,
                "Failed to load default SSL CA: " + r.error().message()));
        }
    }
    if (!config.ssl_cert_path.empty()) {
        if (auto r = state->ctx.load_certificate(config.ssl_cert_path); !r) {
            return std::unexpected(MysqlError(
                MysqlErrorType::kConnection,
                "Failed to load MySQL client cert: " + r.error().message()));
        }
    }
    if (!config.ssl_key_path.empty()) {
        if (auto r = state->ctx.load_private_key(config.ssl_key_path); !r) {
            return std::unexpected(MysqlError(
                MysqlErrorType::kConnection,
                "Failed to load MySQL client key: " + r.error().message()));
        }
    }
    state->ctx.set_verify_mode(verify_peer ? galay::ssl::SslVerifyMode::Peer
                                           : galay::ssl::SslVerifyMode::None);

    state->engine = galay::ssl::SslEngine(&state->ctx);
    if (!state->engine.is_valid()) {
        return std::unexpected(MysqlError(MysqlErrorType::kConnection,
                                          "Failed to initialize MySQL SSL engine"));
    }
    if (auto bio = state->engine.init_memory_bio(); !bio) {
        return std::unexpected(MysqlError(
            MysqlErrorType::kConnection,
            "Failed to initialize MySQL SSL memory BIO: " + bio.error().message()));
    }
    state->engine.set_connect_state();

    if (config.ssl_mode == MysqlSslMode::kVerifyIdentity) {
        const std::string& server_name =
            config.ssl_server_name.empty() ? config.host : config.ssl_server_name;
        if (!server_name.empty()) {
            if (auto sni = state->engine.set_hostname(server_name); !sni) {
                return std::unexpected(MysqlError(
                    MysqlErrorType::kConnection,
                    "Failed to set MySQL TLS hostname: " + sni.error().message()));
            }
        }
    } else if (!config.ssl_server_name.empty()) {
        if (auto sni = state->engine.set_sni_hostname(config.ssl_server_name); !sni) {
            return std::unexpected(MysqlError(
                MysqlErrorType::kConnection,
                "Failed to set MySQL TLS SNI: " + sni.error().message()));
        }
    }

    m_tls = std::move(state);
    return {};
#else
    return std::unexpected(MysqlError(
        MysqlErrorType::kConnection,
        "MySQL TLS requested but galay-ssl is not enabled in this build"));
#endif
}

template<RingBufferBackendStrategy Strategy>
MysqlConnectAwaitable<Strategy> AsyncMysqlClient<Strategy>::connect(MysqlConfig config)
{
    if (m_socket.handle() == GHandle::invalid()) {
        m_socket = galay::async::AsyncTcpSocket(galay::kernel::IPType::IPV4);
    }
    return MysqlConnectAwaitable<Strategy>(*this, std::move(config));
}

template<RingBufferBackendStrategy Strategy>
MysqlConnectAwaitable<Strategy> AsyncMysqlClient<Strategy>::connect(std::string_view host, uint16_t port,
                                                std::string_view user, std::string_view password,
                                                std::string_view database)
{
    MysqlConfig config;
    config.host.assign(host.data(), host.size());
    config.port = port;
    config.username.assign(user.data(), user.size());
    config.password.assign(password.data(), password.size());
    config.database.assign(database.data(), database.size());
    config.tcp_no_delay = m_config.tcp_no_delay;
    return connect(std::move(config));
}

template<RingBufferBackendStrategy Strategy>
MysqlQueryAwaitable<Strategy> AsyncMysqlClient<Strategy>::query(std::string_view sql)
{
    return MysqlQueryAwaitable<Strategy>(*this, sql);
}

template<RingBufferBackendStrategy Strategy>
MysqlQueryAwaitable<Strategy> AsyncMysqlClient<Strategy>::query_view(
    std::string_view sql,
    RowViewCallback on_row)
{
    return MysqlQueryAwaitable<Strategy>(*this, sql, std::move(on_row));
}

template<RingBufferBackendStrategy Strategy>
MysqlPipelineAwaitable<Strategy> AsyncMysqlClient<Strategy>::batch(std::span<const protocol::MysqlCommandView> commands)
{
    return MysqlPipelineAwaitable<Strategy>(*this, commands);
}

template<RingBufferBackendStrategy Strategy>
MysqlPipelineAwaitable<Strategy> AsyncMysqlClient<Strategy>::pipeline(std::span<const std::string_view> sqls)
{
    size_t reserve_bytes = 0;
    for (const auto sql : sqls) {
        reserve_bytes += protocol::MYSQL_PACKET_HEADER_SIZE + 1 + sql.size();
    }

    protocol::MysqlCommandBuilder builder;
    builder.reserve(sqls.size(), reserve_bytes);
    for (const auto sql : sqls) {
        builder.append_query(sql);
    }

    return batch(builder.commands());
}

template<RingBufferBackendStrategy Strategy>
MysqlPrepareAwaitable<Strategy> AsyncMysqlClient<Strategy>::prepare(std::string_view sql)
{
    return MysqlPrepareAwaitable<Strategy>(*this, sql);
}

template<RingBufferBackendStrategy Strategy>
MysqlStmtExecuteAwaitable<Strategy> AsyncMysqlClient<Strategy>::stmt_execute(uint32_t stmt_id,
                                                        std::span<const std::optional<std::string>> params,
                                                        std::span<const uint8_t> param_types)
{
    return MysqlStmtExecuteAwaitable<Strategy>(*this, m_encoder.encode_stmt_execute(stmt_id, params, param_types, 0));
}

template<RingBufferBackendStrategy Strategy>
MysqlStmtExecuteAwaitable<Strategy> AsyncMysqlClient<Strategy>::stmt_execute(uint32_t stmt_id,
                                                        std::span<const std::optional<std::string_view>> params,
                                                        std::span<const uint8_t> param_types)
{
    return MysqlStmtExecuteAwaitable<Strategy>(*this, m_encoder.encode_stmt_execute(stmt_id, params, param_types, 0));
}

template<RingBufferBackendStrategy Strategy>
MysqlQueryAwaitable<Strategy> AsyncMysqlClient<Strategy>::stmt_close(uint32_t stmt_id)
{
    return MysqlQueryAwaitable<Strategy>::from_encoded(
        *this, m_encoder.encode_stmt_close(stmt_id, 0), false);
}

template<RingBufferBackendStrategy Strategy>
MysqlQueryAwaitable<Strategy> AsyncMysqlClient<Strategy>::begin_transaction()
{
    return query("BEGIN");
}

template<RingBufferBackendStrategy Strategy>
MysqlQueryAwaitable<Strategy> AsyncMysqlClient<Strategy>::commit()
{
    return query("COMMIT");
}

template<RingBufferBackendStrategy Strategy>
MysqlQueryAwaitable<Strategy> AsyncMysqlClient<Strategy>::rollback()
{
    return query("ROLLBACK");
}

template<RingBufferBackendStrategy Strategy>
MysqlQueryAwaitable<Strategy> AsyncMysqlClient<Strategy>::ping()
{
    return MysqlQueryAwaitable<Strategy>::from_encoded(
        *this, m_encoder.encode_ping(0), true);
}

template<RingBufferBackendStrategy Strategy>
MysqlQueryAwaitable<Strategy> AsyncMysqlClient<Strategy>::reset_connection()
{
    return MysqlQueryAwaitable<Strategy>::from_encoded(
        *this, m_encoder.encode_reset_connection(0), true);
}

template<RingBufferBackendStrategy Strategy>
MysqlQueryAwaitable<Strategy> AsyncMysqlClient<Strategy>::use_database(std::string_view database)
{
    std::string sql;
    sql.reserve(4 + database.size());
    sql.append("USE ");
    sql.append(database.data(), database.size());
    return query(sql);
}

template class details::MysqlConnectAwaitable<RingBufferBackendStrategy::Mmap>;
template class details::MysqlConnectAwaitable<RingBufferBackendStrategy::Vector>;
template class details::MysqlConnectAwaitable<RingBufferBackendStrategy::Auto>;
template class details::MysqlQueryAwaitable<RingBufferBackendStrategy::Mmap>;
template class details::MysqlQueryAwaitable<RingBufferBackendStrategy::Vector>;
template class details::MysqlQueryAwaitable<RingBufferBackendStrategy::Auto>;
template class details::MysqlPrepareAwaitable<RingBufferBackendStrategy::Mmap>;
template class details::MysqlPrepareAwaitable<RingBufferBackendStrategy::Vector>;
template class details::MysqlPrepareAwaitable<RingBufferBackendStrategy::Auto>;
template class details::MysqlStmtExecuteAwaitable<RingBufferBackendStrategy::Mmap>;
template class details::MysqlStmtExecuteAwaitable<RingBufferBackendStrategy::Vector>;
template class details::MysqlStmtExecuteAwaitable<RingBufferBackendStrategy::Auto>;
template class details::MysqlPipelineAwaitable<RingBufferBackendStrategy::Mmap>;
template class details::MysqlPipelineAwaitable<RingBufferBackendStrategy::Vector>;
template class details::MysqlPipelineAwaitable<RingBufferBackendStrategy::Auto>;
template class AsyncMysqlClient<RingBufferBackendStrategy::Mmap>;
template class AsyncMysqlClient<RingBufferBackendStrategy::Vector>;
template class AsyncMysqlClient<RingBufferBackendStrategy::Auto>;

} // namespace galay::mysql
