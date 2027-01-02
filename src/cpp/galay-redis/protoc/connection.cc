#include "connection.h"
#include "../../galay-kernel/async/async_dns.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <utility>

namespace galay::redis::protocol
{
    namespace
    {
        bool apply_socket_timeout_opt(int fd, int optname, uint32_t timeout_ms) noexcept
        {
            struct timeval tv{};
            tv.tv_sec = static_cast<time_t>(timeout_ms / 1000U);
            tv.tv_usec = static_cast<suseconds_t>((timeout_ms % 1000U) * 1000U);
            return ::setsockopt(fd, SOL_SOCKET, optname, &tv, sizeof(tv)) == 0;
        }
    } // namespace

    Connection::Connection()
        : m_recv_offset(0)
        , m_recv_size(0)
        , m_socket_fd(-1)
        , m_connected(false)
    {
        try {
            m_recv_buffer.resize(BUFFER_SIZE);
        } catch (...) {
        }
    }

    Connection::Connection(Connection&& other) noexcept
        : m_recv_buffer(std::move(other.m_recv_buffer))
        , m_recv_offset(std::exchange(other.m_recv_offset, 0))
        , m_recv_size(std::exchange(other.m_recv_size, 0))
        , m_socket_fd(std::exchange(other.m_socket_fd, -1))
        , m_connected(std::exchange(other.m_connected, false))
        , m_parser(std::move(other.m_parser))
    {
    }

    Connection& Connection::operator=(Connection&& other) noexcept
    {
        if (this != &other) {
            disconnect();
            m_recv_buffer = std::move(other.m_recv_buffer);
            m_recv_offset = std::exchange(other.m_recv_offset, 0);
            m_recv_size = std::exchange(other.m_recv_size, 0);
            m_socket_fd = std::exchange(other.m_socket_fd, -1);
            m_connected = std::exchange(other.m_connected, false);
            m_parser = std::move(other.m_parser);
        }
        return *this;
    }

    Connection::~Connection()
    {
        disconnect();
    }

    std::expected<void, RedisError> Connection::connect(const std::string& host,
                                                        int port,
                                                        uint32_t timeout_ms,
                                                        bool tcp_no_delay)
    {
        try {
        // Close any previously open socket and clear residual parser/buffer state before reconnecting.
        disconnect();
        if (m_recv_buffer.size() < BUFFER_SIZE) {
            m_recv_buffer.resize(BUFFER_SIZE);
        }

        if (host.empty()) {
            return std::unexpected(RedisError(RedisErrorType::kHostInvalid, "Host cannot be empty"));
        }
        if (port <= 0 || port > 65535) {
            return std::unexpected(RedisError(RedisErrorType::kPortInvalid, "Port out of range"));
        }

        auto resolved = galay::kernel::resolve_host_sync(
            host,
            static_cast<uint16_t>(port),
            galay::kernel::IPType::AUTO);
        if (!resolved || !resolved->valid()) {
            return std::unexpected(RedisError(
                RedisErrorType::kConnection,
                "Failed to resolve hostname: " + host));
        }

        m_socket_fd = ::socket(resolved->sock_addr()->sa_family, SOCK_STREAM, 0);
        if (m_socket_fd < 0) {
            const int saved_errno = errno;
            return std::unexpected(RedisError(
                RedisErrorType::kConnection,
                "Failed to create socket: " + std::string(std::strerror(saved_errno))));
        }

        const int flags = ::fcntl(m_socket_fd, F_GETFL, 0);
        if (flags == -1 || ::fcntl(m_socket_fd, F_SETFL, flags | O_NONBLOCK) == -1) {
            const int saved_errno = errno;
            disconnect();
            return std::unexpected(RedisError(
                RedisErrorType::kConnection,
                "Failed to set non-blocking mode: " + std::string(std::strerror(saved_errno))));
        }

        if (tcp_no_delay) {
            int opt = 1;
            if (::setsockopt(m_socket_fd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt)) != 0) {
                const int saved_errno = errno;
                disconnect();
                return std::unexpected(RedisError(
                    RedisErrorType::kConnection,
                    "Failed to set TCP_NODELAY: " + std::string(std::strerror(saved_errno))));
            }
        }

        const auto& target_host = std::as_const(*resolved);
        const auto deadline = timeout_ms > 0
            ? (std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms))
            : std::chrono::steady_clock::time_point::max();
        const int connect_result = ::connect(m_socket_fd, target_host.sock_addr(), target_host.addr_len());
        if (connect_result < 0) {
            if (errno != EINPROGRESS) {
                const int saved_errno = errno;
                disconnect();
                return std::unexpected(RedisError(
                    RedisErrorType::kConnection,
                    "Connection failed: " + std::string(std::strerror(saved_errno))));
            }

            while (true) {
                int wait_ms = -1;
                if (timeout_ms > 0) {
                    const auto now = std::chrono::steady_clock::now();
                    if (now >= deadline) {
                        disconnect();
                        return std::unexpected(RedisError(
                            RedisErrorType::kTimeout,
                            "Connection timeout"));
                    }
                    const auto remaining_ms =
                        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                    wait_ms = remaining_ms > 0
                        ? static_cast<int>(std::min<int64_t>(remaining_ms, INT_MAX))
                        : 1;
                }

                struct pollfd pfd{};
                pfd.fd = m_socket_fd;
                pfd.events = POLLOUT;

                const int poll_result = ::poll(&pfd, 1, wait_ms);
                if (poll_result < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    const int saved_errno = errno;
                    disconnect();
                    return std::unexpected(RedisError(
                        RedisErrorType::kConnection,
                        "Poll failed: " + std::string(std::strerror(saved_errno))));
                }
                if (poll_result == 0) {
                    disconnect();
                    return std::unexpected(RedisError(
                        RedisErrorType::kTimeout,
                        "Connection timeout"));
                }

                int sock_error = 0;
                socklen_t len = sizeof(sock_error);
                if (::getsockopt(m_socket_fd, SOL_SOCKET, SO_ERROR, &sock_error, &len) < 0) {
                    const int saved_errno = errno;
                    disconnect();
                    return std::unexpected(RedisError(
                        RedisErrorType::kConnection,
                        "getsockopt(SO_ERROR) failed: " + std::string(std::strerror(saved_errno))));
                }
                if (sock_error != 0) {
                    disconnect();
                    return std::unexpected(RedisError(
                        RedisErrorType::kConnection,
                        "Connection failed: " + std::string(std::strerror(sock_error))));
                }
                break;
            }
        }

