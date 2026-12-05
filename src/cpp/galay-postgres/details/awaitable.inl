#ifndef GALAY_POSTGRES_DETAILS_AWAITABLE_INL
#define GALAY_POSTGRES_DETAILS_AWAITABLE_INL

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>

#if defined(GALAY_SSL_FEATURE_ENABLED)
#include "../../galay-ssl/ssl/ssl_context.h"
#include "../../galay-ssl/ssl/ssl_engine.h"
#endif

namespace galay::postgres
{

template<RingBufferBackendStrategy Strategy>
struct AsyncPostgresClient<Strategy>::TlsState
{
#if defined(GALAY_SSL_FEATURE_ENABLED)
    galay::ssl::SslContext ctx{galay::ssl::SslMethod::TLS_Client};
    galay::ssl::SslEngine engine{&ctx};
    std::array<char, 16384> rx_cipher{};
    bool active = false;
    bool peer_closed = false;
    bool has_pending_plaintext = false;

    std::expected<void, PostgresError> drain_wbio(std::string& out)
    {
        char chunk[4096];
        while (engine.pending_encrypted_output() > 0) {
            auto extracted = engine.extract_encrypted_output(chunk, sizeof(chunk));
            if (!extracted) {
                return std::unexpected(PostgresError(PostgresErrorType::kSend,
                                                     "PostgreSQL TLS extract failed: " + extracted.error().message()));
            }
            if (*extracted == 0) {
                break;
            }
            out.append(chunk, *extracted);
        }
        return {};
    }

    std::expected<void, PostgresError> encrypt_in_place(std::string& payload)
    {
        std::string cipher;
        cipher.reserve(payload.size() + 128);
        if (auto drained = drain_wbio(cipher); !drained) {
            return drained;
        }
        size_t offset = 0;
        while (offset < payload.size()) {
            size_t written = 0;
            const auto res = engine.write(payload.data() + offset, payload.size() - offset, written);
            if (auto drained = drain_wbio(cipher); !drained) {
                return drained;
            }
            if (res == galay::ssl::SslIOResult::Success && written > 0) {
                offset += written;
                continue;
            }
            if (res == galay::ssl::SslIOResult::WantWrite || res == galay::ssl::SslIOResult::WantRead) {
                if (written > 0) {
                    offset += written;
                    continue;
                }
            }
            return std::unexpected(PostgresError(PostgresErrorType::kSend, "PostgreSQL TLS write failed"));
        }
        if (auto drained = drain_wbio(cipher); !drained) {
            return drained;
        }
        payload = std::move(cipher);
        return {};
    }

    std::expected<void, PostgresError> feed_ciphertext(size_t n)
    {
        size_t fed = 0;
        while (fed < n) {
            auto r = engine.feed_encrypted_input(rx_cipher.data() + fed, n - fed);
            if (!r) {
                return std::unexpected(PostgresError(PostgresErrorType::kRecv,
                                                     "PostgreSQL TLS feed failed: " + r.error().message()));
            }
            if (*r == 0) {
                return std::unexpected(PostgresError(PostgresErrorType::kRecv,
                                                     "PostgreSQL TLS feed returned zero"));
            }
            fed += *r;
        }
        return {};
    }

    std::expected<void, PostgresError> decrypt_into(RingBuffer<Strategy, std::dynamic_extent>& ring_buffer)
    {
        size_t total_produced = 0;
        while (true) {
            std::array<struct iovec, 2> iovecs{};
            const size_t count = ring_buffer.get_write_iovecs(iovecs);
            if (count == 0) {
                has_pending_plaintext = true;
                return {};
            }
            size_t decrypted = 0;
            const auto res = engine.read(static_cast<char*>(iovecs[0].iov_base), iovecs[0].iov_len, decrypted);
            if (res == galay::ssl::SslIOResult::Success) {
                if (decrypted > 0) {
                    ring_buffer.produce(decrypted);
                    total_produced += decrypted;
                    continue;
                }
                has_pending_plaintext = false;
                return {};
            }
            if (res == galay::ssl::SslIOResult::WantRead || res == galay::ssl::SslIOResult::WantWrite) {
                has_pending_plaintext = false;
                return {};
            }
            if (res == galay::ssl::SslIOResult::ZeroReturn) {
                peer_closed = true;
                has_pending_plaintext = false;
                if (total_produced > 0) {
                    return {};
                }
                return std::unexpected(PostgresError(PostgresErrorType::kConnectionClosed,
                                                     "PostgreSQL TLS peer closed connection"));
            }
            has_pending_plaintext = false;
            return std::unexpected(PostgresError(PostgresErrorType::kRecv, "PostgreSQL TLS read failed"));
        }
    }
#else
    bool active = false;
    bool peer_closed = false;
    bool has_pending_plaintext = false;
#endif
};

} // namespace galay::postgres

namespace galay::postgres::details
{

namespace detail
{

template<RingBufferBackendStrategy Strategy>
std::string_view linearize_ring_buffer(const RingBuffer<Strategy, std::dynamic_extent>& ring,
                                     std::string& scratch)
{
    std::array<struct iovec, 2> iovecs{};
    const size_t count = ring.get_read_iovecs(iovecs);
    if (count == 0) {
        return {};
    }
    if (count == 1) {
        return {static_cast<const char*>(iovecs[0].iov_base), iovecs[0].iov_len};
    }

    scratch.clear();
    scratch.reserve(iovecs[0].iov_len + iovecs[1].iov_len);
    for (size_t index = 0; index < count; ++index) {
        scratch.append(static_cast<const char*>(iovecs[index].iov_base),
                       iovecs[index].iov_len);
    }
    return scratch;
}

inline PostgresError protocol_error(std::string_view message)
{
    return PostgresError(PostgresErrorType::kProtocol, std::string(message));
}

inline PostgresError server_error(protocol::ErrorFields fields,
                                 PostgresErrorType type = PostgresErrorType::kServer)
{
    std::string message = std::move(fields.message);
    if (!fields.detail.empty()) {
        message += "; detail: " + fields.detail;
    }
    if (!fields.hint.empty()) {
        message += "; hint: " + fields.hint;
    }
    return PostgresError(type,
                         std::move(fields.sql_state),
                         std::move(fields.severity),
                         std::move(message));
}

inline PostgresError map_io_error(const galay::kernel::IOError& error,
                                PostgresErrorType fallback)
{
    if (galay::kernel::IOError::contains(error.code(), galay::kernel::kTimeout)) {
        return PostgresError(PostgresErrorType::kTimeout, error.message());
    }
    if (galay::kernel::IOError::contains(error.code(), galay::kernel::kDisconnectError) ||
        galay::kernel::IOError::contains(error.code(), galay::kernel::kClosed)) {
        return PostgresError(PostgresErrorType::kConnectionClosed, error.message());
    }
    if (galay::kernel::IOError::contains(error.code(), galay::kernel::kNotReady) ||
        galay::kernel::IOError::contains(error.code(),
                                         galay::kernel::kNotRunningOnIOScheduler)) {
        return PostgresError(PostgresErrorType::kInternal, error.message());
    }
    return PostgresError(fallback, error.message());
}

inline bool invalidates_connection(const galay::kernel::IOError& error)
{
    return !galay::kernel::IOError::contains(error.code(), galay::kernel::kNotReady) &&
           !galay::kernel::IOError::contains(error.code(),
                                             galay::kernel::kNotRunningOnIOScheduler);
}

inline bool invalidates_connection(const PostgresError& error) noexcept
{
    switch (error.type()) {
    case PostgresErrorType::kConnection:
    case PostgresErrorType::kProtocol:
    case PostgresErrorType::kTimeout:
    case PostgresErrorType::kSend:
    case PostgresErrorType::kRecv:
    case PostgresErrorType::kConnectionClosed:
    case PostgresErrorType::kBufferOverflow:
        return true;
    default:
        return false;
    }
}

template<RingBufferBackendStrategy Strategy>
bool prepare_read_window(AsyncPostgresClient<Strategy>& client,
                       std::array<struct iovec, 2>& iovecs,
                       size_t& count,
                       PostgresError& error)
{
#if defined(GALAY_SSL_FEATURE_ENABLED)
    if (auto* tls = client.tls_state(); tls != nullptr) {
        if (tls->active) {
            if (tls->peer_closed) {
                error = PostgresError(PostgresErrorType::kConnectionClosed,
                                      "PostgreSQL TLS peer closed connection");
                return false;
            }
            if (client.ring_buffer().writable() == 0) {
                error = PostgresError(PostgresErrorType::kBufferOverflow,
                                      "PostgreSQL TLS response exceeds receive buffer capacity");
                return false;
            }
        }
        iovecs[0].iov_base = tls->rx_cipher.data();
        iovecs[0].iov_len = tls->rx_cipher.size();
        count = 1;
        return true;
    }
#endif
    count = client.ring_buffer().get_write_iovecs(iovecs);
    if (count != 0) {
        return true;
    }
    error = PostgresError(PostgresErrorType::kBufferOverflow,
                          "PostgreSQL response exceeds receive buffer capacity");
    return false;
}

template<RingBufferBackendStrategy Strategy, typename ParseFn>
std::expected<bool, PostgresError>
parse_and_drain_tls(AsyncPostgresClient<Strategy>& client, ParseFn&& parse_fn)
{
    while (true) {
        auto parsed = parse_fn();
        if (!parsed) {
            return parsed;
        }
        if (*parsed) {
            return true;
        }
#if defined(GALAY_SSL_FEATURE_ENABLED)
        if (auto* tls = client.tls_state();
            tls != nullptr && tls->active && tls->has_pending_plaintext &&
            client.ring_buffer().writable() > 0) {
            const size_t before = client.ring_buffer().readable();
            auto dec = tls->decrypt_into(client.ring_buffer());
            if (!dec) {
                return std::unexpected(std::move(dec.error()));
            }
            if (client.ring_buffer().readable() > before) {
                continue;
            }
        }
#endif
        return false;
    }
}

template<RingBufferBackendStrategy Strategy>
std::expected<void, PostgresError>
consume_read_bytes(AsyncPostgresClient<Strategy>& client, size_t n)
{
#if defined(GALAY_SSL_FEATURE_ENABLED)
    if (auto* tls = client.tls_state(); tls != nullptr && tls->active) {
        if (auto fed = tls->feed_ciphertext(n); !fed) {
            return fed;
        }
        return tls->decrypt_into(client.ring_buffer());
    }
#endif
    client.ring_buffer().produce(n);
    return {};
}

template<RingBufferBackendStrategy Strategy>
std::expected<void, PostgresError>
encrypt_outbound([[maybe_unused]] AsyncPostgresClient<Strategy>& client,
                 [[maybe_unused]] std::string& payload)
{
#if defined(GALAY_SSL_FEATURE_ENABLED)
    if (auto* tls = client.tls_state(); tls != nullptr && tls->active) {
        return tls->encrypt_in_place(payload);
    }
#endif
    return {};
}

inline void append_fields(PostgresResultSet& result,
                         std::vector<protocol::RowDescriptionField> fields)
{
    result.reserve_fields(fields.size());
    for (auto& field : fields) {
        result.add_field(PostgresField(std::move(field.name),
                                      field.table_oid,
                                      field.column_index,
                                      field.type_oid,
                                      field.type_size,
                                      field.type_modifier,
                                      field.format));
    }
}

inline void append_fields(std::vector<PostgresField>& output,
                         std::vector<protocol::RowDescriptionField> fields)
{
    output.reserve(fields.size());
    for (auto& field : fields) {
        output.emplace_back(std::move(field.name),
                            field.table_oid,
                            field.column_index,
                            field.type_oid,
                            field.type_size,
                            field.type_modifier,
                            field.format);
    }
}

template<RingBufferBackendStrategy Strategy>
std::expected<std::optional<protocol::MessageView>, PostgresError>
peek_message(AsyncPostgresClient<Strategy>& client, std::string& scratch)
{
    const std::string_view bytes = linearize_ring_buffer(client.ring_buffer(), scratch);
    if (bytes.empty()) {
        return std::optional<protocol::MessageView>{};
    }
    auto message = client.parser().extract_message(bytes.data(), bytes.size());
    if (!message) {
        if (message.error() == protocol::ParseError::kIncomplete) {
            return std::optional<protocol::MessageView>{};
        }
        return std::unexpected(protocol_error("Malformed PostgreSQL message frame"));
    }
    return std::optional<protocol::MessageView>(*message);
}

template<RingBufferBackendStrategy Strategy>
std::expected<void, PostgresError>
consume_common_message(AsyncPostgresClient<Strategy>& client,
                     const protocol::MessageView& message)
{
    if (message.type == protocol::kMsgParameterStatus) {
        auto status = client.parser().parse_parameter_status(message.payload, message.payload_len);
        if (!status) {
            return std::unexpected(protocol_error("Malformed ParameterStatus"));
        }
        client.set_server_parameter(std::move(status->name), std::move(status->value));
        return {};
    }
    if (message.type == protocol::kMsgBackendKeyData) {
        auto key = client.parser().parse_backend_key_data(message.payload, message.payload_len);
        if (!key) {
            return std::unexpected(protocol_error("Malformed BackendKeyData"));
        }
        client.set_backend_key_data(*key);
        return {};
    }
    return std::unexpected(protocol_error("Unexpected PostgreSQL asynchronous message"));
}

} // namespace detail

template<RingBufferBackendStrategy Strategy>
PostgresConnectAwaitable<Strategy>::PostgresConnectAwaitable(
    AsyncPostgresClient<Strategy>& client,
    PostgresConfig config)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  client.socket().controller(),
                  Machine(SharedState(client, std::move(config))))
                  .build())
{
}

