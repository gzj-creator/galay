/**
 * @file io_handlers.hpp
 * @brief 平台相关的 IO 系统调用封装
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 提供 POSIX 和平台相关 IO 系统调用（accept、recv、send、readv、writev、
 * connect、sendfile 等）的薄内联封装，将错误码转换为 galay::kernel::IOError。
 * 在 io_uring 模式下，封装通过消费完成队列条目（CQE）而非直接执行系统调用。
 */

#ifndef GALAY_KERNEL_IOHANDLERS_HPP
#define GALAY_KERNEL_IOHANDLERS_HPP

#include "../common/kernel_config.h"

#if defined(USE_KQUEUE) || defined(USE_EPOLL)

#include "../common/defn.hpp"
#include "../common/error.h"
#include "../common/handle_option.h"
#include "../common/host.hpp"
#include <fcntl.h>
#ifdef USE_EPOLL
#include "watch_defs.hpp"
#include <sys/inotify.h>
#endif
#include <sys/socket.h>
#include <sys/uio.h>
#ifdef USE_EPOLL
#include <sys/sendfile.h>
#endif
#include <unistd.h>
#include <cerrno>
#include <deque>
#include <expected>
#include <utility>

namespace galay::kernel::io
{

inline constexpr int kSendNoSignalFlag =
#ifdef MSG_NOSIGNAL
    MSG_NOSIGNAL;
#elif defined(__linux__)
    0x4000;
#else
    0;
#endif

inline std::pair<std::expected<GHandle, IOError>, Host> handle_accept(GHandle listen_handle)
{
    sockaddr_storage addr{};
    socklen_t addr_len = sizeof(addr);
    GHandle handle {
#if defined(__linux__)
        .fd = accept4(listen_handle.fd,
                      reinterpret_cast<sockaddr*>(&addr),
                      &addr_len,
                      SOCK_NONBLOCK | SOCK_CLOEXEC),
#else
        .fd = accept(listen_handle.fd, reinterpret_cast<sockaddr*>(&addr), &addr_len),
#endif
    };
    if( handle.fd < 0 ) {
        if( static_cast<uint32_t>(errno) == EAGAIN || static_cast<uint32_t>(errno) == EWOULDBLOCK || static_cast<uint32_t>(errno) == EINTR ) {
            return {std::unexpected(IOError(kNotReady, 0)), Host{}};
        }
        return {std::unexpected(IOError(kAcceptFailed, static_cast<uint32_t>(errno))), Host{}};
    }
#if !defined(__linux__)
    if (::fcntl(handle.fd, F_SETFD, FD_CLOEXEC) < 0) {
        const auto saved_errno = static_cast<uint32_t>(errno);
        if (galay_close(handle.fd) != 0) {
            return {std::unexpected(IOError(kDisconnectError, static_cast<uint32_t>(errno))), Host{}};
        }
        return {std::unexpected(IOError(kAcceptFailed, saved_errno)), Host{}};
    }
    auto non_block = HandleOption(handle).handle_non_block();
    if (!non_block) {
        const auto option_error = non_block.error();
        if (galay_close(handle.fd) != 0) {
            return {std::unexpected(IOError(kDisconnectError, static_cast<uint32_t>(errno))), Host{}};
        }
        return {std::unexpected(option_error), Host{}};
    }
#endif
    auto no_sigpipe = HandleOption(handle).handle_no_sig_pipe();
    if (!no_sigpipe) {
        const auto option_error = no_sigpipe.error();
        if (galay_close(handle.fd) != 0) {
            return {std::unexpected(IOError(kDisconnectError, static_cast<uint32_t>(errno))), Host{}};
        }
        return {std::unexpected(option_error), Host{}};
    }
    Host host = Host::from_sock_addr(addr);
    return {handle, std::move(host)};
}

inline std::expected<size_t, IOError> handle_recv(GHandle handle, char* buffer, size_t length)
{
    ssize_t recvBytes = recv(handle.fd, buffer, length, 0);
    if (recvBytes >= 0) {
        return static_cast<size_t>(recvBytes);
    } else {
        if(static_cast<uint32_t>(errno) == EAGAIN || static_cast<uint32_t>(errno) == EWOULDBLOCK || static_cast<uint32_t>(errno) == EINTR) {
            return std::unexpected(IOError(kNotReady, 0));
        }
        return std::unexpected(IOError(kRecvFailed, static_cast<uint32_t>(errno)));
    }
}

inline std::expected<size_t, IOError> handle_send(GHandle handle, const char* buffer, size_t length)
{
    ssize_t sentBytes = send(handle.fd, buffer, length, kSendNoSignalFlag);
    if (sentBytes >= 0) {
        return static_cast<size_t>(sentBytes);
    } else {
        if (static_cast<uint32_t>(errno) == EAGAIN || static_cast<uint32_t>(errno) == EWOULDBLOCK || static_cast<uint32_t>(errno) == EINTR) {
            return std::unexpected(IOError(kNotReady, 0));
        }
        return std::unexpected(IOError(kSendFailed, static_cast<uint32_t>(errno)));
    }
}

inline std::expected<size_t, IOError> handle_readv(GHandle handle, struct iovec* iovecs, int iovcnt)
{
    ssize_t readBytes = readv(handle.fd, iovecs, iovcnt);
    if (readBytes > 0) {
        return static_cast<size_t>(readBytes);
    } else if (readBytes == 0) {
        return std::unexpected(IOError(kDisconnectError, 0));
    } else {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return std::unexpected(IOError(kNotReady, 0));
        }
        return std::unexpected(IOError(kRecvFailed, static_cast<uint32_t>(errno)));
    }
}

