#ifndef GALAY_MYSQL_DETAILS_AWAITABLE_INL
#define GALAY_MYSQL_DETAILS_AWAITABLE_INL

#include "../base/mysql_log.h"
#include "../protoc/builder.h"
#include <array>
#include <concepts>
#include <sys/uio.h>
#include <utility>

#if defined(GALAY_SSL_FEATURE_ENABLED)
#include "../../galay-ssl/ssl/ssl_context.h"
#include "../../galay-ssl/ssl/ssl_engine.h"
#endif

namespace galay::mysql
{

template<RingBufferBackendStrategy Strategy>
struct AsyncMysqlClient<Strategy>::TlsState
{
#if defined(GALAY_SSL_FEATURE_ENABLED)
    galay::ssl::SslContext ctx{galay::ssl::SslMethod::TLS_Client};
    galay::ssl::SslEngine engine{&ctx};
    std::array<char, 16384> rx_cipher{};
    bool active = false;
    bool peer_closed = false;
    bool has_pending_plaintext = false;

    std::expected<void, MysqlError> drain_wbio(std::string& out)
    {
        char chunk[4096];
        while (engine.pending_encrypted_output() > 0) {
            auto extracted = engine.extract_encrypted_output(chunk, sizeof(chunk));
            if (!extracted) {
                return std::unexpected(MysqlError(MysqlErrorType::kSend,
                                                  "MySQL TLS extract failed: " + extracted.error().message()));
            }
            if (*extracted == 0) {
                break;
            }
            out.append(chunk, *extracted);
        }
        return {};
    }

    std::expected<void, MysqlError> encrypt_in_place(std::string& payload)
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
            if ((res == galay::ssl::SslIOResult::WantWrite || res == galay::ssl::SslIOResult::WantRead) &&
                written > 0) {
                offset += written;
                continue;
            }
            return std::unexpected(MysqlError(MysqlErrorType::kSend, "MySQL TLS write failed"));
        }
        if (auto drained = drain_wbio(cipher); !drained) {
            return drained;
        }
        payload = std::move(cipher);
        return {};
    }

    std::expected<void, MysqlError> feed_ciphertext(size_t n)
    {
        size_t fed = 0;
        while (fed < n) {
            auto r = engine.feed_encrypted_input(rx_cipher.data() + fed, n - fed);
            if (!r) {
                return std::unexpected(MysqlError(MysqlErrorType::kRecv,
                                                  "MySQL TLS feed failed: " + r.error().message()));
            }
            if (*r == 0) {
                return std::unexpected(MysqlError(MysqlErrorType::kRecv, "MySQL TLS feed returned zero"));
            }
            fed += *r;
        }
        return {};
    }

    std::expected<void, MysqlError> decrypt_into(RingBuffer<Strategy, std::dynamic_extent>& ring_buffer)
    {
        size_t total_produced = 0;
        while (true) {
            struct iovec iovecs[2];
            const size_t count = ring_buffer.get_write_iovecs(iovecs, 2);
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
                return std::unexpected(MysqlError(MysqlErrorType::kConnectionClosed,
                                                  "MySQL TLS peer closed connection"));
            }
            has_pending_plaintext = false;
            return std::unexpected(MysqlError(MysqlErrorType::kRecv, "MySQL TLS read failed"));
        }
    }
#else
    bool active = false;
    bool peer_closed = false;
    bool has_pending_plaintext = false;
#endif
};

