/**
 * @file async_udp.cc
 * @brief 异步 UDP 套接字操作实现
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details AsyncUdpSocket 生命周期（create、bind、move、destroy）的具体实现。
 * 异步操作（recvfrom、sendto、close）在此定义，委托给调度器的可等待对象。
 */

#include "async_udp.h"
#include "../common/defn.hpp"
#include "../common/host.hpp"
#include "../common/log_macro.h"
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

namespace galay::async
{

using namespace galay::kernel;

/**
 * @brief 为指定的 IP 协议版本构造 UDP 套接字
 *
 * @param type IP 协议类型（IPV4 或 IPV6）
 * @note 兼容旧调用；创建失败时内部句柄保持 invalid，错误原因通过 create() 返回。
 */
AsyncUdpSocket::AsyncUdpSocket(IPType type)
    : m_controller(std::make_shared<IOController>([](IPType socket_type) {
        auto opened = open_handle(socket_type);
        return opened ? *opened : GHandle::invalid();
    }(type)))
{
}

/**
 * @brief 创建 UDP 套接字并返回显式错误。
 * @param type IP 协议类型（IPV4 或 IPV6）
 * @return 成功返回 AsyncUdpSocket；失败返回 IOError(kOpenFailed, errno)
 */
std::expected<AsyncUdpSocket, IOError> AsyncUdpSocket::create(IPType type)
{
    auto handle = open_handle(type);
    if (!handle) {
        return std::unexpected(handle.error());
    }
    return AsyncUdpSocket(*handle);
}

/**
 * @brief 将已有文件描述符包装为 UDP 套接字
 * @param handle 已有的套接字句柄
 */
AsyncUdpSocket::AsyncUdpSocket(GHandle handle)
    : m_controller(std::make_shared<IOController>(handle))
{
}

/**
 * @brief 释放本对象对共享控制器的持有
 * @return 无返回值
 * @note 本对象是最后一个持有者且句柄仍有效时才关闭句柄
 */
void AsyncUdpSocket::release_shared_ownership() noexcept
{
    if (m_controller == nullptr) {
        return;
    }
    if (m_controller.use_count() == 1 && m_controller->m_handle != GHandle::invalid()) {
        const int fd = m_controller->m_handle.fd;
        if (galay_close(fd) != 0) {
            GALAY_KERNEL_LOG_WARN("[udp] [close]", "close fd={} failed errno={}", fd, errno);
        }
        m_controller->m_handle = GHandle::invalid();
    }
    m_controller.reset();
}

/**
 * @brief 析构函数；递减共享计数，减到 0 时关闭仍由对象持有的套接字
 */
AsyncUdpSocket::~AsyncUdpSocket()
{
    release_shared_ownership();
}

/**
 * @brief 移动构造函数；转移 IO 控制器
 * @param other 被移动的对象
 */
AsyncUdpSocket::AsyncUdpSocket(AsyncUdpSocket&& other) noexcept
    : m_controller(std::move(other.m_controller))
{
}

/**
 * @brief 移动赋值运算符；关闭当前套接字后再转移
 * @param other 被移动的对象
 * @return 当前对象的引用
 */
AsyncUdpSocket& AsyncUdpSocket::operator=(AsyncUdpSocket&& other) noexcept
{
    if (this != &other) {
        release_shared_ownership();
        m_controller = std::move(other.m_controller);
    }
    return *this;
}


/**
 * @brief 为给定地址族创建 UDP 套接字文件描述符
 *
 * @param type IP 协议类型（IPV4 映射到 AF_INET，IPV6 映射到 AF_INET6）
 * @return 成功时返回有效的 GHandle，失败时返回无效的 GHandle
 */
std::expected<GHandle, IOError> AsyncUdpSocket::open_handle(IPType type)
{
    int domain = (type == IPType::IPV4) ? AF_INET : AF_INET6;
#if defined(__linux__) && defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC)
    int fd = ::socket(domain, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
#else
    int fd = ::socket(domain, SOCK_DGRAM, 0);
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
std::expected<void, IOError> AsyncUdpSocket::bind(const Host& host)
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
 * @brief 创建用于异步数据报接收的 RecvFromAwaitable
 * @param buffer 接收数据的目标缓冲区
 * @param length 缓冲区大小（字节）
 * @param from 发送方地址的输出参数（可为 nullptr）
 * @return 绑定到该套接字 IO 控制器的 RecvFromAwaitable
 */
RecvFromAwaitable AsyncUdpSocket::recvfrom(char* buffer, size_t length, Host* from)
{
    return RecvFromAwaitable(m_controller.get(), buffer, length, from);
}

/**
 * @brief 创建用于异步数据报发送的 SendToAwaitable
 * @param buffer 要发送的源数据
 * @param length 要发送的字节数
 * @param to 目标地址
 * @return 绑定到该套接字 IO 控制器的 SendToAwaitable
 */
SendToAwaitable AsyncUdpSocket::sendto(const char* buffer, size_t length, const Host& to)
{
    return SendToAwaitable(m_controller.get(), buffer, length, to);
}

/**
 * @brief 创建用于异步套接字关闭的 CloseAwaitable
 * @return 绑定到该套接字 IO 控制器的 CloseAwaitable
 */
CloseAwaitable AsyncUdpSocket::close()
{
    return CloseAwaitable(std::move(m_controller));
}

}
