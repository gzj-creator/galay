#include "ssl_socket.h"
#include "../common/ssl_log.h"
#include <fcntl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include <cstring>
#include <new>

namespace galay::ssl
{

SslSocket::SslSocket(SslContext* ctx, IPType type)
    : m_controller(new (std::nothrow) IOController(GHandle::invalid(), true))
    , m_engine(ctx)
    , m_isServer(ctx != nullptr && ctx->is_server())
    , m_engineInitialized(false)
{
    if (!m_controller) {
        return;
    }
    if (type != IPType::IPV4 && type != IPType::IPV6) {
        return;
    }
    int domain = (type == IPType::IPV4) ? AF_INET : AF_INET6;
#if defined(__linux__) && defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC)
    int fd = ::socket(domain, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
#else
    int fd = ::socket(domain, SOCK_STREAM, 0);
#endif
    if (fd >= 0) {
        GHandle raw_handle{.fd = fd};
#if !(defined(__linux__) && defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC))
        if (::fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
            SSL_LOG_WARN("[socket] [cloexec]", "fd={} errno={}", fd, errno);
        }
        if (auto nb = HandleOption(raw_handle).handle_non_block(); !nb) {
            SSL_LOG_ERROR("[socket] [nonblock]", "fd={} error={}", fd, nb.error().message());
            if (::close(fd) != 0) {
                SSL_LOG_WARN("[socket] [close]", "fd={} errno={}", fd, errno);
            }
            return;
        }
#endif
        if (auto nosig = HandleOption(raw_handle).handle_no_sig_pipe(); !nosig) {
            SSL_LOG_WARN("[socket] [nosigpipe]", "fd={} error={}", fd, nosig.error().message());
        }
        if (type == IPType::IPV6) {
            if (auto dual = HandleOption(raw_handle).handle_ipv6_only(false); !dual) {
                SSL_LOG_WARN("[socket] [ipv6only]", "fd={} error={}", fd, dual.error().message());
            }
        }
        m_controller->m_handle = raw_handle;
    }
}

SslSocket::SslSocket(SslContext* ctx, GHandle handle)
    : m_controller(new (std::nothrow) IOController(handle, true))
    , m_engine(ctx)
    , m_isServer(ctx == nullptr || ctx->is_server())
    , m_engineInitialized(false)
{
    if (!m_controller) {
        if (handle != GHandle::invalid() && ::close(handle.fd) != 0) {
            SSL_LOG_WARN("[socket] [close]", "fd={} errno={}", handle.fd, errno);
        }
        return;
    }
    if (handle != GHandle::invalid() && !init_engine()) {
        SSL_LOG_WARN("[socket] [init-engine]", "fd={}", handle.fd);
    }
}

SslSocket::~SslSocket()
{
    release_controller();
}

void SslSocket::release_controller() noexcept
{
    if (!m_controller || m_controller->m_handle == GHandle::invalid()) {
        m_controller.reset();
        return;
    }

    const int fd = m_controller->m_handle.fd;
    auto* owner = m_controller->m_owner_scheduler.load(std::memory_order_relaxed);
    if (owner != nullptr && owner == galay::kernel::detail::current_scheduler()) {
        const int result = galay::kernel::detail::register_io_scheduler_close(owner, m_controller.get());
        if (result != 0) {
            const auto error = IOError(kDisconnectError, galay::kernel::detail::normalize_awaitable_errno(result));
            SSL_LOG_WARN("[socket] [close]", "fd={} error={}", fd, error.message());
        }
        m_controller.reset();
        return;
    }

    bool shutdown_issued = false;
#if defined(USE_IOURING)
    if (m_controller->m_buffer_recv_token.valid() || m_controller->m_accept_multishot_armed) {
        if (auto* uring_owner = m_controller->m_uring_multishot_scheduler;
            uring_owner != nullptr && galay::kernel::detail::current_scheduler() == uring_owner) {
            const int result = galay::kernel::detail::register_io_scheduler_close(uring_owner, m_controller.get());
            if (result != 0) {
                const auto error = IOError(kDisconnectError, galay::kernel::detail::normalize_awaitable_errno(result));
                SSL_LOG_WARN("[socket] [close]", "fd={} error={}", fd, error.message());
            }
            m_controller.reset();
            return;
        }
        if (::shutdown(fd, SHUT_RDWR) != 0 && errno != ENOTCONN && errno != EINVAL) {
            const auto error = IOError(kDisconnectError, errno);
            SSL_LOG_WARN("[socket] [shutdown]", "fd={} error={}", fd, error.message());
        }
        shutdown_issued = true;
    }
#endif
    // 跨调度器销毁前先 shutdown 踢醒在途内核读写，避免句柄悬停。
    if (owner != nullptr && !shutdown_issued) {
        if (::shutdown(fd, SHUT_RDWR) != 0 && errno != ENOTCONN && errno != EINVAL) {
            const auto error = IOError(kDisconnectError, errno);
            SSL_LOG_WARN("[socket] [shutdown]", "fd={} error={}", fd, error.message());
        }
    }
    m_controller->m_handle = GHandle::invalid();
    m_controller.reset();
    if (::close(fd) != 0) {
        const auto error = IOError(kDisconnectError, errno);
        SSL_LOG_WARN("[socket] [close]", "fd={} error={}", fd, error.message());
    }
}

SslSocket::SslSocket(SslSocket&& other) noexcept
    : m_controller(std::move(other.m_controller))
    , m_engine(std::move(other.m_engine))
    , m_isServer(other.m_isServer)
    , m_engineInitialized(other.m_engineInitialized)
{
    other.m_engineInitialized = false;
}

SslSocket& SslSocket::operator=(SslSocket&& other) noexcept
{
    if (this != &other) {
        release_controller();
        m_controller = std::move(other.m_controller);
        m_engine = std::move(other.m_engine);
        m_isServer = other.m_isServer;
        m_engineInitialized = other.m_engineInitialized;

        other.m_engineInitialized = false;
    }
    return *this;
}

std::expected<void, IOError> SslSocket::bind(const Host& host)
{
    if (!host.valid()) {
        return std::unexpected(IOError(kParamInvalid, 0));
    }
    if (handle() == GHandle::invalid()) {
        return std::unexpected(IOError(IOErrorCode::kClosed, 0));
    }
    if (::bind(handle().fd, host.sock_addr(), host.addr_len()) < 0) {
        return std::unexpected(IOError(IOErrorCode::kBindFailed, errno));
    }
    return {};
}

std::expected<void, IOError> SslSocket::listen(int backlog)
{
    if (handle() == GHandle::invalid()) {
        return std::unexpected(IOError(IOErrorCode::kClosed, 0));
    }
    if (::listen(handle().fd, backlog) < 0) {
        return std::unexpected(IOError(IOErrorCode::kListenFailed, errno));
    }

    m_isServer = true;
    return {};
}

std::expected<void, SslError> SslSocket::set_hostname(const std::string& hostname)
{
    return m_engine.set_hostname(hostname);
}

bool SslSocket::init_engine()
{
    if (m_engineInitialized) {
        return true;  // 已初始化，避免重复调用
    }

    if (handle().fd < 0 || !m_engine.is_valid()) {
        SSL_LOG_ERROR("[socket] [init]", "fd={} engine init failed", handle().fd);
        return false;
    }

    auto result = m_engine.init_memory_bio();
    if (!result) {
        SSL_LOG_ERROR("[socket] [init]", "fd={} engine init failed", handle().fd);
        return false;
    }

    if (m_isServer) {
        m_engine.set_accept_state();
    } else {
        m_engine.set_connect_state();
    }

    m_engineInitialized = true;
    return true;
}

AcceptAwaitable SslSocket::accept(Host* clientHost)
{
    return AcceptAwaitable(m_controller.get(), clientHost);
}

ConnectAwaitable SslSocket::connect(const Host& host)
{
    // 连接前初始化 SSL 引擎为客户端模式
    m_isServer = false;
    init_engine();

    return ConnectAwaitable(m_controller.get(), host);
}

SslHandshakeAwaitable SslSocket::handshake()
{
    // 确保 SSL 引擎已初始化（只初始化一次）
    if (!m_engineInitialized) {
        init_engine();
    }

    return SslHandshakeAwaitable(m_controller.get(), this);
}

SslRecvAwaitable SslSocket::recv(char* buffer, size_t length)
{
    return SslRecvAwaitable(m_controller.get(), this, buffer, length);
}

SslExactRecvAwaitable SslSocket::read_exact(char* buffer, size_t length)
{
    return SslExactRecvAwaitable(m_controller.get(), this, buffer, length);
}

SslSendAwaitable SslSocket::send(const char* buffer, size_t length)
{
    return SslSendAwaitable(m_controller.get(), this, buffer, length);
}

SslBatchViewsSendAwaitable SslSocket::write_all(std::span<const std::string_view> chunks)
{
    return SslBatchViewsSendAwaitable(m_controller.get(), this, chunks);
}

SslWritevAllAwaitable SslSocket::writev_all(std::span<const struct iovec> iovecs)
{
    return SslWritevAllAwaitable(m_controller.get(), this, iovecs);
}

SslShutdownAwaitable SslSocket::shutdown()
{
    return SslShutdownAwaitable(m_controller.get(), this);
}

CloseAwaitable SslSocket::close()
{
    return CloseAwaitable(m_controller.get());
}

} // namespace galay::ssl
