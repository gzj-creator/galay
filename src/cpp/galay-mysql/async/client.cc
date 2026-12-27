#include "client.h"
#include "../details/awaitable.inl"

namespace galay::mysql
{

// ======================== AsyncMysqlClient 实现 ========================

AsyncMysqlClient::AsyncMysqlClient(IOScheduler* scheduler,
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
    if (auto* ctrl = m_socket.controller(); ctrl != nullptr) {
        ctrl->m_track_owner_scheduler = true;
    }
}

AsyncMysqlClient::~AsyncMysqlClient() = default;

AsyncMysqlClient::AsyncMysqlClient(AsyncMysqlClient&& other) noexcept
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
    , m_is_closed(other.m_is_closed.exchange(true, std::memory_order_acq_rel))
{
}

AsyncMysqlClient& AsyncMysqlClient::operator=(AsyncMysqlClient&& other) noexcept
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
        m_is_closed.store(
            other.m_is_closed.exchange(true, std::memory_order_acq_rel),
            std::memory_order_release);
    }
    return *this;
}

bool AsyncMysqlClient::has_in_flight_io() noexcept
{
    const auto* ctrl = m_socket.controller();
    return ctrl != nullptr &&
           (ctrl->m_sequence_owner[galay::kernel::IOController::READ] != nullptr ||
            ctrl->m_sequence_owner[galay::kernel::IOController::WRITE] != nullptr ||
            ctrl->m_awaitable[galay::kernel::IOController::READ] != nullptr ||
            ctrl->m_awaitable[galay::kernel::IOController::WRITE] != nullptr);
}

bool AsyncMysqlClient::is_closed() const noexcept
{
    return m_is_closed.load(std::memory_order_acquire) || is_tls_peer_closed();
}

IOScheduler* AsyncMysqlClient::resolve_owner_scheduler() noexcept
{
    if (auto* ctrl = m_socket.controller(); ctrl != nullptr) {
        if (auto* tracked = ctrl->m_owner_scheduler.load(std::memory_order_acquire);
            tracked != nullptr && tracked->type() == galay::kernel::kIOScheduler) {
            return static_cast<IOScheduler*>(tracked);
        }
    }
    return m_scheduler;
}

AsyncMysqlClient::DetachedClosePayload::DetachedClosePayload(
    AsyncTcpSocket sock,
    std::unique_ptr<TlsState> tls_state,
    bool used,
    bool closed) noexcept
    : socket(std::move(sock))
    , tls(std::move(tls_state))
    , socket_used(used)
    , was_closed(closed)
{
}

AsyncMysqlClient::DetachedClosePayload::DetachedClosePayload(
    DetachedClosePayload&&) noexcept = default;

AsyncMysqlClient::DetachedClosePayload&
AsyncMysqlClient::DetachedClosePayload::operator=(
    DetachedClosePayload&&) noexcept = default;

AsyncMysqlClient::DetachedClosePayload::~DetachedClosePayload() noexcept = default;

AsyncMysqlClient::DetachedClosePayload AsyncMysqlClient::detach_close_payload() noexcept
{
    const bool prev_used = m_socket_used;
    const bool prev_closed = m_is_closed.load(std::memory_order_acquire);
    DetachedClosePayload payload(
        std::move(m_socket), std::move(m_tls), prev_used, prev_closed);
    m_socket_used = false;
    set_closed(true);
    m_ring_buffer.clear();
    return payload;
}

void AsyncMysqlClient::restore_close_payload(DetachedClosePayload&& payload) noexcept
{
    m_socket = std::move(payload.socket);
    m_tls = std::move(payload.tls);
    m_socket_used = payload.socket_used;
    m_is_closed.store(payload.was_closed, std::memory_order_release);
}

std::expected<void, IOError>
AsyncMysqlClient::close_detached_on_owner(DetachedClosePayload& payload,
                                          IOScheduler* owner) noexcept
{
    auto* ctrl = payload.socket.controller();
    if (ctrl == nullptr || ctrl->m_handle == GHandle::invalid()) {
        AsyncTcpSocket released(std::move(payload.socket));
        payload.tls.reset();
        return std::unexpected(IOError(galay::kernel::kClosed, 0));
    }
    std::expected<void, IOError> result{};
    if (owner != nullptr && payload.socket.get_shared_count() <= 1) {
        const int rc = galay::kernel::detail::register_io_scheduler_close(owner, ctrl);
        if (rc != 0) {
            result = std::unexpected(IOError(
                galay::kernel::kDisconnectError,
                galay::kernel::detail::normalize_awaitable_errno(rc)));
        }
    }
    AsyncTcpSocket released(std::move(payload.socket));
    payload.tls.reset();
    return result;
}

std::expected<void, IOError>
AsyncMysqlClient::close_on_owner(IOScheduler* owner) noexcept
{
    auto payload = detach_close_payload();
    return close_detached_on_owner(payload, owner);
}

bool AsyncMysqlClient::is_tls_active() const noexcept
{
    return m_tls != nullptr && m_tls->active;
}

bool AsyncMysqlClient::is_tls_peer_closed() const noexcept
{
    return m_tls != nullptr && m_tls->peer_closed;
}

void AsyncMysqlClient::clear_tls() noexcept
{
    if (!has_in_flight_io()) {
        m_tls.reset();
    } else {
        deactivate_tls_without_free();
    }
}