template<RingBufferBackendStrategy Strategy>
bool PostgresConnectAwaitable<Strategy>::is_invalid() const
{
    return m_inner.machine().is_invalid();
}

template<RingBufferBackendStrategy Strategy>
PostgresConnectAwaitable<Strategy>::SharedState::SharedState(
    AsyncPostgresClient<Strategy>& client_in,
    PostgresConfig config_in)
    : client(&client_in)
    , config(std::move(config_in))
    , host(galay::kernel::IPType::IPV4, config.host, config.port)
{
    if (config.host.empty() || config.username.empty() || config.port == 0 || !host.valid()) {
        result = std::unexpected(PostgresError(
            PostgresErrorType::kInvalidParam,
            "PostgreSQL async connect requires an IPv4 address, username, and port"));
        phase = Phase::Invalid;
        return;
    }

    outgoing = client->encoder().encode_startup_message(config);
    if (outgoing.empty()) {
        result = std::unexpected(PostgresError(PostgresErrorType::kInvalidParam,
                                               "Invalid PostgreSQL startup parameters"));
        phase = Phase::Invalid;
        return;
    }
    if (config.ssl_mode != PostgresSslMode::kDisable) {
        outgoing = client->encoder().encode_ssl_request();
    }
}

template<RingBufferBackendStrategy Strategy>
PostgresConnectAwaitable<Strategy>::Machine::Machine(SharedState state)
    : m_state(std::move(state))
{
}

template<RingBufferBackendStrategy Strategy>
void PostgresConnectAwaitable<Strategy>::Machine::set_error(PostgresError error) noexcept
{
    m_state.client->set_closed(true);
    m_state.result = std::unexpected(std::move(error));
    m_state.phase = Phase::Invalid;
}

template<RingBufferBackendStrategy Strategy>
void PostgresConnectAwaitable<Strategy>::Machine::set_io_error(
    const galay::kernel::IOError& error,
    PostgresErrorType fallback) noexcept
{
    PostgresError mapped = detail::map_io_error(error, fallback);
    if (detail::invalidates_connection(error)) {
        set_error(std::move(mapped));
        return;
    }
    m_state.result = std::unexpected(std::move(mapped));
    m_state.phase = Phase::Invalid;
}

template<RingBufferBackendStrategy Strategy>
void PostgresConnectAwaitable<Strategy>::Machine::complete_success() noexcept
{
    m_state.client->set_closed(false);
    m_state.phase = Phase::Done;
    m_state.result = std::optional<bool>(true);
}

template<RingBufferBackendStrategy Strategy>
bool PostgresConnectAwaitable<Strategy>::Machine::prepare_read_window()
{
    PostgresError error(PostgresErrorType::kInternal);
    if (!detail::prepare_read_window(*m_state.client,
                                   m_state.read_iovecs,
                                   m_state.read_iov_count,
                                   error)) {
        set_error(std::move(error));
        return false;
    }
    return true;
}