namespace detail
{

inline bool invalidates_mysql_connection(const IOError& error) noexcept
{
    return !IOError::contains(error.code(), galay::kernel::kNotReady) &&
           !IOError::contains(error.code(), galay::kernel::kNotRunningOnIOScheduler);
}

inline bool invalidates_mysql_connection(const MysqlError& error) noexcept
{
    switch (error.type()) {
    case MysqlErrorType::kConnection:
    case MysqlErrorType::kAuth:
    case MysqlErrorType::kProtocol:
    case MysqlErrorType::kTimeout:
    case MysqlErrorType::kSend:
    case MysqlErrorType::kRecv:
    case MysqlErrorType::kConnectionClosed:
    case MysqlErrorType::kBufferOverflow:
        return true;
    default:
        return false;
    }
}

template<RingBufferBackendStrategy Strategy>
inline bool prepare_client_read_window(AsyncMysqlClient<Strategy>& client,
                                       std::array<struct iovec, 2>& iovecs,
                                       size_t& count,
                                       MysqlError& error)
{
#if defined(GALAY_SSL_FEATURE_ENABLED)
    if (auto* tls = client.tls_state(); tls != nullptr) {
        if (tls->active) {
            if (tls->peer_closed) {
                error = MysqlError(MysqlErrorType::kConnectionClosed,
                                   "MySQL TLS peer closed connection");
                return false;
            }
            if (client.ring_buffer().writable() == 0) {
                error = MysqlError(MysqlErrorType::kBufferOverflow,
                                   "MySQL TLS response exceeds receive buffer capacity");
                return false;
            }
        }
        iovecs[0].iov_base = tls->rx_cipher.data();
        iovecs[0].iov_len = tls->rx_cipher.size();
        count = 1;
        return true;
    }
#endif
    count = client.ring_buffer().get_write_iovecs(iovecs.data(), iovecs.size());
    if (count != 0) {
        return true;
    }
    error = MysqlError(MysqlErrorType::kBufferOverflow,
                       "MySQL response exceeds receive buffer capacity");
    return false;
}

template<RingBufferBackendStrategy Strategy, typename ParseFn>
inline std::expected<bool, MysqlError>
parse_and_drain_tls(AsyncMysqlClient<Strategy>& client, ParseFn&& parse_fn)
{
    while (true) {
        auto parsed = parse_fn();
        if (!parsed.has_value()) {
            return parsed;
        }
        if (parsed.value()) {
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
inline std::expected<void, MysqlError>
consume_client_read_bytes(AsyncMysqlClient<Strategy>& client, size_t n)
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
inline std::expected<void, MysqlError>
encrypt_client_outbound([[maybe_unused]] AsyncMysqlClient<Strategy>& client,
                        [[maybe_unused]] std::string& payload)
{
#if defined(GALAY_SSL_FEATURE_ENABLED)
    if (auto* tls = client.tls_state(); tls != nullptr && tls->active) {
        return tls->encrypt_in_place(payload);
    }
#endif
    return {};
}

template<typename Fn>
concept IoErrorCallback = std::invocable<Fn, const IOError&>;

template<typename Fn>
concept VoidCallback = std::invocable<Fn>;

template<typename Fn>
concept ParseErrorCallback = std::invocable<Fn, MysqlError>;

template<typename Fn>
concept ParseFn = requires(Fn&& fn) {
    { std::forward<Fn>(fn)() } -> std::same_as<std::expected<bool, MysqlError>>;
};

inline void sync_send_window(const std::string& payload, size_t sent, const char*& buffer, size_t& length)
{
    if (sent >= payload.size()) {
        buffer = nullptr;
        length = 0;
        return;
    }
    buffer = payload.data() + sent;
    length = payload.size() - sent;
}

template<typename OnIoError, typename OnZeroSend, typename OnDone>
requires IoErrorCallback<OnIoError> &&
         VoidCallback<OnZeroSend> &&
         VoidCallback<OnDone>
bool handle_send_result(std::expected<size_t, IOError>& io_result,
                      size_t& sent,
                      size_t total,
                      OnIoError&& on_io_error,
                      OnZeroSend&& on_zero_send,
                      OnDone&& on_done)
{
    if (!io_result.has_value()) {
        on_io_error(io_result.error());
        return true;
    }

    const size_t sent_once = io_result.value();
    if (sent_once == 0) {
        on_zero_send();
        return true;
    }

    sent += sent_once;
    if (sent >= total) {
        on_done();
        return true;
    }
    return false;
}

template<RingBufferBackendStrategy Strategy>
bool prepare_recv_window(RingBuffer<Strategy>& ring_buffer, std::vector<struct iovec>& iovecs)
{
    struct iovec raw_iovecs[2];
    const size_t count = ring_buffer.get_write_iovecs(raw_iovecs, 2);
    iovecs.assign(raw_iovecs, raw_iovecs + count);
    return !iovecs.empty();
}

template<typename ParseFnType, typename OnParseError>
requires ParseFn<ParseFnType> &&
         ParseErrorCallback<OnParseError>
bool parse_or_set_error(ParseFnType&& parse_fn, OnParseError&& on_parse_error)
{
    auto parsed = parse_fn();
    if (!parsed.has_value()) {
        on_parse_error(std::move(parsed.error()));
        return true;
    }
    return parsed.value();
}

template<typename BufferLike, typename OnIoError, typename OnClosed, typename ParseFnType, typename OnParseError>
requires IoErrorCallback<OnIoError> &&
         VoidCallback<OnClosed> &&
         ParseFn<ParseFnType> &&
         ParseErrorCallback<OnParseError>
bool handle_read_result(std::expected<size_t, IOError>& io_result,
                      BufferLike& ring_buffer,
                      OnIoError&& on_io_error,
                      OnClosed&& on_closed,
                      ParseFnType&& parse_fn,
                      OnParseError&& on_parse_error)
{
    if (!io_result.has_value()) {
        on_io_error(io_result.error());
        return true;
    }

    const size_t n = io_result.value();
    if (n == 0) {
        on_closed();
        return true;
    }

    ring_buffer.produce(n);
    return detail::parse_or_set_error(std::forward<ParseFnType>(parse_fn),
                                   std::forward<OnParseError>(on_parse_error));
}

MysqlError to_timeout_or_internal_error(const IOError& io_error)
{
    if (IOError::contains(io_error.code(), galay::kernel::kTimeout)) {
        return MysqlError(MysqlErrorType::kTimeout, io_error.message());
    }
    return MysqlError(MysqlErrorType::kInternal, io_error.message());
}

MysqlError map_awaitable_io_error(const IOError& io_error, MysqlErrorType fallback_type)
{
    if (IOError::contains(io_error.code(), galay::kernel::kTimeout)) {
        return MysqlError(MysqlErrorType::kTimeout, io_error.message());
    }
    if (IOError::contains(io_error.code(), galay::kernel::kDisconnectError)) {
        return MysqlError(MysqlErrorType::kConnectionClosed, io_error.message());
    }
    return MysqlError(fallback_type, io_error.message());
}

inline std::string_view linearize_read_iovecs(std::span<const struct iovec> iovecs, std::string& scratch)
{
    if (iovecs.size() == 1) {
        return std::string_view(static_cast<const char*>(iovecs[0].iov_base),
                                iovecs[0].iov_len);
    }
    scratch.clear();
    for (const auto& iov : iovecs) {
        scratch.append(static_cast<const char*>(iov.iov_base), iov.iov_len);
    }
    return std::string_view(scratch);
}

inline std::string build_single_command_packet(protocol::CommandType cmd,
                                            std::string_view payload,
                                            protocol::MysqlCommandKind kind)
{
    protocol::MysqlCommandBuilder builder;
    builder.reserve(1, protocol::MYSQL_PACKET_HEADER_SIZE + 1 + payload.size());
    builder.append_fast(cmd, payload, 0, kind);
    return std::move(builder.release().encoded);
}

inline std::string encode_raw_packet(std::string_view payload, uint8_t sequence_id)
{
    std::string packet;
    packet.reserve(protocol::MYSQL_PACKET_HEADER_SIZE + payload.size());
    const uint32_t payload_len = static_cast<uint32_t>(payload.size());
    packet.push_back(static_cast<char>(payload_len & 0xFF));
    packet.push_back(static_cast<char>((payload_len >> 8) & 0xFF));
    packet.push_back(static_cast<char>((payload_len >> 16) & 0xFF));
    packet.push_back(static_cast<char>(sequence_id));
    if (!payload.empty()) {
        packet.append(payload.data(), payload.size());
    }
    return packet;
}

#ifdef IOV_MAX
constexpr int kPipelineWritevMaxIov = IOV_MAX > 0 ? IOV_MAX : 1024;
#else
constexpr int kPipelineWritevMaxIov = 1024;
#endif

std::array<struct iovec, 1>& empty_iovecs()
{
    static std::array<struct iovec, 1> empty{};
    return empty;
}

}

namespace details
{

// ======================== MysqlConnectAwaitable<Strategy> ========================

template<RingBufferBackendStrategy Strategy>
MysqlConnectAwaitable<Strategy>::MysqlConnectAwaitable(AsyncMysqlClient<Strategy>& client, MysqlConfig config)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  client.socket().controller(),
                  Machine(SharedState(client, std::move(config))))
                  .build())
{
}

template<RingBufferBackendStrategy Strategy>
bool MysqlConnectAwaitable<Strategy>::is_invalid() const
{
    return m_inner.machine().is_invalid();
}

template<RingBufferBackendStrategy Strategy>
MysqlConnectAwaitable<Strategy>::SharedState::SharedState(AsyncMysqlClient<Strategy>& client, MysqlConfig config_in)
    : client(&client)
    , config(std::move(config_in))
    , host(IPType::IPV4, config.host, config.port)
{
    client.ring_buffer().clear();
    client.set_closed(true);
    if (config.host.empty() || config.port == 0 || !host.valid()) {
        result = std::unexpected(MysqlError(
            MysqlErrorType::kInvalidParam,
            "MySQL async connect requires a valid IPv4 address and port"));
        phase = Phase::Invalid;
        return;
    }
    auto nonblock_result = client.socket().option().handle_non_block();
    if (!nonblock_result) {
        result = std::unexpected(MysqlError(
            MysqlErrorType::kConnection,
            "Failed to set non-blocking before connect: " + nonblock_result.error().message()));
        phase = Phase::Invalid;
        return;
    }

    if (config.tcp_no_delay) {
        auto nodelay_result = client.socket().option().handle_tcp_no_delay();
        if (!nodelay_result) {
            result = std::unexpected(MysqlError(
                MysqlErrorType::kConnection,
                "Failed to set TCP_NODELAY before connect: " + nodelay_result.error().message()));
            phase = Phase::Invalid;
            return;
        }
    }
}

template<RingBufferBackendStrategy Strategy>
MysqlConnectAwaitable<Strategy>::Machine::Machine(SharedState state)
    : m_state(std::move(state))
{
}

template<RingBufferBackendStrategy Strategy>
void MysqlConnectAwaitable<Strategy>::Machine::set_error(MysqlError error) noexcept
{
    m_state.client->set_closed(true);
    m_state.result = std::unexpected(std::move(error));
    m_state.phase = Phase::Invalid;
}

template<RingBufferBackendStrategy Strategy>
void MysqlConnectAwaitable<Strategy>::Machine::set_connect_error(const IOError& io_error) noexcept
{
    set_error(detail::map_awaitable_io_error(io_error, MysqlErrorType::kConnection));
}

template<RingBufferBackendStrategy Strategy>
void MysqlConnectAwaitable<Strategy>::Machine::set_send_error(const IOError& io_error) noexcept
{
    set_error(detail::map_awaitable_io_error(io_error, MysqlErrorType::kSend));
}

template<RingBufferBackendStrategy Strategy>
void MysqlConnectAwaitable<Strategy>::Machine::set_recv_error(const std::string& phase, const IOError& io_error) noexcept
{
    MysqlError mapped = detail::map_awaitable_io_error(io_error, MysqlErrorType::kRecv);
    set_error(MysqlError(mapped.type(), mapped.message() + " during " + phase));
}

template<RingBufferBackendStrategy Strategy>
void MysqlConnectAwaitable<Strategy>::Machine::complete_success() noexcept
{
    m_state.client->set_closed(false);
    m_state.client->set_in_transaction(false);
    m_state.connected = true;
    m_state.phase = Phase::Done;
    m_state.result = std::optional<bool>(true);
    MYSQL_LOG_INFO("[client]", "MySQL connected successfully to {}:{}",
                 m_state.config.host,
                 m_state.config.port);
}

template<RingBufferBackendStrategy Strategy>
bool MysqlConnectAwaitable<Strategy>::Machine::prepare_read_window()
{
    MysqlError error(MysqlErrorType::kInternal, "");
    if (!detail::prepare_client_read_window(
            *m_state.client, m_state.read_iovecs, m_state.read_iov_count, error)) {
        set_error(std::move(error));
        return false;
    }
    return true;
}

template<RingBufferBackendStrategy Strategy>
galay::kernel::MachineAction<typename MysqlConnectAwaitable<Strategy>::Result>
MysqlConnectAwaitable<Strategy>::Machine::advance()
{
    if (m_state.result.has_value()) {
        return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
    }

    switch (m_state.phase) {
    case Phase::Invalid:
        set_error(MysqlError(MysqlErrorType::kInternal, "Connect machine entered invalid state"));
        return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
    case Phase::Connect:
        return galay::kernel::MachineAction<result_type>::wait_connect(m_state.host);
    case Phase::HandshakeRead: {
        auto parsed = parse_handshake_from_ring_buffer();
        if (!parsed.has_value()) {
            set_error(std::move(parsed.error()));
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
        }
        if (parsed.value()) {
            return galay::kernel::MachineAction<result_type>::continue_();
        }
        if (!prepare_read_window()) {
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
        }
        return galay::kernel::MachineAction<result_type>::wait_readv(
            m_state.read_iovecs.data(),
            m_state.read_iov_count);
    }
    case Phase::SslRequestWrite:
        if (m_state.sent >= m_state.auth_packet.size()) {
            m_state.sent = 0;
            m_state.auth_packet.clear();
            auto tls_init = m_state.client->init_tls(m_state.config);
            if (!tls_init) {
                set_error(std::move(tls_init.error()));
                return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
            }
            m_state.tls_handshake_want_read = false;
            m_state.phase = Phase::TlsHandshake;
            return galay::kernel::MachineAction<result_type>::continue_();
        }
        return galay::kernel::MachineAction<result_type>::wait_write(
            m_state.auth_packet.data() + m_state.sent,
            m_state.auth_packet.size() - m_state.sent);
    case Phase::TlsHandshake: {
        if (m_state.sent < m_state.auth_packet.size()) {
            return galay::kernel::MachineAction<result_type>::wait_write(
                m_state.auth_packet.data() + m_state.sent,
                m_state.auth_packet.size() - m_state.sent);
        }
        m_state.auth_packet.clear();
        m_state.sent = 0;
#if defined(GALAY_SSL_FEATURE_ENABLED)
        auto* tls = m_state.client->tls_state();
        if (tls == nullptr) {
            set_error(MysqlError(MysqlErrorType::kConnection, "MySQL TLS state missing"));
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
        }
        if (m_state.tls_handshake_want_read) {
            m_state.tls_handshake_want_read = false;
            if (!prepare_read_window()) {
                return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
            }
            return galay::kernel::MachineAction<result_type>::wait_readv(
                m_state.read_iovecs.data(),
                m_state.read_iov_count);
        }
        const auto hs = tls->engine.do_handshake();
        if (auto drained = tls->drain_wbio(m_state.auth_packet); !drained) {
            set_error(std::move(drained.error()));
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
        }
        if (hs == galay::ssl::SslIOResult::Success) {
            tls->active = true;
            if (auto dec = tls->decrypt_into(m_state.client->ring_buffer()); !dec) {
                set_error(std::move(dec.error()));
                return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
            }
            std::string encrypted_resp = std::move(m_state.pending_handshake_response);
            if (auto enc = tls->encrypt_in_place(encrypted_resp); !enc) {
                set_error(std::move(enc.error()));
                return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
            }
            m_state.auth_packet.append(encrypted_resp);
            m_state.sent = 0;
            m_state.phase = Phase::AuthWrite;
            return galay::kernel::MachineAction<result_type>::continue_();
        }
        if (hs == galay::ssl::SslIOResult::WantRead || hs == galay::ssl::SslIOResult::WantWrite) {
            if (!m_state.auth_packet.empty()) {
                m_state.tls_handshake_want_read = (hs == galay::ssl::SslIOResult::WantRead);
                return galay::kernel::MachineAction<result_type>::wait_write(
                    m_state.auth_packet.data(),
                    m_state.auth_packet.size());
            }
            if (!prepare_read_window()) {
                return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
            }
            return galay::kernel::MachineAction<result_type>::wait_readv(
                m_state.read_iovecs.data(),
                m_state.read_iov_count);
        }
        set_error(MysqlError(MysqlErrorType::kConnection, "MySQL TLS handshake failed"));
        return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
#else
        set_error(MysqlError(MysqlErrorType::kConnection,
                             "MySQL TLS requested but galay-ssl is not compiled"));
        return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
#endif
    }
    case Phase::AuthWrite:
        if (m_state.sent >= m_state.auth_packet.size()) {
            m_state.sent = 0;
            m_state.phase = Phase::AuthResultRead;
            return galay::kernel::MachineAction<result_type>::continue_();
        }
        return galay::kernel::MachineAction<result_type>::wait_write(
            m_state.auth_packet.data() + m_state.sent,
            m_state.auth_packet.size() - m_state.sent);
    case Phase::AuthResultRead: {
        auto parsed = detail::parse_and_drain_tls(
            *m_state.client, [this] { return parse_auth_result_from_ring_buffer(); });
        if (!parsed.has_value()) {
            set_error(std::move(parsed.error()));
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
        }
        if (parsed.value()) {
            return galay::kernel::MachineAction<result_type>::continue_();
        }
        if (!prepare_read_window()) {
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
        }
        return galay::kernel::MachineAction<result_type>::wait_readv(
            m_state.read_iovecs.data(),
            m_state.read_iov_count);
    }
    case Phase::Done:
        if (!m_state.result.has_value()) {
            complete_success();
        }
        return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
    }

    set_error(MysqlError(MysqlErrorType::kInternal, "Unknown connect machine state"));
    return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
}

template<RingBufferBackendStrategy Strategy>
void MysqlConnectAwaitable<Strategy>::Machine::on_connect(std::expected<void, IOError> result)
{
    if (m_state.result.has_value()) {
        return;
    }
    if (!result.has_value()) {
        set_connect_error(result.error());
        return;
    }

    auto nonblock_result = m_state.client->socket().option().handle_non_block();
    if (!nonblock_result) {
        set_error(MysqlError(MysqlErrorType::kConnection,
                            "Failed to keep non-blocking after connect: " +
                                nonblock_result.error().message()));
        return;
    }

    m_state.phase = Phase::HandshakeRead;
}

template<RingBufferBackendStrategy Strategy>
void MysqlConnectAwaitable<Strategy>::Machine::on_read(std::expected<size_t, IOError> result)
{
    if (m_state.result.has_value()) {
        return;
    }

    const char* phase_name = m_state.phase == Phase::HandshakeRead ? "handshake" : "auth";
    if (!result.has_value()) {
        set_recv_error(phase_name, result.error());
        return;
    }

    const size_t n = result.value();
    if (n == 0) {
        set_error(MysqlError(MysqlErrorType::kConnectionClosed,
                            std::string("Connection closed during ") + phase_name));
        return;
    }

#if defined(GALAY_SSL_FEATURE_ENABLED)
    if (m_state.phase == Phase::TlsHandshake) {
        auto* tls = m_state.client->tls_state();
        if (tls == nullptr) {
            set_error(MysqlError(MysqlErrorType::kConnection, "MySQL TLS state missing"));
            return;
        }
        if (auto fed = tls->feed_ciphertext(n); !fed) {
            set_error(std::move(fed.error()));
        }
        return;
    }
#endif

    if (auto consumed = detail::consume_client_read_bytes(*m_state.client, n); !consumed) {
        set_error(std::move(consumed.error()));
        return;
    }

    auto parsed = m_state.phase == Phase::HandshakeRead
        ? parse_handshake_from_ring_buffer()
        : parse_auth_result_from_ring_buffer();
    if (!parsed.has_value()) {
        set_error(std::move(parsed.error()));
    }
}

template<RingBufferBackendStrategy Strategy>
void MysqlConnectAwaitable<Strategy>::Machine::on_write(std::expected<size_t, IOError> result)
{
    if (m_state.result.has_value()) {
        return;
    }
    if (!result.has_value()) {
        set_send_error(result.error());
        return;
    }

    const size_t sent_once = result.value();
    if (sent_once == 0) {
        set_error(MysqlError(MysqlErrorType::kSend, "Send returned 0 bytes"));
        return;
    }

    m_state.sent += sent_once;
    if (m_state.phase == Phase::AuthWrite && m_state.sent >= m_state.auth_packet.size()) {
        m_state.sent = 0;
        m_state.phase = Phase::AuthResultRead;
    }
}

template<RingBufferBackendStrategy Strategy>
std::expected<bool, MysqlError> MysqlConnectAwaitable<Strategy>::Machine::parse_handshake_from_ring_buffer()
{
    struct iovec read_iovecs[2];
    const size_t read_iovecs_count = m_state.client->ring_buffer().get_read_iovecs(read_iovecs, 2);
    if (read_iovecs_count == 0) {
        return false;
    }

    auto linear = detail::linearize_read_iovecs(
        std::span<const struct iovec>(read_iovecs, read_iovecs_count),
        m_state.client->parse_scratch());
    const char* data = linear.data();
    size_t len = linear.size();

    size_t consumed = 0;
    auto pkt = m_state.client->parser().extract_packet(data, len, consumed);
    if (!pkt) {
        if (pkt.error() == protocol::ParseError::kIncomplete) {
            return false;
        }
        return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse handshake packet"));
    }

    if (static_cast<uint8_t>(pkt->payload[0]) == 0xFF) {
        auto err = m_state.client->parser().parse_err(
            pkt->payload,
            pkt->payload_len,
            protocol::CLIENT_PROTOCOL_41);
        m_state.client->ring_buffer().consume(consumed);
        if (err) {
            return std::unexpected(MysqlError(MysqlErrorType::kServer, err->error_code, err->error_message));
        }
        return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse handshake ERR packet"));
    }

    auto hs = m_state.client->parser().parse_handshake(pkt->payload, pkt->payload_len);
    m_state.client->ring_buffer().consume(consumed);
    if (!hs) {
        return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse handshake packet body"));
    }
    m_state.handshake = std::move(hs.value());
    m_state.auth_plugin_name = m_state.handshake.auth_plugin_name;
    m_state.auth_plugin_data = m_state.handshake.auth_plugin_data;

    protocol::HandshakeResponse41 resp;
    resp.capability_flags = protocol::CLIENT_PROTOCOL_41
        | protocol::CLIENT_SECURE_CONNECTION
        | protocol::CLIENT_PLUGIN_AUTH
        | protocol::CLIENT_TRANSACTIONS
        | protocol::CLIENT_MULTI_STATEMENTS
        | protocol::CLIENT_MULTI_RESULTS
        | protocol::CLIENT_PS_MULTI_RESULTS
        | protocol::CLIENT_PLUGIN_AUTH_LENENC_CLIENT_DATA;
    if (!m_state.config.database.empty()) {
        resp.capability_flags |= protocol::CLIENT_CONNECT_WITH_DB;
    }
    resp.capability_flags &= m_state.handshake.capability_flags;
    m_state.client->set_server_capabilities(resp.capability_flags);
    resp.character_set = protocol::CHARSET_UTF8MB4_GENERAL_CI;
    resp.username = m_state.config.username;
    resp.database = m_state.config.database;
    resp.auth_plugin_name = m_state.auth_plugin_name;

    auto initial_auth = protocol::AuthPlugin::auth_response_for_plugin(
        m_state.auth_plugin_name,
        m_state.config.password,
        m_state.auth_plugin_data);
    if (initial_auth) {
        resp.auth_response = std::move(initial_auth.value());
    } else {
        resp.auth_response = protocol::AuthPlugin::native_password_auth(
            m_state.config.password,
            m_state.handshake.auth_plugin_data);
        resp.auth_plugin_name = "mysql_native_password";
        m_state.auth_plugin_name = resp.auth_plugin_name;
    }

    m_state.auth_stage = AuthStage::InitialResponse;
    if (m_state.config.ssl_mode != MysqlSslMode::kDisable) {
        const bool server_supports_ssl = (m_state.handshake.capability_flags & protocol::CLIENT_SSL) != 0;
        if (server_supports_ssl) {
            if (m_state.client->ring_buffer().readable() != 0) {
                return std::unexpected(MysqlError(
                    MysqlErrorType::kProtocol,
                    "Unexpected plaintext bytes buffered before MySQL TLS handshake"));
            }
            resp.capability_flags |= protocol::CLIENT_SSL;
            m_state.client->set_server_capabilities(resp.capability_flags);
            m_state.pending_handshake_response =
                m_state.client->encoder().encode_handshake_response(resp, pkt->sequence_id + 2);
            m_state.auth_packet = m_state.client->encoder().encode_ssl_request(
                resp.capability_flags, resp.max_packet_size, resp.character_set, pkt->sequence_id + 1);
            m_state.sent = 0;
            m_state.phase = Phase::SslRequestWrite;
            return true;
        }
        if (m_state.config.ssl_mode != MysqlSslMode::kPrefer) {
            return std::unexpected(MysqlError(MysqlErrorType::kConnection,
                                              "MySQL server does not advertise CLIENT_SSL"));
        }
    }

    m_state.auth_packet =
        m_state.client->encoder().encode_handshake_response(resp, pkt->sequence_id + 1);
    m_state.sent = 0;
    m_state.phase = Phase::AuthWrite;
    return true;
}

template<RingBufferBackendStrategy Strategy>
std::expected<bool, MysqlError> MysqlConnectAwaitable<Strategy>::Machine::parse_auth_result_from_ring_buffer()
{
    while (true) {
        struct iovec read_iovecs[2];
        const size_t read_iovecs_count = m_state.client->ring_buffer().get_read_iovecs(read_iovecs, 2);
        if (read_iovecs_count == 0) {
            return false;
        }

        auto linear = detail::linearize_read_iovecs(
            std::span<const struct iovec>(read_iovecs, read_iovecs_count),
            m_state.client->parse_scratch());
        const char* data = linear.data();
        size_t len = linear.size();

        size_t consumed = 0;
        auto pkt = m_state.client->parser().extract_packet(data, len, consumed);
        if (!pkt) {
            if (pkt.error() == protocol::ParseError::kIncomplete) {
                return false;
            }
            return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse auth response packet"));
        }

        const uint8_t first_byte = static_cast<uint8_t>(pkt->payload[0]);
        m_state.client->ring_buffer().consume(consumed);

        if (m_state.auth_stage == AuthStage::AwaitPublicKey) {
            if (first_byte == 0xFF) {
                auto err = m_state.client->parser().parse_err(
                    pkt->payload,
                    pkt->payload_len,
                    m_state.client->server_capabilities());
                if (err) {
                    return std::unexpected(MysqlError(MysqlErrorType::kAuth, err->error_code, err->error_message));
                }
                return std::unexpected(MysqlError(MysqlErrorType::kAuth, "Public key request failed"));
            }

            std::string_view public_key(pkt->payload, pkt->payload_len);
            if (!public_key.empty() && static_cast<uint8_t>(public_key.front()) == 0x01) {
                public_key.remove_prefix(1);
            }

            auto encrypted = protocol::AuthPlugin::caching_sha2_full_auth(
                m_state.config.password,
                m_state.auth_plugin_data,
                public_key);
            if (!encrypted) {
                return std::unexpected(MysqlError(MysqlErrorType::kAuth, encrypted.error()));
            }

            m_state.auth_packet = detail::encode_raw_packet(*encrypted, pkt->sequence_id + 1);
            if (auto enc = detail::encrypt_client_outbound(*m_state.client, m_state.auth_packet); !enc) {
                return std::unexpected(std::move(enc.error()));
            }
            m_state.sent = 0;
            m_state.auth_stage = AuthStage::AwaitFinalResult;
            m_state.phase = Phase::AuthWrite;
            return true;
        }

        if (first_byte == 0x00) {
            auto ok = m_state.client->parser().parse_ok(
                pkt->payload,
                pkt->payload_len,
                m_state.client->server_capabilities());
            complete_success();
            if (ok) {
                m_state.client->update_status_flags(ok->status_flags);
            }
            return true;
        }

        if (first_byte == 0xFF) {
            auto err = m_state.client->parser().parse_err(
                pkt->payload,
                pkt->payload_len,
                m_state.client->server_capabilities());
            if (err) {
                return std::unexpected(MysqlError(MysqlErrorType::kAuth, err->error_code, err->error_message));
            }
            return std::unexpected(MysqlError(MysqlErrorType::kAuth, "Authentication failed"));
        }

        if (first_byte == 0x01) {
            if (pkt->payload_len == 2 && static_cast<uint8_t>(pkt->payload[1]) == 0x03) {
                m_state.auth_stage = AuthStage::AwaitFastAuthResult;
                continue;
            }
            if (pkt->payload_len == 2 &&
                static_cast<uint8_t>(pkt->payload[1]) == 0x04 &&
                m_state.auth_plugin_name == "caching_sha2_password") {
                if (m_state.client->is_tls_active()) {
                    // TLS 通道下 caching_sha2_password 完整认证直接发送 null-terminated 明文密码
                    std::string plain_pw = m_state.config.password;
                    plain_pw.push_back('\0');
                    m_state.auth_packet = detail::encode_raw_packet(plain_pw, pkt->sequence_id + 1);
                    if (auto enc = detail::encrypt_client_outbound(*m_state.client, m_state.auth_packet); !enc) {
                        return std::unexpected(std::move(enc.error()));
                    }
                    m_state.sent = 0;
                    m_state.auth_stage = AuthStage::AwaitFinalResult;
                    m_state.phase = Phase::AuthWrite;
                    return true;
                }
                static const std::string kPublicKeyRequest(1, '\x02');
                m_state.auth_packet = detail::encode_raw_packet(kPublicKeyRequest, pkt->sequence_id + 1);
                m_state.sent = 0;
                m_state.auth_stage = AuthStage::AwaitPublicKey;
                m_state.phase = Phase::AuthWrite;
                return true;
            }
            return std::unexpected(MysqlError(
                MysqlErrorType::kAuth,
                "Full authentication not supported, use mysql_native_password"));
        }

        if (first_byte == 0xFE) {
            auto auth_switch = m_state.client->parser().parse_auth_switch_request(
                pkt->payload,
                pkt->payload_len);
            if (!auth_switch) {
                return std::unexpected(MysqlError(MysqlErrorType::kAuth, "Failed to parse auth switch request"));
            }

            m_state.auth_plugin_name = std::move(auth_switch->auth_plugin_name);
            m_state.auth_plugin_data = std::move(auth_switch->auth_plugin_data);
            auto switched_auth = protocol::AuthPlugin::auth_response_for_plugin(
                m_state.auth_plugin_name,
                m_state.config.password,
                m_state.auth_plugin_data);
            if (!switched_auth) {
                return std::unexpected(MysqlError(MysqlErrorType::kAuth, switched_auth.error()));
            }

            m_state.auth_packet = detail::encode_raw_packet(*switched_auth, pkt->sequence_id + 1);
            if (auto enc = detail::encrypt_client_outbound(*m_state.client, m_state.auth_packet); !enc) {
                return std::unexpected(std::move(enc.error()));
            }
            m_state.sent = 0;
            m_state.auth_stage = AuthStage::AwaitFinalResult;
            m_state.phase = Phase::AuthWrite;
            return true;
        }

        return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Unexpected auth response packet"));
    }
}

// ======================== MysqlQueryAwaitable<Strategy> ========================

template<RingBufferBackendStrategy Strategy>
MysqlQueryAwaitable<Strategy>::MysqlQueryAwaitable(
    AsyncMysqlClient<Strategy>& client,
    std::string_view sql,
    MysqlRowViewCallback row_view_callback)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  client.socket().controller(),
                  Machine(SharedState(client, sql, std::move(row_view_callback))))
                  .build())
{
}

