#include "mysql_client.h"

#include "../details/packet_codec_internal.h"
#include "../../galay-kernel/async/async_dns.h"

#include <algorithm>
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
#include <sys/uio.h>
#include <system_error>
#include <unistd.h>

namespace galay::mysql
{

namespace
{

#ifdef MSG_NOSIGNAL
constexpr int kSyncSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSyncSendFlags = 0;
#endif

constexpr const char* kInternalErrorMsg = "internal error";

inline MysqlError make_sys_error(MysqlErrorType type, std::string_view prefix, int err_num)
{
    std::string msg;
    msg.reserve(prefix.size() + 2 + 32);
    msg.append(prefix.data(), prefix.size());
    msg.append(": ");
    msg.append(std::generic_category().message(err_num));
    if (err_num == EAGAIN || err_num == EWOULDBLOCK || err_num == ETIMEDOUT) {
        return MysqlError(MysqlErrorType::kTimeout, std::move(msg));
    }
    return MysqlError(type, std::move(msg));
}

inline bool set_socket_timeval_opt(int fd, int optname, uint32_t timeout_ms) noexcept
{
    struct timeval tv{};
    tv.tv_sec = static_cast<time_t>(timeout_ms / 1000U);
    tv.tv_usec = static_cast<suseconds_t>((timeout_ms % 1000U) * 1000U);
    return ::setsockopt(fd, SOL_SOCKET, optname, &tv, sizeof(tv)) == 0;
}

inline bool ensure_fd_cloexec(int fd) noexcept
{
    const int flags = ::fcntl(fd, F_GETFD, 0);
    if (flags < 0) {
        return false;
    }
    if ((flags & FD_CLOEXEC) != 0) {
        return true;
    }
    return ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == 0;
}

} // namespace

MysqlClient::MysqlClient()
    : m_recv_ring_buffer(kRecvBufferCapacity)
    , m_socket_fd(-1)
    , m_connected(false)
{
    m_encoder.set_max_packet_size(m_max_packet_size);
}

MysqlClient::~MysqlClient()
{
    close();
}

MysqlClient::MysqlClient(MysqlClient&& other) noexcept
    : m_recv_ring_buffer(std::move(other.m_recv_ring_buffer))
    , m_parse_scratch(std::move(other.m_parse_scratch))
    , m_large_frame_buf(std::move(other.m_large_frame_buf))
    , m_row_view_scratch(std::move(other.m_row_view_scratch))
    , m_max_packet_size(other.m_max_packet_size)
    , m_phys_remaining(std::exchange(other.m_phys_remaining, 0))
    , m_server_capabilities(std::exchange(other.m_server_capabilities, 0))
    , m_status_flags(std::exchange(other.m_status_flags, protocol::SERVER_STATUS_AUTOCOMMIT))
    , m_socket_fd(std::exchange(other.m_socket_fd, -1))
    , m_parser(std::move(other.m_parser))
    , m_encoder(std::move(other.m_encoder))
    , m_large_seq_id(std::exchange(other.m_large_seq_id, 0))
    , m_need_continuation_pkt(std::exchange(other.m_need_continuation_pkt, false))
    , m_in_large_frame(std::exchange(other.m_in_large_frame, false))
    , m_large_frame_ready(std::exchange(other.m_large_frame_ready, false))
    , m_connected(std::exchange(other.m_connected, false))
{
}

MysqlClient& MysqlClient::operator=(MysqlClient&& other) noexcept
{
    if (this != &other) {
        close();

        m_recv_ring_buffer = std::move(other.m_recv_ring_buffer);
        m_parse_scratch = std::move(other.m_parse_scratch);
        m_large_frame_buf = std::move(other.m_large_frame_buf);
        m_row_view_scratch = std::move(other.m_row_view_scratch);
        m_max_packet_size = other.m_max_packet_size;
        m_phys_remaining = std::exchange(other.m_phys_remaining, 0);
        m_server_capabilities = std::exchange(other.m_server_capabilities, 0);
        m_status_flags = std::exchange(other.m_status_flags, protocol::SERVER_STATUS_AUTOCOMMIT);
        m_socket_fd = std::exchange(other.m_socket_fd, -1);
        m_parser = std::move(other.m_parser);
        m_encoder = std::move(other.m_encoder);
        m_large_seq_id = std::exchange(other.m_large_seq_id, 0);
        m_need_continuation_pkt = std::exchange(other.m_need_continuation_pkt, false);
        m_in_large_frame = std::exchange(other.m_in_large_frame, false);
        m_large_frame_ready = std::exchange(other.m_large_frame_ready, false);
        m_connected = std::exchange(other.m_connected, false);
    }
    return *this;
}

void MysqlClient::reset_inbound_frame_state() noexcept
{
    m_large_frame_buf.clear();
    if (m_large_frame_buf.capacity() > (1ULL << 20)) {
        std::string{}.swap(m_large_frame_buf);
    }
    m_phys_remaining = 0;
    m_large_seq_id = 0;
    m_need_continuation_pkt = false;
    m_in_large_frame = false;
    m_large_frame_ready = false;
}

void MysqlClient::consume_extracted_packet(size_t ring_consumed) noexcept
{
    if (m_large_frame_ready) {
        reset_inbound_frame_state();
        return;
    }
    if (ring_consumed > 0) {
        m_recv_ring_buffer.consume(ring_consumed);
    }
}

MysqlVoidResult MysqlClient::ensure_clean_inbound_before_command()
{
    if (m_recv_ring_buffer.readable() != 0 ||
        m_in_large_frame ||
        m_large_frame_ready ||
        !m_large_frame_buf.empty()) {
        close_socket();
        return std::unexpected(MysqlError(
            MysqlErrorType::kProtocol,
            "Unread MySQL bytes remain on connection before command"));
    }
    return {};
}

MysqlVoidResult MysqlClient::connect_socket(const std::string& host, uint16_t port,
                                            uint32_t timeout_ms,
                                            bool tcp_no_delay,
                                            uint32_t read_timeout_ms,
                                            uint32_t write_timeout_ms)
{
    close_socket();

    if (host.empty() || port == 0) {
        return std::unexpected(MysqlError(
            MysqlErrorType::kInvalidParam, "MySQL host must be non-empty and port non-zero"));
    }

    auto resolved = galay::kernel::resolve_host_sync(host, port, galay::kernel::IPType::AUTO);
    if (!resolved) {
        return std::unexpected(MysqlError(
            MysqlErrorType::kConnection, "Failed to resolve host: " + host));
    }

    const int family = resolved->is_ipv6() ? AF_INET6 : AF_INET;
#ifdef SOCK_CLOEXEC
    m_socket_fd = ::socket(family, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (m_socket_fd < 0 && (errno == EINVAL || errno == EPROTOTYPE)) {
        m_socket_fd = ::socket(family, SOCK_STREAM, 0);
    }
#else
    m_socket_fd = ::socket(family, SOCK_STREAM, 0);
#endif
    if (m_socket_fd < 0) {
        const int saved_err = errno;
        return std::unexpected(make_sys_error(MysqlErrorType::kConnection, "Failed to create socket", saved_err));
    }

    if (!ensure_fd_cloexec(m_socket_fd)) {
        const int saved_err = errno;
        close_socket();
        return std::unexpected(make_sys_error(MysqlErrorType::kConnection, "Failed to set FD_CLOEXEC", saved_err));
    }

#ifdef SO_NOSIGPIPE
    {
        const int one = 1;
        (void)::setsockopt(m_socket_fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    }
#endif

    const int original_flags = ::fcntl(m_socket_fd, F_GETFL, 0);
    if (original_flags < 0) {
        const int saved_err = errno;
        close_socket();
        return std::unexpected(make_sys_error(MysqlErrorType::kConnection, "Failed to get socket flags", saved_err));
    }

    if (::fcntl(m_socket_fd, F_SETFL, original_flags | O_NONBLOCK) < 0) {
        const int saved_err = errno;
        close_socket();
        return std::unexpected(make_sys_error(MysqlErrorType::kConnection, "Failed to set non-block socket", saved_err));
    }

    const int ret = ::connect(m_socket_fd, resolved->sock_addr(), *resolved->addr_len());
    if (ret < 0) {
        const int connect_err = errno;
        if (connect_err != EINPROGRESS && connect_err != EINTR) {
            close_socket();
            return std::unexpected(make_sys_error(MysqlErrorType::kConnection, "Connect failed", connect_err));
        }
    }

    if (ret < 0) {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(timeout_ms);
        while (true) {
            int wait_ms = -1;
            if (timeout_ms > 0) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) {
                    close_socket();
                    return std::unexpected(MysqlError(MysqlErrorType::kTimeout, "Connection timed out"));
                }
                const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                wait_ms = static_cast<int>(std::clamp<int64_t>(rem, 1, std::numeric_limits<int>::max()));
            }
            struct pollfd pfd{};
            pfd.fd = m_socket_fd;
            pfd.events = POLLOUT;
            const int poll_ret = ::poll(&pfd, 1, wait_ms);
            if (poll_ret < 0) {
                const int saved_err = errno;
                if (saved_err == EINTR) {
                    continue;
                }
                close_socket();
                return std::unexpected(make_sys_error(MysqlErrorType::kConnection, "Poll during connect failed", saved_err));
            }
            if (poll_ret == 0) {
                if (timeout_ms > 0 && std::chrono::steady_clock::now() < deadline) {
                    continue;
                }
                close_socket();
                return std::unexpected(MysqlError(MysqlErrorType::kTimeout, "Connection timed out"));
            }
            break;
        }

        int sock_error = 0;
        socklen_t sock_error_len = sizeof(sock_error);
        if (::getsockopt(m_socket_fd, SOL_SOCKET, SO_ERROR, &sock_error, &sock_error_len) < 0) {
            const int saved_err = errno;
            close_socket();
            return std::unexpected(make_sys_error(MysqlErrorType::kConnection, "getsockopt failed", saved_err));
        }
        if (sock_error != 0) {
            close_socket();
            return std::unexpected(
                make_sys_error(MysqlErrorType::kConnection, "Connect failed", sock_error));
        }
    }

    if (::fcntl(m_socket_fd, F_SETFL, original_flags) < 0) {
        const int saved_err = errno;
        close_socket();
        return std::unexpected(make_sys_error(MysqlErrorType::kConnection, "Failed to restore socket flags", saved_err));
    }

    if (tcp_no_delay) {
        const int nodelay = 1;
        if (::setsockopt(m_socket_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay)) != 0) {
            const int saved_err = errno;
            close_socket();
            return std::unexpected(make_sys_error(MysqlErrorType::kConnection, "Failed to set TCP_NODELAY", saved_err));
        }
    }