void AsyncMysqlClient::deactivate_tls_without_free() noexcept
{
    if (m_tls != nullptr) {
        m_tls->active = false;
        m_tls->peer_closed = true;
        m_tls->has_pending_plaintext = false;
    }
}

void AsyncMysqlClient::ensure_socket_for_ip_type(IPType ip_type, bool force_recreate)
{
    const IPType target = (ip_type == IPType::IPV6) ? IPType::IPV6 : IPType::IPV4;
    if (m_socket.handle() == GHandle::invalid() ||
        (!has_in_flight_io() &&
         (force_recreate || m_socket_ip_type != target || m_socket_used || m_socket.peer_addr().has_value()))) {
        m_socket = galay::async::AsyncTcpSocket(target);
        if (auto* ctrl = m_socket.controller(); ctrl != nullptr) {
            ctrl->m_track_owner_scheduler = true;
        }
        m_socket_ip_type = target;
        m_socket_used = false;
    }
}

std::expected<void, MysqlError>
AsyncMysqlClient::init_tls([[maybe_unused]] const MysqlConfig& config)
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

MysqlConnectAwaitable AsyncMysqlClient::connect(MysqlConfig config)
{
    const bool input_plausible =
        !config.host.empty() &&
        config.host.size() <= galay::kernel::DnsResolveAwaitable::kMaxHostBytes &&
        config.port != 0;
    if (!has_in_flight_io() && input_plausible) {
        clear_tls();
    }
    std::expected<Host, IOError> fast_host{std::unexpected(IOError(galay::kernel::kNotReady, 0))};
    if (input_plausible &&
        galay::kernel::detail::try_resolve_host_fast(config.host, config.port, IPType::AUTO, fast_host) &&
        fast_host.has_value()) {
        const IPType target_ip = fast_host->is_ipv6() ? IPType::IPV6 : IPType::IPV4;
        ensure_socket_for_ip_type(target_ip, false);
    } else if (m_socket.handle() == GHandle::invalid()) {
        ensure_socket_for_ip_type(IPType::IPV4, false);
    }
    return MysqlConnectAwaitable(*this, std::move(config));
}

MysqlConnectAwaitable AsyncMysqlClient::connect(std::string_view host, uint16_t port,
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

MysqlQueryAwaitable AsyncMysqlClient::query(std::string_view sql)
{
    return MysqlQueryAwaitable(*this, sql);
}

MysqlQueryAwaitable AsyncMysqlClient::query_view(
    std::string_view sql,
    RowViewCallback on_row)
{
    return MysqlQueryAwaitable(*this, sql, std::move(on_row));
}

MysqlPipelineAwaitable AsyncMysqlClient::batch(std::span<const protocol::MysqlCommandView> commands)
{
    return MysqlPipelineAwaitable(*this, commands);
}

MysqlPipelineAwaitable AsyncMysqlClient::pipeline(std::span<const std::string_view> sqls)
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
        return MysqlPipelineAwaitable(*this, protocol::MysqlEncodedBatch{});
    }
    auto released = builder.release();
    if (released.expected_responses == 0) {
        // Contains an invalid/oversized command
        return MysqlPipelineAwaitable(*this, protocol::MysqlEncodedBatch{"", 1});
    }
    return MysqlPipelineAwaitable(*this, std::move(released));
}

MysqlPrepareAwaitable AsyncMysqlClient::prepare(std::string_view sql)
{
    return MysqlPrepareAwaitable(*this, sql);
}

MysqlStmtExecuteAwaitable AsyncMysqlClient::stmt_execute(
    uint32_t stmt_id,
    std::span<const std::optional<std::string>> params,
    std::span<const uint8_t> param_types)
{
    return MysqlStmtExecuteAwaitable(*this, m_encoder.encode_stmt_execute(stmt_id, params, param_types, 0));
}

MysqlStmtExecuteAwaitable AsyncMysqlClient::stmt_execute(
    uint32_t stmt_id,
    std::span<const std::optional<std::string_view>> params,
    std::span<const uint8_t> param_types)
{
    return MysqlStmtExecuteAwaitable(*this, m_encoder.encode_stmt_execute(stmt_id, params, param_types, 0));
}

MysqlQueryAwaitable AsyncMysqlClient::stmt_close(uint32_t stmt_id)
{
    return MysqlQueryAwaitable::from_encoded(
        *this, m_encoder.encode_stmt_close(stmt_id, 0), false);
}

MysqlQueryAwaitable AsyncMysqlClient::begin_transaction()
{
    return query("BEGIN");
}

MysqlQueryAwaitable AsyncMysqlClient::commit()
{
    return query("COMMIT");
}

MysqlQueryAwaitable AsyncMysqlClient::rollback()
{
    return query("ROLLBACK");
}

MysqlQueryAwaitable AsyncMysqlClient::ping()
{
    return MysqlQueryAwaitable::from_encoded(
        *this, m_encoder.encode_ping(0), true);
}

MysqlQueryAwaitable AsyncMysqlClient::reset_connection()
{
    return MysqlQueryAwaitable::from_encoded(
        *this, m_encoder.encode_reset_connection(0), true);
}

MysqlQueryAwaitable AsyncMysqlClient::use_database(std::string_view database)
{
    return MysqlQueryAwaitable::from_encoded(
        *this, m_encoder.encode_init_db(database, 0), true);
}


} // namespace galay::mysql
