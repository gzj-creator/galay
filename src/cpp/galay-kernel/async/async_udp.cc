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
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <new>
#include <sys/socket.h>
#include <sys/uio.h>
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
    try {
        return AsyncUdpSocket(*handle);
    } catch (const std::bad_alloc&) {
        (void)galay_close(handle->fd);
        return std::unexpected(IOError(kOpenFailed, ENOMEM));
    }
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
#ifdef USE_IOURING
        if (m_controller->m_recvfrom_multishot_armed) {
            if (auto* owner = m_controller->m_uring_multishot_scheduler;
                owner != nullptr && galay::kernel::detail::current_scheduler() == owner) {
                (void)galay::kernel::detail::register_io_scheduler_close(
                    owner, m_controller.get());
                m_controller.reset();
                return;
            }
        }
#endif
        if (galay_close(fd) != 0) {
            GALAY_KERNEL_LOG_WARN("[udp] [close]", "close fd={} failed errno={}", fd, errno);
        }
        if (m_controller != nullptr) {
            m_controller->m_handle = GHandle::invalid();
        }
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

namespace {

#ifdef MSG_NOSIGNAL
constexpr int kUdpSendNoSignalFlag = MSG_NOSIGNAL;
#else
constexpr int kUdpSendNoSignalFlag = 0;
#endif

size_t drain_nonblocking_udp_recv(int fd, std::span<UdpRecvPacket> packets) noexcept
{
    if (fd < 0 || packets.empty()) {
        return 0;
    }

    size_t received = 0;
#if defined(__linux__)
    static constexpr size_t kChunkCap = 64;
    std::array<struct mmsghdr, kChunkCap> msgs{};
    std::array<struct iovec, kChunkCap> iovecs{};
    std::array<sockaddr_storage, kChunkCap> addrs{};

    while (received < packets.size()) {
        const size_t chunk = std::min(kChunkCap, packets.size() - received);
        for (size_t i = 0; i < chunk; ++i) {
            auto& pkt = packets[received + i];
            iovecs[i].iov_base = pkt.buffer.data();
            iovecs[i].iov_len = pkt.buffer.size();
            std::memset(&addrs[i], 0, sizeof(addrs[i]));
            std::memset(&msgs[i], 0, sizeof(msgs[i]));
            msgs[i].msg_hdr.msg_name = &addrs[i];
            msgs[i].msg_hdr.msg_namelen = sizeof(addrs[i]);
            msgs[i].msg_hdr.msg_iov = &iovecs[i];
            msgs[i].msg_hdr.msg_iovlen = 1;
        }

        int rc = 0;
        do {
            rc = ::recvmmsg(fd,
                            msgs.data(),
                            static_cast<unsigned int>(chunk),
                            MSG_DONTWAIT,
                            nullptr);
        } while (rc < 0 && errno == EINTR);

        if (rc <= 0) {
            break;
        }

        const size_t batch_got = static_cast<size_t>(rc);
        for (size_t i = 0; i < batch_got; ++i) {
            auto& pkt = packets[received + i];
            pkt.bytes = static_cast<size_t>(msgs[i].msg_len);
            pkt.from = Host::from_sock_addr(addrs[i]);
        }
        received += batch_got;
        if (batch_got < chunk) {
            break;
        }
    }
#else
    while (received < packets.size()) {
        auto& pkt = packets[received];
        sockaddr_storage addr{};
        socklen_t addr_len = sizeof(addr);
        ssize_t n = 0;
        do {
            n = ::recvfrom(fd,
                           pkt.buffer.data(),
                           pkt.buffer.size(),
                           MSG_DONTWAIT,
                           reinterpret_cast<sockaddr*>(&addr),
                           &addr_len);
        } while (n < 0 && errno == EINTR);

        if (n < 0) {
            break;
        }
        pkt.bytes = static_cast<size_t>(n);
        pkt.from = Host::from_sock_addr(addr);
        ++received;
    }
#endif
    return received;
}

} // namespace

UdpRecvBatchAwaitable::UdpRecvBatchAwaitable(IOController* controller,
                                             std::span<UdpRecvPacket> packets) noexcept
    : m_inner(controller,
              packets.empty() ? nullptr : packets[0].buffer.data(),
              packets.empty() ? 0 : packets[0].buffer.size(),
              packets.empty() ? nullptr : &packets[0].from)
    , m_packets(packets)
{
}