    if (read_timeout_ms > 0 && !set_socket_timeval_opt(m_socket_fd, SO_RCVTIMEO, read_timeout_ms)) {
        const int saved_err = errno;
        close_socket();
        return std::unexpected(make_sys_error(MysqlErrorType::kConnection, "Failed to set SO_RCVTIMEO", saved_err));
    }
    if (write_timeout_ms > 0 && !set_socket_timeval_opt(m_socket_fd, SO_SNDTIMEO, write_timeout_ms)) {
        const int saved_err = errno;
        close_socket();
        return std::unexpected(make_sys_error(MysqlErrorType::kConnection, "Failed to set SO_SNDTIMEO", saved_err));
    }

    m_connected = true;
    m_status_flags = protocol::SERVER_STATUS_AUTOCOMMIT;
    m_recv_ring_buffer.clear();
    m_parse_scratch.clear();
    reset_inbound_frame_state();
    return {};
}

void MysqlClient::close_socket() noexcept
{
    if (m_socket_fd >= 0) {
        (void)::close(m_socket_fd); // Best-effort OS fd close during teardown
        m_socket_fd = -1;
    }
    m_connected = false;
    m_status_flags = protocol::SERVER_STATUS_AUTOCOMMIT;
    m_recv_ring_buffer.clear();
    m_parse_scratch.clear();
    reset_inbound_frame_state();
}