template<RingBufferBackendStrategy Strategy>
MysqlQueryAwaitable<Strategy>::MysqlQueryAwaitable(
    AsyncMysqlClient<Strategy>& client,
    EncodedCommandTag tag,
    std::string encoded_cmd,
    bool expect_response)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  client.socket().controller(),
                  Machine(SharedState(client, tag, std::move(encoded_cmd), expect_response)))
                  .build())
{
}

template<RingBufferBackendStrategy Strategy>
MysqlQueryAwaitable<Strategy> MysqlQueryAwaitable<Strategy>::from_encoded(
    AsyncMysqlClient<Strategy>& client,
    std::string encoded_cmd,
    bool expect_response)
{
    return MysqlQueryAwaitable<Strategy>(client, EncodedCommandTag{}, std::move(encoded_cmd), expect_response);
}

template<RingBufferBackendStrategy Strategy>
bool MysqlQueryAwaitable<Strategy>::is_invalid() const
{
    return m_inner.machine().is_invalid();
}

template<RingBufferBackendStrategy Strategy>
MysqlQueryAwaitable<Strategy>::SharedState::SharedState(
    AsyncMysqlClient<Strategy>& client,
    std::string_view sql,
    MysqlRowViewCallback row_view_callback_in)
    : client(&client)
    , encoded_cmd(detail::build_single_command_packet(protocol::CommandType::COM_QUERY,
                                                   sql,
                                                   protocol::MysqlCommandKind::Query))
    , row_view_callback(std::move(row_view_callback_in))
{
    if (client.is_closed()) {
        result = std::unexpected(MysqlError(MysqlErrorType::kConnectionClosed,
                                            "MySQL connection is closed"));
        phase = Phase::Invalid;
        return;
    }
    if (encoded_cmd.empty()) {
        result = std::unexpected(MysqlError(MysqlErrorType::kInvalidParam,
                                            "MySQL query exceeds single-packet limit"));
        phase = Phase::Invalid;
        return;
    }
    if (auto enc = detail::encrypt_client_outbound(client, encoded_cmd); !enc) {
        if (detail::invalidates_mysql_connection(enc.error())) {
            client.set_closed(true);
        }
        result = std::unexpected(std::move(enc.error()));
        phase = Phase::Invalid;
        return;
    }

    if (!row_view_callback && client.async_config().result_row_reserve_hint > 0) {
        result_set.reserve_rows(client.async_config().result_row_reserve_hint);
    }
}