template<RingBufferBackendStrategy Strategy>
std::expected<bool, PostgresError>
PostgresConnectAwaitable<Strategy>::Machine::parse_from_ring_buffer()
{
    while (true) {
        auto message_result = detail::peek_message(*m_state.client, m_state.client->parse_scratch());
        if (!message_result) {
            return std::unexpected(message_result.error());
        }
        if (!message_result->has_value()) {
            return false;
        }

        const protocol::MessageView message = **message_result;
        if (message.type == protocol::kMsgAuthentication) {
            auto authentication = m_state.client->parser().parse_authentication_request(
                message.payload, message.payload_len);
            if (!authentication) {
                return std::unexpected(detail::protocol_error(
                    "Malformed PostgreSQL AuthenticationRequest"));
            }
            m_state.client->ring_buffer().consume(message.consumed);

            switch (authentication->kind) {
            case protocol::AuthRequestKind::Ok:
                m_state.authentication_ok = true;
                m_state.auth_stage = AuthStage::AwaitReadyForQuery;
                continue;
            case protocol::AuthRequestKind::Sasl: {
                if (m_state.auth_stage != AuthStage::AwaitAuthRequest ||
                    std::find(authentication->mechanisms.begin(),
                              authentication->mechanisms.end(),
                              "SCRAM-SHA-256") == authentication->mechanisms.end()) {
                    return std::unexpected(PostgresError(
                        PostgresErrorType::kAuth,
                        "Server did not offer SCRAM-SHA-256 at the expected stage"));
                }
                auto nonce = protocol::ScramSha256::generate_nonce();
                if (!nonce) {
                    return std::unexpected(PostgresError(PostgresErrorType::kAuth, nonce.error()));
                }
                m_state.client_nonce = std::move(*nonce);
                auto first = m_state.scram.client_first_message({}, m_state.client_nonce);
                if (!first) {
                    return std::unexpected(PostgresError(PostgresErrorType::kAuth, first.error()));
                }
                m_state.outgoing = m_state.client->encoder().encode_sasl_initial_response(
                    "SCRAM-SHA-256", *first);
                if (m_state.outgoing.empty()) {
                    return std::unexpected(PostgresError(
                        PostgresErrorType::kAuth,
                        "Failed to encode PostgreSQL SCRAM initial response"));
                }
                if (auto enc = detail::encrypt_outbound(*m_state.client, m_state.outgoing); !enc) {
                    return std::unexpected(enc.error());
                }
                m_state.sent = 0;
                m_state.auth_stage = AuthStage::SendSASLInitial;
                m_state.phase = Phase::AuthWrite;
                return true;
            }
            case protocol::AuthRequestKind::SaslContinue: {
                if (m_state.auth_stage != AuthStage::AwaitSASLContinue) {
                    return std::unexpected(PostgresError(PostgresErrorType::kAuth,
                                                         "Unexpected SCRAM continuation"));
                }
                auto parsed = m_state.scram.parse_server_first(authentication->data);
                if (!parsed) {
                    return std::unexpected(PostgresError(PostgresErrorType::kAuth, parsed.error()));
                }
                auto final_message = m_state.scram.client_final_message(m_state.config.password);
                if (!final_message) {
                    return std::unexpected(PostgresError(PostgresErrorType::kAuth,
                                                         final_message.error()));
                }
                m_state.outgoing =
                    m_state.client->encoder().encode_sasl_response(*final_message);
                if (m_state.outgoing.empty()) {
                    return std::unexpected(PostgresError(
                        PostgresErrorType::kAuth,
                        "Failed to encode PostgreSQL SCRAM final response"));
                }
                if (auto enc = detail::encrypt_outbound(*m_state.client, m_state.outgoing); !enc) {
                    return std::unexpected(enc.error());
                }
                m_state.sent = 0;
                m_state.auth_stage = AuthStage::SendSASLFinal;
                m_state.phase = Phase::AuthWrite;
                return true;
            }
            case protocol::AuthRequestKind::SaslFinal: {
                if (m_state.auth_stage != AuthStage::AwaitSASLFinal) {
                    return std::unexpected(PostgresError(PostgresErrorType::kAuth,
                                                         "Unexpected SCRAM final response"));
                }
                auto verified = m_state.scram.verify_server_final(authentication->data);
                if (!verified) {
                    return std::unexpected(PostgresError(PostgresErrorType::kAuth,
                                                         verified.error()));
                }
                m_state.server_signature_verified = true;
                m_state.auth_stage = AuthStage::AwaitAuthRequest;
                continue;
            }
            case protocol::AuthRequestKind::Md5Password: {
                if (authentication->data.size() != 4) {
                    return std::unexpected(detail::protocol_error(
                        "Malformed PostgreSQL MD5 authentication salt"));
                }
                std::array<uint8_t, 4> salt{};
                std::memcpy(salt.data(), authentication->data.data(), salt.size());
                m_state.outgoing = m_state.client->encoder().encode_password_message(
                    protocol::md5_password(m_state.config.username,
                                          m_state.config.password,
                                          salt));
                if (auto enc = detail::encrypt_outbound(*m_state.client, m_state.outgoing); !enc) {
                    return std::unexpected(enc.error());
                }
                m_state.sent = 0;
                m_state.phase = Phase::AuthWrite;
                m_state.auth_stage = AuthStage::AwaitAuthRequest;
                return true;
            }
            case protocol::AuthRequestKind::CleartextPassword:
                m_state.outgoing = m_state.client->encoder().encode_password_message(
                    m_state.config.password);
                if (auto enc = detail::encrypt_outbound(*m_state.client, m_state.outgoing); !enc) {
                    return std::unexpected(enc.error());
                }
                m_state.sent = 0;
                m_state.phase = Phase::AuthWrite;
                m_state.auth_stage = AuthStage::AwaitAuthRequest;
                return true;
            default:
                return std::unexpected(PostgresError(
                    PostgresErrorType::kAuth,
                    "Unsupported PostgreSQL authentication method"));
            }
        }

        if (message.type == protocol::kMsgParameterStatus ||
            message.type == protocol::kMsgBackendKeyData) {
            auto common = detail::consume_common_message(*m_state.client, message);
            if (!common) {
                return std::unexpected(common.error());
            }
            m_state.client->ring_buffer().consume(message.consumed);
            continue;
        }
        if (message.type == protocol::kMsgNoticeResponse) {
            m_state.client->ring_buffer().consume(message.consumed);
            continue;
        }
        if (message.type == protocol::kMsgErrorResponse) {
            auto fields = m_state.client->parser().parse_error_response(message.payload,
                                                                      message.payload_len);
            m_state.client->ring_buffer().consume(message.consumed);
            if (!fields) {
                return std::unexpected(detail::protocol_error("Malformed ErrorResponse"));
            }
            return std::unexpected(detail::server_error(std::move(*fields),
                                                       PostgresErrorType::kAuth));
        }
        if (message.type == protocol::kMsgReadyForQuery) {
            auto ready = m_state.client->parser().parse_ready_for_query(message.payload,
                                                                     message.payload_len);
            m_state.client->ring_buffer().consume(message.consumed);
            if (!ready) {
                return std::unexpected(detail::protocol_error("Malformed ReadyForQuery"));
            }
            if (!m_state.authentication_ok ||
                (!m_state.client_nonce.empty() && !m_state.server_signature_verified)) {
                return std::unexpected(PostgresError(
                    PostgresErrorType::kAuth,
                    "Authentication did not complete before ReadyForQuery"));
            }
            m_state.client->set_transaction_status(ready->transaction_status);
            m_state.phase = Phase::StartupComplete;
            return true;
        }
        return std::unexpected(detail::protocol_error(
            "Unexpected PostgreSQL message during startup"));
    }
}

template<RingBufferBackendStrategy Strategy>
galay::kernel::MachineAction<typename PostgresConnectAwaitable<Strategy>::Result>
PostgresConnectAwaitable<Strategy>::Machine::advance()
{
    using Action = galay::kernel::MachineAction<result_type>;
    if (m_state.result.has_value()) {
        return Action::complete(std::move(*m_state.result));
    }

    switch (m_state.phase) {
    case Phase::Invalid:
        set_error(PostgresError(PostgresErrorType::kInternal,
                               "PostgreSQL connect machine entered invalid state"));
        return Action::complete(std::move(*m_state.result));
    case Phase::Connect: {
        m_state.client->clear_tls();
        m_state.client->ring_buffer().clear();
        m_state.client->m_server_parameters.clear();
        m_state.client->m_backend_key_data.reset();
        m_state.client->set_transaction_status('I');
        m_state.client->set_closed(true);

        auto nonblocking = m_state.client->socket().option().handle_non_block();
        if (!nonblocking) {
            set_error(PostgresError(PostgresErrorType::kConnection,
                                   nonblocking.error().message()));
            return Action::complete(std::move(*m_state.result));
        }
        if (m_state.config.tcp_no_delay) {
            auto no_delay = m_state.client->socket().option().handle_tcp_no_delay();
            if (!no_delay) {
                set_error(PostgresError(PostgresErrorType::kConnection,
                                       no_delay.error().message()));
                return Action::complete(std::move(*m_state.result));
            }
        }
        return Action::wait_connect(m_state.host);
    }
    case Phase::SslRequestWrite:
        if (m_state.sent >= m_state.outgoing.size()) {
            m_state.sent = 0;
            m_state.phase = Phase::SslResponseRead;
            return Action::continue_();
        }
        return Action::wait_write(m_state.outgoing.data() + m_state.sent,
                                 m_state.outgoing.size() - m_state.sent);
    case Phase::SslResponseRead:
        m_state.read_iovecs[0].iov_base = &m_state.ssl_reply_byte;
        m_state.read_iovecs[0].iov_len = 1;
        m_state.read_iov_count = 1;
        return Action::wait_readv(m_state.read_iovecs.data(), 1);
    case Phase::TlsHandshake: {
        if (m_state.sent < m_state.outgoing.size()) {
            return Action::wait_write(m_state.outgoing.data() + m_state.sent,
                                     m_state.outgoing.size() - m_state.sent);
        }
        m_state.outgoing.clear();
        m_state.sent = 0;
#if defined(GALAY_SSL_FEATURE_ENABLED)
        auto* tls = m_state.client->tls_state();
        if (tls == nullptr) {
            set_error(PostgresError(PostgresErrorType::kConnection, "PostgreSQL TLS state missing"));
            return Action::complete(std::move(*m_state.result));
        }
        if (m_state.tls_handshake_want_read) {
            m_state.tls_handshake_want_read = false;
            if (!prepare_read_window()) {
                return Action::complete(std::move(*m_state.result));
            }
            return Action::wait_readv(m_state.read_iovecs.data(), m_state.read_iov_count);
        }
        const auto hs = tls->engine.do_handshake();
        if (auto drained = tls->drain_wbio(m_state.outgoing); !drained) {
            set_error(std::move(drained.error()));
            return Action::complete(std::move(*m_state.result));
        }
        if (hs == galay::ssl::SslIOResult::Success) {
            tls->active = true;
            if (auto dec = tls->decrypt_into(m_state.client->ring_buffer()); !dec) {
                set_error(std::move(dec.error()));
                return Action::complete(std::move(*m_state.result));
            }
            std::string startup = m_state.client->encoder().encode_startup_message(m_state.config);
            if (auto enc = tls->encrypt_in_place(startup); !enc) {
                set_error(std::move(enc.error()));
                return Action::complete(std::move(*m_state.result));
            }
            m_state.outgoing.append(startup);
            m_state.sent = 0;
            m_state.phase = Phase::StartupWrite;
            return Action::continue_();
        }
        if (hs == galay::ssl::SslIOResult::WantRead || hs == galay::ssl::SslIOResult::WantWrite) {
            if (!m_state.outgoing.empty()) {
                m_state.tls_handshake_want_read = (hs == galay::ssl::SslIOResult::WantRead);
                return Action::wait_write(m_state.outgoing.data(), m_state.outgoing.size());
            }
            if (!prepare_read_window()) {
                return Action::complete(std::move(*m_state.result));
            }
            return Action::wait_readv(m_state.read_iovecs.data(), m_state.read_iov_count);
        }
        set_error(PostgresError(PostgresErrorType::kConnection, "PostgreSQL TLS handshake failed"));
        return Action::complete(std::move(*m_state.result));
#else
        set_error(PostgresError(PostgresErrorType::kConnection,
                                "PostgreSQL TLS requested but galay-ssl is not compiled"));
        return Action::complete(std::move(*m_state.result));
#endif
    }
    case Phase::StartupWrite:
    case Phase::AuthWrite:
        if (m_state.sent >= m_state.outgoing.size()) {
            m_state.sent = 0;
            if (m_state.phase == Phase::StartupWrite) {
                m_state.auth_stage = AuthStage::AwaitAuthRequest;
            } else if (m_state.auth_stage == AuthStage::SendSASLInitial) {
                m_state.auth_stage = AuthStage::AwaitSASLContinue;
            } else if (m_state.auth_stage == AuthStage::SendSASLFinal) {
                m_state.auth_stage = AuthStage::AwaitSASLFinal;
            }
            m_state.phase = Phase::AuthRead;
            return Action::continue_();
        }
        return Action::wait_write(m_state.outgoing.data() + m_state.sent,
                                 m_state.outgoing.size() - m_state.sent);
    case Phase::AuthRead: {
        auto parsed = detail::parse_and_drain_tls(
            *m_state.client, [this] { return parse_from_ring_buffer(); });
        if (!parsed) {
            set_error(std::move(parsed.error()));
            return Action::complete(std::move(*m_state.result));
        }
        if (*parsed) {
            return Action::continue_();
        }
        if (!prepare_read_window()) {
            return Action::complete(std::move(*m_state.result));
        }
        return Action::wait_readv(m_state.read_iovecs.data(), m_state.read_iov_count);
    }
    case Phase::StartupComplete:
        complete_success();
        return Action::continue_();
    case Phase::Done:
        if (!m_state.result.has_value()) {
            complete_success();
        }
        return Action::complete(std::move(*m_state.result));
    }

    set_error(PostgresError(PostgresErrorType::kInternal,
                           "Unknown PostgreSQL connect machine state"));
    return Action::complete(std::move(*m_state.result));
}