MysqlVoidResult MysqlClient::connect(const MysqlConfig& config)
{
    try {
        if (config.ssl_mode != MysqlSslMode::kDisable) {
            return std::unexpected(MysqlError(
                MysqlErrorType::kConnection,
                "Synchronous MysqlClient does not support TLS; use AsyncMysqlClient or set ssl_mode = MysqlSslMode::kDisable"));
        }
        const auto charset_id = protocol::resolve_charset_id(config.charset);
        if (!charset_id) {
            return std::unexpected(charset_id.error());
        }

        m_max_packet_size = config.max_packet_size > 0
            ? config.max_packet_size
            : protocol::MYSQL_DEFAULT_MAX_PACKET_SIZE;
        m_encoder.set_max_packet_size(m_max_packet_size);

        auto conn_result = connect_socket(config.host,
                                          config.port,
                                          config.connect_timeout_ms,
                                          config.tcp_no_delay,
                                          config.read_timeout_ms,
                                          config.write_timeout_ms);
        if (!conn_result) {
            return std::unexpected(conn_result.error());
        }

        size_t hs_consumed = 0;
        auto pkt_result = recv_packet_view(hs_consumed);
        if (!pkt_result) {
            close_socket();
            return std::unexpected(pkt_result.error());
        }
        const auto hs_pkt = pkt_result.value();

        if (hs_pkt.payload_len == 0) {
            consume_extracted_packet(hs_consumed);
            close_socket();
            return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Empty handshake payload"));
        }

        if (static_cast<uint8_t>(hs_pkt.payload[0]) == 0xFF) {
            auto err = m_parser.parse_err(hs_pkt.payload, hs_pkt.payload_len, protocol::CLIENT_PROTOCOL_41);
            consume_extracted_packet(hs_consumed);
            close_socket();
            if (err) {
                return std::unexpected(MysqlError(MysqlErrorType::kServer, err->error_code, err->error_message));
            }
            return std::unexpected(MysqlError(MysqlErrorType::kConnection, "Server sent error during handshake"));
        }

        const uint8_t seq_id = hs_pkt.sequence_id;
        auto hs = m_parser.parse_handshake(hs_pkt.payload, hs_pkt.payload_len);
        consume_extracted_packet(hs_consumed);
        if (!hs) {
            close_socket();
            return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse handshake"));
        }
        m_server_capabilities = hs->capability_flags;

        protocol::HandshakeResponse41 resp;
        resp.capability_flags = protocol::CLIENT_PROTOCOL_41
            | protocol::CLIENT_SECURE_CONNECTION
            | protocol::CLIENT_PLUGIN_AUTH
            | protocol::CLIENT_TRANSACTIONS
            | protocol::CLIENT_MULTI_RESULTS
            | protocol::CLIENT_PS_MULTI_RESULTS
            | protocol::CLIENT_DEPRECATE_EOF
            | protocol::CLIENT_PLUGIN_AUTH_LENENC_CLIENT_DATA;

        if (config.multi_statements) {
            resp.capability_flags |= protocol::CLIENT_MULTI_STATEMENTS;
        }
        if (!config.database.empty()) {
            resp.capability_flags |= protocol::CLIENT_CONNECT_WITH_DB;
        }

        resp.capability_flags &= hs->capability_flags;
        m_server_capabilities = resp.capability_flags;
        resp.max_packet_size = m_max_packet_size > 0xFFFFFFFFULL
            ? 0xFFFFFFFFU
            : static_cast<uint32_t>(m_max_packet_size);
        resp.character_set = *charset_id;
        resp.username = config.username;
        resp.database = config.database;
        resp.auth_plugin_name = hs->auth_plugin_name;

        std::string auth_plugin_name = hs->auth_plugin_name;
        std::string auth_plugin_data = hs->auth_plugin_data;
        auto initial_auth = protocol::AuthPlugin::auth_response_for_plugin(
            auth_plugin_name,
            config.password,
            auth_plugin_data);
        if (initial_auth) {
            resp.auth_response = std::move(initial_auth.value());
        } else {
            resp.auth_response = protocol::AuthPlugin::native_password_auth(config.password, hs->auth_plugin_data);
            resp.auth_plugin_name = "mysql_native_password";
            auth_plugin_name = resp.auth_plugin_name;
        }

        auto auth_packet = m_encoder.encode_handshake_response(resp, static_cast<uint8_t>(seq_id + 1));
        if (auth_packet.empty()) {
            close_socket();
            return std::unexpected(MysqlError(
                MysqlErrorType::kInvalidParam, "Failed to encode MySQL handshake response"));
        }
        auto send_result = send_all(auth_packet);
        if (!send_result) {
            close_socket();
            return std::unexpected(send_result.error());
        }

        auto auth_stage = protocol::AuthStage::InitialResponse;
        while (true) {
            size_t auth_consumed = 0;
            auto auth_result = recv_packet_view(auth_consumed);
            if (!auth_result) {
                close_socket();
                return std::unexpected(auth_result.error());
            }
            const auto auth_pkt = auth_result.value();
            const uint8_t auth_seq = auth_pkt.sequence_id;

            if (auth_pkt.payload_len == 0) {
                consume_extracted_packet(auth_consumed);
                close_socket();
                return std::unexpected(MysqlError(MysqlErrorType::kAuth, "Empty auth response"));
            }

            const uint8_t first_byte = static_cast<uint8_t>(auth_pkt.payload[0]);
            if (first_byte == 0x00) {
                auto ok = m_parser.parse_ok(auth_pkt.payload, auth_pkt.payload_len, m_server_capabilities);
                consume_extracted_packet(auth_consumed);
                if (!ok) {
                    close_socket();
                    return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse auth OK packet"));
                }
                m_status_flags = ok->status_flags;
                return {};
            }

            if (first_byte == 0xFF) {
                auto err = m_parser.parse_err(auth_pkt.payload, auth_pkt.payload_len, m_server_capabilities);
                consume_extracted_packet(auth_consumed);
                close_socket();
                if (err) {
                    return std::unexpected(MysqlError(MysqlErrorType::kAuth, err->error_code, err->error_message));
                }
                return std::unexpected(MysqlError(MysqlErrorType::kAuth, "Authentication failed"));
            }

            if (!protocol::accepts_auth_continuation(auth_stage, first_byte, auth_plugin_name)) {
                consume_extracted_packet(auth_consumed);
                close_socket();
                return std::unexpected(MysqlError(MysqlErrorType::kAuth, "Unexpected auth continuation"));
            }
            if (first_byte == 0xFE) {
                auto auth_switch = m_parser.parse_auth_switch_request(auth_pkt.payload, auth_pkt.payload_len);
                consume_extracted_packet(auth_consumed);
                if (!auth_switch) {
                    close_socket();
                    return std::unexpected(MysqlError(MysqlErrorType::kAuth, "Failed to parse auth switch request"));
                }

                auth_plugin_name = std::move(auth_switch->auth_plugin_name);
                auth_plugin_data = std::move(auth_switch->auth_plugin_data);
                auto switched_auth = protocol::AuthPlugin::auth_response_for_plugin(
                    auth_plugin_name,
                    config.password,
                    auth_plugin_data);
                if (!switched_auth) {
                    close_socket();
                    return std::unexpected(MysqlError(MysqlErrorType::kAuth, switched_auth.error()));
                }

                auto switched_packet = protocol::wrap_mysql_payload(
                    *switched_auth, static_cast<uint8_t>(auth_seq + 1), m_max_packet_size);
                if (switched_packet.empty()) {
                    close_socket();
                    return std::unexpected(MysqlError(MysqlErrorType::kBufferOverflow, "Auth switch packet too large"));
                }
                auto switched_result = send_all(switched_packet);
                if (!switched_result) {
                    close_socket();
                    return std::unexpected(switched_result.error());
                }
                auth_stage = protocol::AuthStage::SwitchedPlugin;
                continue;
            }

            auth_stage = protocol::AuthStage::AwaitFinalResult;
            const uint8_t sub_code =
                auth_pkt.payload_len == 2 ? static_cast<uint8_t>(auth_pkt.payload[1]) : 0;
            consume_extracted_packet(auth_consumed);

            if (sub_code == 0x03) {
                continue;
            }

            if (sub_code == 0x04) {
                const std::string public_key_request(1, '\x02');
                auto request_packet = protocol::wrap_mysql_payload(
                    public_key_request, static_cast<uint8_t>(auth_seq + 1), m_max_packet_size);
                if (request_packet.empty()) {
                    close_socket();
                    return std::unexpected(MysqlError(MysqlErrorType::kBufferOverflow, "Public key request packet too large"));
                }
                auto request_result = send_all(request_packet);
                if (!request_result) {
                    close_socket();
                    return std::unexpected(request_result.error());
                }

                size_t pk_consumed = 0;
                auto public_key_result = recv_packet_view(pk_consumed);
                if (!public_key_result) {
                    close_socket();
                    return std::unexpected(public_key_result.error());
                }
                const auto pk_pkt = public_key_result.value();
                const uint8_t public_key_seq = pk_pkt.sequence_id;

                if (pk_pkt.payload_len == 0) {
                    consume_extracted_packet(pk_consumed);
                    close_socket();
                    return std::unexpected(MysqlError(MysqlErrorType::kAuth, "Empty public key response"));
                }
                if (static_cast<uint8_t>(pk_pkt.payload[0]) == 0xFF) {
                    auto err = m_parser.parse_err(pk_pkt.payload,
                                                  pk_pkt.payload_len,
                                                  m_server_capabilities);
                    consume_extracted_packet(pk_consumed);
                    close_socket();
                    if (err) {
                        return std::unexpected(MysqlError(MysqlErrorType::kAuth,
                                                          err->error_code,
                                                          err->error_message));
                    }
                    return std::unexpected(MysqlError(MysqlErrorType::kAuth,
                                                      "Public key request failed"));
                }

                std::string_view public_key_data(pk_pkt.payload, pk_pkt.payload_len);
                if (!public_key_data.empty() &&
                    static_cast<uint8_t>(public_key_data.front()) == 0x01) {
                    public_key_data.remove_prefix(1);
                }

                auto encrypted = protocol::AuthPlugin::caching_sha2_full_auth(config.password,
                                                                              auth_plugin_data,
                                                                              public_key_data);
                consume_extracted_packet(pk_consumed);
                if (!encrypted) {
                    close_socket();
                    return std::unexpected(MysqlError(MysqlErrorType::kAuth, encrypted.error()));
                }

                auto encrypted_packet = protocol::wrap_mysql_payload(
                    *encrypted, static_cast<uint8_t>(public_key_seq + 1), m_max_packet_size);
                if (encrypted_packet.empty()) {
                    close_socket();
                    return std::unexpected(MysqlError(MysqlErrorType::kBufferOverflow, "Encrypted auth packet too large"));
                }
                auto encrypted_result = send_all(encrypted_packet);
                if (!encrypted_result) {
                    close_socket();
                    return std::unexpected(encrypted_result.error());
                }
                continue;
            }

            close_socket();
            return std::unexpected(MysqlError(MysqlErrorType::kAuth, "Full auth not supported"));
        }
    } catch (...) {
        if (m_connected || m_socket_fd >= 0) {
            close_socket();
        }
        return std::unexpected(MysqlError(MysqlErrorType::kInternal, kInternalErrorMsg));
    }
}