template<RingBufferBackendStrategy Strategy>
MysqlQueryAwaitable<Strategy>::SharedState::SharedState(
    AsyncMysqlClient<Strategy>& client,
    EncodedCommandTag,
    std::string encoded_cmd_in,
    bool expect_response_in)
    : client(&client)
    , encoded_cmd(std::move(encoded_cmd_in))
    , expect_response(expect_response_in)
{
    if (client.is_closed()) {
        result = std::unexpected(MysqlError(MysqlErrorType::kConnectionClosed,
                                            "MySQL connection is closed"));
        phase = Phase::Invalid;
        return;
    }
    if (encoded_cmd.empty()) {
        result = std::unexpected(MysqlError(MysqlErrorType::kInvalidParam,
                                            "Empty encoded MySQL command"));
        phase = Phase::Invalid;
        return;
    }
    if (auto enc = detail::encrypt_client_outbound(client, encoded_cmd); !enc) {
        if (detail::invalidates_mysql_connection(enc.error())) {
            client.set_closed(true);
        }
        result = std::unexpected(std::move(enc.error()));
        phase = Phase::Invalid;
    }
}

template<RingBufferBackendStrategy Strategy>
MysqlQueryAwaitable<Strategy>::Machine::Machine(SharedState state)
    : m_state(std::move(state))
{
}

template<RingBufferBackendStrategy Strategy>
void MysqlQueryAwaitable<Strategy>::Machine::set_error(MysqlError error) noexcept
{
    if (detail::invalidates_mysql_connection(error)) {
        m_state.client->set_closed(true);
    }
    m_state.result = std::unexpected(std::move(error));
    m_state.phase = Phase::Invalid;
}

template<RingBufferBackendStrategy Strategy>
void MysqlQueryAwaitable<Strategy>::Machine::set_send_error(const IOError& io_error) noexcept
{
    MYSQL_LOG_DEBUG("[client]", "send query failed: {}", io_error.message());
    if (detail::invalidates_mysql_connection(io_error)) {
        m_state.client->set_closed(true);
    }
    set_error(detail::map_awaitable_io_error(io_error, MysqlErrorType::kSend));
}

template<RingBufferBackendStrategy Strategy>
void MysqlQueryAwaitable<Strategy>::Machine::set_recv_error(const IOError& io_error) noexcept
{
    MYSQL_LOG_DEBUG("[client]", "recv query failed: {}", io_error.message());
    if (detail::invalidates_mysql_connection(io_error)) {
        m_state.client->set_closed(true);
    }
    set_error(detail::map_awaitable_io_error(io_error, MysqlErrorType::kRecv));
}

template<RingBufferBackendStrategy Strategy>
bool MysqlQueryAwaitable<Strategy>::Machine::prepare_read_window()
{
    MysqlError error(MysqlErrorType::kInternal, "");
    if (!detail::prepare_client_read_window(
            *m_state.client, m_state.read_iovecs, m_state.read_iov_count, error)) {
        set_error(std::move(error));
        return false;
    }
    return true;
}

template<RingBufferBackendStrategy Strategy>
galay::kernel::MachineAction<typename MysqlQueryAwaitable<Strategy>::Result>
MysqlQueryAwaitable<Strategy>::Machine::advance()
{
    if (m_state.result.has_value()) {
        return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
    }

    switch (m_state.phase) {
    case Phase::Invalid:
        set_error(MysqlError(MysqlErrorType::kInternal, "Query machine entered invalid state"));
        return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
    case Phase::SendCommand:
        if (m_state.sent >= m_state.encoded_cmd.size()) {
            if (!m_state.expect_response) {
                m_state.phase = Phase::Done;
                return galay::kernel::MachineAction<result_type>::continue_();
            }
            m_state.client->ring_buffer().clear();
            m_state.phase = Phase::ReceivingHeader;
            return galay::kernel::MachineAction<result_type>::continue_();
        }
        return galay::kernel::MachineAction<result_type>::wait_write(
            m_state.encoded_cmd.data() + m_state.sent,
            m_state.encoded_cmd.size() - m_state.sent);
    case Phase::ReceivingHeader:
    case Phase::ReceivingColumns:
    case Phase::ReceivingColumnEof:
    case Phase::ReceivingRows: {
        auto parsed = detail::parse_and_drain_tls(
            *m_state.client, [this] { return try_parse_from_ring_buffer(); });
        if (!parsed.has_value()) {
            set_error(std::move(parsed.error()));
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
        }
        if (parsed.value()) {
            return galay::kernel::MachineAction<result_type>::continue_();
        }
        if (!prepare_read_window()) {
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
        }
        return galay::kernel::MachineAction<result_type>::wait_readv(
            m_state.read_iovecs.data(),
            m_state.read_iov_count);
    }
    case Phase::Done:
        if (!m_state.result.has_value()) {
            m_state.result = std::optional<MysqlResultSet>(std::move(m_state.result_set));
        }
        return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
    }

    set_error(MysqlError(MysqlErrorType::kInternal, "Unknown query machine state"));
    return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
}

template<RingBufferBackendStrategy Strategy>
void MysqlQueryAwaitable<Strategy>::Machine::on_read(std::expected<size_t, IOError> result)
{
    if (m_state.result.has_value()) {
        return;
    }
    if (!result.has_value()) {
        set_recv_error(result.error());
        return;
    }
    if (result.value() == 0) {
        set_error(MysqlError(MysqlErrorType::kConnectionClosed, "Connection closed"));
        return;
    }
    if (auto consumed = detail::consume_client_read_bytes(*m_state.client, result.value()); !consumed) {
        set_error(std::move(consumed.error()));
    }
}

template<RingBufferBackendStrategy Strategy>
void MysqlQueryAwaitable<Strategy>::Machine::on_write(std::expected<size_t, IOError> result)
{
    if (m_state.result.has_value()) {
        return;
    }
    if (!result.has_value()) {
        set_send_error(result.error());
        return;
    }
    if (result.value() == 0) {
        set_error(MysqlError(MysqlErrorType::kSend, "Send returned 0 bytes"));
        return;
    }
    m_state.sent += result.value();
    if (m_state.sent >= m_state.encoded_cmd.size()) {
        if (!m_state.expect_response) {
            m_state.phase = Phase::Done;
        } else {
            m_state.client->ring_buffer().clear();
            m_state.phase = Phase::ReceivingHeader;
        }
    }
}

