#include "postgres_client.h"
#include "../../galay-kernel/async/async_dns.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

namespace galay::postgres
{

namespace
{

#ifdef MSG_NOSIGNAL
constexpr int kSyncSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSyncSendFlags = 0;
#endif

constexpr size_t kMaxRetainedSyncScratchBytes = 1024 * 1024;

PostgresError system_error(PostgresErrorType type, std::string_view prefix, int error_number)
{
    return PostgresError(type,
                         std::string(prefix) + ": " + std::string(std::strerror(error_number)));
}

PostgresError map_socket_io_errno(PostgresErrorType fallback,
                                  std::string_view prefix,
                                  int error_number)
{
    if (error_number == EAGAIN || error_number == EWOULDBLOCK) {
        return PostgresError(PostgresErrorType::kTimeout,
                             std::string(prefix) + ": operation timed out");
    }
    return system_error(fallback, prefix, error_number);
}

PostgresError protocol_error(std::string_view message)
{
    return PostgresError(PostgresErrorType::kProtocol, std::string(message));
}

PostgresError server_error(protocol::ErrorFields fields, PostgresErrorType type)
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

std::expected<protocol::ErrorFields, PostgresError>
parse_server_error(const protocol::PostgresParser& parser, const char* data, size_t len)
{
    auto parsed = parser.parse_error_response(data, len);
    if (!parsed) {
        return std::unexpected(protocol_error("Malformed PostgreSQL ErrorResponse"));
    }
    return std::move(*parsed);
}

bool set_socket_timeout_ms(int fd, int optname, uint32_t timeout_ms) noexcept
{
    if (timeout_ms == 0) {
        return true;
    }
    timeval tv{};
    tv.tv_sec = static_cast<time_t>(timeout_ms / 1000);
    tv.tv_usec = static_cast<suseconds_t>((timeout_ms % 1000) * 1000);
    return ::setsockopt(fd, SOL_SOCKET, optname, &tv, sizeof(tv)) == 0;
}

} // namespace

PostgresClient::PrepareResult PostgresClient::PrepareResult::clone() const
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

PostgresClient::PostgresClient()
    : m_recv_ring_buffer(kRecvBufferCapacity)
{
}

PostgresClient::~PostgresClient()
{
    close();
}

PostgresClient::PostgresClient(PostgresClient&& other) noexcept
    : m_recv_ring_buffer(std::move(other.m_recv_ring_buffer))
    , m_server_parameters(std::move(other.m_server_parameters))
    , m_parse_scratch(std::move(other.m_parse_scratch))
    , m_large_frame_buf(std::move(other.m_large_frame_buf))
    , m_large_frame_expected(std::exchange(other.m_large_frame_expected, 0))
    , m_max_packet_size(other.m_max_packet_size)
    , m_backend_key_data(std::move(other.m_backend_key_data))
    , m_parser(std::move(other.m_parser))
    , m_encoder(std::move(other.m_encoder))
    , m_socket_fd(std::exchange(other.m_socket_fd, -1))
    , m_transaction_status(other.m_transaction_status)
    , m_connected(std::exchange(other.m_connected, false))
{
    other.m_transaction_status = 'I';
}

PostgresClient& PostgresClient::operator=(PostgresClient&& other) noexcept
{
    if (this != &other) {
        close();
        m_recv_ring_buffer = std::move(other.m_recv_ring_buffer);
        m_server_parameters = std::move(other.m_server_parameters);
        m_parse_scratch = std::move(other.m_parse_scratch);
        m_large_frame_buf = std::move(other.m_large_frame_buf);
        m_large_frame_expected = std::exchange(other.m_large_frame_expected, 0);
        m_max_packet_size = other.m_max_packet_size;
        m_backend_key_data = std::move(other.m_backend_key_data);
        m_parser = std::move(other.m_parser);
        m_encoder = std::move(other.m_encoder);
        m_socket_fd = std::exchange(other.m_socket_fd, -1);
        m_transaction_status = other.m_transaction_status;
        m_connected = std::exchange(other.m_connected, false);
        other.m_transaction_status = 'I';
    }
    return *this;
}

PostgresVoidResult PostgresClient::connect_socket(const PostgresConfig& config)
{
    close_socket();

    auto resolved = galay::kernel::resolve_host_sync(
        config.host, config.port, galay::kernel::IPType::AUTO);
    if (!resolved) {
        return std::unexpected(PostgresError(
            PostgresErrorType::kConnection,
            "Failed to resolve host " + config.host + ": " + resolved.error().message()));
    }

    const int family = resolved->is_ipv6() ? AF_INET6 : AF_INET;
#ifdef SOCK_CLOEXEC
    m_socket_fd = ::socket(family, SOCK_STREAM | SOCK_CLOEXEC, 0);
#else
    m_socket_fd = ::socket(family, SOCK_STREAM, 0);
#endif
    if (m_socket_fd < 0) {
        return std::unexpected(system_error(PostgresErrorType::kConnection,
                                            "Failed to create PostgreSQL socket",
                                            errno));
    }
#ifndef SOCK_CLOEXEC
    if (::fcntl(m_socket_fd, F_SETFD, FD_CLOEXEC) < 0) {
        const int saved_errno = errno;
        close_socket();
        return std::unexpected(system_error(PostgresErrorType::kConnection,
                                            "Failed to set close-on-exec on PostgreSQL socket",
                                            saved_errno));
    }
#endif
#ifdef SO_NOSIGPIPE
    {
        const int nosigpipe = 1;
        // SO_NOSIGPIPE suppresses SIGPIPE on BSD/macOS; send flags handle platforms without it.
        const int rc = ::setsockopt(
            m_socket_fd, SOL_SOCKET, SO_NOSIGPIPE, &nosigpipe, sizeof(nosigpipe));
        (void)rc;
    }
#endif

    const int original_flags = ::fcntl(m_socket_fd, F_GETFL, 0);
    if (original_flags < 0 || ::fcntl(m_socket_fd, F_SETFL, original_flags | O_NONBLOCK) != 0) {
        const int saved_errno = errno;
        close_socket();
        return std::unexpected(system_error(PostgresErrorType::kConnection,
                                            "Failed to configure non-blocking connect",
                                            saved_errno));
    }

    const int connected = ::connect(m_socket_fd, resolved->sock_addr(), *resolved->addr_len());
    if (connected != 0 && errno != EINPROGRESS) {
        const int saved_errno = errno;
        close_socket();
        return std::unexpected(system_error(PostgresErrorType::kConnection,
                                            "PostgreSQL connect failed",
                                            saved_errno));
    }
    if (connected != 0) {
        const bool has_deadline = config.connect_timeout_ms > 0;
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(config.connect_timeout_ms);
        pollfd descriptor{.fd = m_socket_fd, .events = POLLOUT, .revents = 0};
        int poll_result = 0;
        while (true) {
            int wait_ms = -1;
            if (has_deadline) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) {
                    poll_result = 0;
                    break;
                }
                const auto rem_ms =
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                wait_ms = rem_ms > static_cast<long long>(std::numeric_limits<int>::max())
                    ? std::numeric_limits<int>::max()
                    : static_cast<int>(std::max<long long>(1, rem_ms));
            }
            descriptor.revents = 0;
            poll_result = ::poll(&descriptor, 1, wait_ms);
            if (poll_result < 0 && errno == EINTR) {
                continue;
            }
            break;
        }
        if (poll_result == 0) {
            close_socket();
            return std::unexpected(PostgresError(PostgresErrorType::kTimeout,
                                                 "PostgreSQL connection timed out"));
        }
        if (poll_result < 0) {
            const int saved_errno = errno;
            close_socket();
            return std::unexpected(system_error(PostgresErrorType::kConnection,
                                                "Polling PostgreSQL connection failed",
                                                saved_errno));
        }

