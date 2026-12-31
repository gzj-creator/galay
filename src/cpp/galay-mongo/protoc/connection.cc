#include "connection.h"
#include "../base/mongo_config.h"

#include "../../galay-kernel/async/async_dns.h"
#include "../../galay-kernel/common/handle_option.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>

namespace galay::mongo::protocol
{

namespace
{

int32_t read_int32_le(const char* p)
{
    return static_cast<int32_t>(
        (static_cast<uint32_t>(static_cast<uint8_t>(p[0]))      ) |
        (static_cast<uint32_t>(static_cast<uint8_t>(p[1])) <<  8) |
        (static_cast<uint32_t>(static_cast<uint8_t>(p[2])) << 16) |
        (static_cast<uint32_t>(static_cast<uint8_t>(p[3])) << 24));
}

std::expected<void, MongoError> wait_for_socket_ready(int fd,
                                                      short events,
                                                      uint32_t timeout_ms,
                                                      MongoErrorType io_error_type,
                                                      const char* timeout_msg)
{
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (true) {
        int wait_ms = -1;
        if (timeout_ms > 0) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                return std::unexpected(MongoError(MongoErrorType::kTimeout, timeout_msg));
            }
            const auto rem =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            wait_ms = static_cast<int>(std::min<long long>(std::max<long long>(1, rem), INT_MAX));
        }

        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = events;
        const int poll_ret = ::poll(&pfd, 1, wait_ms);
        if (poll_ret < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected(MongoError(
                io_error_type,
                "Poll failed: " + std::string(std::strerror(errno))));
        }
        if (poll_ret == 0) {
            return std::unexpected(MongoError(MongoErrorType::kTimeout, timeout_msg));
        }
        return {};
    }
}

} // namespace

Connection::ConnectOptions::ConnectOptions()
    : host(::galay::mongo::MongoConfig::kDefaultHost)
    , recv_buffer_size(::galay::mongo::MongoConfig::kDefaultRecvBufferSize)
    , timeout_ms(::galay::mongo::MongoConfig::kDefaultConnectTimeoutMs)
    , port(::galay::mongo::MongoConfig::kDefaultPort)
    , tcp_nodelay(::galay::mongo::MongoConfig::kDefaultTcpNoDelay)
{
}

Connection::ConnectOptions
Connection::ConnectOptions::from_mongo_config(const ::galay::mongo::MongoConfig& config)
{
    ConnectOptions options;
    options.host = config.host;
    options.port = config.port;
    options.timeout_ms = config.connect_timeout_ms;
    options.tcp_nodelay = config.tcp_nodelay;
    options.recv_buffer_size = config.recv_buffer_size;
    return options;
}

Connection::Connection()
    : m_recv_ring(kDefaultBufferSize)
    , m_socket_fd(-1)
    , m_connected(false)
{
}

Connection::~Connection()
{
    disconnect();
}

Connection::Connection(Connection&& other) noexcept
    : m_recv_ring(std::move(other.m_recv_ring))
    , m_decode_buffer(std::move(other.m_decode_buffer))
    , m_op_timeout_ms(other.m_op_timeout_ms)
    , m_socket_fd(other.m_socket_fd)
    , m_connected(other.m_connected)
{
    other.m_op_timeout_ms = 0;
    other.m_socket_fd = -1;
    other.m_connected = false;
}

Connection& Connection::operator=(Connection&& other) noexcept
{
    if (this != &other) {
        disconnect();
        m_op_timeout_ms = other.m_op_timeout_ms;
        m_socket_fd = other.m_socket_fd;
        m_connected = other.m_connected;
        m_recv_ring = std::move(other.m_recv_ring);
        m_decode_buffer = std::move(other.m_decode_buffer);

        other.m_op_timeout_ms = 0;
        other.m_socket_fd = -1;
        other.m_connected = false;
    }
    return *this;
}