template<RingBufferBackendStrategy Strategy>
std::expected<bool, MysqlError> MysqlQueryAwaitable<Strategy>::Machine::try_parse_from_ring_buffer()
{
    while (true) {
        struct iovec read_iovecs[2];
        const size_t read_iovecs_count = m_state.client->ring_buffer().get_read_iovecs(read_iovecs, 2);
        if (read_iovecs_count == 0) {
            return false;
        }

        auto linear = detail::linearize_read_iovecs(
            std::span<const struct iovec>(read_iovecs, read_iovecs_count),
            m_state.client->parse_scratch());
        const char* data = linear.data();
        size_t len = linear.size();

        size_t consumed = 0;
        auto pkt = m_state.client->parser().extract_packet(data, len, consumed);
        if (!pkt) {
            if (pkt.error() == protocol::ParseError::kIncomplete) {
                return false;
            }
            return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Parse query packet failed"));
        }

        const uint8_t first_byte = static_cast<uint8_t>(pkt->payload[0]);
        const uint32_t caps = m_state.client->server_capabilities();

        if (m_state.phase == Phase::ReceivingHeader) {
            if (first_byte == 0xFF) {
                auto err = m_state.client->parser().parse_err(pkt->payload, pkt->payload_len, caps);
                m_state.client->ring_buffer().consume(consumed);
                if (err) {
                    return std::unexpected(MysqlError(MysqlErrorType::kServer, err->error_code, err->error_message));
                }
                return std::unexpected(MysqlError(MysqlErrorType::kQuery, "Query failed"));
            }

            if (first_byte == 0x00) {
                auto ok = m_state.client->parser().parse_ok(pkt->payload, pkt->payload_len, caps);
                m_state.client->ring_buffer().consume(consumed);
                if (!ok) {
                    return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse OK packet"));
                }
                m_state.result_set.set_affected_rows(ok->affected_rows);
                m_state.result_set.set_last_insert_id(ok->last_insert_id);
                m_state.result_set.set_warnings(ok->warnings);
                m_state.result_set.set_status_flags(ok->status_flags);
                m_state.result_set.set_info(ok->info);
                m_state.client->update_status_flags(ok->status_flags);
                m_state.phase = Phase::Done;
                return true;
            }

            size_t int_consumed = 0;
            auto col_count = protocol::read_len_enc_int(pkt->payload, pkt->payload_len, int_consumed);
            if (!col_count) {
                m_state.client->ring_buffer().consume(consumed);
                return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse column count"));
            }

            m_state.column_count = col_count.value();
            m_state.columns_received = 0;
            m_state.result_set.reserve_fields(static_cast<size_t>(m_state.column_count));
            m_state.client->ring_buffer().consume(consumed);
            m_state.phase = Phase::ReceivingColumns;
            continue;
        }

        if (m_state.phase == Phase::ReceivingColumns) {
            auto col = m_state.client->parser().parse_column_definition(pkt->payload, pkt->payload_len);
            m_state.client->ring_buffer().consume(consumed);
            if (!col) {
                return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse column definition"));
            }

            MysqlField field(col->name,
                             static_cast<MysqlFieldType>(col->column_type),
                             col->flags,
                             col->column_length,
                             col->decimals);
            field.set_catalog(col->catalog);
            field.set_schema(col->schema);
            field.set_table(col->table);
            field.set_org_table(col->org_table);
            field.set_org_name(col->org_name);
            field.set_character_set(col->character_set);
            m_state.result_set.add_field(std::move(field));

            ++m_state.columns_received;
            if (m_state.columns_received >= m_state.column_count) {
                m_state.phase = (caps & protocol::CLIENT_DEPRECATE_EOF)
                    ? Phase::ReceivingRows
                    : Phase::ReceivingColumnEof;
            }
            continue;
        }

        if (m_state.phase == Phase::ReceivingColumnEof) {
            m_state.client->ring_buffer().consume(consumed);
            m_state.phase = Phase::ReceivingRows;
            continue;
        }

        if (m_state.phase == Phase::ReceivingRows) {
            if (first_byte == 0xFE && pkt->payload_len < 0xFFFFFF) {
                if (caps & protocol::CLIENT_DEPRECATE_EOF) {
                    auto ok = m_state.client->parser().parse_ok(pkt->payload, pkt->payload_len, caps);
                    if (ok) {
                        m_state.result_set.set_warnings(ok->warnings);
                        m_state.result_set.set_status_flags(ok->status_flags);
                        m_state.client->update_status_flags(ok->status_flags);
                    }
                } else {
                    auto eof = m_state.client->parser().parse_eof(pkt->payload, pkt->payload_len);
                    if (eof) {
                        m_state.result_set.set_warnings(eof->warnings);
                        m_state.result_set.set_status_flags(eof->status_flags);
                        m_state.client->update_status_flags(eof->status_flags);
                    }
                }
                m_state.client->ring_buffer().consume(consumed);
                m_state.phase = Phase::Done;
                return true;
            }

            if (first_byte == 0xFF) {
                auto err = m_state.client->parser().parse_err(pkt->payload, pkt->payload_len, caps);
                m_state.client->ring_buffer().consume(consumed);
                if (err) {
                    return std::unexpected(MysqlError(MysqlErrorType::kServer, err->error_code, err->error_message));
                }
                return std::unexpected(MysqlError(MysqlErrorType::kQuery, "Error during row fetch"));
            }

            if (m_state.row_view_callback) {
                auto row_view = m_state.client->parser().parse_text_row_view(
                    pkt->payload,
                    pkt->payload_len,
                    m_state.column_count);
                if (!row_view) {
                    m_state.client->ring_buffer().consume(consumed);
                    return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse text row"));
                }
                // Invoke callback while pkt->payload in ring_buffer is still live, then consume.
                m_state.row_view_callback(std::span<const std::optional<std::string_view>>(*row_view));
                m_state.client->ring_buffer().consume(consumed);
                continue;
            }
            auto row = m_state.client->parser().parse_text_row(
                pkt->payload,
                pkt->payload_len,
                m_state.column_count);
            m_state.client->ring_buffer().consume(consumed);
            if (!row) {
                return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse text row"));
            }
            m_state.result_set.add_row(MysqlRow(std::move(row.value())));
            continue;
        }

        return std::unexpected(MysqlError(MysqlErrorType::kInternal, "Invalid query parser state"));
    }
}

// ======================== MysqlPrepareAwaitable<Strategy> ========================

template<RingBufferBackendStrategy Strategy>
MysqlPrepareAwaitable<Strategy>::MysqlPrepareAwaitable(AsyncMysqlClient<Strategy>& client, std::string_view sql)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  client.socket().controller(),
                  Machine(SharedState(client, sql)))
                  .build())
{
}

template<RingBufferBackendStrategy Strategy>
bool MysqlPrepareAwaitable<Strategy>::is_invalid() const
{
    return m_inner.machine().is_invalid();
}

template<RingBufferBackendStrategy Strategy>
MysqlPrepareAwaitable<Strategy>::SharedState::SharedState(AsyncMysqlClient<Strategy>& client, std::string_view sql)
    : client(&client)
    , encoded_cmd(detail::build_single_command_packet(protocol::CommandType::COM_STMT_PREPARE,
                                                   sql,
                                                   protocol::MysqlCommandKind::StmtPrepare))
{
    if (client.is_closed()) {
        result = std::unexpected(MysqlError(MysqlErrorType::kConnectionClosed,
                                            "MySQL connection is closed"));
        phase = Phase::Invalid;
        return;
    }
    if (encoded_cmd.empty()) {
        result = std::unexpected(MysqlError(MysqlErrorType::kInvalidParam,
                                            "MySQL prepare exceeds single-packet limit"));
        phase = Phase::Invalid;
        return;
    }
    if (auto enc = detail::encrypt_client_outbound(client, encoded_cmd); !enc) {
        if (detail::invalidates_mysql_connection(enc.error())) {
            client.set_closed(true);
        }
        result = std::unexpected(std::move(enc.error()));
        phase = Phase::Invalid;
    }
}

template<RingBufferBackendStrategy Strategy>
MysqlPrepareAwaitable<Strategy>::Machine::Machine(SharedState state)
    : m_state(std::move(state))
{
}

template<RingBufferBackendStrategy Strategy>
void MysqlPrepareAwaitable<Strategy>::Machine::set_error(MysqlError error) noexcept
{
    if (detail::invalidates_mysql_connection(error)) {
        m_state.client->set_closed(true);
    }
    m_state.result = std::unexpected(std::move(error));
    m_state.phase = Phase::Invalid;
}

template<RingBufferBackendStrategy Strategy>
void MysqlPrepareAwaitable<Strategy>::Machine::set_send_error(const IOError& io_error) noexcept
{
    if (detail::invalidates_mysql_connection(io_error)) {
        m_state.client->set_closed(true);
    }
    set_error(detail::map_awaitable_io_error(io_error, MysqlErrorType::kSend));
}

template<RingBufferBackendStrategy Strategy>
void MysqlPrepareAwaitable<Strategy>::Machine::set_recv_error(const IOError& io_error) noexcept
{
    if (detail::invalidates_mysql_connection(io_error)) {
        m_state.client->set_closed(true);
    }
    set_error(detail::map_awaitable_io_error(io_error, MysqlErrorType::kRecv));
}

template<RingBufferBackendStrategy Strategy>
bool MysqlPrepareAwaitable<Strategy>::Machine::prepare_read_window()
{
    MysqlError error(MysqlErrorType::kInternal, "");
    if (!detail::prepare_client_read_window(
            *m_state.client, m_state.read_iovecs, m_state.read_iov_count, error)) {
        set_error(std::move(error));
        return false;
    }
    return true;
}

template<RingBufferBackendStrategy Strategy>
galay::kernel::MachineAction<typename MysqlPrepareAwaitable<Strategy>::Result>
MysqlPrepareAwaitable<Strategy>::Machine::advance()
{
    if (m_state.result.has_value()) {
        return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
    }

    switch (m_state.phase) {
    case Phase::Invalid:
        set_error(MysqlError(MysqlErrorType::kInternal, "Prepare machine entered invalid state"));
        return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
    case Phase::SendCommand:
        if (m_state.sent >= m_state.encoded_cmd.size()) {
            m_state.client->ring_buffer().clear();
            m_state.phase = Phase::ReceivingPrepareOk;
            return galay::kernel::MachineAction<result_type>::continue_();
        }
        return galay::kernel::MachineAction<result_type>::wait_write(
            m_state.encoded_cmd.data() + m_state.sent,
            m_state.encoded_cmd.size() - m_state.sent);
    case Phase::ReceivingPrepareOk:
    case Phase::ReceivingParamDefs:
    case Phase::ReceivingParamEof:
    case Phase::ReceivingColumnDefs:
    case Phase::ReceivingColumnEof: {
        auto parsed = detail::parse_and_drain_tls(
            *m_state.client, [this] { return try_parse_from_ring_buffer(); });
        if (!parsed.has_value()) {
            set_error(std::move(parsed.error()));
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
        }
        if (parsed.value()) {
            return galay::kernel::MachineAction<result_type>::continue_();
        }
        if (!prepare_read_window()) {
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
        }
        return galay::kernel::MachineAction<result_type>::wait_readv(
            m_state.read_iovecs.data(),
            m_state.read_iov_count);
    }
    case Phase::Done:
        if (!m_state.result.has_value()) {
            m_state.result = std::optional<PrepareResult>(std::move(m_state.prepare_result));
        }
        return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
    }

    set_error(MysqlError(MysqlErrorType::kInternal, "Unknown prepare machine state"));
    return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
}

template<RingBufferBackendStrategy Strategy>
void MysqlPrepareAwaitable<Strategy>::Machine::on_read(std::expected<size_t, IOError> result)
{
    if (m_state.result.has_value()) {
        return;
    }
    if (!result.has_value()) {
        set_recv_error(result.error());
        return;
    }
    if (result.value() == 0) {
        set_error(MysqlError(MysqlErrorType::kConnectionClosed, "Connection closed"));
        return;
    }
    if (auto consumed = detail::consume_client_read_bytes(*m_state.client, result.value()); !consumed) {
        set_error(std::move(consumed.error()));
    }
}

template<RingBufferBackendStrategy Strategy>
void MysqlPrepareAwaitable<Strategy>::Machine::on_write(std::expected<size_t, IOError> result)
{
    if (m_state.result.has_value()) {
        return;
    }
    if (!result.has_value()) {
        set_send_error(result.error());
        return;
    }
    if (result.value() == 0) {
        set_error(MysqlError(MysqlErrorType::kSend, "Send returned 0 bytes"));
        return;
    }
    m_state.sent += result.value();
    if (m_state.sent >= m_state.encoded_cmd.size()) {
        m_state.client->ring_buffer().clear();
        m_state.phase = Phase::ReceivingPrepareOk;
    }
}