        int socket_error = 0;
        socklen_t error_length = sizeof(socket_error);
        if (::getsockopt(m_socket_fd,
                         SOL_SOCKET,
                         SO_ERROR,
                         &socket_error,
                         &error_length) != 0 || socket_error != 0) {
            const int saved_errno = socket_error != 0 ? socket_error : errno;
            close_socket();
            return std::unexpected(system_error(PostgresErrorType::kConnection,
                                                "PostgreSQL connect failed",
                                                saved_errno));
        }
    }

    if (::fcntl(m_socket_fd, F_SETFL, original_flags) != 0) {
        const int saved_errno = errno;
        close_socket();
        return std::unexpected(system_error(PostgresErrorType::kConnection,
                                            "Failed to restore socket flags",
                                            saved_errno));
    }
    if (config.tcp_no_delay) {
        const int enabled = 1;
        if (::setsockopt(m_socket_fd,
                         IPPROTO_TCP,
                         TCP_NODELAY,
                         &enabled,
                         sizeof(enabled)) != 0) {
            const int saved_errno = errno;
            close_socket();
            return std::unexpected(system_error(PostgresErrorType::kConnection,
                                                "Failed to enable TCP_NODELAY",
                                                saved_errno));
        }
    }
    if (!set_socket_timeout_ms(m_socket_fd, SO_RCVTIMEO, config.read_timeout_ms) ||
        !set_socket_timeout_ms(m_socket_fd, SO_SNDTIMEO, config.write_timeout_ms)) {
        const int saved_errno = errno;
        close_socket();
        return std::unexpected(system_error(PostgresErrorType::kConnection,
                                            "Failed to configure socket I/O timeouts",
                                            saved_errno));
    }

    m_connected = true;
    m_recv_ring_buffer.clear();
    m_parse_scratch.clear();
    m_large_frame_buf.clear();
    m_large_frame_expected = 0;
    return {};
}

void PostgresClient::close_socket() noexcept
{
    if (m_socket_fd >= 0) {
        // close() has no useful recovery path in this noexcept cleanup boundary.
        const int close_result = ::close(m_socket_fd);
        (void)close_result;
        m_socket_fd = -1;
    }
    m_connected = false;
    m_transaction_status = 'I';
    m_recv_ring_buffer.clear();
    m_parse_scratch.clear();
    m_large_frame_buf.clear();
    m_large_frame_expected = 0;
    m_server_parameters.clear();
    m_backend_key_data.reset();
}

PostgresVoidResult PostgresClient::consume_async_message(const protocol::MessageView& message)
{
    if (message.type == protocol::kMsgParameterStatus) {
        auto status = m_parser.parse_parameter_status(message.payload, message.payload_len);
        if (!status) {
            close_socket();
            return std::unexpected(protocol_error("Malformed ParameterStatus"));
        }
        m_server_parameters.insert_or_assign(std::move(status->name), std::move(status->value));
        return {};
    }
    if (message.type == protocol::kMsgBackendKeyData) {
        auto key = m_parser.parse_backend_key_data(message.payload, message.payload_len);
        if (!key) {
            close_socket();
            return std::unexpected(protocol_error("Malformed BackendKeyData"));
        }
        m_backend_key_data = *key;
        return {};
    }
    if (message.type == protocol::kMsgNotificationResponse) {
        auto notification =
            m_parser.parse_notification_response(message.payload, message.payload_len);
        if (!notification) {
            close_socket();
            return std::unexpected(protocol_error("Malformed NotificationResponse"));
        }
        return {};
    }
    close_socket();
    return std::unexpected(protocol_error("Unexpected PostgreSQL asynchronous message"));
}