        if (::fcntl(m_socket_fd, F_SETFL, flags) == -1) {
            const int saved_errno = errno;
            disconnect();
            return std::unexpected(RedisError(
                RedisErrorType::kConnection,
                "Failed to restore blocking mode: " + std::string(std::strerror(saved_errno))));
        }

#ifdef SO_NOSIGPIPE
        {
            int no_sigpipe = 1;
            // Best-effort SIGPIPE suppression on BSD/macOS sockets.
            (void)::setsockopt(m_socket_fd, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe));
        }
#endif

        m_connected = true;
        if (auto timeouts = set_io_timeouts(timeout_ms, timeout_ms); !timeouts) {
            disconnect();
            return timeouts;
        }
        return {};
        } catch (...) {
            disconnect();
            return std::unexpected(RedisError(RedisErrorType::kInternal));
        }
    }

    std::expected<void, RedisError> Connection::set_io_timeouts(uint32_t send_timeout_ms,
                                                                uint32_t recv_timeout_ms)
    {
        try {
        if (!m_connected || m_socket_fd < 0) {
            return std::unexpected(RedisError(RedisErrorType::kConnection, "Not connected"));
        }
        if (send_timeout_ms > 0 && !apply_socket_timeout_opt(m_socket_fd, SO_SNDTIMEO, send_timeout_ms)) {
            const int saved_errno = errno;
            return std::unexpected(RedisError(
                RedisErrorType::kConnection,
                "Failed to set SO_SNDTIMEO: " + std::string(std::strerror(saved_errno))));
        }
        if (recv_timeout_ms > 0 && !apply_socket_timeout_opt(m_socket_fd, SO_RCVTIMEO, recv_timeout_ms)) {
            const int saved_errno = errno;
            return std::unexpected(RedisError(
                RedisErrorType::kConnection,
                "Failed to set SO_RCVTIMEO: " + std::string(std::strerror(saved_errno))));
        }
        return {};
        } catch (...) {
            return std::unexpected(RedisError(RedisErrorType::kInternal));
        }
    }

    void Connection::disconnect() noexcept
    {
        if (m_socket_fd >= 0) {
            // Best-effort socket close during teardown/reconnect.
            (void)::close(m_socket_fd);
            m_socket_fd = -1;
        }
        m_connected = false;
        m_recv_offset = 0;
        m_recv_size = 0;
        m_parser.reset();
    }

    std::expected<void, RedisError> Connection::send(std::string_view data)
    {
        try {
        if (!m_connected || m_socket_fd < 0) {
            return std::unexpected(RedisError(RedisErrorType::kConnection, "Not connected"));
        }

#ifdef MSG_NOSIGNAL
        constexpr int kSendFlags = MSG_NOSIGNAL;
#else
        constexpr int kSendFlags = 0;
#endif

        size_t total_sent = 0;
        while (total_sent < data.size()) {
            const ssize_t sent = ::send(
                m_socket_fd,
                data.data() + total_sent,
                data.size() - total_sent,
                kSendFlags);
            if (sent < 0) {
                if (errno == EINTR) {
                    continue;
                }
                const int saved_errno = errno;
                disconnect();
                if (saved_errno == EAGAIN || saved_errno == EWOULDBLOCK) {
                    return std::unexpected(RedisError(RedisErrorType::kTimeout, "Send timeout"));
                }
                return std::unexpected(RedisError(
                    RedisErrorType::kSend,
                    "Send failed: " + std::string(std::strerror(saved_errno))));
            }
            if (sent == 0) {
                disconnect();
                return std::unexpected(RedisError(RedisErrorType::kSend, "Send returned 0"));
            }
            total_sent += static_cast<size_t>(sent);
        }

        return {};
        } catch (...) {
            disconnect();
            return std::unexpected(RedisError(RedisErrorType::kInternal));
        }
    }

    std::expected<RedisReply, RedisError> Connection::receive_reply()
    {
        try {
        if (!m_connected || m_socket_fd < 0) {
            return std::unexpected(RedisError(RedisErrorType::kConnection, "Not connected"));
        }
        if (m_recv_buffer.empty()) {
            m_recv_buffer.resize(BUFFER_SIZE);
        }

        while (true) {
            if (m_recv_offset < m_recv_size) {
                RedisReply reply;
                const auto parse_result = m_parser.parse_incremental(
                    m_recv_buffer.data() + m_recv_offset,
                    m_recv_size - m_recv_offset,
                    &reply);
                if (parse_result.state == IncrementalParseState::kComplete) {
                    m_recv_offset += parse_result.consumed;
                    if (m_recv_offset >= m_recv_size) {
                        m_recv_offset = 0;
                        m_recv_size = 0;
                    }
                    return reply;
                }
                if (parse_result.state != IncrementalParseState::kIncomplete) {
                    disconnect();
                    return std::unexpected(RedisError(
                        RedisErrorType::kParse,
                        "Failed to parse response"));
                }
                // parse_incremental consumed the entire slice into m_parser state.
                m_recv_offset = 0;
                m_recv_size = 0;
            }

            const ssize_t received = ::recv(m_socket_fd, m_recv_buffer.data(), m_recv_buffer.size(), 0);
            if (received < 0) {
                if (errno == EINTR) {
                    continue;
                }
                const int saved_errno = errno;
                disconnect();
                if (saved_errno == EAGAIN || saved_errno == EWOULDBLOCK) {
                    return std::unexpected(RedisError(RedisErrorType::kTimeout, "Receive timeout"));
                }
                return std::unexpected(RedisError(
                    RedisErrorType::kRecv,
                    "Receive failed: " + std::string(std::strerror(saved_errno))));
            }
            if (received == 0) {
                disconnect();
                return std::unexpected(RedisError(
                    RedisErrorType::kConnection,
                    "Connection closed by peer"));
            }

            m_recv_offset = 0;
            m_recv_size = static_cast<size_t>(received);
        }
        } catch (...) {
            disconnect();
            return std::unexpected(RedisError(RedisErrorType::kInternal));
        }
    }

    std::expected<RedisReply, RedisError> Connection::execute(const std::string& encoded_command)
    {
        try {
            auto send_result = send(encoded_command);
            if (!send_result) {
                return std::unexpected(send_result.error());
            }

            return receive_reply();
        } catch (...) {
            disconnect();
            return std::unexpected(RedisError(RedisErrorType::kInternal));
        }
    }
}