bool UdpRecvBatchAwaitable::await_ready()
{
    auto* controller = m_inner.m_controller;
    if (controller == nullptr ||
        controller->m_handle == GHandle::invalid() ||
        controller->m_sequence_owner[IOController::READ] != nullptr ||
        controller->m_awaitable[IOController::READ] != nullptr) {
        return false;
    }
    auto* scheduler = galay::kernel::detail::current_scheduler();
    auto* task_state = galay::kernel::detail::current_task_state();
    if (scheduler == nullptr ||
        scheduler->type() != kIOScheduler ||
        task_state == nullptr ||
        task_state->m_scheduler != scheduler) {
        return false;
    }
    if (m_packets.empty()) {
        m_immediate_result = size_t{0};
        return true;
    }
#ifdef USE_IOURING
    if (m_inner.await_ready()) {
        return true;
    }
    if (controller->m_recvfrom_multishot_armed || m_packets.size() == 1) {
        return false;
    }
#else
    if (m_packets.size() == 1) {
        return m_inner.await_ready();
    }
#endif
    if (controller->m_inline_udp_receives >= IOController::kInlineUdpReceiveLimit) {
        return false;
    }
    errno = 0;
    const size_t got = drain_nonblocking_udp_recv(controller->m_handle.fd, m_packets);
    if (got > 0) {
        controller->m_inline_udp_receives = static_cast<uint8_t>(std::min<size_t>(
            IOController::kInlineUdpReceiveLimit, controller->m_inline_udp_receives + got));
        m_immediate_result = got;
        return true;
    }
    if (errno != 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        m_immediate_result = std::unexpected(
            IOError(kRecvFailed, static_cast<uint32_t>(errno)));
        return true;
    }
    m_inner.m_optimistic_tried = true;
    return false;
}

bool UdpRecvBatchAwaitable::suspend_empty(Scheduler* scheduler) noexcept
{
    if (m_inner.m_controller == nullptr ||
        m_inner.m_controller->m_handle == GHandle::invalid()) {
        m_immediate_result = std::unexpected(IOError(kClosed, 0));
        m_inner.cancel_bound_timeout_timer();
        return false;
    }
    if (scheduler == nullptr || scheduler->type() != kIOScheduler) {
        m_immediate_result = std::unexpected(IOError(kNotRunningOnIOScheduler, 0));
        m_inner.cancel_bound_timeout_timer();
        return false;
    }
    m_immediate_result = size_t{0};
    m_inner.cancel_bound_timeout_timer();
    return false;
}

std::expected<size_t, IOError> UdpRecvBatchAwaitable::await_resume()
{
    if (m_immediate_result.has_value()) {
        return *m_immediate_result;
    }

    auto first_res = m_inner.await_resume();
    if (!first_res.has_value()) {
        return first_res;
    }

    m_packets[0].bytes = *first_res;
    size_t count = 1;
    auto* controller = m_inner.m_controller;
    if (count >= m_packets.size() ||
        controller == nullptr ||
        controller->m_handle == GHandle::invalid()) {
        return count;
    }

#ifdef USE_IOURING
    while (count < m_packets.size() && controller->has_ready_recv_from_data()) {
        std::expected<size_t, IOError> next_res{};
        if (!controller->try_consume_ready_recv_from(m_packets[count].buffer.data(),
                                                     m_packets[count].buffer.size(),
                                                     &m_packets[count].from,
                                                     next_res)) {
            break;
        }
        if (!next_res.has_value()) {
            break;
        }
        m_packets[count].bytes = *next_res;
        ++count;
    }
    if (count < m_packets.size() && !controller->m_recvfrom_multishot_armed) {
        count += drain_nonblocking_udp_recv(
            controller->m_handle.fd, m_packets.subspan(count));
    }
#else
    count += drain_nonblocking_udp_recv(
        controller->m_handle.fd, m_packets.subspan(count));
#endif

    return count;
}