PostgresVoidResult PostgresClient::connect(const PostgresConfig& config)
{
    if (config.host.empty() || config.username.empty() || config.port == 0) {
        return std::unexpected(PostgresError(PostgresErrorType::kInvalidParam,
                                             "Host, username, and port are required"));
    }
    if (config.ssl_mode != PostgresSslMode::kDisable) {
        return std::unexpected(PostgresError(
            PostgresErrorType::kConnection,
            "PostgreSQL synchronous client does not support SSL/TLS; use AsyncPostgresClient or PostgresSslMode::kDisable"));
    }
    m_max_packet_size = config.max_packet_size > 0
        ? config.max_packet_size
        : protocol::kDefaultMaxPacketSize;

    auto socket_result = connect_socket(config);
    if (!socket_result) {
        return std::unexpected(socket_result.error());
    }

    const std::string startup = m_encoder.encode_startup_message(config);
    if (startup.empty()) {
        close_socket();
        return std::unexpected(PostgresError(PostgresErrorType::kInvalidParam,
                                             "Invalid PostgreSQL startup parameters"));
    }
    auto sent = send_all(startup);
    if (!sent) {
        close_socket();
        return std::unexpected(sent.error());
    }

    enum class SyncAuthStage : uint8_t
    {
        kAwaitInitial = 0,
        kAwaitSaslContinue,
        kAwaitSaslFinal,
        kAwaitAuthOk,
        kAwaitReadyForQuery,
    };

    protocol::ScramSha256 scram;
    SyncAuthStage auth_stage = SyncAuthStage::kAwaitInitial;
    bool scram_started = false;
    bool scram_verified = false;
    bool authentication_ok = false;
    while (true) {
        auto message_result = recv_message();
        if (!message_result) {
            close_socket();
            return std::unexpected(message_result.error());
        }
        const protocol::MessageView message = *message_result;
        struct ScopedMessageConsume
        {
            PostgresClient* self;
            protocol::MessageView msg;
            ~ScopedMessageConsume() noexcept { self->consume_extracted_message(msg); }
        } consume_guard{this, message};
        if (message.type == protocol::kMsgAuthentication) {
            auto auth = m_parser.parse_authentication_request(message.payload,
                                                              message.payload_len);
            if (!auth) {
                close_socket();
                return std::unexpected(protocol_error("Malformed AuthenticationRequest"));
            }
            switch (auth->kind) {
            case protocol::AuthRequestKind::Ok:
                if (auth_stage != SyncAuthStage::kAwaitInitial &&
                    auth_stage != SyncAuthStage::kAwaitAuthOk) {
                    close_socket();
                    return std::unexpected(PostgresError(
                        PostgresErrorType::kAuth,
                        "Unexpected PostgreSQL AuthenticationOk stage"));
                }
                authentication_ok = true;
                auth_stage = SyncAuthStage::kAwaitReadyForQuery;
                break;
            case protocol::AuthRequestKind::Sasl: {
                if (auth_stage != SyncAuthStage::kAwaitInitial ||
                    std::find(auth->mechanisms.begin(),
                              auth->mechanisms.end(),
                              "SCRAM-SHA-256") == auth->mechanisms.end()) {
                    close_socket();
                    return std::unexpected(PostgresError(PostgresErrorType::kAuth,
                                                         "Server does not offer SCRAM-SHA-256"));
                }
                auto nonce = protocol::ScramSha256::generate_nonce();
                auto first = nonce ? scram.client_first_message({}, *nonce)
                                   : std::expected<std::string, std::string>(
                                         std::unexpected(nonce.error()));
                if (!first) {
                    close_socket();
                    return std::unexpected(PostgresError(PostgresErrorType::kAuth, first.error()));
                }
                const std::string response =
                    m_encoder.encode_sasl_initial_response("SCRAM-SHA-256", *first);
                if (response.empty()) {
                    close_socket();
                    return std::unexpected(PostgresError(
                        PostgresErrorType::kAuth,
                        "Failed to encode PostgreSQL SCRAM initial response"));
                }
                auto response_result = send_all(response);
                if (!response_result) {
                    close_socket();
                    return std::unexpected(response_result.error());
                }
                scram_started = true;
                auth_stage = SyncAuthStage::kAwaitSaslContinue;
                break;
            }
            case protocol::AuthRequestKind::SaslContinue: {
                if (auth_stage != SyncAuthStage::kAwaitSaslContinue) {
                    close_socket();
                    return std::unexpected(PostgresError(PostgresErrorType::kAuth,
                                                         "Unexpected SCRAM continuation"));
                }
                auto parsed = scram.parse_server_first(auth->data);
                auto final_message = parsed ? scram.client_final_message(config.password)
                                            : std::expected<std::string, std::string>(
                                                  std::unexpected(parsed.error()));
                if (!final_message) {
                    close_socket();
                    return std::unexpected(PostgresError(PostgresErrorType::kAuth,
                                                         final_message.error()));
                }
                const std::string response = m_encoder.encode_sasl_response(*final_message);
                if (response.empty()) {
                    close_socket();
                    return std::unexpected(PostgresError(
                        PostgresErrorType::kAuth,
                        "Failed to encode PostgreSQL SCRAM final response"));
                }
                auto response_result = send_all(response);
                if (!response_result) {
                    close_socket();
                    return std::unexpected(response_result.error());
                }
                auth_stage = SyncAuthStage::kAwaitSaslFinal;
                break;
            }
            case protocol::AuthRequestKind::SaslFinal: {
                if (auth_stage != SyncAuthStage::kAwaitSaslFinal) {
                    close_socket();
                    return std::unexpected(PostgresError(PostgresErrorType::kAuth,
                                                         "Unexpected SCRAM final response"));
                }
                auto verified = scram.verify_server_final(auth->data);
                if (!verified) {
                    close_socket();
                    return std::unexpected(PostgresError(PostgresErrorType::kAuth,
                                                         verified.error()));
                }
                scram_verified = true;
                auth_stage = SyncAuthStage::kAwaitAuthOk;
                break;
            }
            case protocol::AuthRequestKind::Md5Password: {
                if (auth_stage != SyncAuthStage::kAwaitInitial) {
                    close_socket();
                    return std::unexpected(PostgresError(
                        PostgresErrorType::kAuth,
                        "Unexpected MD5 authentication request stage"));
                }
                if (auth->data.size() != 4) {
                    close_socket();
                    return std::unexpected(protocol_error("Malformed MD5 authentication salt"));
                }
                std::array<uint8_t, 4> salt{};
                std::copy_n(reinterpret_cast<const uint8_t*>(auth->data.data()), 4, salt.begin());
                const std::string encoded_pwd = m_encoder.encode_password_message(
                    protocol::md5_password(config.username, config.password, salt));
                if (encoded_pwd.empty()) {
                    close_socket();
                    return std::unexpected(PostgresError(
                        PostgresErrorType::kAuth,
                        "Failed to encode PostgreSQL MD5 password message"));
                }
                auto response_result = send_all(encoded_pwd);
                if (!response_result) {
                    close_socket();
                    return std::unexpected(response_result.error());
                }
                auth_stage = SyncAuthStage::kAwaitAuthOk;
                break;
            }
            case protocol::AuthRequestKind::CleartextPassword: {
                if (auth_stage != SyncAuthStage::kAwaitInitial) {
                    close_socket();
                    return std::unexpected(PostgresError(
                        PostgresErrorType::kAuth,
                        "Unexpected cleartext password authentication stage"));
                }
                const std::string encoded_pwd = m_encoder.encode_password_message(config.password);
                if (encoded_pwd.empty()) {
                    close_socket();
                    return std::unexpected(PostgresError(
                        PostgresErrorType::kAuth,
                        "Failed to encode PostgreSQL password message"));
                }
                auto response_result = send_all(encoded_pwd);
                if (!response_result) {
                    close_socket();
                    return std::unexpected(response_result.error());
                }
                auth_stage = SyncAuthStage::kAwaitAuthOk;
                break;
            }
            default:
                close_socket();
                return std::unexpected(PostgresError(PostgresErrorType::kAuth,
                                                     "Unsupported PostgreSQL authentication method"));
            }
            continue;
        }
        if (message.type == protocol::kMsgParameterStatus ||
            message.type == protocol::kMsgBackendKeyData ||
            message.type == protocol::kMsgNotificationResponse) {
            if (auto async_res = consume_async_message(message); !async_res) {
                return async_res;
            }
            continue;
        }
        if (message.type == protocol::kMsgNoticeResponse) {
            continue;
        }
        if (message.type == protocol::kMsgErrorResponse) {
            auto fields = parse_server_error(m_parser, message.payload, message.payload_len);
            close_socket();
            return fields
                ? std::unexpected(server_error(std::move(*fields), PostgresErrorType::kAuth))
                : std::unexpected(fields.error());
        }
        if (message.type == protocol::kMsgReadyForQuery) {
            auto ready = m_parser.parse_ready_for_query(message.payload, message.payload_len);
            if (!ready || !authentication_ok || (scram_started && !scram_verified)) {
                close_socket();
                return std::unexpected(PostgresError(
                    PostgresErrorType::kAuth,
                    "Authentication did not complete before ReadyForQuery"));
            }
            m_transaction_status = ready->transaction_status;
            return {};
        }
        close_socket();
        return std::unexpected(protocol_error("Unexpected message during PostgreSQL startup"));
    }
}