template<RingBufferBackendStrategy Strategy>
std::expected<bool, MysqlError> MysqlPrepareAwaitable<Strategy>::Machine::try_parse_from_ring_buffer()
{
    while (true) {
        struct iovec read_iovecs[2];
        const size_t read_iovecs_count = m_state.client->ring_buffer().get_read_iovecs(read_iovecs, 2);
        if (read_iovecs_count == 0) {
            return false;
        }

        auto linear = detail::linearize_read_iovecs(
            std::span<const struct iovec>(read_iovecs, read_iovecs_count),
            m_state.client->parse_scratch());
        const char* data = linear.data();
        size_t len = linear.size();

        size_t consumed = 0;
        auto pkt = m_state.client->parser().extract_packet(data, len, consumed);
        if (!pkt) {
            if (pkt.error() == protocol::ParseError::kIncomplete) {
                return false;
            }
            return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Parse prepare packet failed"));
        }

        const uint8_t first_byte = static_cast<uint8_t>(pkt->payload[0]);
        const uint32_t caps = m_state.client->server_capabilities();

        if (m_state.phase == Phase::ReceivingPrepareOk) {
            if (first_byte == 0xFF) {
                auto err = m_state.client->parser().parse_err(pkt->payload, pkt->payload_len, caps);
                m_state.client->ring_buffer().consume(consumed);
                if (err) {
                    return std::unexpected(MysqlError(MysqlErrorType::kPreparedStmt, err->error_code, err->error_message));
                }
                return std::unexpected(MysqlError(MysqlErrorType::kPreparedStmt, "Prepare failed"));
            }

            auto ok = m_state.client->parser().parse_stmt_prepare_ok(pkt->payload, pkt->payload_len);
            m_state.client->ring_buffer().consume(consumed);
            if (!ok) {
                return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse COM_STMT_PREPARE OK"));
            }

            m_state.prepare_result.statement_id = ok->statement_id;
            m_state.prepare_result.num_params = ok->num_params;
            m_state.prepare_result.num_columns = ok->num_columns;
            m_state.prepare_result.param_fields.reserve(m_state.prepare_result.num_params);
            m_state.prepare_result.column_fields.reserve(m_state.prepare_result.num_columns);
            m_state.params_received = 0;
            m_state.columns_received = 0;

            if (ok->num_params > 0) {
                m_state.phase = Phase::ReceivingParamDefs;
                continue;
            }
            if (ok->num_columns > 0) {
                m_state.phase = Phase::ReceivingColumnDefs;
                continue;
            }
            m_state.phase = Phase::Done;
            return true;
        }

        if (m_state.phase == Phase::ReceivingParamDefs) {
            auto col = m_state.client->parser().parse_column_definition(pkt->payload, pkt->payload_len);
            m_state.client->ring_buffer().consume(consumed);
            if (!col) {
                return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Parse parameter definition failed"));
            }

            MysqlField field(col->name,
                             static_cast<MysqlFieldType>(col->column_type),
                             col->flags,
                             col->column_length,
                             col->decimals);
            m_state.prepare_result.param_fields.push_back(std::move(field));
            ++m_state.params_received;
            if (m_state.params_received >= m_state.prepare_result.num_params) {
                m_state.phase = Phase::ReceivingParamEof;
            }
            continue;
        }

        if (m_state.phase == Phase::ReceivingParamEof) {
            m_state.client->ring_buffer().consume(consumed);
            if (m_state.prepare_result.num_columns > 0) {
                m_state.phase = Phase::ReceivingColumnDefs;
                continue;
            }
            m_state.phase = Phase::Done;
            return true;
        }

        if (m_state.phase == Phase::ReceivingColumnDefs) {
            auto col = m_state.client->parser().parse_column_definition(pkt->payload, pkt->payload_len);
            m_state.client->ring_buffer().consume(consumed);
            if (!col) {
                return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Parse column definition failed"));
            }

            MysqlField field(col->name,
                             static_cast<MysqlFieldType>(col->column_type),
                             col->flags,
                             col->column_length,
                             col->decimals);
            m_state.prepare_result.column_fields.push_back(std::move(field));
            ++m_state.columns_received;
            if (m_state.columns_received >= m_state.prepare_result.num_columns) {
                m_state.phase = Phase::ReceivingColumnEof;
            }
            continue;
        }

        if (m_state.phase == Phase::ReceivingColumnEof) {
            m_state.client->ring_buffer().consume(consumed);
            m_state.phase = Phase::Done;
            return true;
        }

        return std::unexpected(MysqlError(MysqlErrorType::kInternal, "Invalid prepare parser state"));
    }
}

// ======================== MysqlStmtExecuteAwaitable<Strategy> ========================

template<RingBufferBackendStrategy Strategy>
MysqlStmtExecuteAwaitable<Strategy>::MysqlStmtExecuteAwaitable(AsyncMysqlClient<Strategy>& client, std::string encoded_cmd)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  client.socket().controller(),
                  Machine(SharedState(client, std::move(encoded_cmd))))
                  .build())
{
}

template<RingBufferBackendStrategy Strategy>
bool MysqlStmtExecuteAwaitable<Strategy>::is_invalid() const
{
    return m_inner.machine().is_invalid();
}

template<RingBufferBackendStrategy Strategy>
MysqlStmtExecuteAwaitable<Strategy>::SharedState::SharedState(AsyncMysqlClient<Strategy>& client, std::string encoded_cmd_in)
    : client(&client)
    , encoded_cmd(std::move(encoded_cmd_in))
{
    if (client.is_closed()) {
        result = std::unexpected(MysqlError(MysqlErrorType::kConnectionClosed,
                                            "MySQL connection is closed"));
        phase = Phase::Invalid;
        return;
    }
    if (encoded_cmd.empty()) {
        result = std::unexpected(MysqlError(MysqlErrorType::kInvalidParam,
                                            "MySQL statement execute exceeds single-packet limit"));
        phase = Phase::Invalid;
        return;
    }
    if (auto enc = detail::encrypt_client_outbound(client, encoded_cmd); !enc) {
        if (detail::invalidates_mysql_connection(enc.error())) {
            client.set_closed(true);
        }
        result = std::unexpected(std::move(enc.error()));
        phase = Phase::Invalid;
        return;
    }

    if (client.async_config().result_row_reserve_hint > 0) {
        result_set.reserve_rows(client.async_config().result_row_reserve_hint);
    }
}

template<RingBufferBackendStrategy Strategy>
MysqlStmtExecuteAwaitable<Strategy>::Machine::Machine(SharedState state)
    : m_state(std::move(state))
{
}

template<RingBufferBackendStrategy Strategy>
void MysqlStmtExecuteAwaitable<Strategy>::Machine::set_error(MysqlError error) noexcept
{
    if (detail::invalidates_mysql_connection(error)) {
        m_state.client->set_closed(true);
    }
    m_state.result = std::unexpected(std::move(error));
    m_state.phase = Phase::Invalid;
}

template<RingBufferBackendStrategy Strategy>
void MysqlStmtExecuteAwaitable<Strategy>::Machine::set_send_error(const IOError& io_error) noexcept
{
    if (detail::invalidates_mysql_connection(io_error)) {
        m_state.client->set_closed(true);
    }
    set_error(detail::map_awaitable_io_error(io_error, MysqlErrorType::kSend));
}

template<RingBufferBackendStrategy Strategy>
void MysqlStmtExecuteAwaitable<Strategy>::Machine::set_recv_error(const IOError& io_error) noexcept
{
    if (detail::invalidates_mysql_connection(io_error)) {
        m_state.client->set_closed(true);
    }
    set_error(detail::map_awaitable_io_error(io_error, MysqlErrorType::kRecv));
}

template<RingBufferBackendStrategy Strategy>
bool MysqlStmtExecuteAwaitable<Strategy>::Machine::prepare_read_window()
{
    MysqlError error(MysqlErrorType::kInternal, "");
    if (!detail::prepare_client_read_window(
            *m_state.client, m_state.read_iovecs, m_state.read_iov_count, error)) {
        set_error(std::move(error));
        return false;
    }
    return true;
}

template<RingBufferBackendStrategy Strategy>
galay::kernel::MachineAction<typename MysqlStmtExecuteAwaitable<Strategy>::Result>
MysqlStmtExecuteAwaitable<Strategy>::Machine::advance()
{
    if (m_state.result.has_value()) {
        return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
    }

    switch (m_state.phase) {
    case Phase::Invalid:
        set_error(MysqlError(MysqlErrorType::kInternal, "StmtExecute machine entered invalid state"));
        return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
    case Phase::SendCommand:
        if (m_state.sent >= m_state.encoded_cmd.size()) {
            m_state.client->ring_buffer().clear();
            m_state.phase = Phase::ReceivingHeader;
            return galay::kernel::MachineAction<result_type>::continue_();
        }
        return galay::kernel::MachineAction<result_type>::wait_write(
            m_state.encoded_cmd.data() + m_state.sent,
            m_state.encoded_cmd.size() - m_state.sent);
    case Phase::ReceivingHeader:
    case Phase::ReceivingColumns:
    case Phase::ReceivingColumnEof:
    case Phase::ReceivingRows: {
        auto parsed = detail::parse_and_drain_tls(
            *m_state.client, [this] { return try_parse_from_ring_buffer(); });
        if (!parsed.has_value()) {
            set_error(std::move(parsed.error()));
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
        }
        if (parsed.value()) {
            return galay::kernel::MachineAction<result_type>::continue_();
        }
        if (!prepare_read_window()) {
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
        }
        return galay::kernel::MachineAction<result_type>::wait_readv(
            m_state.read_iovecs.data(),
            m_state.read_iov_count);
    }
    case Phase::Done:
        if (!m_state.result.has_value()) {
            m_state.result = std::optional<MysqlResultSet>(std::move(m_state.result_set));
        }
        return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
    }

    set_error(MysqlError(MysqlErrorType::kInternal, "Unknown stmt-execute machine state"));
    return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
}

template<RingBufferBackendStrategy Strategy>
void MysqlStmtExecuteAwaitable<Strategy>::Machine::on_read(std::expected<size_t, IOError> result)
{
    if (m_state.result.has_value()) {
        return;
    }
    if (!result.has_value()) {
        set_recv_error(result.error());
        return;
    }
    if (result.value() == 0) {
        set_error(MysqlError(MysqlErrorType::kConnectionClosed, "Connection closed"));
        return;
    }
    if (auto consumed = detail::consume_client_read_bytes(*m_state.client, result.value()); !consumed) {
        set_error(std::move(consumed.error()));
    }
}

template<RingBufferBackendStrategy Strategy>
void MysqlStmtExecuteAwaitable<Strategy>::Machine::on_write(std::expected<size_t, IOError> result)
{
    if (m_state.result.has_value()) {
        return;
    }
    if (!result.has_value()) {
        set_send_error(result.error());
        return;
    }
    if (result.value() == 0) {
        set_error(MysqlError(MysqlErrorType::kSend, "Send returned 0 bytes"));
        return;
    }
    m_state.sent += result.value();
    if (m_state.sent >= m_state.encoded_cmd.size()) {
        m_state.client->ring_buffer().clear();
        m_state.phase = Phase::ReceivingHeader;
    }
}