std::expected<void, MongoError>
Connection::connect(const ConnectOptions& options)
{
    if (m_socket_fd >= 0 || m_connected) {
        disconnect();
    }

    auto resolved = ::galay::kernel::resolve_host_sync(
        options.host, options.port, ::galay::kernel::IPType::AUTO);
    if (!resolved.has_value() || !resolved->valid()) {
        return std::unexpected(MongoError(
            MongoErrorType::kConnection,
            "Failed to resolve host: " + options.host +
                (resolved.has_value() ? std::string{} : " (" + resolved.error().message() + ")")));
    }

    const int family = resolved->sock_addr()->sa_family;
#ifdef SOCK_CLOEXEC
    m_socket_fd = ::socket(family, SOCK_STREAM | SOCK_CLOEXEC, 0);
#else
    m_socket_fd = ::socket(family, SOCK_STREAM, 0);
#endif
    if (m_socket_fd < 0) {
        return std::unexpected(MongoError(MongoErrorType::kConnection,
                                          "Failed to create socket: " + std::string(std::strerror(errno))));
    }
#ifndef SOCK_CLOEXEC
    if (::fcntl(m_socket_fd, F_SETFD, FD_CLOEXEC) < 0) {
        const int saved_errno = errno;
        if (::close(m_socket_fd) != 0) {
            const int close_errno = errno;
            m_socket_fd = -1;
            return std::unexpected(MongoError(MongoErrorType::kConnection,
                "Failed to close socket: " + std::string(std::strerror(close_errno))));
        }
        m_socket_fd = -1;
        return std::unexpected(MongoError(MongoErrorType::kConnection,
            "Failed to set close-on-exec: " + std::string(std::strerror(saved_errno))));
    }
#endif

#ifdef SO_NOSIGPIPE
    {
        int nosigpipe = 1;
        // SO_NOSIGPIPE 仅用于 BSD/macOS 抑制 SIGPIPE；若不支持则由 send 侧处理。
        [[maybe_unused]] const int rc =
            ::setsockopt(m_socket_fd, SOL_SOCKET, SO_NOSIGPIPE, &nosigpipe, sizeof(nosigpipe));
    }
#endif

    int flags = ::fcntl(m_socket_fd, F_GETFL, 0);
    if (flags < 0) {
        const int saved_errno = errno;
        ::close(m_socket_fd);
        m_socket_fd = -1;
        return std::unexpected(MongoError(MongoErrorType::kConnection,
                                          "Failed to get socket flags: " + std::string(std::strerror(saved_errno))));
    }

    if (::fcntl(m_socket_fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        const int saved_errno = errno;
        ::close(m_socket_fd);
        m_socket_fd = -1;
        return std::unexpected(MongoError(MongoErrorType::kConnection,
                                          "Failed to set non-blocking socket: " +
                                          std::string(std::strerror(saved_errno))));
    }

    int ret = ::connect(m_socket_fd, resolved->sock_addr(), *resolved->addr_len());
    if (ret < 0 && errno != EINPROGRESS) {
        const int err = errno;
        ::close(m_socket_fd);
        m_socket_fd = -1;
        return std::unexpected(MongoError(MongoErrorType::kConnection,
                                          "Connect failed: " + std::string(std::strerror(err))));
    }

    if (ret < 0) {
        auto ready = wait_for_socket_ready(
            m_socket_fd,
            POLLOUT,
            options.timeout_ms,
            MongoErrorType::kConnection,
            "Connection timeout");
        if (!ready.has_value()) {
            ::close(m_socket_fd);
            m_socket_fd = -1;
            return std::unexpected(ready.error());
        }

        int error = 0;
        socklen_t error_len = sizeof(error);
        if (::getsockopt(m_socket_fd, SOL_SOCKET, SO_ERROR, &error, &error_len) != 0) {
            const int err = errno;
            ::close(m_socket_fd);
            m_socket_fd = -1;
            return std::unexpected(MongoError(MongoErrorType::kConnection,
                                              "getsockopt(SO_ERROR) failed: " +
                                                  std::string(std::strerror(err))));
        }
        if (error != 0) {
            ::close(m_socket_fd);
            m_socket_fd = -1;
            return std::unexpected(MongoError(MongoErrorType::kConnection,
                                              "Connect failed: " + std::string(std::strerror(error))));
        }
    }

    if (options.tcp_nodelay) {
        auto nodelay_result =
            ::galay::kernel::HandleOption(::GHandle{m_socket_fd}).handle_tcp_no_delay();
        if (!nodelay_result.has_value()) {
            ::close(m_socket_fd);
            m_socket_fd = -1;
            return std::unexpected(MongoError(MongoErrorType::kConnection,
                                              "Failed to set TCP_NODELAY: " +
                                              nodelay_result.error().message()));
        }
    }

    m_op_timeout_ms = options.timeout_ms;
    m_connected = true;
    if (options.recv_buffer_size > 0 && m_recv_ring.capacity() != options.recv_buffer_size) {
        m_recv_ring = galay::utils::RingBuffer(options.recv_buffer_size);
    } else {
        m_recv_ring.clear();
    }

    return {};
}

void Connection::disconnect()
{
    if (m_socket_fd >= 0) {
        ::close(m_socket_fd);
        m_socket_fd = -1;
    }

    m_connected = false;
    m_recv_ring.clear();
}

std::expected<void, MongoError> Connection::send(const std::string& data)
{
    if (!m_connected || m_socket_fd < 0) {
        return std::unexpected(MongoError(MongoErrorType::kConnectionClosed, "Not connected"));
    }

    size_t sent_total = 0;
#ifdef MSG_NOSIGNAL
    constexpr int kSendFlags = MSG_NOSIGNAL;
#else
    constexpr int kSendFlags = 0;
#endif
    while (sent_total < data.size()) {
        const ssize_t n = ::send(m_socket_fd,
                                 data.data() + sent_total,
                                 data.size() - sent_total,
                                 kSendFlags);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                auto ready = wait_for_socket_ready(
                    m_socket_fd, POLLOUT, m_op_timeout_ms, MongoErrorType::kSend, "Send timeout");
                if (!ready.has_value()) {
                    disconnect();
                    return std::unexpected(ready.error());
                }
                continue;
            }
            const int send_errno = errno;
            disconnect();
            return std::unexpected(MongoError(MongoErrorType::kSend,
                                              "Send failed: " + std::string(std::strerror(send_errno))));
        }

        if (n == 0) {
            disconnect();
            return std::unexpected(MongoError(MongoErrorType::kConnectionClosed,
                                              "Connection closed during send"));
        }

        sent_total += static_cast<size_t>(n);
    }

    return {};
}