PostgresVoidResult PostgresClient::connect(const std::string& host,
                                           uint16_t port,
                                           const std::string& user,
                                           const std::string& password,
                                           const std::string& database)
{
    return connect(PostgresConfig::create(host, port, user, password, database));
}

PostgresVoidResult PostgresClient::send_all(std::string_view data)
{
    if (!m_connected) {
        return std::unexpected(PostgresError(PostgresErrorType::kConnectionClosed,
                                             "PostgreSQL connection is closed"));
    }
    size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t count = ::send(m_socket_fd,
                                     data.data() + sent,
                                     data.size() - sent,
                                     kSyncSendFlags);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count < 0) {
            const int saved_errno = errno;
            close_socket();
            return std::unexpected(map_socket_io_errno(PostgresErrorType::kSend,
                                                       "PostgreSQL send failed",
                                                       saved_errno));
        }
        if (count == 0) {
            close_socket();
            return std::unexpected(PostgresError(PostgresErrorType::kConnectionClosed,
                                                 "Connection closed during send"));
        }
        sent += static_cast<size_t>(count);
    }
    return {};
}

PostgresVoidResult PostgresClient::send_allv(std::span<const struct iovec> iovecs)
{
    if (!m_connected) {
        return std::unexpected(PostgresError(PostgresErrorType::kConnectionClosed,
                                             "PostgreSQL connection is closed"));
    }
    size_t index = 0;
    size_t offset = 0;
    std::vector<struct iovec> window;
    window.reserve(std::min<size_t>(iovecs.size(), 1024));
    while (index < iovecs.size()) {
        window.clear();
        for (size_t cursor = index; cursor < iovecs.size() && window.size() < 1024; ++cursor) {
            if (iovecs[cursor].iov_len == 0 || (cursor == index && offset >= iovecs[cursor].iov_len)) {
                continue;
            }
            struct iovec item = iovecs[cursor];
            if (cursor == index && offset != 0) {
                item.iov_base = static_cast<char*>(item.iov_base) + offset;
                item.iov_len -= offset;
            }
            window.push_back(item);
        }
        if (window.empty()) {
            ++index;
            offset = 0;
            continue;
        }
        msghdr msg{};
        msg.msg_iov = window.data();
        msg.msg_iovlen = window.size();
        const ssize_t count = ::sendmsg(m_socket_fd, &msg, kSyncSendFlags);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            const int saved_errno = count < 0 ? errno : ECONNRESET;
            close_socket();
            return std::unexpected(map_socket_io_errno(PostgresErrorType::kSend,
                                                       "PostgreSQL sendmsg failed",
                                                       saved_errno));
        }
        size_t consumed = static_cast<size_t>(count);
        while (consumed != 0 && index < iovecs.size()) {
            if (iovecs[index].iov_len <= offset) {
                ++index;
                offset = 0;
                continue;
            }
            const size_t remaining = iovecs[index].iov_len - offset;
            if (consumed < remaining) {
                offset += consumed;
                consumed = 0;
            } else {
                consumed -= remaining;
                ++index;
                offset = 0;
            }
        }
    }
    return {};
}

