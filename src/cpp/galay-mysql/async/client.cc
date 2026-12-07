#include "client.h"
#include "../details/awaitable.inl"

namespace galay::mysql
{

// ======================== AsyncMysqlClient<Strategy> 实现 ========================

template<RingBufferBackendStrategy Strategy>
AsyncMysqlClient<Strategy>::AsyncMysqlClient(IOScheduler* scheduler,
                                             AsyncMysqlConfig config)
    : m_socket(IPType::IPV4)
    , m_scheduler(scheduler)
    , m_config(std::move(config))
    , m_ring_buffer(std::max<size_t>(m_config.buffer_size, 64))
    , m_effective_max_packet_size(m_config.max_packet_size > 0
                                      ? m_config.max_packet_size
                                      : protocol::MYSQL_DEFAULT_MAX_PACKET_SIZE)
    , m_socket_ip_type(IPType::IPV4)
{
    m_encoder.set_max_packet_size(m_effective_max_packet_size);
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
    , m_large_frame_buf(std::move(other.m_large_frame_buf))
    , m_row_view_scratch(std::move(other.m_row_view_scratch))
    , m_effective_max_packet_size(other.m_effective_max_packet_size)
    , m_phys_remaining(std::exchange(other.m_phys_remaining, 0))
    , m_server_capabilities(other.m_server_capabilities)
    , m_status_flags(std::exchange(other.m_status_flags, protocol::SERVER_STATUS_AUTOCOMMIT))
    , m_parser(std::move(other.m_parser))
    , m_encoder(std::move(other.m_encoder))
    , m_tls(std::move(other.m_tls))
    , m_socket_ip_type(other.m_socket_ip_type)
    , m_large_seq_id(std::exchange(other.m_large_seq_id, 0))
    , m_need_continuation_pkt(std::exchange(other.m_need_continuation_pkt, false))
    , m_in_large_frame(std::exchange(other.m_in_large_frame, false))
    , m_large_frame_ready(std::exchange(other.m_large_frame_ready, false))
    , m_socket_used(std::exchange(other.m_socket_used, false))
    , m_in_transaction(std::exchange(other.m_in_transaction, false))
    , m_is_closed(std::exchange(other.m_is_closed, true))
{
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
        m_large_frame_buf = std::move(other.m_large_frame_buf);
        m_row_view_scratch = std::move(other.m_row_view_scratch);
        m_effective_max_packet_size = other.m_effective_max_packet_size;
        m_phys_remaining = std::exchange(other.m_phys_remaining, 0);
        m_server_capabilities = other.m_server_capabilities;
        m_status_flags = std::exchange(other.m_status_flags, protocol::SERVER_STATUS_AUTOCOMMIT);
        m_parser = std::move(other.m_parser);
        m_encoder = std::move(other.m_encoder);
        m_tls = std::move(other.m_tls);
        m_socket_ip_type = other.m_socket_ip_type;
        m_large_seq_id = std::exchange(other.m_large_seq_id, 0);
        m_need_continuation_pkt = std::exchange(other.m_need_continuation_pkt, false);
        m_in_large_frame = std::exchange(other.m_in_large_frame, false);
        m_large_frame_ready = std::exchange(other.m_large_frame_ready, false);
        m_socket_used = std::exchange(other.m_socket_used, false);
        m_in_transaction = std::exchange(other.m_in_transaction, false);
        m_is_closed = std::exchange(other.m_is_closed, true);
    }
    return *this;
}

template<RingBufferBackendStrategy Strategy>
bool AsyncMysqlClient<Strategy>::has_in_flight_io() noexcept
{
    const auto* ctrl = m_socket.controller();
    return ctrl != nullptr &&
           (ctrl->m_sequence_owner[galay::kernel::IOController::READ] != nullptr ||
            ctrl->m_sequence_owner[galay::kernel::IOController::WRITE] != nullptr ||
            ctrl->m_awaitable[galay::kernel::IOController::READ] != nullptr ||
            ctrl->m_awaitable[galay::kernel::IOController::WRITE] != nullptr);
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
    if (!has_in_flight_io()) {
        m_tls.reset();
    } else {
        deactivate_tls_without_free();
    }
}

template<RingBufferBackendStrategy Strategy>
void AsyncMysqlClient<Strategy>::deactivate_tls_without_free() noexcept
{
    if (m_tls != nullptr) {
        m_tls->active = false;
        m_tls->peer_closed = true;
        m_tls->has_pending_plaintext = false;
    }
}

template<RingBufferBackendStrategy Strategy>
void AsyncMysqlClient<Strategy>::ensure_socket_for_ip_type(IPType ip_type, bool force_recreate)
{
    const IPType target = (ip_type == IPType::IPV6) ? IPType::IPV6 : IPType::IPV4;
    if (m_socket.handle() == GHandle::invalid() ||
        (!has_in_flight_io() &&
         (force_recreate || m_socket_ip_type != target || m_socket_used || m_socket.peer_addr().has_value()))) {
        m_socket = galay::async::AsyncTcpSocket(target);
        m_socket_ip_type = target;
        m_socket_used = false;
    }
}

template<RingBufferBackendStrategy Strategy>
std::expected<void, MysqlError>
AsyncMysqlClient<Strategy>::init_tls([[maybe_unused]] const MysqlConfig& config)
{
#if defined(GALAY_SSL_FEATURE_ENABLED)
    auto state = std::make_unique<TlsState>();
    const bool verify_ca = config.ssl_mode == MysqlSslMode::kVerifyCa;
    const bool verify_identity = config.ssl_mode == MysqlSslMode::kVerifyIdentity;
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
        return std::unexpected(MysqlError(
            MysqlErrorType::kConnection,
            "Failed to configure MySQL TLS: " + configured.error().message()));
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
    const bool input_plausible =
        !config.host.empty() &&
        config.host.size() <= galay::kernel::DnsResolveAwaitable::kMaxHostBytes &&
        config.port != 0;
    std::expected<Host, IOError> fast_host{std::unexpected(IOError(galay::kernel::kNotReady, 0))};
    if (input_plausible &&
        galay::kernel::detail::try_resolve_host_fast(config.host, config.port, IPType::AUTO, fast_host) &&
        fast_host.has_value()) {
        const IPType target_ip = fast_host->is_ipv6() ? IPType::IPV6 : IPType::IPV4;
        ensure_socket_for_ip_type(target_ip, false);
    } else if (m_socket.handle() == GHandle::invalid()) {
        ensure_socket_for_ip_type(IPType::IPV4, false);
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
    config.max_packet_size = m_config.max_packet_size;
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
    builder.set_max_packet_size(m_effective_max_packet_size);
    builder.reserve(sqls.size(), reserve_bytes);
    for (const auto sql : sqls) {
        builder.append_query(sql);
    }
    if (sqls.empty()) {
        return MysqlPipelineAwaitable<Strategy>(*this, protocol::MysqlEncodedBatch{});
    }
    auto released = builder.release();
    if (released.expected_responses == 0) {
        // Contains an invalid/oversized command
        return MysqlPipelineAwaitable<Strategy>(*this, protocol::MysqlEncodedBatch{"", 1});
    }
    return MysqlPipelineAwaitable<Strategy>(*this, std::move(released));
}

template<RingBufferBackendStrategy Strategy>
MysqlPrepareAwaitable<Strategy> AsyncMysqlClient<Strategy>::prepare(std::string_view sql)
{
    return MysqlPrepareAwaitable<Strategy>(*this, sql);
}

template<RingBufferBackendStrategy Strategy>
MysqlStmtExecuteAwaitable<Strategy> AsyncMysqlClient<Strategy>::stmt_execute(
    uint32_t stmt_id,
    std::span<const std::optional<std::string>> params,
    std::span<const uint8_t> param_types)
{
    return MysqlStmtExecuteAwaitable<Strategy>(*this, m_encoder.encode_stmt_execute(stmt_id, params, param_types, 0));
}

template<RingBufferBackendStrategy Strategy>
MysqlStmtExecuteAwaitable<Strategy> AsyncMysqlClient<Strategy>::stmt_execute(
    uint32_t stmt_id,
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