MysqlVoidResult MysqlClient::connect(const std::string& host, uint16_t port,
                                     const std::string& user, const std::string& password,
                                     const std::string& database)
{
    try {
        return connect(MysqlConfig::create(host, port, user, password, database));
    } catch (...) {
        if (m_connected || m_socket_fd >= 0) {
            close_socket();
        }
        return std::unexpected(MysqlError(MysqlErrorType::kInternal, kInternalErrorMsg));
    }
}

MysqlVoidResult MysqlClient::send_all(std::string_view data)
{
    if (!m_connected) {
        return std::unexpected(MysqlError(MysqlErrorType::kConnectionClosed, "Not connected"));
    }

    size_t total_sent = 0;
    while (total_sent < data.size()) {
        const ssize_t n = ::send(m_socket_fd,
                                 data.data() + total_sent,
                                 data.size() - total_sent,
                                 kSyncSendFlags);
        if (n < 0) {
            const int saved_err = errno;
            if (saved_err == EINTR) {
                continue;
            }
            close_socket();
            return std::unexpected(make_sys_error(MysqlErrorType::kSend, "Send failed", saved_err));
        }
        if (n == 0) {
            close_socket();
            return std::unexpected(MysqlError(MysqlErrorType::kConnectionClosed,
                                              "Connection closed during send"));
        }
        total_sent += static_cast<size_t>(n);
    }

    return {};
}

MysqlVoidResult MysqlClient::send_allv(std::span<const struct iovec> iovecs)
{
    if (!m_connected) {
        return std::unexpected(MysqlError(MysqlErrorType::kConnectionClosed, "Not connected"));
    }
    if (iovecs.empty()) {
        return {};
    }

    size_t iov_index = 0;
    size_t iov_offset = 0;

#ifdef IOV_MAX
    static constexpr int kMaxWritevIov = IOV_MAX > 0 ? IOV_MAX : 1024;
#else
    static constexpr int kMaxWritevIov = 1024;
#endif

    while (iov_index < iovecs.size()) {
        struct iovec window[kMaxWritevIov];
        int window_count = 0;

        size_t cursor = iov_index;
        size_t cursor_offset = iov_offset;
        while (cursor < iovecs.size() && window_count < kMaxWritevIov) {
            const auto& src = iovecs[cursor];
            if (src.iov_len == 0 || cursor_offset >= src.iov_len) {
                ++cursor;
                cursor_offset = 0;
                continue;
            }

            struct iovec out{};
            out.iov_base = static_cast<char*>(src.iov_base) + cursor_offset;
            out.iov_len = src.iov_len - cursor_offset;
            window[window_count++] = out;
            ++cursor;
            cursor_offset = 0;
        }

        if (window_count == 0) {
            break;
        }

        struct msghdr msg{};
        msg.msg_iov = window;
        msg.msg_iovlen = static_cast<decltype(msg.msg_iovlen)>(window_count);

        const ssize_t n = ::sendmsg(m_socket_fd, &msg, kSyncSendFlags);
        if (n < 0) {
            const int saved_err = errno;
            if (saved_err == EINTR) {
                continue;
            }
            close_socket();
            return std::unexpected(make_sys_error(MysqlErrorType::kSend, "Sendmsg failed", saved_err));
        }
        if (n == 0) {
            close_socket();
            return std::unexpected(MysqlError(MysqlErrorType::kConnectionClosed,
                                              "Connection closed during writev"));
        }

        size_t sent = static_cast<size_t>(n);
        while (sent > 0 && iov_index < iovecs.size()) {
            const size_t cur_len = iovecs[iov_index].iov_len;
            if (cur_len == 0) {
                ++iov_index;
                iov_offset = 0;
                continue;
            }

            const size_t remaining = cur_len - iov_offset;
            if (sent < remaining) {
                iov_offset += sent;
                sent = 0;
            } else {
                sent -= remaining;
                ++iov_index;
                iov_offset = 0;
            }
        }
    }

    return {};
}