PostgresVoidResult PostgresClient::recv_into_ring_buffer()
{
    if (!m_connected) {
        return std::unexpected(PostgresError(PostgresErrorType::kConnectionClosed,
                                             "PostgreSQL connection is closed"));
    }
    std::array<struct iovec, 2> iovecs{};
    const size_t count = m_recv_ring_buffer.get_write_iovecs(iovecs);
    if (count == 0) {
        close_socket();
        return std::unexpected(PostgresError(PostgresErrorType::kBufferOverflow,
                                             "PostgreSQL response exceeds receive buffer capacity"));
    }
    ssize_t received = 0;
    do {
        received = ::readv(m_socket_fd, iovecs.data(), static_cast<int>(count));
    } while (received < 0 && errno == EINTR);
    if (received < 0) {
        const int saved_errno = errno;
        close_socket();
        return std::unexpected(map_socket_io_errno(PostgresErrorType::kRecv,
                                                   "PostgreSQL readv failed",
                                                   saved_errno));
    }
    if (received == 0) {
        close_socket();
        return std::unexpected(PostgresError(PostgresErrorType::kConnectionClosed,
                                             "Connection closed during receive"));
    }
    m_recv_ring_buffer.produce(static_cast<size_t>(received));
    return {};
}

std::expected<std::optional<protocol::MessageView>, PostgresError>
PostgresClient::peek_message()
{
    auto drain_into_large = [this]() {
        std::array<struct iovec, 2> iovecs{};
        const size_t count = m_recv_ring_buffer.get_read_iovecs(iovecs);
        if (count == 0 || m_large_frame_buf.size() >= m_large_frame_expected) {
            return;
        }
        size_t remaining = m_large_frame_expected - m_large_frame_buf.size();
        size_t avail_to_take = 0;
        for (size_t i = 0; i < count && avail_to_take < remaining; ++i) {
            avail_to_take += std::min(iovecs[i].iov_len, remaining - avail_to_take);
        }
        if (avail_to_take > 0) {
            const size_t needed = m_large_frame_buf.size() + avail_to_take;
            if (needed > m_large_frame_buf.capacity()) {
                const size_t doubled = m_large_frame_buf.capacity() > (m_large_frame_expected / 2)
                    ? m_large_frame_expected
                    : std::max<size_t>(1ULL << 20, m_large_frame_buf.capacity() * 2);
                m_large_frame_buf.reserve(
                    std::min(m_large_frame_expected, std::max(needed, doubled)));
            }
        }
        size_t consumed = 0;
        for (size_t i = 0; i < count && remaining > 0; ++i) {
            const size_t take = std::min(iovecs[i].iov_len, remaining);
            m_large_frame_buf.append(static_cast<const char*>(iovecs[i].iov_base), take);
            consumed += take;
            remaining -= take;
        }
        if (consumed > 0) {
            m_recv_ring_buffer.consume(consumed);
        }
    };

    if (m_large_frame_expected != 0) {
        drain_into_large();
        if (m_large_frame_buf.size() < m_large_frame_expected) {
            return std::optional<protocol::MessageView>{};
        }
        const uint32_t payload_len = static_cast<uint32_t>(
            m_large_frame_expected - protocol::kMessageHeaderSize);
        return std::optional<protocol::MessageView>(protocol::MessageView{
            .payload = m_large_frame_buf.data() + protocol::kMessageHeaderSize,
            .consumed = 0,
            .payload_len = payload_len,
            .type = m_large_frame_buf[0],
        });
    }

    std::array<struct iovec, 2> iovecs{};
    const size_t count = m_recv_ring_buffer.get_read_iovecs(iovecs);
    if (count == 0) {
        return std::optional<protocol::MessageView>{};
    }

    const size_t first_len = iovecs[0].iov_len;
    const size_t second_len = count > 1 ? iovecs[1].iov_len : 0;
    const size_t total_readable = first_len + second_len;
    if (total_readable < protocol::kMessageHeaderSize) {
        return std::optional<protocol::MessageView>{};
    }

    const char* first_ptr = static_cast<const char*>(iovecs[0].iov_base);
    std::expected<protocol::MessageHeader, protocol::ParseError> header =
        std::unexpected(protocol::ParseError::kIncomplete);
    if (first_len >= protocol::kMessageHeaderSize) {
        header = m_parser.parse_header(first_ptr, first_len);
    } else {
        char hdr_buf[protocol::kMessageHeaderSize];
        std::memcpy(hdr_buf, first_ptr, first_len);
        std::memcpy(hdr_buf + first_len,
                    iovecs[1].iov_base,
                    protocol::kMessageHeaderSize - first_len);
        header = m_parser.parse_header(hdr_buf, sizeof(hdr_buf));
    }
    if (!header) {
        close_socket();
        return std::unexpected(protocol_error("Malformed PostgreSQL message frame"));
    }

    const uint32_t payload_len =
        header->length - static_cast<uint32_t>(protocol::kLengthFieldSize);
    if (static_cast<size_t>(payload_len) > m_max_packet_size) {
        close_socket();
        return std::unexpected(PostgresError(
            PostgresErrorType::kBufferOverflow,
            "PostgreSQL message payload exceeds max_packet_size"));
    }

    const size_t total_length = 1 + static_cast<size_t>(header->length);
    if (total_length > m_recv_ring_buffer.capacity()) {
        m_large_frame_expected = total_length;
        m_large_frame_buf.clear();
        m_large_frame_buf.reserve(std::min<size_t>(total_length, 1ULL << 20));
        drain_into_large();
        if (m_large_frame_buf.size() < total_length) {
            return std::optional<protocol::MessageView>{};
        }
        return std::optional<protocol::MessageView>(protocol::MessageView{
            .payload = m_large_frame_buf.data() + protocol::kMessageHeaderSize,
            .consumed = 0,
            .payload_len = payload_len,
            .type = m_large_frame_buf[0],
        });
    }

    if (total_readable < total_length) {
        return std::optional<protocol::MessageView>{};
    }

    if (first_len >= total_length) {
        return std::optional<protocol::MessageView>(protocol::MessageView{
            .payload = first_ptr + protocol::kMessageHeaderSize,
            .consumed = total_length,
            .payload_len = payload_len,
            .type = header->type,
        });
    }
    if (first_len < protocol::kMessageHeaderSize) {
        const size_t second_offset = protocol::kMessageHeaderSize - first_len;
        return std::optional<protocol::MessageView>(protocol::MessageView{
            .payload = static_cast<const char*>(iovecs[1].iov_base) + second_offset,
            .consumed = total_length,
            .payload_len = payload_len,
            .type = header->type,
        });
    }

    const size_t first_payload = first_len - protocol::kMessageHeaderSize;
    m_parse_scratch.clear();
    m_parse_scratch.reserve(payload_len);
    if (first_payload > 0) {
        m_parse_scratch.append(first_ptr + protocol::kMessageHeaderSize, first_payload);
    }
    m_parse_scratch.append(static_cast<const char*>(iovecs[1].iov_base),
                           static_cast<size_t>(payload_len) - first_payload);
    return std::optional<protocol::MessageView>(protocol::MessageView{
        .payload = m_parse_scratch.data(),
        .consumed = total_length,
        .payload_len = payload_len,
        .type = header->type,
    });
}