namespace detail {

UdpSendBatchInner::UdpSendBatchInner(IOController* controller,
                                     std::span<const UdpSendPacket> packets) noexcept
    : SendToAwaitable(controller,
                      packets.empty() ? nullptr : packets[0].payload.data(),
                      packets.empty() ? 0 : packets[0].payload.size(),
                      packets.empty() ? Host{} : packets[0].to)
    , m_packets(packets)
{
    for (const auto& pkt : m_packets) {
        if (!pkt.to.valid()) {
            m_param_invalid = true;
            break;
        }
    }
}

void UdpSendBatchInner::bind_current_packet() noexcept
{
    if (m_index < m_packets.size()) {
        m_buffer = m_packets[m_index].payload.data();
        m_length = m_packets[m_index].payload.size();
        m_to = m_packets[m_index].to;
    }
}

bool UdpSendBatchInner::drain_nonblocking(int fd) noexcept
{
    if (m_param_invalid) {
        m_result = std::unexpected(IOError(kParamInvalid, 0));
        return true;
    }
    if (m_index >= m_packets.size()) {
        m_result = m_packets.size();
        return true;
    }

#if defined(__linux__)
    static constexpr size_t kChunkCap = 64;
    std::array<struct mmsghdr, kChunkCap> msgs{};
    std::array<struct iovec, kChunkCap> iovecs{};

    while (m_index < m_packets.size()) {
        const size_t chunk = std::min(kChunkCap, m_packets.size() - m_index);
        for (size_t i = 0; i < chunk; ++i) {
            const auto& pkt = m_packets[m_index + i];
            iovecs[i].iov_base = const_cast<char*>(pkt.payload.data());
            iovecs[i].iov_len = pkt.payload.size();
            std::memset(&msgs[i], 0, sizeof(msgs[i]));
            msgs[i].msg_hdr.msg_name = const_cast<sockaddr*>(pkt.to.sock_addr());
            msgs[i].msg_hdr.msg_namelen = pkt.to.addr_len();
            msgs[i].msg_hdr.msg_iov = &iovecs[i];
            msgs[i].msg_hdr.msg_iovlen = 1;
        }

        int rc = 0;
        do {
            rc = ::sendmmsg(fd,
                            msgs.data(),
                            static_cast<unsigned int>(chunk),
                            MSG_DONTWAIT | kUdpSendNoSignalFlag);
        } while (rc < 0 && errno == EINTR);

        if (rc > 0) {
            m_index += static_cast<size_t>(rc);
            continue;
        }
        if (rc == 0 || errno == EAGAIN || errno == EWOULDBLOCK) {
            bind_current_packet();
            return false;
        }
        m_result = std::unexpected(IOError(kSendFailed, static_cast<uint32_t>(errno)));
        return true;
    }
#else
    while (m_index < m_packets.size()) {
        const auto& pkt = m_packets[m_index];
        ssize_t n = 0;
        do {
            n = ::sendto(fd,
                         pkt.payload.data(),
                         pkt.payload.size(),
                         MSG_DONTWAIT | kUdpSendNoSignalFlag,
                         pkt.to.sock_addr(),
                         pkt.to.addr_len());
        } while (n < 0 && errno == EINTR);

        if (n >= 0) {
            ++m_index;
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            bind_current_packet();
            return false;
        }
        m_result = std::unexpected(IOError(kSendFailed, static_cast<uint32_t>(errno)));
        return true;
    }
#endif

    m_result = m_packets.size();
    return true;
}

bool UdpSendBatchInner::await_ready()
{
    if (m_controller == nullptr ||
        m_controller->m_handle == GHandle::invalid() ||
        m_controller->m_sequence_owner[IOController::WRITE] != nullptr ||
        m_controller->m_awaitable[IOController::WRITE] != nullptr) {
        return false;
    }
    auto* scheduler = galay::kernel::detail::current_scheduler();
    auto* task_state = galay::kernel::detail::current_task_state();
    if (scheduler == nullptr ||
        scheduler->type() != kIOScheduler ||
        task_state == nullptr ||
        task_state->m_scheduler != scheduler) {
        return false;
    }
    if (drain_nonblocking(m_controller->m_handle.fd)) {
        return true;
    }
    m_optimistic_tried = true;
    return false;
}

bool UdpSendBatchInner::prepare_before_suspend(Scheduler* scheduler) noexcept
{
    if (m_controller == nullptr || m_controller->m_handle == GHandle::invalid()) {
        m_result = std::unexpected(IOError(kClosed, 0));
        cancel_bound_timeout_timer();
        return false;
    }
    if (scheduler == nullptr || scheduler->type() != kIOScheduler) {
        m_result = std::unexpected(IOError(kNotRunningOnIOScheduler, 0));
        cancel_bound_timeout_timer();
        return false;
    }
    if (m_param_invalid) {
        m_result = std::unexpected(IOError(kParamInvalid, 0));
        cancel_bound_timeout_timer();
        return false;
    }
    if (m_packets.empty()) {
        m_result = size_t{0};
        cancel_bound_timeout_timer();
        return false;
    }
    if (!m_optimistic_tried &&
        m_controller->m_sequence_owner[IOController::WRITE] == nullptr &&
        m_controller->m_awaitable[IOController::WRITE] == nullptr) {
        if (drain_nonblocking(m_controller->m_handle.fd)) {
            cancel_bound_timeout_timer();
            return false;
        }
        m_optimistic_tried = true;
    }
    bind_current_packet();
    return true;
}

#ifdef USE_IOURING
bool UdpSendBatchInner::handle_complete(struct io_uring_cqe* cqe, GHandle handle)
{
    if (!SendToIOContext::handle_complete(cqe, handle)) {
        return false;
    }
    if (!m_result.has_value()) {
        return true;
    }
    ++m_index;
    return drain_nonblocking(handle.fd);
}
#else
bool UdpSendBatchInner::handle_complete(GHandle handle)
{
    return drain_nonblocking(handle.fd);
}
#endif

std::expected<size_t, IOError> UdpSendBatchInner::await_resume()
{
    return SendToAwaitable::await_resume();
}

} // namespace detail

UdpRecvBatchAwaitable AsyncUdpSocket::recv_batch(std::span<UdpRecvPacket> packets)
{
    return UdpRecvBatchAwaitable(m_controller.get(), packets);
}

UdpSendBatchAwaitable AsyncUdpSocket::send_batch(std::span<const UdpSendPacket> packets)
{
    return UdpSendBatchAwaitable(m_controller.get(), packets);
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