template<RingBufferBackendStrategy Strategy>
void PostgresConnectAwaitable<Strategy>::Machine::on_connect(
    std::expected<void, galay::kernel::IOError> result)
{
    if (m_state.result.has_value()) {
        return;
    }
    if (!result) {
        set_io_error(result.error(), PostgresErrorType::kConnection);
        return;
    }
    m_state.phase = (m_state.config.ssl_mode != PostgresSslMode::kDisable)
        ? Phase::SslRequestWrite
        : Phase::StartupWrite;
}

template<RingBufferBackendStrategy Strategy>
void PostgresConnectAwaitable<Strategy>::Machine::on_read(
    std::expected<size_t, galay::kernel::IOError> result)
{
    if (m_state.result.has_value()) {
        return;
    }
    if (!result) {
        set_io_error(result.error(), PostgresErrorType::kRecv);
        return;
    }
    if (*result == 0) {
        set_error(PostgresError(PostgresErrorType::kConnectionClosed,
                               "Connection closed during PostgreSQL startup"));
        return;
    }
    if (m_state.phase == Phase::SslResponseRead) {
        auto ssl_reply = m_state.client->parser().parse_ssl_response(m_state.ssl_reply_byte);
        if (!ssl_reply) {
            set_error(detail::protocol_error("Invalid PostgreSQL SSLRequest response byte"));
            return;
        }
        if (!*ssl_reply) {
            if (m_state.config.ssl_mode == PostgresSslMode::kPrefer) {
                m_state.outgoing = m_state.client->encoder().encode_startup_message(m_state.config);
                m_state.sent = 0;
                m_state.phase = Phase::StartupWrite;
                return;
            }
            set_error(PostgresError(PostgresErrorType::kConnection,
                                   "PostgreSQL server rejected SSL upgrade"));
            return;
        }
        auto tls_init = m_state.client->init_tls(m_state.config);
        if (!tls_init) {
            set_error(std::move(tls_init.error()));
            return;
        }
        m_state.outgoing.clear();
        m_state.sent = 0;
        m_state.tls_handshake_want_read = false;
        m_state.phase = Phase::TlsHandshake;
        return;
    }
#if defined(GALAY_SSL_FEATURE_ENABLED)
    if (m_state.phase == Phase::TlsHandshake) {
        auto* tls = m_state.client->tls_state();
        if (tls == nullptr) {
            set_error(PostgresError(PostgresErrorType::kConnection, "PostgreSQL TLS state missing"));
            return;
        }
        if (auto fed = tls->feed_ciphertext(*result); !fed) {
            set_error(std::move(fed.error()));
        }
        return;
    }
#endif
    if (auto consumed = detail::consume_read_bytes(*m_state.client, *result); !consumed) {
        set_error(std::move(consumed.error()));
        return;
    }
    auto parsed = parse_from_ring_buffer();
    if (!parsed) {
        set_error(std::move(parsed.error()));
    }
}

template<RingBufferBackendStrategy Strategy>
void PostgresConnectAwaitable<Strategy>::Machine::on_write(
    std::expected<size_t, galay::kernel::IOError> result)
{
    if (m_state.result.has_value()) {
        return;
    }
    if (!result) {
        set_io_error(result.error(), PostgresErrorType::kSend);
        return;
    }
    if (*result == 0) {
        set_error(PostgresError(PostgresErrorType::kSend,
                               "PostgreSQL startup send returned zero bytes"));
        return;
    }
    m_state.sent += *result;
}

template<RingBufferBackendStrategy Strategy>
PostgresQueryAwaitable<Strategy>::PostgresQueryAwaitable(
    AsyncPostgresClient<Strategy>& client,
    std::string_view sql,
    PostgresRowViewCallback row_view_callback)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  client.socket().controller(),
                  Machine(SharedState(client, sql, std::move(row_view_callback))))
                  .build())
{
}

template<RingBufferBackendStrategy Strategy>
bool PostgresQueryAwaitable<Strategy>::is_invalid() const
{
    return m_inner.machine().is_invalid();
}

template<RingBufferBackendStrategy Strategy>
PostgresQueryAwaitable<Strategy>::SharedState::SharedState(
    AsyncPostgresClient<Strategy>& client_in,
    std::string_view sql,
    PostgresRowViewCallback row_view_callback_in)
    : client(&client_in)
    , encoded_cmd(client_in.encoder().encode_query(sql))
    , row_view_callback(std::move(row_view_callback_in))
{
    if (client_in.is_closed()) {
        result = std::unexpected(PostgresError(PostgresErrorType::kConnectionClosed,
                                               "PostgreSQL connection is closed"));
        phase = Phase::Invalid;
    } else if (encoded_cmd.empty()) {
        result = std::unexpected(PostgresError(PostgresErrorType::kInvalidParam,
                                               "Invalid PostgreSQL query"));
        phase = Phase::Invalid;
    } else {
        if (auto enc = detail::encrypt_outbound(client_in, encoded_cmd); !enc) {
            result = std::unexpected(std::move(enc.error()));
            phase = Phase::Invalid;
            return;
        }
        if (!row_view_callback && client_in.async_config().result_row_reserve_hint != 0) {
            result_set.reserve_rows(client_in.async_config().result_row_reserve_hint);
        }
    }
}

template<RingBufferBackendStrategy Strategy>
PostgresQueryAwaitable<Strategy>::Machine::Machine(SharedState state)
    : m_state(std::move(state))
{
}

template<RingBufferBackendStrategy Strategy>
void PostgresQueryAwaitable<Strategy>::Machine::set_error(PostgresError error) noexcept
{
    if (detail::invalidates_connection(error)) {
        m_state.client->set_closed(true);
    }
    m_state.result = std::unexpected(std::move(error));
    m_state.phase = Phase::Invalid;
}

template<RingBufferBackendStrategy Strategy>
void PostgresQueryAwaitable<Strategy>::Machine::set_io_error(
    const galay::kernel::IOError& error,
    PostgresErrorType fallback) noexcept
{
    if (detail::invalidates_connection(error)) {
        m_state.client->set_closed(true);
    }
    set_error(detail::map_io_error(error, fallback));
}

template<RingBufferBackendStrategy Strategy>
bool PostgresQueryAwaitable<Strategy>::Machine::prepare_read_window()
{
    PostgresError error(PostgresErrorType::kInternal);
    if (!detail::prepare_read_window(*m_state.client,
                                   m_state.read_iovecs,
                                   m_state.read_iov_count,
                                   error)) {
        set_error(std::move(error));
        return false;
    }
    return true;
}