void PostgresClient::consume_extracted_message(const protocol::MessageView& message) noexcept
{
    if (message.consumed != 0) {
        if (m_recv_ring_buffer.readable() >= message.consumed) {
            m_recv_ring_buffer.consume(message.consumed);
        }
        if (!m_parse_scratch.empty()) {
            m_parse_scratch.clear();
            if (m_parse_scratch.capacity() > kMaxRetainedSyncScratchBytes) {
                std::string().swap(m_parse_scratch);
            }
        }
    } else if (m_large_frame_expected != 0) {
        m_large_frame_buf.clear();
        m_large_frame_expected = 0;
        if (m_large_frame_buf.capacity() > kMaxRetainedSyncScratchBytes) {
            std::string().swap(m_large_frame_buf);
        }
    }
}

std::expected<protocol::MessageView, PostgresError> PostgresClient::recv_message()
{
    while (true) {
        auto parsed = peek_message();
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        if (parsed->has_value()) {
            return parsed->value();
        }
        auto received = recv_into_ring_buffer();
        if (!received) {
            return std::unexpected(received.error());
        }
    }
}

PostgresResult PostgresClient::receive_result_until_ready()
{
    PostgresResultSet result;
    std::optional<PostgresError> pending_error;
    bool command_completed = false;
    while (true) {
        auto received = recv_message();
        if (!received) {
            return std::unexpected(received.error());
        }
        const protocol::MessageView message = *received;
        struct ScopedMessageConsume
        {
            PostgresClient* self;
            protocol::MessageView msg;
            ~ScopedMessageConsume() noexcept { self->consume_extracted_message(msg); }
        } consume_guard{this, message};
        switch (message.type) {
        case protocol::kMsgRowDescription: {
            if (command_completed) {
                result.clear_for_next_result();
                command_completed = false;
            }
            auto fields = m_parser.parse_row_description(message.payload, message.payload_len);
            if (!fields) {
                close_socket();
                return std::unexpected(protocol_error("Malformed RowDescription"));
            }
            if (result.field_count() != 0) {
                result.clear_for_next_result();
            }
            result.reserve_fields(fields->size());
            for (auto& field : *fields) {
                result.add_field(PostgresField(std::move(field.name),
                                               field.table_oid,
                                               field.column_index,
                                               field.type_oid,
                                               field.type_size,
                                               field.type_modifier,
                                               field.format));
            }
            break;
        }
        case protocol::kMsgDataRow: {
            if (command_completed) {
                result.clear_for_next_result();
                command_completed = false;
            }
            auto parsed = m_parser.parse_data_row_into_result(
                message.payload, message.payload_len, result);
            if (!parsed) {
                close_socket();
                return std::unexpected(protocol_error("Malformed DataRow"));
            }
            break;
        }
        case protocol::kMsgCommandComplete: {
            if (command_completed) {
                result.clear_for_next_result();
            }
            auto complete = m_parser.parse_command_complete(message.payload,
                                                            message.payload_len);
            if (!complete) {
                close_socket();
                return std::unexpected(protocol_error("Malformed CommandComplete"));
            }
            result.set_command_tag(std::move(complete->tag));
            result.set_affected_rows(complete->affected_rows);
            command_completed = true;
            break;
        }
        case protocol::kMsgEmptyQueryResponse:
            if (command_completed) {
                result.clear_for_next_result();
            }
            command_completed = true;
            break;
        case protocol::kMsgParameterDescription: {
            if (!m_parser.parse_parameter_description(message.payload, message.payload_len)) {
                close_socket();
                return std::unexpected(protocol_error("Malformed ParameterDescription"));
            }
            break;
        }
        case protocol::kMsgParseComplete:
        case protocol::kMsgBindComplete:
        case protocol::kMsgNoData:
        case protocol::kMsgPortalSuspended:
        case protocol::kMsgCloseComplete:
        case protocol::kMsgNoticeResponse:
            break;
        case protocol::kMsgParameterStatus:
        case protocol::kMsgBackendKeyData:
        case protocol::kMsgNotificationResponse:
            if (auto async_res = consume_async_message(message); !async_res) {
                return std::unexpected(async_res.error());
            }
            break;
        case protocol::kMsgErrorResponse: {
            auto fields = parse_server_error(m_parser, message.payload, message.payload_len);
            if (!fields) {
                close_socket();
                return std::unexpected(fields.error());
            }
            if (!pending_error) {
                pending_error = server_error(std::move(*fields), PostgresErrorType::kServer);
            }
            break;
        }
        case protocol::kMsgReadyForQuery: {
            auto ready = m_parser.parse_ready_for_query(message.payload, message.payload_len);
            if (!ready) {
                close_socket();
                return std::unexpected(protocol_error("Malformed ReadyForQuery"));
            }
            m_transaction_status = ready->transaction_status;
            if (pending_error) {
                return std::unexpected(std::move(*pending_error));
            }
            return result;
        }
        default:
            close_socket();
            return std::unexpected(protocol_error("Unexpected PostgreSQL result message"));
        }
    }
}

