#include "client.h"
#include "../details/awaitable.inl"
#include "../details/packet_codec_internal.h"

#include <limits>

namespace galay::mysql
{

namespace
{
constexpr const char* kAsyncInternalErrorMsg = "internal error";
} // namespace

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
    other.m_close_generation.fetch_add(1, std::memory_order_acq_rel);
    other.m_dns_owner.store(nullptr, std::memory_order_release);
    other.m_dns_bridge.reset();
}

AsyncMysqlClient& AsyncMysqlClient::operator=(AsyncMysqlClient&& other) noexcept
{
    if (this != &other) {
        m_close_generation.fetch_add(1, std::memory_order_acq_rel);
        other.m_close_generation.fetch_add(1, std::memory_order_acq_rel);
        m_dns_owner.store(nullptr, std::memory_order_release);
        m_dns_bridge.reset();
        other.m_dns_owner.store(nullptr, std::memory_order_release);
        other.m_dns_bridge.reset();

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
    // The DNS caller owns adoption, including replacement of m_socket.
    if (auto* owner = m_dns_owner.load(std::memory_order_acquire)) {
        return owner;
    }
    if (auto* ctrl = m_socket.controller(); ctrl != nullptr) {
        if (auto* tracked = ctrl->m_owner_scheduler.load(std::memory_order_acquire);
            tracked != nullptr && tracked->type() == galay::kernel::kIOScheduler) {
            return static_cast<IOScheduler*>(tracked);
        }
    }
    return m_scheduler;
}

std::expected<void, IOError>
AsyncMysqlClient::close_on_owner(IOScheduler* owner) noexcept
{
    m_close_generation.fetch_add(1, std::memory_order_acq_rel);
    auto* ctrl = m_socket.controller();
    std::expected<void, IOError> result{};
    if (auto bridge = m_dns_bridge.lock(); bridge && bridge->is_pending()) {
        if (bridge->connecting_client) {
            result = bridge->connecting_client->close_on_owner(owner);
        }
        // Finish the caller even if DNS is still pending. A timeout may already own the wake.
        std::unique_ptr<AsyncMysqlClient> empty;
        bool published = false;
        try {
            published = bridge->try_publish(empty, std::unexpected(MysqlError(
                MysqlErrorType::kConnectionClosed, "MySQL connection closed during DNS connect")));
        } catch (...) {
            try {
                published = bridge->try_publish(
                    empty, std::unexpected(MysqlError(MysqlErrorType::kConnectionClosed)));
            } catch (...) {
            }
        }
        if (!published) {
            try {
                MYSQL_LOG_DEBUG("[client]", "DNS connect already completed or timed out");
            } catch (...) {
            }
        }
    }
    if (ctrl == nullptr || ctrl->m_handle == GHandle::invalid()) {
        result = std::unexpected(IOError(galay::kernel::kClosed, 0));
    } else if (owner != nullptr && m_socket.get_shared_count() <= 1) {
        const int rc = galay::kernel::detail::register_io_scheduler_close(owner, ctrl);
        if (rc != 0) {
            result = std::unexpected(IOError(
                galay::kernel::kDisconnectError,
                galay::kernel::detail::normalize_awaitable_errno(rc)));
        }
    }
    AsyncTcpSocket released(std::move(m_socket));
    m_socket_used = false;
    m_tls.reset();
    set_closed(true);
    m_ring_buffer.clear();
    m_dns_bridge.reset();
    m_dns_owner.store(nullptr, std::memory_order_release);
    return result;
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
    try {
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
    } catch (...) {
        return std::unexpected(MysqlError(MysqlErrorType::kInternal, kAsyncInternalErrorMsg));
    }
}

MysqlConnectAwaitable AsyncMysqlClient::connect(MysqlConfig config)
{
    try {
        return MysqlConnectAwaitable(*this, std::move(config));
    } catch (...) {
        return MysqlConnectAwaitable::make_error(
            MysqlError(MysqlErrorType::kInternal, kAsyncInternalErrorMsg));
    }
}

MysqlConnectAwaitable AsyncMysqlClient::connect(std::string_view host, uint16_t port,
                                                std::string_view user, std::string_view password,
                                                std::string_view database)
{
    try {
        MysqlConfig config;
        config.host.assign(host.data(), host.size());
        config.port = port;
        config.username.assign(user.data(), user.size());
        config.password.assign(password.data(), password.size());
        config.database.assign(database.data(), database.size());
        config.tcp_no_delay = m_config.tcp_no_delay;
        config.max_packet_size = m_config.max_packet_size;
        return connect(std::move(config));
    } catch (...) {
        return MysqlConnectAwaitable::make_error(
            MysqlError(MysqlErrorType::kInternal, kAsyncInternalErrorMsg));
    }
}

MysqlQueryAwaitable AsyncMysqlClient::query(std::string_view sql)
{
    try {
        return MysqlQueryAwaitable(*this, sql);
    } catch (...) {
        return MysqlQueryAwaitable::make_error(
            MysqlError(MysqlErrorType::kInternal, kAsyncInternalErrorMsg));
    }
}

MysqlQueryAwaitable AsyncMysqlClient::query_view(
    std::string_view sql,
    RowViewCallback on_row)
{
    try {
        return MysqlQueryAwaitable(*this, sql, std::move(on_row));
    } catch (...) {
        return MysqlQueryAwaitable::make_error(
            MysqlError(MysqlErrorType::kInternal, kAsyncInternalErrorMsg));
    }
}

MysqlPipelineAwaitable AsyncMysqlClient::batch(std::span<const protocol::MysqlCommandView> commands)
{
    try {
        return MysqlPipelineAwaitable(*this, commands);
    } catch (...) {
        return MysqlPipelineAwaitable::make_error(
            MysqlError(MysqlErrorType::kInternal, kAsyncInternalErrorMsg));
    }
}

MysqlPipelineAwaitable AsyncMysqlClient::pipeline(std::span<const std::string_view> sqls)
{
    try {
        if (sqls.empty()) {
            return MysqlPipelineAwaitable(*this, protocol::MysqlEncodedBatch{});
        }

        size_t reserve_bytes = 0;
        for (const auto sql : sqls) {
            if (m_effective_max_packet_size < 1U ||
                sql.size() > m_effective_max_packet_size - 1U) {
                return MysqlPipelineAwaitable(*this, protocol::MysqlEncodedBatch{"", 1});
            }
            const size_t wire_bytes =
                protocol::detail::estimate_simple_command_wire_bytes(sql.size());
            if (wire_bytes == 0 ||
                reserve_bytes > std::numeric_limits<size_t>::max() - wire_bytes) {
                return MysqlPipelineAwaitable(*this, protocol::MysqlEncodedBatch{"", 1});
            }
            reserve_bytes += wire_bytes;
        }

        protocol::MysqlCommandBuilder builder;
        builder.set_max_packet_size(m_effective_max_packet_size);
        builder.reserve(sqls.size(), reserve_bytes);
        for (const auto sql : sqls) {
            builder.append_query(sql);
        }
        auto released = builder.release();
        if (released.expected_responses == 0) {
            // Contains an invalid/oversized command
            return MysqlPipelineAwaitable(*this, protocol::MysqlEncodedBatch{"", 1});
        }
        return MysqlPipelineAwaitable(*this, std::move(released));
    } catch (...) {
        return MysqlPipelineAwaitable::make_error(
            MysqlError(MysqlErrorType::kInternal, kAsyncInternalErrorMsg));
    }
}

MysqlPrepareAwaitable AsyncMysqlClient::prepare(std::string_view sql)
{
    try {
        return MysqlPrepareAwaitable(*this, sql);
    } catch (...) {
        return MysqlPrepareAwaitable::make_error(
            MysqlError(MysqlErrorType::kInternal, kAsyncInternalErrorMsg));
    }
}

MysqlStmtExecuteAwaitable AsyncMysqlClient::stmt_execute(
    uint32_t stmt_id,
    std::span<const std::optional<std::string>> params,
    std::span<const uint8_t> param_types)
{
    try {
        return MysqlStmtExecuteAwaitable(
            *this, m_encoder.encode_stmt_execute(stmt_id, params, param_types, 0));
    } catch (...) {
        return MysqlStmtExecuteAwaitable::make_error(
            MysqlError(MysqlErrorType::kInternal, kAsyncInternalErrorMsg));
    }
}

MysqlStmtExecuteAwaitable AsyncMysqlClient::stmt_execute(
    uint32_t stmt_id,
    std::span<const std::optional<std::string_view>> params,
    std::span<const uint8_t> param_types)
{
    try {
        return MysqlStmtExecuteAwaitable(
            *this, m_encoder.encode_stmt_execute(stmt_id, params, param_types, 0));
    } catch (...) {
        return MysqlStmtExecuteAwaitable::make_error(
            MysqlError(MysqlErrorType::kInternal, kAsyncInternalErrorMsg));
    }
}

MysqlQueryAwaitable AsyncMysqlClient::stmt_close(uint32_t stmt_id)
{
    try {
        return MysqlQueryAwaitable::from_encoded(
            *this, m_encoder.encode_stmt_close(stmt_id, 0), false);
    } catch (...) {
        return MysqlQueryAwaitable::make_error(
            MysqlError(MysqlErrorType::kInternal, kAsyncInternalErrorMsg));
    }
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
    try {
        return MysqlQueryAwaitable::from_encoded(
            *this, m_encoder.encode_ping(0), true);
    } catch (...) {
        return MysqlQueryAwaitable::make_error(
            MysqlError(MysqlErrorType::kInternal, kAsyncInternalErrorMsg));
    }
}

MysqlQueryAwaitable AsyncMysqlClient::reset_connection()
{
    try {
        return MysqlQueryAwaitable::from_encoded(
            *this, m_encoder.encode_reset_connection(0), true);
    } catch (...) {
        return MysqlQueryAwaitable::make_error(
            MysqlError(MysqlErrorType::kInternal, kAsyncInternalErrorMsg));
    }
}

MysqlQueryAwaitable AsyncMysqlClient::use_database(std::string_view database)
{
    try {
        return MysqlQueryAwaitable::from_encoded(
            *this, m_encoder.encode_init_db(database, 0), true);
    } catch (...) {
        return MysqlQueryAwaitable::make_error(
            MysqlError(MysqlErrorType::kInternal, kAsyncInternalErrorMsg));
    }
}

} // namespace galay::mysql