template<RingBufferBackendStrategy Strategy>
std::expected<bool, PostgresError>
PostgresQueryAwaitable<Strategy>::Machine::parse_from_ring_buffer()
{
    while (true) {
        auto message_result = detail::peek_message(*m_state.client, m_state.client->parse_scratch());
        if (!message_result) {
            return std::unexpected(message_result.error());
        }
        if (!message_result->has_value()) {
            return false;
        }
        const protocol::MessageView message = **message_result;

        switch (message.type) {
        case protocol::kMsgRowDescription: {
            auto fields = m_state.client->parser().parse_row_description(message.payload,
                                                                       message.payload_len);
            if (!fields) {
                return std::unexpected(detail::protocol_error("Malformed RowDescription"));
            }
            detail::append_fields(m_state.result_set, std::move(*fields));
            break;
        }
        case protocol::kMsgDataRow: {
            if (m_state.row_view_callback) {
                auto& row_view = m_state.client->row_view_scratch();
                auto parsed = m_state.client->parser().parse_data_row_view_into(
                    message.payload, message.payload_len, row_view);
                if (!parsed || (m_state.result_set.field_count() != 0 &&
                                row_view.size() != m_state.result_set.field_count())) {
                    return std::unexpected(detail::protocol_error("Malformed DataRow"));
                }
                m_state.row_view_callback(std::span<const std::optional<std::string_view>>(row_view));
            } else {
                auto row = m_state.client->parser().parse_data_row(message.payload,
                                                                 message.payload_len);
                if (!row || (m_state.result_set.field_count() != 0 &&
                             row->size() != m_state.result_set.field_count())) {
                    return std::unexpected(detail::protocol_error("Malformed DataRow"));
                }
                m_state.result_set.add_row(std::move(*row));
            }
            break;
        }
        case protocol::kMsgCommandComplete: {
            auto complete = m_state.client->parser().parse_command_complete(message.payload,
                                                                          message.payload_len);
            if (!complete) {
                return std::unexpected(detail::protocol_error("Malformed CommandComplete"));
            }
            m_state.result_set.set_command_tag(std::move(complete->tag));
            m_state.result_set.set_affected_rows(complete->affected_rows);
            break;
        }
        case protocol::kMsgEmptyQueryResponse:
        case protocol::kMsgNoticeResponse:
            break;
        case protocol::kMsgParameterStatus: {
            auto common = detail::consume_common_message(*m_state.client, message);
            if (!common) {
                return std::unexpected(common.error());
            }
            break;
        }
        case protocol::kMsgErrorResponse: {
            auto fields = m_state.client->parser().parse_error_response(message.payload,
                                                                      message.payload_len);
            if (!fields) {
                return std::unexpected(detail::protocol_error("Malformed ErrorResponse"));
            }
            if (!m_state.pending_error.has_value()) {
                m_state.pending_error = detail::server_error(std::move(*fields));
            }
            break;
        }
        case protocol::kMsgReadyForQuery: {
            auto ready = m_state.client->parser().parse_ready_for_query(message.payload,
                                                                     message.payload_len);
            if (!ready) {
                return std::unexpected(detail::protocol_error("Malformed ReadyForQuery"));
            }
            m_state.client->ring_buffer().consume(message.consumed);
            m_state.client->set_transaction_status(ready->transaction_status);
            m_state.phase = Phase::Done;
            if (m_state.pending_error.has_value()) {
                m_state.result = std::unexpected(std::move(*m_state.pending_error));
            } else {
                m_state.result = std::optional<PostgresResultSet>(
                    std::move(m_state.result_set));
            }
            return true;
        }
        default:
            return std::unexpected(detail::protocol_error(
                "Unexpected PostgreSQL simple-query response message"));
        }
        m_state.client->ring_buffer().consume(message.consumed);
    }
}

template<RingBufferBackendStrategy Strategy>
galay::kernel::MachineAction<typename PostgresQueryAwaitable<Strategy>::Result>
PostgresQueryAwaitable<Strategy>::Machine::advance()
{
    using Action = galay::kernel::MachineAction<result_type>;
    if (m_state.result.has_value()) {
        return Action::complete(std::move(*m_state.result));
    }
    switch (m_state.phase) {
    case Phase::Invalid:
        set_error(PostgresError(PostgresErrorType::kInternal,
                               "PostgreSQL query machine entered invalid state"));
        return Action::complete(std::move(*m_state.result));
    case Phase::SendCommand:
        if (m_state.sent >= m_state.encoded_cmd.size()) {
            m_state.phase = Phase::Receiving;
            return Action::continue_();
        }
        return Action::wait_write(m_state.encoded_cmd.data() + m_state.sent,
                                 m_state.encoded_cmd.size() - m_state.sent);
    case Phase::Receiving: {
        auto parsed = detail::parse_and_drain_tls(
            *m_state.client, [this] { return parse_from_ring_buffer(); });
        if (!parsed) {
            set_error(std::move(parsed.error()));
            return Action::complete(std::move(*m_state.result));
        }
        if (*parsed) {
            return Action::continue_();
        }
        if (!prepare_read_window()) {
            return Action::complete(std::move(*m_state.result));
        }
        return Action::wait_readv(m_state.read_iovecs.data(), m_state.read_iov_count);
    }
    case Phase::Done:
        if (!m_state.result.has_value()) {
            m_state.result = std::optional<PostgresResultSet>(std::move(m_state.result_set));
        }
        return Action::complete(std::move(*m_state.result));
    }
    set_error(PostgresError(PostgresErrorType::kInternal,
                           "Unknown PostgreSQL query machine state"));
    return Action::complete(std::move(*m_state.result));
}

template<RingBufferBackendStrategy Strategy>
void PostgresQueryAwaitable<Strategy>::Machine::on_read(
    std::expected<size_t, galay::kernel::IOError> result)
{
    if (m_state.result.has_value()) {
        return;
    }
    if (!result) {
        set_io_error(result.error(), PostgresErrorType::kRecv);
        return;
    }
    if (*result == 0) {
        m_state.client->set_closed(true);
        set_error(PostgresError(PostgresErrorType::kConnectionClosed,
                               "Connection closed during PostgreSQL query"));
        return;
    }
    if (auto consumed = detail::consume_read_bytes(*m_state.client, *result); !consumed) {
        set_error(std::move(consumed.error()));
        return;
    }
    auto parsed = parse_from_ring_buffer();
    if (!parsed) {
        set_error(std::move(parsed.error()));
    }
}

template<RingBufferBackendStrategy Strategy>
void PostgresQueryAwaitable<Strategy>::Machine::on_write(
    std::expected<size_t, galay::kernel::IOError> result)
{
    if (m_state.result.has_value()) {
        return;
    }
    if (!result) {
        set_io_error(result.error(), PostgresErrorType::kSend);
        return;
    }
    if (*result == 0) {
        set_error(PostgresError(PostgresErrorType::kSend,
                               "PostgreSQL query send returned zero bytes"));
        return;
    }
    m_state.sent += *result;
}

template<RingBufferBackendStrategy Strategy>
typename PostgresPrepareAwaitable<Strategy>::PrepareResult
PostgresPrepareAwaitable<Strategy>::PrepareResult::clone() const
{
    PrepareResult copy;
    copy.statement_name = statement_name;
    copy.parameter_types = parameter_types;
    copy.fields.reserve(fields.size());
    for (const auto& field : fields) {
        copy.fields.push_back(field.clone());
    }
    return copy;
}

template<RingBufferBackendStrategy Strategy>
PostgresPrepareAwaitable<Strategy>::PostgresPrepareAwaitable(
    AsyncPostgresClient<Strategy>& client,
    std::string_view name,
    std::string_view sql,
    std::span<const uint32_t> parameter_types)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  client.socket().controller(),
                  Machine(SharedState(client, name, sql, parameter_types)))
                  .build())
{
}

template<RingBufferBackendStrategy Strategy>
bool PostgresPrepareAwaitable<Strategy>::is_invalid() const
{
    return m_inner.machine().is_invalid();
}

template<RingBufferBackendStrategy Strategy>
PostgresPrepareAwaitable<Strategy>::SharedState::SharedState(
    AsyncPostgresClient<Strategy>& client_in,
    std::string_view name,
    std::string_view sql,
    std::span<const uint32_t> parameter_types)
    : client(&client_in)
{
    prepare_result.statement_name.assign(name);
    if (client->is_closed()) {
        result = std::unexpected(PostgresError(PostgresErrorType::kConnectionClosed,
                                               "PostgreSQL connection is closed"));
        phase = Phase::Invalid;
        return;
    }

    std::string parse = client->encoder().encode_parse(name, sql, parameter_types);
    std::string describe = client->encoder().encode_describe_statement(name);
    std::string sync = client->encoder().encode_sync();
    if (parse.empty() || describe.empty() || sync.empty()) {
        result = std::unexpected(PostgresError(PostgresErrorType::kInvalidParam,
                                               "Invalid PostgreSQL prepared statement"));
        phase = Phase::Invalid;
        return;
    }
    parse += describe;
    parse += sync;
    encoded_cmd = std::move(parse);
    if (auto enc = detail::encrypt_outbound(*client, encoded_cmd); !enc) {
        result = std::unexpected(std::move(enc.error()));
        phase = Phase::Invalid;
    }
}

template<RingBufferBackendStrategy Strategy>
PostgresPrepareAwaitable<Strategy>::Machine::Machine(SharedState state)
    : m_state(std::move(state))
{
}

template<RingBufferBackendStrategy Strategy>
void PostgresPrepareAwaitable<Strategy>::Machine::set_error(PostgresError error) noexcept
{
    m_state.client->erase_prepared_fields(m_state.prepare_result.statement_name);
    if (detail::invalidates_connection(error)) {
        m_state.client->set_closed(true);
    }
    m_state.result = std::unexpected(std::move(error));
    m_state.phase = Phase::Invalid;
}