PostgresResult PostgresClient::query(std::string_view sql)
{
    std::string command;
    if (!m_encoder.encode_query_into(command, sql) ||
        command.size() - protocol::kMessageHeaderSize > m_max_packet_size) {
        return std::unexpected(PostgresError(PostgresErrorType::kInvalidParam,
                                             "Invalid PostgreSQL query"));
    }
    auto sent = send_all(command);
    if (!sent) {
        return std::unexpected(sent.error());
    }
    return receive_result_until_ready();
}

PostgresBatchResult PostgresClient::batch(std::span<const protocol::PostgresCommandView> commands)
{
    if (commands.empty()) {
        return std::vector<PostgresResultSet>{};
    }
    std::vector<struct iovec> iovecs;
    iovecs.reserve(commands.size());
    size_t expected_ready = 0;
    for (const auto& command : commands) {
        if (command.encoded.empty() ||
            command.encoded.size() > m_max_packet_size + protocol::kMessageHeaderSize) {
            return std::unexpected(PostgresError(PostgresErrorType::kInvalidParam,
                                                 "Batch contains an invalid command"));
        }
        if (command.kind == protocol::PostgresCommandKind::Query ||
            command.kind == protocol::PostgresCommandKind::Sync) {
            ++expected_ready;
        }
        iovecs.push_back({.iov_base = const_cast<char*>(command.encoded.data()),
                          .iov_len = command.encoded.size()});
    }
    if (expected_ready == 0 ||
        (commands.back().kind != protocol::PostgresCommandKind::Query &&
         commands.back().kind != protocol::PostgresCommandKind::Sync)) {
        return std::unexpected(PostgresError(
            PostgresErrorType::kInvalidParam,
            "Batch must terminate with a Query or Sync ReadyForQuery boundary"));
    }
    auto sent = send_allv(iovecs);
    if (!sent) {
        return std::unexpected(sent.error());
    }

    std::vector<PostgresResultSet> results;
    results.reserve(expected_ready);
    std::optional<PostgresError> first_error;
    for (size_t index = 0; index < expected_ready; ++index) {
        auto result = receive_result_until_ready();
        if (result) {
            results.push_back(std::move(*result));
        } else {
            if (!first_error) {
                first_error = result.error();
            }
            if (!m_connected) {
                break;
            }
        }
    }
    if (first_error) {
        return std::unexpected(std::move(*first_error));
    }
    return results;
}

PostgresBatchResult PostgresClient::pipeline(std::span<const std::string_view> sqls)
{
    size_t encoded_bytes = 0;
    for (std::string_view sql : sqls) {
        if (sql.size() + 1 > m_max_packet_size) {
            return std::unexpected(PostgresError(PostgresErrorType::kInvalidParam,
                                                 "Invalid PostgreSQL pipeline query"));
        }
        encoded_bytes += protocol::kMessageHeaderSize + sql.size() + 1;
    }
    protocol::PostgresCommandBuilder builder;
    builder.reserve(sqls.size(), encoded_bytes);
    for (std::string_view sql : sqls) {
        builder.append_query(sql);
    }
    return batch(builder.commands());
}

