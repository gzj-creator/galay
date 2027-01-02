/**
 * @file async_tcp.cc
 * @brief 异步 TCP 套接字操作实现
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details AsyncTcpSocket 生命周期（create、bind、listen、move、destroy）的具体实现。
 * 异步操作（accept、connect、send、recv、close）在头文件中内联，
 * 委托给调度器的可等待对象。
 */

#include "async_tcp.h"
#include "../common/defn.hpp"
#include "../common/log_macro.h"
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <new>

namespace galay::async
{

using namespace galay::kernel;

/**
 * @brief 为指定的 IP 协议版本构造 TCP 套接字
 *
 * @param type IP 协议类型（IPV4 或 IPV6）
 * @note 兼容旧调用；创建失败时内部句柄保持 invalid，错误原因通过 create() 返回。
 */
AsyncTcpSocket::AsyncTcpSocket(IPType type)
{
    auto opened = open_handle(type);
    const GHandle handle = opened ? *opened : GHandle::invalid();
    try {
        m_controller = std::make_shared<IOController>(handle);
    } catch (const std::bad_alloc&) {
        if (handle != GHandle::invalid()) {
            (void)galay_close(handle.fd);
        }
        m_controller.reset();
    }
}

/**
 * @brief 创建 TCP 套接字并返回显式错误。
 * @param type IP 协议类型（IPV4 或 IPV6）
 * @return 成功返回 AsyncTcpSocket；失败返回 IOError
 */
std::expected<AsyncTcpSocket, IOError> AsyncTcpSocket::create(IPType type)
{
    auto handle = open_handle(type);
    if (!handle) {
        return std::unexpected(handle.error());
    }
    try {
        return AsyncTcpSocket(*handle);
    } catch (const std::bad_alloc&) {
        (void)galay_close(handle->fd);
        return std::unexpected(IOError(kOpenFailed, ENOMEM));
    }
}

/**
 * @brief 将已有文件描述符包装为 TCP 套接字
 * @param handle 已有的套接字句柄（例如来自 accept）
 */
AsyncTcpSocket::AsyncTcpSocket(GHandle handle)
    : m_controller(std::make_shared<IOController>(handle))
{
}

/**
 * @brief 释放本对象对共享控制器的持有
 * @return 无返回值
 * @note 本对象是最后一个持有者且句柄仍有效时才关闭句柄
 */
void AsyncTcpSocket::release_shared_ownership() noexcept
{
    if (m_controller == nullptr) {
        return;
    }
    if (m_controller.use_count() == 1 && m_controller->m_handle != GHandle::invalid()) {
        const int fd = m_controller->m_handle.fd;
#ifdef USE_IOURING
        if (m_controller->m_buffer_recv_token.valid() || m_controller->m_accept_multishot_armed) {
            if (auto* owner = m_controller->m_uring_multishot_scheduler;
                owner != nullptr && detail::current_scheduler() == owner) {
                const int rc = detail::register_io_scheduler_close(owner, m_controller.get());
                if (rc < 0) {
                    GALAY_KERNEL_LOG_WARN("[tcp] [close]", "close fd={} failed errno={}", fd, -rc);
                }
                m_controller.reset();
                return;
            }
            // 触发内核中挂起的 multishot 请求立即结束并释放 struct file* 引用。
            if (::shutdown(fd, SHUT_RDWR) != 0 && errno != ENOTCONN && errno != EINVAL) {
                GALAY_KERNEL_LOG_WARN("[tcp] [shutdown]", "shutdown fd={} failed errno={}", fd, errno);
            }
        }
#endif
        if (galay_close(fd) != 0) {
            GALAY_KERNEL_LOG_WARN("[tcp] [close]", "close fd={} failed errno={}", fd, errno);
        }
        m_controller->m_handle = GHandle::invalid();
    }
    m_controller.reset();
}

/**
 * @brief 析构函数；递减共享计数，减到 0 时关闭仍由对象持有的套接字
 */
AsyncTcpSocket::~AsyncTcpSocket()
{
    release_shared_ownership();
}

/**
 * @brief 移动构造函数；转移共享控制器
 * @param other 被移动的对象，移动后 other 变为无效状态
 */
AsyncTcpSocket::AsyncTcpSocket(AsyncTcpSocket&& other) noexcept
    : m_controller(std::move(other.m_controller))
{
}

/**
 * @brief 移动赋值运算符；释放当前持有后再转移
 * @param other 被移动的对象
 * @return 当前对象的引用
 */
AsyncTcpSocket& AsyncTcpSocket::operator=(AsyncTcpSocket&& other) noexcept
{
    if (this != &other) {
        release_shared_ownership();
        m_controller = std::move(other.m_controller);
    }
    return *this;
}

/**
 * @brief 为给定地址族创建 TCP 套接字文件描述符
 *
 * @param type IP 协议类型（IPV4 映射到 AF_INET，IPV6 映射到 AF_INET6）
 * @return 成功时返回有效的 GHandle，失败时返回无效的 GHandle
 */
std::expected<GHandle, IOError> AsyncTcpSocket::open_handle(IPType type)
{
    int domain = (type == IPType::IPV4) ? AF_INET : AF_INET6;
#if defined(__linux__) && defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC)
    int fd = ::socket(domain, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
#else
    int fd = ::socket(domain, SOCK_STREAM, 0);
#endif
    if (fd < 0) {
        return std::unexpected(IOError(kOpenFailed, errno));
    }
#if !(defined(__linux__) && defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC))
    if (::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        const int saved_errno = errno;
        if (::close(fd) != 0) {
            return std::unexpected(IOError(kDisconnectError, errno));
        }
        return std::unexpected(IOError(kOpenFailed, saved_errno));
    }
    auto non_block = HandleOption(GHandle{.fd = fd}).handle_non_block();
    if (!non_block) {
        const auto option_error = non_block.error();
        if (::close(fd) != 0) {
            return std::unexpected(IOError(kDisconnectError, errno));
        }
        return std::unexpected(option_error);
    }
#endif
    auto no_sigpipe = HandleOption(GHandle{.fd = fd}).handle_no_sig_pipe();
    if (!no_sigpipe) {
        const auto option_error = no_sigpipe.error();
        if (::close(fd) != 0) {
            return std::unexpected(IOError(kDisconnectError, errno));
        }
        return std::unexpected(option_error);
    }
    if (type == IPType::IPV6) {
        auto dual_stack = HandleOption(GHandle{.fd = fd}).handle_ipv6_only(false);
        if (!dual_stack) {
            const auto option_error = dual_stack.error();
            if (::close(fd) != 0) {
                return std::unexpected(IOError(kDisconnectError, errno));
            }
            return std::unexpected(option_error);
        }
    }
    return GHandle{.fd = fd};
}

/**
 * @brief 将套接字绑定到本地地址
 *
 * @param host 要绑定的本地地址（IP 和端口）
 * @return 成功返回 void；Host 非法返回 kParamInvalid；系统 bind 失败返回 kBindFailed
 */
std::expected<void, IOError> AsyncTcpSocket::bind(const Host& host)
{
    if (!host.valid()) {
        return std::unexpected(IOError(kParamInvalid, 0));
    }
    if (!m_controller || m_controller->m_handle == GHandle::invalid()) {
        return std::unexpected(IOError(kClosed, 0));
    }
    if (::bind(m_controller->m_handle.fd, host.sock_addr(), host.addr_len()) < 0) {
        return std::unexpected(IOError(kBindFailed, errno));
    }
    return {};
}

/**
 * @brief 开始监听传入连接
 *
 * @param backlog 待处理连接队列的最大长度（默认 128）
 * @return 成功返回 void，失败返回带 kListenFailed 的 IOError
 */
std::expected<void, IOError> AsyncTcpSocket::listen(int backlog)
{
    if (!m_controller || m_controller->m_handle == GHandle::invalid()) {
        return std::unexpected(IOError(kClosed, 0));
    }
    if (::listen(m_controller->m_handle.fd, backlog) < 0) {
        return std::unexpected(IOError(kListenFailed, errno));
    }
    return {};
}

std::expected<void, IOError> AsyncTcpSocket::shutdown(ShutdownHow how)
{
    if (!m_controller || m_controller->m_handle == GHandle::invalid()) {
        return std::unexpected(IOError(kClosed, 0));
    }
    int flag = SHUT_RDWR;
    switch (how) {
    case ShutdownHow::kRead:
        flag = SHUT_RD;
        break;
    case ShutdownHow::kWrite:
        flag = SHUT_WR;
        break;
    case ShutdownHow::kBoth:
        flag = SHUT_RDWR;
        break;
    }
    int rc = 0;
    do {
        rc = ::shutdown(m_controller->m_handle.fd, flag);
    } while (rc < 0 && errno == EINTR);
    if (rc < 0) {
        return std::unexpected(IOError(kDisconnectError, errno));
    }
    return {};
}

std::expected<Host, IOError> AsyncTcpSocket::local_addr() const
{
    if (!m_controller || m_controller->m_handle == GHandle::invalid()) {
        return std::unexpected(IOError(kClosed, 0));
    }
    sockaddr_storage addr{};
    socklen_t len = sizeof(addr);
    if (::getsockname(m_controller->m_handle.fd, reinterpret_cast<sockaddr*>(&addr), &len) < 0) {
        return std::unexpected(IOError(kParamInvalid, errno));
    }
    return Host::from_sock_addr(addr);
}

std::expected<Host, IOError> AsyncTcpSocket::peer_addr() const
{
    if (!m_controller || m_controller->m_handle == GHandle::invalid()) {
        return std::unexpected(IOError(kClosed, 0));
    }
    sockaddr_storage addr{};
    socklen_t len = sizeof(addr);
    if (::getpeername(m_controller->m_handle.fd, reinterpret_cast<sockaddr*>(&addr), &len) < 0) {
        return std::unexpected(IOError(kDisconnectError, errno));
    }
    return Host::from_sock_addr(addr);
}

}