MysqlVoidResult MysqlClient::recv_into_ring_buffer()
{
    if (!m_connected) {
        return std::unexpected(MysqlError(MysqlErrorType::kConnectionClosed, "Not connected"));
    }

    struct iovec write_iovecs[2];
    const size_t write_count = m_recv_ring_buffer.get_write_iovecs(write_iovecs, 2);
    if (write_count == 0) {
        close_socket();
        return std::unexpected(MysqlError(MysqlErrorType::kBufferOverflow,
                                          "Ring buffer exhausted before parsing complete MySQL responses"));
    }

    ssize_t n = -1;
    int saved_err = 0;
    while (true) {
        n = ::readv(m_socket_fd, write_iovecs, static_cast<int>(write_count));
        if (n < 0) {
            saved_err = errno;
            if (saved_err == EINTR) {
                continue;
            }
        }
        break;
    }

    if (n < 0) {
        close_socket();
        return std::unexpected(make_sys_error(MysqlErrorType::kRecv, "Readv failed", saved_err));
    }

    if (n == 0) {
        close_socket();
        return std::unexpected(MysqlError(MysqlErrorType::kConnectionClosed,
                                          "Connection closed during recv"));
    }

    m_recv_ring_buffer.produce(static_cast<size_t>(n));
    return {};
}

std::expected<std::optional<protocol::MysqlParser::PacketView>, MysqlError>
MysqlClient::try_extract_packet_view(size_t& consumed)
{
    auto res = detail::extract_next_packet_from_ring(
        m_recv_ring_buffer,
        m_parse_scratch,
        m_large_frame_buf,
        m_phys_remaining,
        m_large_seq_id,
        m_need_continuation_pkt,
        m_in_large_frame,
        m_large_frame_ready,
        m_max_packet_size,
        consumed);
    if (!res) {
        close_socket();
    }
    return res;
}

std::expected<protocol::MysqlParser::PacketView, MysqlError>
MysqlClient::recv_packet_view(size_t& consumed)
{
    while (true) {
        consumed = 0;
        auto parsed = try_extract_packet_view(consumed);
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        if (parsed->has_value()) {
            return parsed->value();
        }

        auto recv_result = recv_into_ring_buffer();
        if (!recv_result) {
            return std::unexpected(recv_result.error());
        }
    }
}

MysqlResult MysqlClient::query(const std::string& sql)
{
    bool wire_touched = false;
    try {
        auto cmd = m_encoder.encode_query(sql, 0);
        if (cmd.empty()) {
            return std::unexpected(MysqlError(MysqlErrorType::kInvalidParam,
                                              "MySQL query exceeds max_packet_size"));
        }
        if (!m_connected) {
            return std::unexpected(MysqlError(MysqlErrorType::kConnectionClosed, "Not connected"));
        }
        if (auto clean = ensure_clean_inbound_before_command(); !clean) {
            return std::unexpected(clean.error());
        }

        wire_touched = true;
        auto send_result = send_all(cmd);
        if (!send_result) {
            return std::unexpected(send_result.error());
        }
        return receive_result_set(false);
    } catch (...) {
        if (wire_touched || m_in_large_frame || m_large_frame_ready) {
            close_socket();
        }
        return std::unexpected(MysqlError(MysqlErrorType::kInternal, kInternalErrorMsg));
    }
}

MysqlBatchResult MysqlClient::batch(std::span<const protocol::MysqlCommandView> commands)
{
    bool wire_touched = false;
    try {
        std::vector<MysqlResultSet> results;
        if (commands.empty()) {
            return results;
        }

        std::vector<struct iovec> iovecs;
        iovecs.reserve(commands.size());
        for (const auto& cmd : commands) {
            if (cmd.encoded.empty()) {
                return std::unexpected(MysqlError(MysqlErrorType::kInvalidParam,
                                                  "Batch command encoded payload is empty"));
            }
            const uint8_t raw_cmd = cmd.encoded.size() > protocol::MYSQL_PACKET_HEADER_SIZE
                ? static_cast<uint8_t>(cmd.encoded[protocol::MYSQL_PACKET_HEADER_SIZE])
                : 0;
            if (cmd.kind == protocol::MysqlCommandKind::StmtPrepare ||
                cmd.kind == protocol::MysqlCommandKind::Quit ||
                raw_cmd == static_cast<uint8_t>(protocol::CommandType::COM_STMT_PREPARE) ||
                raw_cmd == static_cast<uint8_t>(protocol::CommandType::COM_QUIT)) {
                return std::unexpected(MysqlError(
                    MysqlErrorType::kInvalidParam,
                    "Batch command kind is unsupported for text result-set batch()"));
            }
            struct iovec iov{};
            iov.iov_base = const_cast<char*>(cmd.encoded.data());
            iov.iov_len = cmd.encoded.size();
            iovecs.push_back(iov);
        }

        if (!m_connected) {
            return std::unexpected(MysqlError(MysqlErrorType::kConnectionClosed, "Not connected"));
        }
        if (auto clean = ensure_clean_inbound_before_command(); !clean) {
            return std::unexpected(clean.error());
        }

        wire_touched = true;
        auto send_result = send_allv(std::span<const struct iovec>(iovecs.data(), iovecs.size()));
        if (!send_result) {
            return std::unexpected(send_result.error());
        }

        results.reserve(commands.size());
        std::optional<MysqlError> first_server_err;
        for (size_t i = 0; i < commands.size(); ++i) {
            auto one = receive_result_set(false);
            if (!one) {
                if (one.error().type() == MysqlErrorType::kServer && m_connected) {
                    if (!first_server_err.has_value()) {
                        first_server_err = std::move(one.error());
                    }
                    continue;
                }
                return std::unexpected(one.error());
            }
            if (!first_server_err.has_value()) {
                results.push_back(std::move(one.value()));
            }
        }

        if (first_server_err.has_value()) {
            return std::unexpected(std::move(*first_server_err));
        }
        return results;
    } catch (...) {
        if (wire_touched || m_in_large_frame || m_large_frame_ready) {
            close_socket();
        }
        return std::unexpected(MysqlError(MysqlErrorType::kInternal, kInternalErrorMsg));
    }
}

MysqlBatchResult MysqlClient::pipeline(std::span<const std::string_view> sqls)
{
    try {
        if (sqls.empty()) {
            return std::vector<MysqlResultSet>{};
        }

        size_t reserve_bytes = 0;
        for (const auto sql : sqls) {
            if (m_max_packet_size < 1U || sql.size() > m_max_packet_size - 1U) {
                return std::unexpected(MysqlError(
                    MysqlErrorType::kInvalidParam,
                    "MySQL pipeline command exceeds max_packet_size"));
            }
            const size_t wire_bytes = protocol::detail::estimate_simple_command_wire_bytes(sql.size());
            if (wire_bytes == 0 || reserve_bytes > std::numeric_limits<size_t>::max() - wire_bytes) {
                return std::unexpected(MysqlError(
                    MysqlErrorType::kInvalidParam,
                    "MySQL pipeline total encoded size overflows"));
            }
            reserve_bytes += wire_bytes;
        }

        protocol::MysqlCommandBuilder builder;
        builder.set_max_packet_size(m_max_packet_size);
        builder.reserve(sqls.size(), reserve_bytes);
        for (const auto sql : sqls) {
            builder.append_query(sql);
        }

        return batch(builder.commands());
    } catch (...) {
        return std::unexpected(MysqlError(MysqlErrorType::kInternal, kInternalErrorMsg));
    }
}