template<RingBufferBackendStrategy Strategy>
void PostgresPrepareAwaitable<Strategy>::Machine::set_io_error(
    const galay::kernel::IOError& error,
    PostgresErrorType fallback) noexcept
{
    if (detail::invalidates_connection(error)) {
        m_state.client->set_closed(true);
    }
    set_error(detail::map_io_error(error, fallback));
}

template<RingBufferBackendStrategy Strategy>
bool PostgresPrepareAwaitable<Strategy>::Machine::prepare_read_window()
{
    PostgresError error(PostgresErrorType::kInternal);
    if (!detail::prepare_read_window(*m_state.client,
                                   m_state.read_iovecs,
                                   m_state.read_iov_count,
                                   error)) {
        set_error(std::move(error));
        return false;
    }
    return true;
}

template<RingBufferBackendStrategy Strategy>
std::expected<bool, PostgresError>
PostgresPrepareAwaitable<Strategy>::Machine::parse_from_ring_buffer()
{
    while (true) {
        auto message_result = detail::peek_message(*m_state.client, m_state.client->parse_scratch());
        if (!message_result) {
            return std::unexpected(message_result.error());
        }
        if (!message_result->has_value()) {
            return false;
        }
        const protocol::MessageView message = **message_result;
        switch (message.type) {
        case protocol::kMsgParseComplete:
            if (!m_state.client->parser().parse_parse_complete(message.payload,
                                                              message.payload_len)) {
                return std::unexpected(detail::protocol_error("Malformed ParseComplete"));
            }
            break;
        case protocol::kMsgParameterDescription: {
            auto parameters = m_state.client->parser().parse_parameter_description(
                message.payload, message.payload_len);
            if (!parameters) {
                return std::unexpected(detail::protocol_error(
                    "Malformed ParameterDescription"));
            }
            m_state.prepare_result.parameter_types = std::move(*parameters);
            break;
        }
        case protocol::kMsgRowDescription: {
            auto fields = m_state.client->parser().parse_row_description(message.payload,
                                                                       message.payload_len);
            if (!fields) {
                return std::unexpected(detail::protocol_error(
                    "Malformed prepared RowDescription"));
            }
            detail::append_fields(m_state.prepare_result.fields, std::move(*fields));
            break;
        }
        case protocol::kMsgNoData:
        case protocol::kMsgNoticeResponse:
            break;
        case protocol::kMsgParameterStatus: {
            auto common = detail::consume_common_message(*m_state.client, message);
            if (!common) {
                return std::unexpected(common.error());
            }
            break;
        }
        case protocol::kMsgErrorResponse: {
            auto fields = m_state.client->parser().parse_error_response(message.payload,
                                                                      message.payload_len);
            if (!fields) {
                return std::unexpected(detail::protocol_error("Malformed ErrorResponse"));
            }
            if (!m_state.pending_error.has_value()) {
                m_state.pending_error = detail::server_error(
                    std::move(*fields), PostgresErrorType::kPreparedStmt);
            }
            break;
        }
        case protocol::kMsgReadyForQuery: {
            auto ready = m_state.client->parser().parse_ready_for_query(message.payload,
                                                                     message.payload_len);
            if (!ready) {
                return std::unexpected(detail::protocol_error("Malformed ReadyForQuery"));
            }
            m_state.client->ring_buffer().consume(message.consumed);
            m_state.client->set_transaction_status(ready->transaction_status);
            m_state.phase = Phase::Done;
            if (m_state.pending_error.has_value()) {
                m_state.client->erase_prepared_fields(m_state.prepare_result.statement_name);
                m_state.result = std::unexpected(std::move(*m_state.pending_error));
            } else {
                m_state.client->cache_prepared_fields(
                    m_state.prepare_result.statement_name, m_state.prepare_result.fields);
                m_state.result = std::optional<PrepareResult>(
                    std::move(m_state.prepare_result));
            }
            return true;
        }
        default:
            return std::unexpected(detail::protocol_error(
                "Unexpected PostgreSQL prepare response message"));
        }
        m_state.client->ring_buffer().consume(message.consumed);
    }
}

template<RingBufferBackendStrategy Strategy>
galay::kernel::MachineAction<typename PostgresPrepareAwaitable<Strategy>::Result>
PostgresPrepareAwaitable<Strategy>::Machine::advance()
{
    using Action = galay::kernel::MachineAction<result_type>;
    if (m_state.result.has_value()) {
        return Action::complete(std::move(*m_state.result));
    }
    switch (m_state.phase) {
    case Phase::Invalid:
        set_error(PostgresError(PostgresErrorType::kInternal,
                               "PostgreSQL prepare machine entered invalid state"));
        return Action::complete(std::move(*m_state.result));
    case Phase::SendCommand:
        if (m_state.sent >= m_state.encoded_cmd.size()) {
            m_state.phase = Phase::Receiving;
            return Action::continue_();
        }
        return Action::wait_write(m_state.encoded_cmd.data() + m_state.sent,
                                 m_state.encoded_cmd.size() - m_state.sent);
    case Phase::Receiving: {
        auto parsed = detail::parse_and_drain_tls(
            *m_state.client, [this] { return parse_from_ring_buffer(); });
        if (!parsed) {
            set_error(std::move(parsed.error()));
            return Action::complete(std::move(*m_state.result));
        }
        if (*parsed) {
            return Action::continue_();
        }
        if (!prepare_read_window()) {
            return Action::complete(std::move(*m_state.result));
        }
        return Action::wait_readv(m_state.read_iovecs.data(), m_state.read_iov_count);
    }
    case Phase::Done:
        return Action::complete(std::move(*m_state.result));
    }
    set_error(PostgresError(PostgresErrorType::kInternal,
                           "Unknown PostgreSQL prepare machine state"));
    return Action::complete(std::move(*m_state.result));
}

template<RingBufferBackendStrategy Strategy>
void PostgresPrepareAwaitable<Strategy>::Machine::on_read(
    std::expected<size_t, galay::kernel::IOError> result)
{
    if (m_state.result.has_value()) return;
    if (!result) {
        set_io_error(result.error(), PostgresErrorType::kRecv);
    } else if (*result == 0) {
        m_state.client->set_closed(true);
        set_error(PostgresError(PostgresErrorType::kConnectionClosed,
                               "Connection closed during PostgreSQL prepare"));
    } else {
        if (auto consumed = detail::consume_read_bytes(*m_state.client, *result); !consumed) {
            set_error(std::move(consumed.error()));
            return;
        }
        auto parsed = parse_from_ring_buffer();
        if (!parsed) set_error(std::move(parsed.error()));
    }
}

template<RingBufferBackendStrategy Strategy>
void PostgresPrepareAwaitable<Strategy>::Machine::on_write(
    std::expected<size_t, galay::kernel::IOError> result)
{
    if (m_state.result.has_value()) return;
    if (!result) {
        set_io_error(result.error(), PostgresErrorType::kSend);
    } else if (*result == 0) {
        set_error(PostgresError(PostgresErrorType::kSend,
                               "PostgreSQL prepare send returned zero bytes"));
    } else {
        m_state.sent += *result;
    }
}

template<RingBufferBackendStrategy Strategy>
PostgresExecuteAwaitable<Strategy>::PostgresExecuteAwaitable(
    AsyncPostgresClient<Strategy>& client,
    std::string_view name,
    std::span<const std::optional<std::string_view>> params,
    PostgresRowViewCallback row_view_callback)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  client.socket().controller(),
                  Machine(SharedState(client, name, params, std::move(row_view_callback))))
                  .build())
{
}

template<RingBufferBackendStrategy Strategy>
bool PostgresExecuteAwaitable<Strategy>::is_invalid() const
{
    return m_inner.machine().is_invalid();
}

template<RingBufferBackendStrategy Strategy>
PostgresExecuteAwaitable<Strategy>::SharedState::SharedState(
    AsyncPostgresClient<Strategy>& client_in,
    std::string_view name,
    std::span<const std::optional<std::string_view>> params,
    PostgresRowViewCallback row_view_callback_in)
    : client(&client_in)
    , row_view_callback(std::move(row_view_callback_in))
{
    if (client->is_closed()) {
        result = std::unexpected(PostgresError(PostgresErrorType::kConnectionClosed,
                                               "PostgreSQL connection is closed"));
        phase = Phase::Invalid;
        return;
    }

    if (const auto* cached_fields = client->find_prepared_fields(name); cached_fields != nullptr) {
        encoded_cmd = client->encoder().encode_bind_execute_sync(name, params);
        for (const auto& field : *cached_fields) {
            result_set.add_field(field.clone());
        }
    } else {
        encoded_cmd = client->encoder().encode_bind_describe_execute_sync(name, params);
    }
    if (encoded_cmd.empty()) {
        result = std::unexpected(PostgresError(PostgresErrorType::kInvalidParam,
                                               "Invalid PostgreSQL prepared execution"));
        phase = Phase::Invalid;
        return;
    }
    if (auto enc = detail::encrypt_outbound(*client, encoded_cmd); !enc) {
        result = std::unexpected(std::move(enc.error()));
        phase = Phase::Invalid;
        return;
    }
    if (!row_view_callback && client->async_config().result_row_reserve_hint != 0) {
        result_set.reserve_rows(client->async_config().result_row_reserve_hint);
    }
}