std::expected<void, MongoError> Connection::ensure_data(size_t n)
{
    if (n > m_recv_ring.capacity()) {
        return std::unexpected(MongoError(MongoErrorType::kInvalidParam,
                                          "Requested bytes exceed receive ring buffer capacity"));
    }

    while (m_recv_ring.readable() < n) {
        if (m_recv_ring.writable() == 0) {
            return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                              "Receive ring buffer is full before enough data"));
        }

        std::array<struct iovec, 2> write_iovecs{};
        const size_t write_iovecs_count = m_recv_ring.get_write_iovecs(write_iovecs);
        if (write_iovecs_count == 0) {
            return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                              "Receive ring buffer has no writable regions"));
        }

        const ssize_t received = ::readv(m_socket_fd,
                                         write_iovecs.data(),
                                         static_cast<int>(write_iovecs_count));
        if (received < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                auto ready = wait_for_socket_ready(
                    m_socket_fd, POLLIN, m_op_timeout_ms, MongoErrorType::kRecv, "Recv timeout");
                if (!ready.has_value()) {
                    disconnect();
                    return std::unexpected(ready.error());
                }
                continue;
            }

            const int recv_errno = errno;
            disconnect();
            return std::unexpected(MongoError(MongoErrorType::kRecv,
                                              "Recv failed: " + std::string(std::strerror(recv_errno))));
        }

        if (received == 0) {
            disconnect();
            return std::unexpected(MongoError(MongoErrorType::kConnectionClosed,
                                              "Connection closed during recv"));
        }

        m_recv_ring.produce(static_cast<size_t>(received));
    }

    return {};
}

void Connection::copy_readable(size_t offset, char* dst, size_t len) const
{
    std::array<struct iovec, 2> read_iovecs{};
    const size_t read_iovecs_count = m_recv_ring.get_read_iovecs(read_iovecs);
    size_t skipped = offset;
    size_t copied = 0;

    for (size_t i = 0; i < read_iovecs_count; ++i) {
        const auto& iov = read_iovecs[i];
        if (copied >= len) {
            break;
        }

        const char* src = static_cast<const char*>(iov.iov_base);
        size_t src_len = iov.iov_len;
        if (skipped >= src_len) {
            skipped -= src_len;
            continue;
        }

        src += skipped;
        src_len -= skipped;
        skipped = 0;

        const size_t chunk = std::min(src_len, len - copied);
        std::memcpy(dst + copied, src, chunk);
        copied += chunk;
    }
}

std::string Connection::consume_to_string(size_t len)
{
    std::string data(len, '\0');
    if (len > 0) {
        copy_readable(0, data.data(), len);
        m_recv_ring.consume(len);
    }
    return data;
}