MysqlVoidResult MysqlClient::receive_single_result_set(bool binary_protocol,
                                                       bool discard_rows,
                                                       MysqlResultSet& rs)
{
    size_t hdr_consumed = 0;
    auto pkt_result = recv_packet_view(hdr_consumed);
    if (!pkt_result) {
        return std::unexpected(pkt_result.error());
    }
    const auto hdr_pkt = pkt_result.value();

    if (hdr_pkt.payload_len == 0) {
        consume_extracted_packet(hdr_consumed);
        close_socket();
        return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Empty server payload"));
    }

    const uint8_t first_byte = static_cast<uint8_t>(hdr_pkt.payload[0]);

    if (first_byte == 0xFF) {
        auto err = m_parser.parse_err(hdr_pkt.payload, hdr_pkt.payload_len, m_server_capabilities);
        consume_extracted_packet(hdr_consumed);
        if (err) {
            return std::unexpected(MysqlError(MysqlErrorType::kServer, err->error_code, err->error_message));
        }
        close_socket();
        return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Malformed ERR packet"));
    }

    if (first_byte == 0x00) {
        auto ok = m_parser.parse_ok(hdr_pkt.payload, hdr_pkt.payload_len, m_server_capabilities);
        consume_extracted_packet(hdr_consumed);
        if (!ok) {
            close_socket();
            return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse OK packet"));
        }

        m_status_flags = ok->status_flags;
        if (!discard_rows) {
            rs.set_affected_rows(ok->affected_rows);
            rs.set_last_insert_id(ok->last_insert_id);
            rs.set_warnings(ok->warnings);
            rs.set_status_flags(ok->status_flags);
            rs.set_info(std::move(ok->info));
        }
        return {};
    }

    if (first_byte == 0xFB) {
        consume_extracted_packet(hdr_consumed);
        close_socket();
        return std::unexpected(
            MysqlError(MysqlErrorType::kProtocol, "MySQL LOCAL INFILE request is not supported"));
    }

    size_t int_consumed = 0;
    auto col_count_result = protocol::read_len_enc_int(hdr_pkt.payload, hdr_pkt.payload_len, int_consumed);
    const size_t hdr_len = hdr_pkt.payload_len;
    consume_extracted_packet(hdr_consumed);
    if (!col_count_result || col_count_result.value() == 0 ||
        col_count_result.value() > 65535 || int_consumed != hdr_len) {
        close_socket();
        return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse column count"));
    }

    const uint64_t col_count = col_count_result.value();
    MysqlResultSet local_fields_holder;
    MysqlResultSet& target_rs = discard_rows ? local_fields_holder : rs;
    target_rs.reserve_fields(static_cast<size_t>(col_count));

    for (uint64_t i = 0; i < col_count; ++i) {
        size_t col_consumed = 0;
        auto col_pkt = recv_packet_view(col_consumed);
        if (!col_pkt) {
            return std::unexpected(col_pkt.error());
        }

        auto col = m_parser.parse_column_definition(col_pkt->payload, col_pkt->payload_len);
        consume_extracted_packet(col_consumed);
        if (!col) {
            close_socket();
            return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse column definition"));
        }

        MysqlField field(std::move(col->name),
                         static_cast<MysqlFieldType>(col->column_type),
                         col->flags,
                         col->column_length,
                         col->decimals);
        if (!discard_rows) {
            field.set_catalog(std::move(col->catalog));
            field.set_schema(std::move(col->schema));
            field.set_table(std::move(col->table));
            field.set_org_table(std::move(col->org_table));
            field.set_org_name(std::move(col->org_name));
            field.set_character_set(col->character_set);
        }
        target_rs.add_field(std::move(field));
    }

    const bool deprecate_eof = (m_server_capabilities & protocol::CLIENT_DEPRECATE_EOF) != 0;
    if (!deprecate_eof) {
        size_t eof_consumed = 0;
        auto eof_pkt = recv_packet_view(eof_consumed);
        if (!eof_pkt) {
            return std::unexpected(eof_pkt.error());
        }
        if (eof_pkt->payload_len > 0 && static_cast<uint8_t>(eof_pkt->payload[0]) == 0xFF) {
            auto err = m_parser.parse_err(eof_pkt->payload, eof_pkt->payload_len, m_server_capabilities);
            consume_extracted_packet(eof_consumed);
            if (err) {
                return std::unexpected(
                    MysqlError(MysqlErrorType::kServer, err->error_code, err->error_message));
            }
            close_socket();
            return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Malformed column ERR packet"));
        }
        auto eof = m_parser.parse_eof(eof_pkt->payload, eof_pkt->payload_len);
        consume_extracted_packet(eof_consumed);
        if (!eof) {
            close_socket();
            return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse column EOF packet"));
        }
        m_status_flags = eof->status_flags;
    }

    while (true) {
        size_t row_consumed = 0;
        auto row_pkt = recv_packet_view(row_consumed);
        if (!row_pkt) {
            return std::unexpected(row_pkt.error());
        }

        if (row_pkt->payload_len == 0) {
            consume_extracted_packet(row_consumed);
            close_socket();
            return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Empty row payload"));
        }

        const uint8_t fb = static_cast<uint8_t>(row_pkt->payload[0]);
        const bool is_eof_or_ok = fb == 0xFE &&
            (deprecate_eof
                ? (row_pkt->payload_len < protocol::MYSQL_MAX_PACKET_SIZE)
                : (row_pkt->payload_len < 9U));
        if (is_eof_or_ok) {
            if (deprecate_eof) {
                auto ok = m_parser.parse_ok(row_pkt->payload, row_pkt->payload_len, m_server_capabilities);
                consume_extracted_packet(row_consumed);
                if (!ok) {
                    close_socket();
                    return std::unexpected(
                        MysqlError(MysqlErrorType::kProtocol, "Failed to parse result-set OK packet"));
                }
                m_status_flags = ok->status_flags;
                if (!discard_rows) {
                    rs.set_warnings(ok->warnings);
                    rs.set_status_flags(ok->status_flags);
                }
            } else {
                auto eof = m_parser.parse_eof(row_pkt->payload, row_pkt->payload_len);
                consume_extracted_packet(row_consumed);
                if (!eof) {
                    close_socket();
                    return std::unexpected(
                        MysqlError(MysqlErrorType::kProtocol, "Failed to parse result-set EOF packet"));
                }
                m_status_flags = eof->status_flags;
                if (!discard_rows) {
                    rs.set_warnings(eof->warnings);
                    rs.set_status_flags(eof->status_flags);
                }
            }
            break;
        }

        if (fb == 0xFF) {
            auto err = m_parser.parse_err(row_pkt->payload, row_pkt->payload_len, m_server_capabilities);
            consume_extracted_packet(row_consumed);
            if (err) {
                return std::unexpected(MysqlError(MysqlErrorType::kServer, err->error_code, err->error_message));
            }
            close_socket();
            return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Malformed row ERR packet"));
        }

        if (discard_rows) {
            if (binary_protocol) {
                auto row = m_parser.parse_binary_row(row_pkt->payload, row_pkt->payload_len, target_rs.fields());
                if (!row) {
                    const auto terr = m_parser.parse_text_row_view_into(
                        row_pkt->payload, row_pkt->payload_len, static_cast<size_t>(col_count), m_row_view_scratch);
                    consume_extracted_packet(row_consumed);
                    if (terr != protocol::ParseError::kSuccess) {
                        close_socket();
                        return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse trailing row"));
                    }
                    continue;
                }
                consume_extracted_packet(row_consumed);
            } else {
                const auto terr = m_parser.parse_text_row_view_into(
                    row_pkt->payload, row_pkt->payload_len, static_cast<size_t>(col_count), m_row_view_scratch);
                consume_extracted_packet(row_consumed);
                if (terr != protocol::ParseError::kSuccess) {
                    close_socket();
                    return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse trailing text row"));
                }
            }
            continue;
        }

        const auto row_err = binary_protocol
            ? m_parser.parse_binary_row_into_result(row_pkt->payload, row_pkt->payload_len, rs.fields(), rs)
            : m_parser.parse_text_row_into_result(
                  row_pkt->payload, row_pkt->payload_len, static_cast<size_t>(col_count), rs);
        consume_extracted_packet(row_consumed);
        if (row_err != protocol::ParseError::kSuccess) {
            close_socket();
            return std::unexpected(MysqlError(
                MysqlErrorType::kProtocol,
                binary_protocol ? "Failed to parse binary row" : "Failed to parse text row"));
        }
    }

    return {};
}