inline std::expected<size_t, IOError> handle_writev(GHandle handle, struct iovec* iovecs, int iovcnt)
{
    struct msghdr msg{};
    msg.msg_iov = iovecs;
    msg.msg_iovlen = static_cast<size_t>(iovcnt);
    ssize_t writtenBytes = sendmsg(handle.fd, &msg, kSendNoSignalFlag);
    if (writtenBytes >= 0) {
        return static_cast<size_t>(writtenBytes);
    } else {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return std::unexpected(IOError(kNotReady, 0));
        }
        return std::unexpected(IOError(kSendFailed, static_cast<uint32_t>(errno)));
    }
}

inline std::expected<void, IOError> query_connect_so_error(GHandle handle)
{
    int so_error = 0;
    socklen_t so_len = sizeof(so_error);
    if (::getsockopt(handle.fd, SOL_SOCKET, SO_ERROR, &so_error, &so_len) != 0) {
        return std::unexpected(IOError(kConnectFailed, static_cast<uint32_t>(errno)));
    }
    if (so_error == 0) {
        return {};
    }
    if (so_error == EINPROGRESS || so_error == EALREADY) {
        return std::unexpected(IOError(kNotReady, 0));
    }
    return std::unexpected(IOError(kConnectFailed, static_cast<uint32_t>(so_error)));
}

inline std::expected<void, IOError> handle_connect(GHandle handle, const Host& host, bool& initiated)
{
    if (initiated) {
        return query_connect_so_error(handle);
    }

    const int result = ::connect(handle.fd, host.sock_addr(), host.addr_len());
    if (result == 0) {
        initiated = true;
        return {};
    }
    if (errno == EINPROGRESS || errno == EALREADY || errno == EINTR) {
        initiated = true;
        return std::unexpected(IOError(kNotReady, 0));
    }
    if (errno == EISCONN) {
        initiated = true;
        return query_connect_so_error(handle);
    }
    return std::unexpected(IOError(kConnectFailed, static_cast<uint32_t>(errno)));
}

inline std::expected<void, IOError> handle_connect(GHandle handle, const Host& host)
{
    bool initiated = false;
    return handle_connect(handle, host, initiated);
}