template<RingBufferBackendStrategy Strategy>
std::expected<bool, MysqlError> MysqlStmtExecuteAwaitable<Strategy>::Machine::try_parse_from_ring_buffer()
{
    while (true) {
        struct iovec read_iovecs[2];
        const size_t read_iovecs_count = m_state.client->ring_buffer().get_read_iovecs(read_iovecs, 2);
        if (read_iovecs_count == 0) {
            return false;
        }

        auto linear = detail::linearize_read_iovecs(
            std::span<const struct iovec>(read_iovecs, read_iovecs_count),
            m_state.client->parse_scratch());
        const char* data = linear.data();
        size_t len = linear.size();

        size_t consumed = 0;
        auto pkt = m_state.client->parser().extract_packet(data, len, consumed);
        if (!pkt) {
            if (pkt.error() == protocol::ParseError::kIncomplete) {
                return false;
            }
            return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Parse stmt-execute packet failed"));
        }

        const uint8_t first_byte = static_cast<uint8_t>(pkt->payload[0]);
        const uint32_t caps = m_state.client->server_capabilities();

        if (m_state.phase == Phase::ReceivingHeader) {
            if (first_byte == 0xFF) {
                auto err = m_state.client->parser().parse_err(pkt->payload, pkt->payload_len, caps);
                m_state.client->ring_buffer().consume(consumed);
                if (err) {
                    return std::unexpected(MysqlError(MysqlErrorType::kServer, err->error_code, err->error_message));
                }
                return std::unexpected(MysqlError(MysqlErrorType::kQuery, "Execute failed"));
            }

            if (first_byte == 0x00) {
                auto ok = m_state.client->parser().parse_ok(pkt->payload, pkt->payload_len, caps);
                m_state.client->ring_buffer().consume(consumed);
                if (!ok) {
                    return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse OK packet"));
                }
                m_state.result_set.set_affected_rows(ok->affected_rows);
                m_state.result_set.set_last_insert_id(ok->last_insert_id);
                m_state.result_set.set_warnings(ok->warnings);
                m_state.result_set.set_status_flags(ok->status_flags);
                m_state.client->update_status_flags(ok->status_flags);
                m_state.phase = Phase::Done;
                return true;
            }

            size_t int_consumed = 0;
            auto col_count = protocol::read_len_enc_int(pkt->payload, pkt->payload_len, int_consumed);
            if (!col_count) {
                m_state.client->ring_buffer().consume(consumed);
                return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse column count"));
            }
            m_state.column_count = col_count.value();
            m_state.columns_received = 0;
            m_state.result_set.reserve_fields(static_cast<size_t>(m_state.column_count));
            m_state.client->ring_buffer().consume(consumed);
            m_state.phase = Phase::ReceivingColumns;
            continue;
        }

        if (m_state.phase == Phase::ReceivingColumns) {
            auto col = m_state.client->parser().parse_column_definition(pkt->payload, pkt->payload_len);
            m_state.client->ring_buffer().consume(consumed);
            if (!col) {
                return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Parse column definition failed"));
            }

            MysqlField field(col->name,
                             static_cast<MysqlFieldType>(col->column_type),
                             col->flags,
                             col->column_length,
                             col->decimals);
            field.set_catalog(col->catalog);
            field.set_schema(col->schema);
            field.set_table(col->table);
            field.set_org_table(col->org_table);
            field.set_org_name(col->org_name);
            field.set_character_set(col->character_set);
            m_state.result_set.add_field(std::move(field));

            ++m_state.columns_received;
            if (m_state.columns_received >= m_state.column_count) {
                m_state.phase = (caps & protocol::CLIENT_DEPRECATE_EOF)
                    ? Phase::ReceivingRows
                    : Phase::ReceivingColumnEof;
            }
            continue;
        }

        if (m_state.phase == Phase::ReceivingColumnEof) {
            m_state.client->ring_buffer().consume(consumed);
            m_state.phase = Phase::ReceivingRows;
            continue;
        }

        if (m_state.phase == Phase::ReceivingRows) {
            if (first_byte == 0xFE && pkt->payload_len < 0xFFFFFF) {
                if (caps & protocol::CLIENT_DEPRECATE_EOF) {
                    auto ok = m_state.client->parser().parse_ok(pkt->payload, pkt->payload_len, caps);
                    if (ok) {
                        m_state.result_set.set_warnings(ok->warnings);
                        m_state.result_set.set_status_flags(ok->status_flags);
                        m_state.client->update_status_flags(ok->status_flags);
                    }
                } else {
                    auto eof = m_state.client->parser().parse_eof(pkt->payload, pkt->payload_len);
                    if (eof) {
                        m_state.result_set.set_warnings(eof->warnings);
                        m_state.result_set.set_status_flags(eof->status_flags);
                        m_state.client->update_status_flags(eof->status_flags);
                    }
                }
                m_state.client->ring_buffer().consume(consumed);
                m_state.phase = Phase::Done;
                return true;
            }

            if (first_byte == 0xFF) {
                auto err = m_state.client->parser().parse_err(pkt->payload, pkt->payload_len, caps);
                m_state.client->ring_buffer().consume(consumed);
                if (err) {
                    return std::unexpected(MysqlError(MysqlErrorType::kServer, err->error_code, err->error_message));
                }
                return std::unexpected(MysqlError(MysqlErrorType::kQuery, "Error during row fetch"));
            }

            auto row = m_state.client->parser().parse_binary_row(
                pkt->payload,
                pkt->payload_len,
                m_state.result_set.fields());
            m_state.client->ring_buffer().consume(consumed);
            if (!row) {
                return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Parse binary row failed"));
            }
            m_state.result_set.add_row(MysqlRow(std::move(row.value())));
            continue;
        }

        return std::unexpected(MysqlError(MysqlErrorType::kInternal, "Invalid stmt-execute parser state"));
    }
}

// ======================== MysqlPipelineAwaitable<Strategy> ========================

template<RingBufferBackendStrategy Strategy>
MysqlPipelineAwaitable<Strategy>::MysqlPipelineAwaitable(AsyncMysqlClient<Strategy>& client,
                                               std::span<const protocol::MysqlCommandView> commands)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  client.socket().controller(),
                  Machine(SharedState(client, commands)))
                  .build())
{
}

template<RingBufferBackendStrategy Strategy>
bool MysqlPipelineAwaitable<Strategy>::is_invalid() const
{
    return m_inner.machine().is_invalid();
}

template<RingBufferBackendStrategy Strategy>
MysqlPipelineAwaitable<Strategy>::SharedState::SharedState(
    AsyncMysqlClient<Strategy>& client,
    std::span<const protocol::MysqlCommandView> commands)
    : client(&client)
    , expected_results(commands.size())
    , phase(commands.empty() ? Phase::Done : Phase::SendCommands)
{
    results.reserve(expected_results);
    if (client.async_config().result_row_reserve_hint > 0) {
        current_result.reserve_rows(client.async_config().result_row_reserve_hint);
    }

    if (commands.empty()) {
        result = std::optional<std::vector<MysqlResultSet>>(std::vector<MysqlResultSet>{});
        return;
    }

    if (client.is_closed()) {
        result = std::unexpected(MysqlError(MysqlErrorType::kConnectionClosed,
                                            "MySQL connection is closed"));
        phase = Phase::Invalid;
        return;
    }

    size_t encoded_bytes = 0;
    for (const auto& cmd : commands) {
        if (cmd.encoded.empty()) {
            result = std::unexpected(
                MysqlError(MysqlErrorType::kInvalidParam, "Pipeline command encoded payload is empty"));
            phase = Phase::Invalid;
            return;
        }
        encoded_bytes += cmd.encoded.size();
    }

    encoded_buffer.reserve(encoded_bytes);
    encoded_slices.reserve(commands.size());
    for (const auto& cmd : commands) {
        const size_t offset = encoded_buffer.size();
        encoded_buffer.append(cmd.encoded.data(), cmd.encoded.size());
        encoded_slices.push_back(EncodedSlice{offset, cmd.encoded.size()});
    }
    if (client.is_tls_active()) {
        if (auto enc = detail::encrypt_client_outbound(client, encoded_buffer); !enc) {
            if (detail::invalidates_mysql_connection(enc.error())) {
                client.set_closed(true);
            }
            result = std::unexpected(std::move(enc.error()));
            phase = Phase::Invalid;
            return;
        }
        encoded_slices.clear();
        encoded_slices.push_back(EncodedSlice{0, encoded_buffer.size()});
    }

    const size_t reserve_hint = encoded_slices.size() <
                                        static_cast<size_t>(detail::kPipelineWritevMaxIov)
                                    ? encoded_slices.size()
                                    : static_cast<size_t>(detail::kPipelineWritevMaxIov);
    write_iovecs.reserve(reserve_hint);
}

template<RingBufferBackendStrategy Strategy>
MysqlPipelineAwaitable<Strategy>::Machine::Machine(SharedState state)
    : m_state(std::move(state))
{
}

template<RingBufferBackendStrategy Strategy>
void MysqlPipelineAwaitable<Strategy>::Machine::set_error(MysqlError error) noexcept
{
    if (detail::invalidates_mysql_connection(error)) {
        m_state.client->set_closed(true);
    }
    m_state.result = std::unexpected(std::move(error));
    m_state.phase = Phase::Invalid;
}

template<RingBufferBackendStrategy Strategy>
void MysqlPipelineAwaitable<Strategy>::Machine::set_send_error(const IOError& io_error) noexcept
{
    if (detail::invalidates_mysql_connection(io_error)) {
        m_state.client->set_closed(true);
    }
    set_error(detail::map_awaitable_io_error(io_error, MysqlErrorType::kSend));
}

template<RingBufferBackendStrategy Strategy>
void MysqlPipelineAwaitable<Strategy>::Machine::set_recv_error(const IOError& io_error) noexcept
{
    if (detail::invalidates_mysql_connection(io_error)) {
        m_state.client->set_closed(true);
    }
    set_error(detail::map_awaitable_io_error(io_error, MysqlErrorType::kRecv));
}

template<RingBufferBackendStrategy Strategy>
void MysqlPipelineAwaitable<Strategy>::Machine::refill_write_iov_window()
{
    if (m_state.write_iov_cursor > 0) {
        m_state.write_iovecs.erase(
            m_state.write_iovecs.begin(),
            m_state.write_iovecs.begin() +
                static_cast<std::vector<struct iovec>::difference_type>(m_state.write_iov_cursor));
        m_state.write_iov_cursor = 0;
    }

    while (m_state.write_iovecs.size() < static_cast<size_t>(detail::kPipelineWritevMaxIov) &&
           m_state.next_command_index < m_state.encoded_slices.size()) {
        const auto encoded_slice = m_state.encoded_slices[m_state.next_command_index++];
        if (encoded_slice.length == 0) {
            continue;
        }

        struct iovec iov{};
        iov.iov_base = const_cast<char*>(m_state.encoded_buffer.data() + encoded_slice.offset);
        iov.iov_len = encoded_slice.length;
        m_state.write_iovecs.push_back(iov);
    }
}

template<RingBufferBackendStrategy Strategy>
size_t MysqlPipelineAwaitable<Strategy>::Machine::pending_write_iov_count()
{
    while (m_state.write_iov_cursor < m_state.write_iovecs.size() &&
           m_state.write_iovecs[m_state.write_iov_cursor].iov_len == 0) {
        ++m_state.write_iov_cursor;
    }

    if (m_state.write_iov_cursor >= m_state.write_iovecs.size()) {
        refill_write_iov_window();
        while (m_state.write_iov_cursor < m_state.write_iovecs.size() &&
               m_state.write_iovecs[m_state.write_iov_cursor].iov_len == 0) {
            ++m_state.write_iov_cursor;
        }
    }

    if (m_state.write_iov_cursor >= m_state.write_iovecs.size()) {
        return 0;
    }

    return m_state.write_iovecs.size() - m_state.write_iov_cursor;
}