template<RingBufferBackendStrategy Strategy>
PostgresExecuteAwaitable<Strategy>::Machine::Machine(SharedState state)
    : m_state(std::move(state))
{
}

template<RingBufferBackendStrategy Strategy>
void PostgresExecuteAwaitable<Strategy>::Machine::set_error(PostgresError error) noexcept
{
    if (detail::invalidates_connection(error)) {
        m_state.client->set_closed(true);
    }
    m_state.result = std::unexpected(std::move(error));
    m_state.phase = Phase::Invalid;
}

template<RingBufferBackendStrategy Strategy>
void PostgresExecuteAwaitable<Strategy>::Machine::set_io_error(
    const galay::kernel::IOError& error,
    PostgresErrorType fallback) noexcept
{
    if (detail::invalidates_connection(error)) {
        m_state.client->set_closed(true);
    }
    set_error(detail::map_io_error(error, fallback));
}

template<RingBufferBackendStrategy Strategy>
bool PostgresExecuteAwaitable<Strategy>::Machine::prepare_read_window()
{
    PostgresError error(PostgresErrorType::kInternal);
    if (!detail::prepare_read_window(*m_state.client,
                                   m_state.read_iovecs,
                                   m_state.read_iov_count,
                                   error)) {
        set_error(std::move(error));
        return false;
    }
    return true;
}

template<RingBufferBackendStrategy Strategy>
std::expected<bool, PostgresError>
PostgresExecuteAwaitable<Strategy>::Machine::parse_from_ring_buffer()
{
    while (true) {
        auto message_result = detail::peek_message(*m_state.client, m_state.client->parse_scratch());
        if (!message_result) return std::unexpected(message_result.error());
        if (!message_result->has_value()) return false;
        const protocol::MessageView message = **message_result;

        switch (message.type) {
        case protocol::kMsgBindComplete:
            if (!m_state.client->parser().parse_bind_complete(message.payload,
                                                             message.payload_len)) {
                return std::unexpected(detail::protocol_error("Malformed BindComplete"));
            }
            break;
        case protocol::kMsgRowDescription: {
            auto fields = m_state.client->parser().parse_row_description(message.payload,
                                                                       message.payload_len);
            if (!fields) return std::unexpected(detail::protocol_error("Malformed RowDescription"));
            detail::append_fields(m_state.result_set, std::move(*fields));
            break;
        }
        case protocol::kMsgDataRow: {
            if (m_state.row_view_callback) {
                auto& row_view = m_state.client->row_view_scratch();
                auto parsed = m_state.client->parser().parse_data_row_view_into(
                    message.payload, message.payload_len, row_view);
                if (!parsed || (m_state.result_set.field_count() != 0 &&
                                row_view.size() != m_state.result_set.field_count())) {
                    return std::unexpected(detail::protocol_error("Malformed DataRow"));
                }
                m_state.row_view_callback(std::span<const std::optional<std::string_view>>(row_view));
            } else {
                auto row = m_state.client->parser().parse_data_row(message.payload,
                                                                 message.payload_len);
                if (!row || (m_state.result_set.field_count() != 0 &&
                             row->size() != m_state.result_set.field_count())) {
                    return std::unexpected(detail::protocol_error("Malformed DataRow"));
                }
                m_state.result_set.add_row(std::move(*row));
            }
            break;
        }
        case protocol::kMsgCommandComplete: {
            auto complete = m_state.client->parser().parse_command_complete(message.payload,
                                                                          message.payload_len);
            if (!complete) return std::unexpected(detail::protocol_error("Malformed CommandComplete"));
            m_state.result_set.set_command_tag(std::move(complete->tag));
            m_state.result_set.set_affected_rows(complete->affected_rows);
            break;
        }
        case protocol::kMsgNoData:
        case protocol::kMsgPortalSuspended:
        case protocol::kMsgNoticeResponse:
            break;
        case protocol::kMsgParameterStatus: {
            auto common = detail::consume_common_message(*m_state.client, message);
            if (!common) return std::unexpected(common.error());
            break;
        }
        case protocol::kMsgErrorResponse: {
            auto fields = m_state.client->parser().parse_error_response(message.payload,
                                                                      message.payload_len);
            if (!fields) return std::unexpected(detail::protocol_error("Malformed ErrorResponse"));
            if (!m_state.pending_error.has_value()) {
                m_state.pending_error = detail::server_error(
                    std::move(*fields), PostgresErrorType::kPreparedStmt);
            }
            break;
        }
        case protocol::kMsgReadyForQuery: {
            auto ready = m_state.client->parser().parse_ready_for_query(message.payload,
                                                                     message.payload_len);
            if (!ready) return std::unexpected(detail::protocol_error("Malformed ReadyForQuery"));
            m_state.client->ring_buffer().consume(message.consumed);
            m_state.client->set_transaction_status(ready->transaction_status);
            m_state.phase = Phase::Done;
            if (m_state.pending_error.has_value()) {
                m_state.result = std::unexpected(std::move(*m_state.pending_error));
            } else {
                m_state.result = std::optional<PostgresResultSet>(
                    std::move(m_state.result_set));
            }
            return true;
        }
        default:
            return std::unexpected(detail::protocol_error(
                "Unexpected PostgreSQL execute response message"));
        }
        m_state.client->ring_buffer().consume(message.consumed);
    }
}

template<RingBufferBackendStrategy Strategy>
galay::kernel::MachineAction<typename PostgresExecuteAwaitable<Strategy>::Result>
PostgresExecuteAwaitable<Strategy>::Machine::advance()
{
    using Action = galay::kernel::MachineAction<result_type>;
    if (m_state.result.has_value()) return Action::complete(std::move(*m_state.result));
    switch (m_state.phase) {
    case Phase::Invalid:
        set_error(PostgresError(PostgresErrorType::kInternal,
                               "PostgreSQL execute machine entered invalid state"));
        return Action::complete(std::move(*m_state.result));
    case Phase::SendCommand:
        if (m_state.sent >= m_state.encoded_cmd.size()) {
            m_state.phase = Phase::Receiving;
            return Action::continue_();
        }
        return Action::wait_write(m_state.encoded_cmd.data() + m_state.sent,
                                 m_state.encoded_cmd.size() - m_state.sent);
    case Phase::Receiving: {
        auto parsed = detail::parse_and_drain_tls(
            *m_state.client, [this] { return parse_from_ring_buffer(); });
        if (!parsed) {
            set_error(std::move(parsed.error()));
            return Action::complete(std::move(*m_state.result));
        }
        if (*parsed) return Action::continue_();
        if (!prepare_read_window()) return Action::complete(std::move(*m_state.result));
        return Action::wait_readv(m_state.read_iovecs.data(), m_state.read_iov_count);
    }
    case Phase::Done:
        return Action::complete(std::move(*m_state.result));
    }
    set_error(PostgresError(PostgresErrorType::kInternal,
                           "Unknown PostgreSQL execute machine state"));
    return Action::complete(std::move(*m_state.result));
}

template<RingBufferBackendStrategy Strategy>
void PostgresExecuteAwaitable<Strategy>::Machine::on_read(
    std::expected<size_t, galay::kernel::IOError> result)
{
    if (m_state.result.has_value()) return;
    if (!result) set_io_error(result.error(), PostgresErrorType::kRecv);
    else if (*result == 0) {
        m_state.client->set_closed(true);
        set_error(PostgresError(PostgresErrorType::kConnectionClosed,
                               "Connection closed during PostgreSQL execute"));
    } else {
        if (auto consumed = detail::consume_read_bytes(*m_state.client, *result); !consumed) {
            set_error(std::move(consumed.error()));
            return;
        }
        auto parsed = parse_from_ring_buffer();
        if (!parsed) set_error(std::move(parsed.error()));
    }
}

template<RingBufferBackendStrategy Strategy>
void PostgresExecuteAwaitable<Strategy>::Machine::on_write(
    std::expected<size_t, galay::kernel::IOError> result)
{
    if (m_state.result.has_value()) return;
    if (!result) set_io_error(result.error(), PostgresErrorType::kSend);
    else if (*result == 0) {
        set_error(PostgresError(PostgresErrorType::kSend,
                               "PostgreSQL execute send returned zero bytes"));
    } else m_state.sent += *result;
}

template<RingBufferBackendStrategy Strategy>
PostgresPipelineAwaitable<Strategy>::PostgresPipelineAwaitable(
    AsyncPostgresClient<Strategy>& client,
    std::span<const protocol::PostgresCommandView> commands)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  client.socket().controller(),
                  Machine(SharedState(client, commands)))
                  .build())
{
}

template<RingBufferBackendStrategy Strategy>
bool PostgresPipelineAwaitable<Strategy>::is_invalid() const
{
    return m_inner.machine().is_invalid();
}