std::expected<PostgresClient::PrepareResult, PostgresError>
PostgresClient::prepare(std::string_view name,
                        std::string_view sql,
                        std::span<const uint32_t> parameter_types)
{
    std::string command;
    command.reserve(protocol::kMessageHeaderSize * 3 + name.size() * 2 + sql.size() +
                    parameter_types.size() * 4 + 8);
    if (!m_encoder.encode_parse_into(command, name, sql, parameter_types) ||
        !m_encoder.encode_describe_statement_into(command, name) ||
        !m_encoder.encode_sync_into(command)) {
        return std::unexpected(PostgresError(PostgresErrorType::kInvalidParam,
                                             "Invalid prepared statement"));
    }
    auto sent = send_all(command);
    if (!sent) {
        return std::unexpected(sent.error());
    }

    PrepareResult result;
    result.statement_name.assign(name);
    std::optional<PostgresError> pending_error;
    while (true) {
        auto received = recv_message();
        if (!received) {
            return std::unexpected(received.error());
        }
        const protocol::MessageView message = *received;
        struct ScopedMessageConsume
        {
            PostgresClient* self;
            protocol::MessageView msg;
            ~ScopedMessageConsume() noexcept { self->consume_extracted_message(msg); }
        } consume_guard{this, message};
        switch (message.type) {
        case protocol::kMsgParseComplete:
            if (!m_parser.parse_parse_complete(message.payload, message.payload_len)) {
                close_socket();
                return std::unexpected(protocol_error("Malformed ParseComplete"));
            }
            break;
        case protocol::kMsgNoData:
        case protocol::kMsgNoticeResponse:
            break;
        case protocol::kMsgParameterStatus:
        case protocol::kMsgBackendKeyData:
        case protocol::kMsgNotificationResponse:
            if (auto async_res = consume_async_message(message); !async_res) {
                return std::unexpected(async_res.error());
            }
            break;
        case protocol::kMsgParameterDescription: {
            auto parameters = m_parser.parse_parameter_description(message.payload,
                                                                   message.payload_len);
            if (!parameters) {
                close_socket();
                return std::unexpected(protocol_error("Malformed ParameterDescription"));
            }
            result.parameter_types = std::move(*parameters);
            break;
        }
        case protocol::kMsgRowDescription: {
            auto fields = m_parser.parse_row_description(message.payload, message.payload_len);
            if (!fields) {
                close_socket();
                return std::unexpected(protocol_error("Malformed prepared RowDescription"));
            }
            result.fields.reserve(fields->size());
            for (auto& field : *fields) {
                result.fields.emplace_back(std::move(field.name),
                                           field.table_oid,
                                           field.column_index,
                                           field.type_oid,
                                           field.type_size,
                                           field.type_modifier,
                                           field.format);
            }
            break;
        }
        case protocol::kMsgErrorResponse: {
            auto fields = parse_server_error(m_parser, message.payload, message.payload_len);
            if (!fields) {
                close_socket();
                return std::unexpected(fields.error());
            }
            if (!pending_error) {
                pending_error = server_error(std::move(*fields), PostgresErrorType::kPreparedStmt);
            }
            break;
        }
        case protocol::kMsgReadyForQuery: {
            auto ready = m_parser.parse_ready_for_query(message.payload, message.payload_len);
            if (!ready) {
                close_socket();
                return std::unexpected(protocol_error("Malformed ReadyForQuery"));
            }
            m_transaction_status = ready->transaction_status;
            if (pending_error) {
                return std::unexpected(std::move(*pending_error));
            }
            return result;
        }
        default:
            close_socket();
            return std::unexpected(protocol_error("Unexpected prepared statement response"));
        }
    }
}

PostgresResult PostgresClient::execute(
    std::string_view name,
    const std::vector<std::optional<std::string>>& params)
{
    std::string command;
    if (!m_encoder.encode_bind_into(command, {}, name, params) ||
        !m_encoder.encode_describe_portal_into(command, {}) ||
        !m_encoder.encode_execute_into(command, {}) ||
        !m_encoder.encode_sync_into(command)) {
        return std::unexpected(PostgresError(PostgresErrorType::kInvalidParam,
                                             "Invalid prepared statement execution"));
    }
    auto sent = send_all(command);
    if (!sent) {
        return std::unexpected(sent.error());
    }
    return receive_result_until_ready();
}

PostgresVoidResult PostgresClient::close_prepared(std::string_view name)
{
    std::string command;
    command.reserve(protocol::kMessageHeaderSize * 2 + name.size() + 2);
    if (!m_encoder.encode_close_statement_into(command, name) ||
        !m_encoder.encode_sync_into(command)) {
        return std::unexpected(PostgresError(PostgresErrorType::kInvalidParam,
                                             "Invalid prepared statement name"));
    }
    auto sent = send_all(command);
    if (!sent) {
        return std::unexpected(sent.error());
    }
    auto result = receive_result_until_ready();
    if (!result) {
        return std::unexpected(result.error());
    }
    return {};
}

PostgresVoidResult PostgresClient::run_simple_statement(std::string_view sql)
{
    auto result = query(sql);
    if (!result) {
        return std::unexpected(result.error());
    }
    return {};
}

PostgresVoidResult PostgresClient::begin_transaction() { return run_simple_statement("BEGIN"); }

PostgresVoidResult PostgresClient::commit()
{
    const bool was_failed_tx = (m_transaction_status == 'E');
    auto result = query("COMMIT");
    if (!result) {
        return std::unexpected(result.error());
    }
    if (was_failed_tx || result->command_tag() == "ROLLBACK") {
        return std::unexpected(PostgresError(
            PostgresErrorType::kTransaction,
            "25P02",
            "ERROR",
            "Transaction was implicitly rolled back on COMMIT"));
    }
    return {};
}

PostgresVoidResult PostgresClient::rollback() { return run_simple_statement("ROLLBACK"); }
PostgresVoidResult PostgresClient::ping() { return run_simple_statement("SELECT 1"); }

void PostgresClient::close() noexcept
{
    if (m_connected) {
        const std::string terminate = m_encoder.encode_terminate();
        // Terminate is best-effort because the public cleanup boundary is noexcept.
        const auto ignored = send_all(terminate);
        (void)ignored;
    }
    close_socket();
}

} // namespace galay::postgres