template<RingBufferBackendStrategy Strategy>
bool MysqlPipelineAwaitable<Strategy>::Machine::advance_after_write(size_t sent_bytes)
{
    size_t remaining = sent_bytes;
    while (remaining > 0 && m_state.write_iov_cursor < m_state.write_iovecs.size()) {
        auto& iov = m_state.write_iovecs[m_state.write_iov_cursor];
        if (iov.iov_len == 0) {
            ++m_state.write_iov_cursor;
            continue;
        }

        if (remaining < iov.iov_len) {
            iov.iov_base = static_cast<char*>(iov.iov_base) + remaining;
            iov.iov_len -= remaining;
            return true;
        }

        remaining -= iov.iov_len;
        iov.iov_len = 0;
        ++m_state.write_iov_cursor;
    }

    if (remaining != 0) {
        return false;
    }

    if (m_state.write_iov_cursor >= m_state.write_iovecs.size()) {
        refill_write_iov_window();
    }

    return true;
}

template<RingBufferBackendStrategy Strategy>
bool MysqlPipelineAwaitable<Strategy>::Machine::prepare_read_window()
{
    MysqlError error(MysqlErrorType::kInternal, "");
    if (!detail::prepare_client_read_window(
            *m_state.client, m_state.read_iovecs, m_state.read_iov_count, error)) {
        set_error(std::move(error));
        return false;
    }
    return true;
}

template<RingBufferBackendStrategy Strategy>
void MysqlPipelineAwaitable<Strategy>::Machine::reset_current_result()
{
    m_state.phase = Phase::ReceivingHeader;
    m_state.current_result = MysqlResultSet{};
    if (m_state.client->async_config().result_row_reserve_hint > 0) {
        m_state.current_result.reserve_rows(m_state.client->async_config().result_row_reserve_hint);
    }
    m_state.column_count = 0;
    m_state.columns_received = 0;
}

template<RingBufferBackendStrategy Strategy>
void MysqlPipelineAwaitable<Strategy>::Machine::finalize_current_result()
{
    m_state.results.push_back(std::move(m_state.current_result));
    if (m_state.results.size() >= m_state.expected_results) {
        m_state.phase = Phase::Done;
    } else {
        reset_current_result();
    }
}

template<RingBufferBackendStrategy Strategy>
galay::kernel::MachineAction<typename MysqlPipelineAwaitable<Strategy>::Result>
MysqlPipelineAwaitable<Strategy>::Machine::advance()
{
    if (m_state.result.has_value()) {
        return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
    }

    switch (m_state.phase) {
    case Phase::Invalid:
        set_error(MysqlError(MysqlErrorType::kInternal, "Pipeline machine entered invalid state"));
        return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
    case Phase::SendCommands: {
        const size_t pending = pending_write_iov_count();
        if (pending == 0) {
            m_state.client->ring_buffer().clear();
            m_state.phase = Phase::ReceivingHeader;
            return galay::kernel::MachineAction<result_type>::continue_();
        }
        return galay::kernel::MachineAction<result_type>::wait_writev(
            m_state.write_iovecs.data() + m_state.write_iov_cursor,
            pending);
    }
    case Phase::ReceivingHeader:
    case Phase::ReceivingColumns:
    case Phase::ReceivingColumnEof:
    case Phase::ReceivingRows: {
        auto parsed = detail::parse_and_drain_tls(
            *m_state.client, [this] { return try_parse_from_ring_buffer(); });
        if (!parsed.has_value()) {
            set_error(std::move(parsed.error()));
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
        }
        if (parsed.value()) {
            return galay::kernel::MachineAction<result_type>::continue_();
        }
        if (!prepare_read_window()) {
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
        }
        return galay::kernel::MachineAction<result_type>::wait_readv(
            m_state.read_iovecs.data(),
            m_state.read_iov_count);
    }
    case Phase::Done:
        if (!m_state.result.has_value()) {
            m_state.result =
                std::optional<std::vector<MysqlResultSet>>(std::move(m_state.results));
        }
        return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
    }

    set_error(MysqlError(MysqlErrorType::kInternal, "Unknown pipeline machine state"));
    return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
}

template<RingBufferBackendStrategy Strategy>
void MysqlPipelineAwaitable<Strategy>::Machine::on_read(std::expected<size_t, IOError> result)
{
    if (m_state.result.has_value()) {
        return;
    }
    if (!result.has_value()) {
        set_recv_error(result.error());
        return;
    }
    if (result.value() == 0) {
        set_error(MysqlError(MysqlErrorType::kConnectionClosed, "Connection closed"));
        return;
    }
    if (auto consumed = detail::consume_client_read_bytes(*m_state.client, result.value()); !consumed) {
        set_error(std::move(consumed.error()));
    }
}

template<RingBufferBackendStrategy Strategy>
void MysqlPipelineAwaitable<Strategy>::Machine::on_write(std::expected<size_t, IOError> result)
{
    if (m_state.result.has_value()) {
        return;
    }
    if (!result) {
        set_send_error(result.error());
        return;
    }

    const size_t sent = result.value();
    if (sent == 0) {
        set_error(MysqlError(MysqlErrorType::kSend, "Send returned 0 bytes in pipeline"));
        return;
    }

    if (!advance_after_write(sent)) {
        set_send_error(IOError(galay::kernel::kSendFailed, 0));
        return;
    }

    if (pending_write_iov_count() == 0) {
        m_state.client->ring_buffer().clear();
        m_state.phase = Phase::ReceivingHeader;
    }
}
template<RingBufferBackendStrategy Strategy>
std::expected<bool, MysqlError> MysqlPipelineAwaitable<Strategy>::Machine::try_parse_from_ring_buffer()
{
    while (m_state.results.size() < m_state.expected_results) {
        struct iovec read_iovecs[2];
        const size_t read_iovecs_count = m_state.client->ring_buffer().get_read_iovecs(read_iovecs, 2);
        if (read_iovecs_count == 0) {
            return false;
        }

        auto linear = detail::linearize_read_iovecs(
            std::span<const struct iovec>(read_iovecs, read_iovecs_count),
            m_state.client->parse_scratch());
        const char* data = linear.data();
        size_t len = linear.size();

        size_t consumed = 0;
        auto pkt = m_state.client->parser().extract_packet(data, len, consumed);
        if (!pkt) {
            if (pkt.error() == protocol::ParseError::kIncomplete) {
                return false;
            }
            return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Parse pipeline packet failed"));
        }

        const uint8_t first_byte = static_cast<uint8_t>(pkt->payload[0]);
        const uint32_t caps = m_state.client->server_capabilities();

        if (m_state.phase == Phase::ReceivingHeader) {
            if (first_byte == 0xFF) {
                auto err = m_state.client->parser().parse_err(pkt->payload, pkt->payload_len, caps);
                m_state.client->ring_buffer().consume(consumed);
                if (err) {
                    return std::unexpected(MysqlError(MysqlErrorType::kServer, err->error_code, err->error_message));
                }
                return std::unexpected(MysqlError(MysqlErrorType::kQuery, "Pipeline query failed"));
            }

            if (first_byte == 0x00) {
                auto ok = m_state.client->parser().parse_ok(pkt->payload, pkt->payload_len, caps);
                m_state.client->ring_buffer().consume(consumed);
                if (!ok) {
                    return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse OK packet"));
                }

                m_state.current_result.set_affected_rows(ok->affected_rows);
                m_state.current_result.set_last_insert_id(ok->last_insert_id);
                m_state.current_result.set_warnings(ok->warnings);
                m_state.current_result.set_status_flags(ok->status_flags);
                m_state.current_result.set_info(ok->info);
                m_state.client->update_status_flags(ok->status_flags);
                finalize_current_result();
                continue;
            }

            size_t int_consumed = 0;
            auto col_count = protocol::read_len_enc_int(pkt->payload, pkt->payload_len, int_consumed);
            if (!col_count) {
                m_state.client->ring_buffer().consume(consumed);
                return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse column count"));
            }

            m_state.column_count = col_count.value();
            m_state.columns_received = 0;
            m_state.current_result.reserve_fields(static_cast<size_t>(m_state.column_count));
            m_state.client->ring_buffer().consume(consumed);
            m_state.phase = Phase::ReceivingColumns;
            continue;
        }

        if (m_state.phase == Phase::ReceivingColumns) {
            auto col = m_state.client->parser().parse_column_definition(pkt->payload, pkt->payload_len);
            m_state.client->ring_buffer().consume(consumed);
            if (!col) {
                return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse column definition"));
            }

            MysqlField field(col->name,
                             static_cast<MysqlFieldType>(col->column_type),
                             col->flags,
                             col->column_length,
                             col->decimals);
            field.set_catalog(col->catalog);
            field.set_schema(col->schema);
            field.set_table(col->table);
            field.set_org_table(col->org_table);
            field.set_org_name(col->org_name);
            field.set_character_set(col->character_set);
            m_state.current_result.add_field(std::move(field));

            ++m_state.columns_received;
            if (m_state.columns_received >= m_state.column_count) {
                m_state.phase = (caps & protocol::CLIENT_DEPRECATE_EOF)
                    ? Phase::ReceivingRows
                    : Phase::ReceivingColumnEof;
            }
            continue;
        }

        if (m_state.phase == Phase::ReceivingColumnEof) {
            m_state.client->ring_buffer().consume(consumed);
            m_state.phase = Phase::ReceivingRows;
            continue;
        }

        if (m_state.phase == Phase::ReceivingRows) {
            if (first_byte == 0xFE && pkt->payload_len < 0xFFFFFF) {
                if (caps & protocol::CLIENT_DEPRECATE_EOF) {
                    auto ok = m_state.client->parser().parse_ok(pkt->payload, pkt->payload_len, caps);
                    if (ok) {
                        m_state.current_result.set_warnings(ok->warnings);
                        m_state.current_result.set_status_flags(ok->status_flags);
                        m_state.client->update_status_flags(ok->status_flags);
                    }
                } else {
                    auto eof = m_state.client->parser().parse_eof(pkt->payload, pkt->payload_len);
                    if (eof) {
                        m_state.current_result.set_warnings(eof->warnings);
                        m_state.current_result.set_status_flags(eof->status_flags);
                        m_state.client->update_status_flags(eof->status_flags);
                    }
                }

                m_state.client->ring_buffer().consume(consumed);
                finalize_current_result();
                continue;
            }

            if (first_byte == 0xFF) {
                auto err = m_state.client->parser().parse_err(pkt->payload, pkt->payload_len, caps);
                m_state.client->ring_buffer().consume(consumed);
                if (err) {
                    return std::unexpected(MysqlError(MysqlErrorType::kServer, err->error_code, err->error_message));
                }
                return std::unexpected(MysqlError(MysqlErrorType::kQuery, "Pipeline row fetch failed"));
            }

            auto row = m_state.client->parser().parse_text_row(
                pkt->payload,
                pkt->payload_len,
                m_state.column_count);
            m_state.client->ring_buffer().consume(consumed);
            if (!row) {
                return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse text row"));
            }
            m_state.current_result.add_row(MysqlRow(std::move(row.value())));
            continue;
        }

        return std::unexpected(MysqlError(MysqlErrorType::kInternal, "Invalid pipeline parser state"));
    }

    m_state.phase = Phase::Done;
    return true;
}

} // namespace details
} // namespace galay::mysql

#endif // GALAY_MYSQL_DETAILS_AWAITABLE_INL