inline std::pair<std::expected<size_t, IOError>, Host> handle_recv_from(GHandle handle, char* buffer, size_t length)
{
    sockaddr_storage addr{};
    socklen_t addr_len = sizeof(addr);
    ssize_t recvBytes = recvfrom(handle.fd, buffer, length, 0, reinterpret_cast<sockaddr*>(&addr), &addr_len);
    if (recvBytes >= 0) {
        Host host = Host::from_sock_addr(addr);
        return {static_cast<size_t>(recvBytes), std::move(host)};
    } else {
        if (static_cast<uint32_t>(errno) == EAGAIN || static_cast<uint32_t>(errno) == EWOULDBLOCK || static_cast<uint32_t>(errno) == EINTR) {
            return {std::unexpected(IOError(kNotReady, 0)), Host{}};
        }
        return {std::unexpected(IOError(kRecvFailed, static_cast<uint32_t>(errno))), Host{}};
    }
}

inline std::expected<size_t, IOError> handle_send_to(GHandle handle, const char* buffer, size_t length, const Host& to)
{
    ssize_t sentBytes = sendto(handle.fd, buffer, length, kSendNoSignalFlag, to.sock_addr(), to.addr_len());
    if (sentBytes >= 0) {
        return static_cast<size_t>(sentBytes);
    } else {
        if (static_cast<uint32_t>(errno) == EAGAIN || static_cast<uint32_t>(errno) == EWOULDBLOCK || static_cast<uint32_t>(errno) == EINTR) {
            return std::unexpected(IOError(kNotReady, 0));
        }
        return std::unexpected(IOError(kSendFailed, static_cast<uint32_t>(errno)));
    }
}

inline std::expected<size_t, IOError> handle_file_read(GHandle handle, char* buffer, size_t length, off_t offset)
{
    ssize_t readBytes = pread(handle.fd, buffer, length, offset);
    if (readBytes >= 0) {
        return static_cast<size_t>(readBytes);
    } else {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return std::unexpected(IOError(kNotReady, 0));
        }
        return std::unexpected(IOError(kReadFailed, static_cast<uint32_t>(errno)));
    }
}

inline std::expected<size_t, IOError> handle_file_write(GHandle handle, const char* buffer, size_t length, off_t offset)
{
    ssize_t writtenBytes = pwrite(handle.fd, buffer, length, offset);
    if (writtenBytes >= 0) {
        return static_cast<size_t>(writtenBytes);
    } else {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return std::unexpected(IOError(kNotReady, 0));
        }
        return std::unexpected(IOError(kWriteFailed, static_cast<uint32_t>(errno)));
    }
}

inline std::expected<size_t, IOError> handle_send_file(GHandle socket_handle, int file_fd, off_t offset, size_t count)
{
#ifdef USE_KQUEUE
    // macOS: sendfile(in_fd, out_fd, offset, &len, hdtr, flags)
    off_t len = static_cast<off_t>(count);
    int result = ::sendfile(file_fd, socket_handle.fd, offset, &len, nullptr, 0);
    if (result == 0) {
        return static_cast<size_t>(len);
    } else {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            if (len > 0) {
                return static_cast<size_t>(len);
            }
            return std::unexpected(IOError(kNotReady, 0));
        }
        return std::unexpected(IOError(kSendFailed, static_cast<uint32_t>(errno)));
    }
#elif defined(USE_EPOLL)
    // Linux: sendfile(out_fd, in_fd, &offset, count)
    ssize_t sentBytes = ::sendfile(socket_handle.fd, file_fd, &offset, count);
    if (sentBytes >= 0) {
        return static_cast<size_t>(sentBytes);
    } else {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return std::unexpected(IOError(kNotReady, 0));
        }
        return std::unexpected(IOError(kSendFailed, static_cast<uint32_t>(errno)));
    }
#endif
}