std::expected<std::string, MongoError> Connection::recv_bytes(size_t expected_len)
{
    if (expected_len > kMaxMessageSize) {
        return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                          "Mongo message exceeds max supported size"));
    }
    if (expected_len <= m_recv_ring.capacity()) {
        auto ensured = ensure_data(expected_len);
        if (!ensured) {
            return std::unexpected(ensured.error());
        }

        return consume_to_string(expected_len);
    }

    constexpr size_t kLargeRecvChunkBytes = 64 * 1024;
    const size_t buffered = std::min(m_recv_ring.readable(), expected_len);
    std::string data;
    const size_t initial_alloc = std::min(
        expected_len,
        buffered <= expected_len - kLargeRecvChunkBytes
            ? buffered + kLargeRecvChunkBytes
            : expected_len);
    data.resize(initial_alloc);
    if (buffered > 0) {
        copy_readable(0, data.data(), buffered);
        m_recv_ring.consume(buffered);
    }

    size_t got = buffered;
    while (got < expected_len) {
        if (got == data.size()) {
            const size_t doubled = data.size() <= (expected_len / 2)
                ? data.size() * 2
                : expected_len;
            const size_t min_step = got <= expected_len - kLargeRecvChunkBytes
                ? got + kLargeRecvChunkBytes
                : expected_len;
            data.resize(std::min(expected_len, std::max(doubled, min_step)));
        }
        const ssize_t received = ::recv(
            m_socket_fd, data.data() + got, data.size() - got, 0);
        if (received < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                auto ready = wait_for_socket_ready(
                    m_socket_fd, POLLIN, m_op_timeout_ms, MongoErrorType::kRecv, "Recv timeout");
                if (!ready.has_value()) {
                    disconnect();
                    return std::unexpected(ready.error());
                }
                continue;
            }
            const int recv_errno = errno;
            disconnect();
            return std::unexpected(MongoError(MongoErrorType::kRecv,
                                              "Recv failed: " + std::string(std::strerror(recv_errno))));
        }
        if (received == 0) {
            disconnect();
            return std::unexpected(MongoError(MongoErrorType::kConnectionClosed,
                                              "Connection closed during recv"));
        }
        got += static_cast<size_t>(received);
    }

    return data;
}

std::expected<std::string, MongoError> Connection::recv_message_raw()
{
    auto ensured = ensure_data(4);
    if (!ensured) {
        return std::unexpected(ensured.error());
    }

    char len_bytes[4];
    copy_readable(0, len_bytes, sizeof(len_bytes));
    const int32_t message_len = read_int32_le(len_bytes);
    if (message_len < 16 || static_cast<size_t>(message_len) > kMaxMessageSize) {
        return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                          "Invalid Mongo message length: " +
                                          std::to_string(message_len)));
    }

    return recv_bytes(static_cast<size_t>(message_len));
}

std::expected<MongoMessage, MongoError> Connection::recv_message()
{
    auto ensured = ensure_data(4);
    if (!ensured) {
        return std::unexpected(ensured.error());
    }

    char len_bytes[4];
    copy_readable(0, len_bytes, sizeof(len_bytes));
    const int32_t message_len = read_int32_le(len_bytes);
    if (message_len < 16 || static_cast<size_t>(message_len) > kMaxMessageSize) {
        return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                          "Invalid Mongo message length: " +
                                          std::to_string(message_len)));
    }

    const size_t message_size = static_cast<size_t>(message_len);
    if (message_size <= m_recv_ring.capacity()) {
        ensured = ensure_data(message_size);
        if (!ensured) {
            return std::unexpected(ensured.error());
        }

        std::array<struct iovec, 2> read_iovecs{};
        const size_t read_iovecs_count = m_recv_ring.get_read_iovecs(read_iovecs);
        if (read_iovecs_count == 0) {
            return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                              "Receive ring buffer has no readable regions"));
        }

        std::expected<MongoMessage, MongoError> decoded;
        if (read_iovecs[0].iov_len >= message_size) {
            decoded = MongoProtocol::decode_message(
                static_cast<const char*>(read_iovecs[0].iov_base),
                message_size);
        } else {
            m_decode_buffer.resize(message_size);
            copy_readable(0, m_decode_buffer.data(), message_size);
            decoded = MongoProtocol::decode_message(m_decode_buffer.data(), message_size);
        }

        m_recv_ring.consume(message_size);
        if (!decoded) {
            return std::unexpected(decoded.error());
        }
        return decoded;
    }

    auto raw_or_err = recv_message_raw();
    if (!raw_or_err) {
        return std::unexpected(raw_or_err.error());
    }
    return MongoProtocol::decode_message(raw_or_err->data(), raw_or_err->size());
}

} // namespace galay::mongo::protocol