template<RingBufferBackendStrategy Strategy>
PostgresPipelineAwaitable<Strategy>::SharedState::SharedState(
    AsyncPostgresClient<Strategy>& client_in,
    std::span<const protocol::PostgresCommandView> commands)
    : client(&client_in)
{
    if (commands.empty()) {
        phase = Phase::Done;
        result = std::optional<std::vector<PostgresResultSet>>(
            std::vector<PostgresResultSet>{});
        return;
    }
    if (client->is_closed()) {
        phase = Phase::Invalid;
        result = std::unexpected(PostgresError(PostgresErrorType::kConnectionClosed,
                                               "PostgreSQL connection is closed"));
        return;
    }
    size_t bytes = 0;
    for (const auto& command : commands) {
        if (command.encoded.empty()) {
            phase = Phase::Invalid;
            result = std::unexpected(PostgresError(PostgresErrorType::kInvalidParam,
                                                   "Pipeline contains an empty command"));
            return;
        }
        bytes += command.encoded.size();
        if (command.kind == protocol::PostgresCommandKind::Query ||
            command.kind == protocol::PostgresCommandKind::Sync) {
            ++expected_ready;
        }
    }
    if (expected_ready == 0) {
        phase = Phase::Invalid;
        result = std::unexpected(PostgresError(
            PostgresErrorType::kInvalidParam,
            "PostgreSQL pipeline must contain Query or Sync boundaries"));
        return;
    }
    encoded_commands.reserve(bytes);
    for (const auto& command : commands) {
        encoded_commands.append(command.encoded);
    }
    if (auto enc = detail::encrypt_outbound(*client, encoded_commands); !enc) {
        result = std::unexpected(std::move(enc.error()));
        phase = Phase::Invalid;
        return;
    }
    results.reserve(expected_ready);
    if (client->async_config().result_row_reserve_hint != 0) {
        current_result.reserve_rows(client->async_config().result_row_reserve_hint);
    }
}

template<RingBufferBackendStrategy Strategy>
PostgresPipelineAwaitable<Strategy>::Machine::Machine(SharedState state)
    : m_state(std::move(state))
{
}

template<RingBufferBackendStrategy Strategy>
void PostgresPipelineAwaitable<Strategy>::Machine::set_error(PostgresError error) noexcept
{
    if (detail::invalidates_connection(error)) {
        m_state.client->set_closed(true);
    }
    m_state.result = std::unexpected(std::move(error));
    m_state.phase = Phase::Invalid;
}

template<RingBufferBackendStrategy Strategy>
void PostgresPipelineAwaitable<Strategy>::Machine::set_io_error(
    const galay::kernel::IOError& error,
    PostgresErrorType fallback) noexcept
{
    if (detail::invalidates_connection(error)) {
        m_state.client->set_closed(true);
    }
    set_error(detail::map_io_error(error, fallback));
}

template<RingBufferBackendStrategy Strategy>
bool PostgresPipelineAwaitable<Strategy>::Machine::prepare_read_window()
{
    PostgresError error(PostgresErrorType::kInternal);
    if (!detail::prepare_read_window(*m_state.client,
                                   m_state.read_iovecs,
                                   m_state.read_iov_count,
                                   error)) {
        set_error(std::move(error));
        return false;
    }
    return true;
}

template<RingBufferBackendStrategy Strategy>
std::expected<bool, PostgresError>
PostgresPipelineAwaitable<Strategy>::Machine::parse_from_ring_buffer()
{
    while (m_state.completed_ready < m_state.expected_ready) {
        auto message_result = detail::peek_message(*m_state.client, m_state.client->parse_scratch());
        if (!message_result) return std::unexpected(message_result.error());
        if (!message_result->has_value()) return false;
        const protocol::MessageView message = **message_result;

        switch (message.type) {
        case protocol::kMsgRowDescription: {
            auto fields = m_state.client->parser().parse_row_description(message.payload,
                                                                       message.payload_len);
            if (!fields) return std::unexpected(detail::protocol_error("Malformed RowDescription"));
            detail::append_fields(m_state.current_result, std::move(*fields));
            break;
        }
        case protocol::kMsgDataRow: {
            auto row = m_state.client->parser().parse_data_row(message.payload,
                                                             message.payload_len);
            if (!row || (m_state.current_result.field_count() != 0 &&
                         row->size() != m_state.current_result.field_count())) {
                return std::unexpected(detail::protocol_error("Malformed DataRow"));
            }
            m_state.current_result.add_row(std::move(*row));
            break;
        }
        case protocol::kMsgCommandComplete: {
            auto complete = m_state.client->parser().parse_command_complete(message.payload,
                                                                          message.payload_len);
            if (!complete) return std::unexpected(detail::protocol_error("Malformed CommandComplete"));
            m_state.current_result.set_command_tag(std::move(complete->tag));
            m_state.current_result.set_affected_rows(complete->affected_rows);
            break;
        }
        case protocol::kMsgParseComplete:
        case protocol::kMsgBindComplete:
        case protocol::kMsgNoData:
        case protocol::kMsgPortalSuspended:
        case protocol::kMsgCloseComplete:
        case protocol::kMsgEmptyQueryResponse:
        case protocol::kMsgNoticeResponse:
            break;
        case protocol::kMsgParameterStatus: {
            auto common = detail::consume_common_message(*m_state.client, message);
            if (!common) return std::unexpected(common.error());
            break;
        }
        case protocol::kMsgErrorResponse: {
            auto fields = m_state.client->parser().parse_error_response(message.payload,
                                                                      message.payload_len);
            if (!fields) return std::unexpected(detail::protocol_error("Malformed ErrorResponse"));
            if (!m_state.first_error.has_value()) {
                m_state.first_error = detail::server_error(std::move(*fields));
            }
            break;
        }
        case protocol::kMsgReadyForQuery: {
            auto ready = m_state.client->parser().parse_ready_for_query(message.payload,
                                                                     message.payload_len);
            if (!ready) return std::unexpected(detail::protocol_error("Malformed ReadyForQuery"));
            m_state.client->set_transaction_status(ready->transaction_status);
            m_state.client->ring_buffer().consume(message.consumed);
            m_state.results.push_back(std::move(m_state.current_result));
            ++m_state.completed_ready;
            if (m_state.completed_ready >= m_state.expected_ready) {
                m_state.phase = Phase::Done;
                if (m_state.first_error.has_value()) {
                    m_state.result = std::unexpected(std::move(*m_state.first_error));
                } else {
                    m_state.result = std::optional<std::vector<PostgresResultSet>>(
                        std::move(m_state.results));
                }
                return true;
            }
            m_state.current_result = PostgresResultSet{};
            if (m_state.client->async_config().result_row_reserve_hint != 0) {
                m_state.current_result.reserve_rows(
                    m_state.client->async_config().result_row_reserve_hint);
            }
            continue;
        }
        default:
            return std::unexpected(detail::protocol_error(
                "Unexpected PostgreSQL pipeline response message"));
        }
        m_state.client->ring_buffer().consume(message.consumed);
    }
    return true;
}

template<RingBufferBackendStrategy Strategy>
galay::kernel::MachineAction<typename PostgresPipelineAwaitable<Strategy>::Result>
PostgresPipelineAwaitable<Strategy>::Machine::advance()
{
    using Action = galay::kernel::MachineAction<result_type>;
    if (m_state.result.has_value()) return Action::complete(std::move(*m_state.result));
    switch (m_state.phase) {
    case Phase::Invalid:
        set_error(PostgresError(PostgresErrorType::kInternal,
                               "PostgreSQL pipeline machine entered invalid state"));
        return Action::complete(std::move(*m_state.result));
    case Phase::SendCommands:
        if (m_state.sent >= m_state.encoded_commands.size()) {
            m_state.phase = Phase::Receiving;
            return Action::continue_();
        }
        return Action::wait_write(m_state.encoded_commands.data() + m_state.sent,
                                 m_state.encoded_commands.size() - m_state.sent);
    case Phase::Receiving: {
        auto parsed = detail::parse_and_drain_tls(
            *m_state.client, [this] { return parse_from_ring_buffer(); });
        if (!parsed) {
            set_error(std::move(parsed.error()));
            return Action::complete(std::move(*m_state.result));
        }
        if (*parsed) return Action::continue_();
        if (!prepare_read_window()) return Action::complete(std::move(*m_state.result));
        return Action::wait_readv(m_state.read_iovecs.data(), m_state.read_iov_count);
    }
    case Phase::Done:
        return Action::complete(std::move(*m_state.result));
    }
    set_error(PostgresError(PostgresErrorType::kInternal,
                           "Unknown PostgreSQL pipeline machine state"));
    return Action::complete(std::move(*m_state.result));
}

template<RingBufferBackendStrategy Strategy>
void PostgresPipelineAwaitable<Strategy>::Machine::on_read(
    std::expected<size_t, galay::kernel::IOError> result)
{
    if (m_state.result.has_value()) return;
    if (!result) set_io_error(result.error(), PostgresErrorType::kRecv);
    else if (*result == 0) {
        m_state.client->set_closed(true);
        set_error(PostgresError(PostgresErrorType::kConnectionClosed,
                               "Connection closed during PostgreSQL pipeline"));
    } else {
        if (auto consumed = detail::consume_read_bytes(*m_state.client, *result); !consumed) {
            set_error(std::move(consumed.error()));
            return;
        }
        auto parsed = parse_from_ring_buffer();
        if (!parsed) set_error(std::move(parsed.error()));
    }
}

template<RingBufferBackendStrategy Strategy>
void PostgresPipelineAwaitable<Strategy>::Machine::on_write(
    std::expected<size_t, galay::kernel::IOError> result)
{
    if (m_state.result.has_value()) return;
    if (!result) set_io_error(result.error(), PostgresErrorType::kSend);
    else if (*result == 0) {
        set_error(PostgresError(PostgresErrorType::kSend,
                               "PostgreSQL pipeline send returned zero bytes"));
    } else m_state.sent += *result;
}

} // namespace galay::postgres::details

#endif // GALAY_POSTGRES_DETAILS_AWAITABLE_INL