#ifdef USE_EPOLL
inline FileWatchResult make_inotify_watch_result(const struct inotify_event& event)
{
    FileWatchResult result{};
    result.isDir = (event.mask & IN_ISDIR) != 0;
    if (event.len > 0) {
        result.name = std::string(event.name);
    }
    uint32_t mask = 0;
    if (event.mask & IN_ACCESS) mask |= static_cast<uint32_t>(FileWatchEvent::Access);
    if (event.mask & IN_MODIFY) mask |= static_cast<uint32_t>(FileWatchEvent::Modify);
    if (event.mask & IN_ATTRIB) mask |= static_cast<uint32_t>(FileWatchEvent::Attrib);
    if (event.mask & IN_CLOSE_WRITE) mask |= static_cast<uint32_t>(FileWatchEvent::CloseWrite);
    if (event.mask & IN_CLOSE_NOWRITE) mask |= static_cast<uint32_t>(FileWatchEvent::CloseNoWrite);
    if (event.mask & IN_OPEN) mask |= static_cast<uint32_t>(FileWatchEvent::Open);
    if (event.mask & IN_MOVED_FROM) mask |= static_cast<uint32_t>(FileWatchEvent::MovedFrom);
    if (event.mask & IN_MOVED_TO) mask |= static_cast<uint32_t>(FileWatchEvent::MovedTo);
    if (event.mask & IN_CREATE) mask |= static_cast<uint32_t>(FileWatchEvent::Create);
    if (event.mask & IN_DELETE) mask |= static_cast<uint32_t>(FileWatchEvent::Delete);
    if (event.mask & IN_DELETE_SELF) mask |= static_cast<uint32_t>(FileWatchEvent::DeleteSelf);
    if (event.mask & IN_MOVE_SELF) mask |= static_cast<uint32_t>(FileWatchEvent::MoveSelf);
    result.event = static_cast<FileWatchEvent>(mask);
    return result;
}

inline std::expected<FileWatchResult, IOError> parse_inotify_events(
    const char* buffer,
    size_t length,
    std::deque<FileWatchResult>* ready_events)
{
    size_t offset = 0;
    bool has_first = false;
    FileWatchResult first{};
    while (offset + sizeof(struct inotify_event) <= length) {
        const auto* event =
            reinterpret_cast<const struct inotify_event*>(buffer + offset);
        const size_t event_size = sizeof(struct inotify_event) + event->len;
        if (event_size == 0 || offset + event_size > length) {
            break;
        }
        auto result = make_inotify_watch_result(*event);
        if (!has_first) {
            first = std::move(result);
            has_first = true;
        } else if (ready_events != nullptr) {
            ready_events->push_back(std::move(result));
        }
        offset += event_size;
    }
    if (!has_first) {
        return std::unexpected(IOError(kReadFailed, 0));
    }
    return first;
}
#endif

} // namespace galay::kernel::io


#elif defined(USE_IOURING)

#include "../common/defn.hpp"
#include "../common/error.h"
#include "../common/host.hpp"
#include "watch_defs.hpp"
#include <liburing.h>
#ifdef BLOCK_SIZE
#undef BLOCK_SIZE
#endif
#include <cerrno>
#include <deque>
#include <expected>
#include <sys/inotify.h>
#include <sys/sendfile.h>