MysqlResult MysqlClient::receive_result_set(bool binary_protocol)
{
    MysqlResultSet rs;
    if (auto first = receive_single_result_set(binary_protocol, false, rs); !first) {
        if ((m_status_flags & protocol::SERVER_MORE_RESULTS_EXISTS) != 0) {
            close_socket();
        }
        return std::unexpected(std::move(first.error()));
    }

    while ((m_status_flags & protocol::SERVER_MORE_RESULTS_EXISTS) != 0) {
        MysqlResultSet discarded;
        if (auto extra = receive_single_result_set(binary_protocol, true, discarded); !extra) {
            if ((m_status_flags & protocol::SERVER_MORE_RESULTS_EXISTS) != 0) {
                close_socket();
            }
            return std::unexpected(std::move(extra.error()));
        }
        rs.set_status_flags(m_status_flags);
    }

    return rs;
}

std::expected<MysqlClient::PrepareResult, MysqlError> MysqlClient::prepare(const std::string& sql)
{
    bool wire_touched = false;
    try {
        if (!m_connected) {
            return std::unexpected(MysqlError(MysqlErrorType::kConnectionClosed, "Not connected"));
        }
        auto cmd = m_encoder.encode_stmt_prepare(sql, 0);
        if (cmd.empty()) {
            return std::unexpected(MysqlError(MysqlErrorType::kInvalidParam,
                                              "MySQL prepare exceeds max_packet_size"));
        }
        if (auto clean = ensure_clean_inbound_before_command(); !clean) {
            return std::unexpected(clean.error());
        }

        wire_touched = true;
        auto send_result = send_all(cmd);
        if (!send_result) {
            return std::unexpected(send_result.error());
        }

        size_t ok_consumed = 0;
        auto pkt_result = recv_packet_view(ok_consumed);
        if (!pkt_result) {
            return std::unexpected(pkt_result.error());
        }
        const auto pkt = pkt_result.value();

        if (pkt.payload_len == 0) {
            consume_extracted_packet(ok_consumed);
            close_socket();
            return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Empty prepare response"));
        }

        if (static_cast<uint8_t>(pkt.payload[0]) == 0xFF) {
            auto err = m_parser.parse_err(pkt.payload, pkt.payload_len, m_server_capabilities);
            consume_extracted_packet(ok_consumed);
            if (err) {
                return std::unexpected(MysqlError(MysqlErrorType::kPreparedStmt,
                                                  err->error_code,
                                                  err->error_message));
            }
            close_socket();
            return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Malformed prepare ERR packet"));
        }

        auto ok = m_parser.parse_stmt_prepare_ok(pkt.payload, pkt.payload_len);
        consume_extracted_packet(ok_consumed);
        if (!ok) {
            close_socket();
            return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse prepare ok"));
        }

        for (uint16_t i = 0; i < ok->num_params; ++i) {
            size_t p_consumed = 0;
            auto p = recv_packet_view(p_consumed);
            if (!p) return std::unexpected(p.error());
            const auto parsed_col = m_parser.parse_column_definition(p->payload, p->payload_len);
            consume_extracted_packet(p_consumed);
            if (!parsed_col) {
                close_socket();
                return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse prepare param def"));
            }
        }
        if (ok->num_params > 0 && !(m_server_capabilities & protocol::CLIENT_DEPRECATE_EOF)) {
            size_t eof_consumed = 0;
            auto eof_pkt = recv_packet_view(eof_consumed);
            if (!eof_pkt) return std::unexpected(eof_pkt.error());
            auto eof = m_parser.parse_eof(eof_pkt->payload, eof_pkt->payload_len);
            consume_extracted_packet(eof_consumed);
            if (!eof) {
                close_socket();
                return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse prepare param EOF"));
            }
            m_status_flags = eof->status_flags;
        }

        for (uint16_t i = 0; i < ok->num_columns; ++i) {
            size_t c_consumed = 0;
            auto c = recv_packet_view(c_consumed);
            if (!c) return std::unexpected(c.error());
            const auto parsed_col = m_parser.parse_column_definition(c->payload, c->payload_len);
            consume_extracted_packet(c_consumed);
            if (!parsed_col) {
                close_socket();
                return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse prepare column def"));
            }
        }
        if (ok->num_columns > 0 && !(m_server_capabilities & protocol::CLIENT_DEPRECATE_EOF)) {
            size_t eof_consumed = 0;
            auto eof_pkt = recv_packet_view(eof_consumed);
            if (!eof_pkt) return std::unexpected(eof_pkt.error());
            auto eof = m_parser.parse_eof(eof_pkt->payload, eof_pkt->payload_len);
            consume_extracted_packet(eof_consumed);
            if (!eof) {
                close_socket();
                return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse prepare column EOF"));
            }
            m_status_flags = eof->status_flags;
        }

        return PrepareResult{ok->statement_id, ok->num_columns, ok->num_params};
    } catch (...) {
        if (wire_touched || m_in_large_frame || m_large_frame_ready) {
            close_socket();
        }
        return std::unexpected(MysqlError(MysqlErrorType::kInternal, kInternalErrorMsg));
    }
}

