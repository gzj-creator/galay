#include "connection.h"
#include "../base/mongo_config.h"

#include "../../galay-kernel/common/handle_option.h"

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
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
    , m_socket_fd(other.m_socket_fd)
    , m_connected(other.m_connected)
{
    other.m_socket_fd = -1;
    other.m_connected = false;
}

Connection& Connection::operator=(Connection&& other) noexcept
{
    if (this != &other) {
        disconnect();
        m_socket_fd = other.m_socket_fd;
        m_connected = other.m_connected;
        m_recv_ring = std::move(other.m_recv_ring);
        m_decode_buffer = std::move(other.m_decode_buffer);

        other.m_socket_fd = -1;
        other.m_connected = false;
    }
    return *this;
}

std::expected<void, MongoError>
Connection::connect(const ConnectOptions& options)
{
    if (m_connected) {
        disconnect();
    }

    m_socket_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (m_socket_fd < 0) {
        return std::unexpected(MongoError(MongoErrorType::kConnection,
                                          "Failed to create socket: " + std::string(std::strerror(errno))));
    }

    int flags = ::fcntl(m_socket_fd, F_GETFL, 0);
    if (flags < 0) {
        ::close(m_socket_fd);
        m_socket_fd = -1;
        return std::unexpected(MongoError(MongoErrorType::kConnection,
                                          "Failed to get socket flags: " + std::string(std::strerror(errno))));
    }

    if (::fcntl(m_socket_fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        ::close(m_socket_fd);
        m_socket_fd = -1;
        return std::unexpected(MongoError(MongoErrorType::kConnection,
                                          "Failed to set non-blocking socket: " +
                                          std::string(std::strerror(errno))));
    }

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(options.port);

    if (::inet_pton(AF_INET, options.host.c_str(), &addr.sin_addr) <= 0) {
        struct addrinfo hints{};
        struct addrinfo* result = nullptr;
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        int ret = ::getaddrinfo(options.host.c_str(), nullptr, &hints, &result);
        if (ret != 0 || result == nullptr) {
            ::close(m_socket_fd);
            m_socket_fd = -1;
            return std::unexpected(MongoError(MongoErrorType::kConnection,
                                              "Failed to resolve host: " + options.host));
        }
        addr.sin_addr = reinterpret_cast<struct sockaddr_in*>(result->ai_addr)->sin_addr;
        ::freeaddrinfo(result);
    }

    int ret = ::connect(m_socket_fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
    if (ret < 0 && errno != EINPROGRESS) {
        ::close(m_socket_fd);
        m_socket_fd = -1;
        return std::unexpected(MongoError(MongoErrorType::kConnection,
                                          "Connect failed: " + std::string(std::strerror(errno))));
    }

    if (ret < 0) {
        struct pollfd pfd{};
        pfd.fd = m_socket_fd;
        pfd.events = POLLOUT;

        const int poll_ret = ::poll(&pfd, 1, static_cast<int>(options.timeout_ms));
        if (poll_ret <= 0) {
            ::close(m_socket_fd);
            m_socket_fd = -1;
            return std::unexpected(MongoError(MongoErrorType::kTimeout, "Connection timeout"));
        }

        int error = 0;
        socklen_t error_len = sizeof(error);
        ::getsockopt(m_socket_fd, SOL_SOCKET, SO_ERROR, &error, &error_len);
        if (error != 0) {
            ::close(m_socket_fd);
            m_socket_fd = -1;
            return std::unexpected(MongoError(MongoErrorType::kConnection,
                                              "Connect failed: " + std::string(std::strerror(error))));
        }
    }

    if (::fcntl(m_socket_fd, F_SETFL, flags) < 0) {
        ::close(m_socket_fd);
        m_socket_fd = -1;
        return std::unexpected(MongoError(MongoErrorType::kConnection,
                                          "Failed to restore blocking mode: " +
                                          std::string(std::strerror(errno))));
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
    while (sent_total < data.size()) {
        const ssize_t n = ::send(m_socket_fd,
                                 data.data() + sent_total,
                                 data.size() - sent_total,
                                 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            m_connected = false;
            return std::unexpected(MongoError(MongoErrorType::kSend,
                                              "Send failed: " + std::string(std::strerror(errno))));
        }

        if (n == 0) {
            m_connected = false;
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

            m_connected = false;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return std::unexpected(MongoError(MongoErrorType::kTimeout, "Recv timeout"));
            }
            return std::unexpected(MongoError(MongoErrorType::kRecv,
                                              "Recv failed: " + std::string(std::strerror(errno))));
        }

        if (received == 0) {
            m_connected = false;
            return std::unexpected(MongoError(MongoErrorType::kConnectionClosed,
                                              "Connection closed during recv"));
        }

        m_recv_ring.produce(static_cast<size_t>(received));
    }

    return {};
}

std::expected<void, MongoError> Connection::recv_exact(char* buffer, size_t n)
{
    size_t received_total = 0;
    while (received_total < n) {
        const ssize_t received = ::recv(m_socket_fd,
                                        buffer + received_total,
                                        n - received_total,
                                        0);
        if (received < 0) {
            if (errno == EINTR) {
                continue;
            }
            m_connected = false;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return std::unexpected(MongoError(MongoErrorType::kTimeout, "Recv timeout"));
            }
            return std::unexpected(MongoError(MongoErrorType::kRecv,
                                              "Recv failed: " + std::string(std::strerror(errno))));
        }
        if (received == 0) {
            m_connected = false;
            return std::unexpected(MongoError(MongoErrorType::kConnectionClosed,
                                              "Connection closed during recv"));
        }
        received_total += static_cast<size_t>(received);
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
            m_connected = false;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return std::unexpected(MongoError(MongoErrorType::kTimeout, "Recv timeout"));
            }
            return std::unexpected(MongoError(MongoErrorType::kRecv,
                                              "Recv failed: " + std::string(std::strerror(errno))));
        }
        if (received == 0) {
            m_connected = false;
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