namespace galay::kernel::io
{

inline std::expected<GHandle, IOError> handle_accept(struct io_uring_cqe* cqe)
{
    int res = cqe->res;
    if (res >= 0) {
        return GHandle{.fd = res};
    }
    if (-res == EAGAIN || -res == EWOULDBLOCK || -res == EINTR) {
        return std::unexpected(IOError(kNotReady, 0));
    }
    return std::unexpected(IOError(kAcceptFailed, static_cast<uint32_t>(-res)));
}

inline std::expected<size_t, IOError> handle_recv(struct io_uring_cqe* cqe,
                                                [[maybe_unused]] char* buffer)
{
    int res = cqe->res;
    if (res >= 0) {
        return static_cast<size_t>(res);
    }
    if (-res == EAGAIN || -res == EWOULDBLOCK || -res == EINTR) {
        return std::unexpected(IOError(kNotReady, 0));
    }
    return std::unexpected(IOError(kRecvFailed, static_cast<uint32_t>(-res)));
}

inline std::expected<size_t, IOError> handle_send(struct io_uring_cqe* cqe)
{
    int res = cqe->res;
    if (res >= 0) {
        return static_cast<size_t>(res);
    }
    if (-res == EAGAIN || -res == EWOULDBLOCK || -res == EINTR) {
        return std::unexpected(IOError(kNotReady, 0));
    }
    return std::unexpected(IOError(kSendFailed, static_cast<uint32_t>(-res)));
}

inline std::expected<size_t, IOError> handle_readv(struct io_uring_cqe* cqe)
{
    int res = cqe->res;
    if (res > 0) {
        return static_cast<size_t>(res);
    } else if (res == 0) {
        return std::unexpected(IOError(kDisconnectError, 0));
    }
    if (-res == EAGAIN || -res == EWOULDBLOCK || -res == EINTR) {
        return std::unexpected(IOError(kNotReady, 0));
    }
    return std::unexpected(IOError(kRecvFailed, static_cast<uint32_t>(-res)));
}

inline std::expected<size_t, IOError> handle_writev(struct io_uring_cqe* cqe)
{
    int res = cqe->res;
    if (res >= 0) {
        return static_cast<size_t>(res);
    }
    if (-res == EAGAIN || -res == EWOULDBLOCK || -res == EINTR) {
        return std::unexpected(IOError(kNotReady, 0));
    }
    return std::unexpected(IOError(kSendFailed, static_cast<uint32_t>(-res)));
}

inline std::expected<void, IOError> handle_connect(struct io_uring_cqe* cqe)
{
    int res = cqe->res;
    if (res == 0 || -res == EISCONN) {
        return {};
    }
    if (-res == EAGAIN || -res == EWOULDBLOCK || -res == EINTR) {
        return std::unexpected(IOError(kNotReady, 0));
    }
    return std::unexpected(IOError(kConnectFailed, static_cast<uint32_t>(-res)));
}

inline std::pair<std::expected<size_t, IOError>, Host> handle_recv_from(
    struct io_uring_cqe* cqe,
    [[maybe_unused]] char* buffer,
    const sockaddr_storage& addr)
{
    int res = cqe->res;
    if (res >= 0) {
        Host host = Host::from_sock_addr(addr);
        return {static_cast<size_t>(res), std::move(host)};
    }
    if (-res == EAGAIN || -res == EWOULDBLOCK || -res == EINTR) {
        return {std::unexpected(IOError(kNotReady, 0)), Host{}};
    }
    return {std::unexpected(IOError(kRecvFailed, static_cast<uint32_t>(-res))), Host{}};
}

inline std::expected<size_t, IOError> handle_send_to(struct io_uring_cqe* cqe)
{
    int res = cqe->res;
    if (res >= 0) {
        return static_cast<size_t>(res);
    }
    if (-res == EAGAIN || -res == EWOULDBLOCK || -res == EINTR) {
        return std::unexpected(IOError(kNotReady, 0));
    }
    return std::unexpected(IOError(kSendFailed, static_cast<uint32_t>(-res)));
}

inline std::expected<size_t, IOError> handle_file_read(struct io_uring_cqe* cqe,
                                                     [[maybe_unused]] char* buffer)
{
    int res = cqe->res;
    if (res >= 0) {
        return static_cast<size_t>(res);
    }
    if (-res == EAGAIN || -res == EWOULDBLOCK || -res == EINTR) {
        return std::unexpected(IOError(kNotReady, 0));
    }
    return std::unexpected(IOError(kReadFailed, static_cast<uint32_t>(-res)));
}

inline std::expected<size_t, IOError> handle_file_write(struct io_uring_cqe* cqe)
{
    int res = cqe->res;
    if (res >= 0) {
        return static_cast<size_t>(res);
    }
    if (-res == EAGAIN || -res == EWOULDBLOCK || -res == EINTR) {
        return std::unexpected(IOError(kNotReady, 0));
    }
    return std::unexpected(IOError(kWriteFailed, static_cast<uint32_t>(-res)));
}

inline FileWatchResult make_inotify_watch_result(const struct inotify_event& event)
{
    FileWatchResult result{};
    result.isDir = (event.mask & IN_ISDIR) != 0;
    if (event.len > 0) {
        result.name = std::string(event.name);
    }
    uint32_t mask = 0;
    if (event.mask & IN_ACCESS)       mask |= static_cast<uint32_t>(FileWatchEvent::Access);
    if (event.mask & IN_MODIFY)       mask |= static_cast<uint32_t>(FileWatchEvent::Modify);
    if (event.mask & IN_ATTRIB)       mask |= static_cast<uint32_t>(FileWatchEvent::Attrib);
    if (event.mask & IN_CLOSE_WRITE)  mask |= static_cast<uint32_t>(FileWatchEvent::CloseWrite);
    if (event.mask & IN_CLOSE_NOWRITE) mask |= static_cast<uint32_t>(FileWatchEvent::CloseNoWrite);
    if (event.mask & IN_OPEN)         mask |= static_cast<uint32_t>(FileWatchEvent::Open);
    if (event.mask & IN_MOVED_FROM)   mask |= static_cast<uint32_t>(FileWatchEvent::MovedFrom);
    if (event.mask & IN_MOVED_TO)     mask |= static_cast<uint32_t>(FileWatchEvent::MovedTo);
    if (event.mask & IN_CREATE)       mask |= static_cast<uint32_t>(FileWatchEvent::Create);
    if (event.mask & IN_DELETE)       mask |= static_cast<uint32_t>(FileWatchEvent::Delete);
    if (event.mask & IN_DELETE_SELF)  mask |= static_cast<uint32_t>(FileWatchEvent::DeleteSelf);
    if (event.mask & IN_MOVE_SELF)    mask |= static_cast<uint32_t>(FileWatchEvent::MoveSelf);
    result.event = static_cast<FileWatchEvent>(mask);
    return result;
}

inline std::expected<FileWatchResult, IOError> parse_inotify_events(
    const char* buffer,
    size_t length,
    std::deque<FileWatchResult>* ready_events)
{
    size_t offset = 0;
    bool has_first = false;
    FileWatchResult first{};
    while (offset + sizeof(struct inotify_event) <= length) {
        const auto* event =
            reinterpret_cast<const struct inotify_event*>(buffer + offset);
        const size_t event_size = sizeof(struct inotify_event) + event->len;
        if (event_size == 0 || offset + event_size > length) {
            break;
        }
        auto result = make_inotify_watch_result(*event);
        if (!has_first) {
            first = std::move(result);
            has_first = true;
        } else if (ready_events != nullptr) {
            ready_events->push_back(std::move(result));
        }
        offset += event_size;
    }
    if (!has_first) {
        return std::unexpected(IOError(kReadFailed, 0));
    }
    return first;
}

inline std::expected<FileWatchResult, IOError> handle_file_watch(
    struct io_uring_cqe* cqe,
    char* buffer,
    std::deque<FileWatchResult>* ready_events)
{
    int res = cqe->res;
    if (res > 0) {
        return parse_inotify_events(buffer, static_cast<size_t>(res), ready_events);
    } else if (res == 0) {
        return std::unexpected(IOError(kReadFailed, 0));
    }
    if (-res == EAGAIN || -res == EWOULDBLOCK || -res == EINTR) {
        return std::unexpected(IOError(kNotReady, 0));
    }
    return std::unexpected(IOError(kReadFailed, static_cast<uint32_t>(-res)));
}

inline std::expected<size_t, IOError> handle_send_file(struct io_uring_cqe* cqe, GHandle socket_handle, int file_fd, off_t offset, size_t count)
{
    int res = cqe->res;
    if (res < 0) {
        if (-res == EAGAIN || -res == EWOULDBLOCK || -res == EINTR) {
            return std::unexpected(IOError(kNotReady, 0));
        }
        return std::unexpected(IOError(kSendFailed, static_cast<uint32_t>(-res)));
    }
    // poll 完成后，调用 sendfile 系统调用
    ssize_t sentBytes = ::sendfile(socket_handle.fd, file_fd, &offset, count);
    if (sentBytes > 0) {
        return static_cast<size_t>(sentBytes);
    } else if (sentBytes == 0) {
        return static_cast<size_t>(0);
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        return std::unexpected(IOError(kNotReady, 0));
    }
    return std::unexpected(IOError(kSendFailed, static_cast<uint32_t>(errno)));
}

} // namespace galay::kernel::io

#endif // defined(USE_IOURING)

#endif // GALAY_KERNEL_IOHANDLERS_HPP