MysqlResult MysqlClient::stmt_execute(uint32_t stmt_id,
                                      const std::vector<std::optional<std::string>>& params,
                                      const std::vector<uint8_t>& param_types)
{
    bool wire_touched = false;
    try {
        if (!m_connected) {
            return std::unexpected(MysqlError(MysqlErrorType::kConnectionClosed, "Not connected"));
        }
        auto cmd = m_encoder.encode_stmt_execute(stmt_id, params, param_types, 0);
        if (cmd.empty()) {
            return std::unexpected(MysqlError(MysqlErrorType::kInvalidParam,
                                              "MySQL statement execute invalid or exceeds max_packet_size"));
        }
        if (auto clean = ensure_clean_inbound_before_command(); !clean) {
            return std::unexpected(clean.error());
        }

        wire_touched = true;
        auto send_result = send_all(cmd);
        if (!send_result) {
            return std::unexpected(send_result.error());
        }
        return receive_result_set(true);
    } catch (...) {
        if (wire_touched || m_in_large_frame || m_large_frame_ready) {
            close_socket();
        }
        return std::unexpected(MysqlError(MysqlErrorType::kInternal, kInternalErrorMsg));
    }
}

MysqlVoidResult MysqlClient::stmt_close(uint32_t stmt_id)
{
    bool wire_touched = false;
    try {
        auto cmd = m_encoder.encode_stmt_close(stmt_id, 0);
        if (cmd.empty()) {
            return std::unexpected(MysqlError(MysqlErrorType::kInvalidParam,
                                              "MySQL stmt_close exceeds max_packet_size"));
        }
        if (!m_connected) {
            return std::unexpected(MysqlError(MysqlErrorType::kConnectionClosed, "Not connected"));
        }
        if (auto clean = ensure_clean_inbound_before_command(); !clean) {
            return std::unexpected(clean.error());
        }
        wire_touched = true;
        return send_all(cmd);
    } catch (...) {
        if (wire_touched || m_in_large_frame || m_large_frame_ready) {
            close_socket();
        }
        return std::unexpected(MysqlError(MysqlErrorType::kInternal, kInternalErrorMsg));
    }
}

MysqlVoidResult MysqlClient::run_simple_statement(const std::string& sql)
{
    auto result = query(sql);
    if (!result) {
        return std::unexpected(result.error());
    }
    return {};
}

MysqlVoidResult MysqlClient::begin_transaction()
{
    try {
        return run_simple_statement("BEGIN");
    } catch (...) {
        return std::unexpected(MysqlError(MysqlErrorType::kInternal, kInternalErrorMsg));
    }
}

MysqlVoidResult MysqlClient::commit()
{
    try {
        return run_simple_statement("COMMIT");
    } catch (...) {
        return std::unexpected(MysqlError(MysqlErrorType::kInternal, kInternalErrorMsg));
    }
}

MysqlVoidResult MysqlClient::rollback()
{
    try {
        return run_simple_statement("ROLLBACK");
    } catch (...) {
        return std::unexpected(MysqlError(MysqlErrorType::kInternal, kInternalErrorMsg));
    }
}

MysqlVoidResult MysqlClient::ping()
{
    bool wire_touched = false;
    try {
        auto cmd = m_encoder.encode_ping(0);
        if (cmd.empty()) {
            return std::unexpected(MysqlError(MysqlErrorType::kInvalidParam,
                                              "MySQL ping exceeds max_packet_size"));
        }
        if (!m_connected) {
            return std::unexpected(MysqlError(MysqlErrorType::kConnectionClosed, "Not connected"));
        }
        if (auto clean = ensure_clean_inbound_before_command(); !clean) {
            return std::unexpected(clean.error());
        }
        wire_touched = true;
        auto send_result = send_all(cmd);
        if (!send_result) {
            return std::unexpected(send_result.error());
        }
        auto res = receive_result_set(false);
        if (!res) {
            return std::unexpected(res.error());
        }
        return {};
    } catch (...) {
        if (wire_touched || m_in_large_frame || m_large_frame_ready) {
            close_socket();
        }
        return std::unexpected(MysqlError(MysqlErrorType::kInternal, kInternalErrorMsg));
    }
}

MysqlVoidResult MysqlClient::reset_connection()
{
    bool wire_touched = false;
    try {
        auto cmd = m_encoder.encode_reset_connection(0);
        if (cmd.empty()) {
            return std::unexpected(MysqlError(MysqlErrorType::kInvalidParam,
                                              "MySQL reset_connection exceeds max_packet_size"));
        }
        if (!m_connected) {
            return std::unexpected(MysqlError(MysqlErrorType::kConnectionClosed, "Not connected"));
        }
        if (auto clean = ensure_clean_inbound_before_command(); !clean) {
            return std::unexpected(clean.error());
        }
        wire_touched = true;
        auto send_result = send_all(cmd);
        if (!send_result) {
            return std::unexpected(send_result.error());
        }
        auto res = receive_result_set(false);
        if (!res) {
            return std::unexpected(res.error());
        }
        return {};
    } catch (...) {
        if (wire_touched || m_in_large_frame || m_large_frame_ready) {
            close_socket();
        }
        return std::unexpected(MysqlError(MysqlErrorType::kInternal, kInternalErrorMsg));
    }
}

MysqlVoidResult MysqlClient::use_database(const std::string& database)
{
    bool wire_touched = false;
    try {
        auto cmd = m_encoder.encode_init_db(database, 0);
        if (cmd.empty()) {
            return std::unexpected(MysqlError(MysqlErrorType::kInvalidParam,
                                              "MySQL use_database exceeds max_packet_size"));
        }
        if (!m_connected) {
            return std::unexpected(MysqlError(MysqlErrorType::kConnectionClosed, "Not connected"));
        }
        if (auto clean = ensure_clean_inbound_before_command(); !clean) {
            return std::unexpected(clean.error());
        }
        wire_touched = true;
        auto send_result = send_all(cmd);
        if (!send_result) {
            return std::unexpected(send_result.error());
        }
        auto res = receive_result_set(false);
        if (!res) {
            return std::unexpected(res.error());
        }
        return {};
    } catch (...) {
        if (wire_touched || m_in_large_frame || m_large_frame_ready) {
            close_socket();
        }
        return std::unexpected(MysqlError(MysqlErrorType::kInternal, kInternalErrorMsg));
    }
}

void MysqlClient::close()
{
    try {
        if (m_connected && m_socket_fd >= 0 && m_max_packet_size >= 1U) {
            const char quit_pkt[5] = {
                '\x01', '\x00', '\x00', '\x00',
                static_cast<char>(protocol::CommandType::COM_QUIT)
            };
            size_t total_sent = 0;
            while (total_sent < sizeof(quit_pkt)) {
                const ssize_t n = ::send(m_socket_fd,
                                         quit_pkt + total_sent,
                                         sizeof(quit_pkt) - total_sent,
                                         kSyncSendFlags);
                if (n < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    break;
                }
                if (n == 0) {
                    break;
                }
                total_sent += static_cast<size_t>(n);
            }
        }
    } catch (...) {
        // Best-effort COM_QUIT must never throw
    }
    close_socket();
}

} // namespace galay::mysql
