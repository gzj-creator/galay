/**
 * @file awaitable.cc
 * @brief 异步 IO awaitable 恢复实现
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 实现各 IO awaitable 类型的 await_resume() 方法，
 * 以及将 IOEventType 映射到对应 IOScheduler 注册方法的分发函数。
 */

#include "awaitable.h"
#include "../common/error.h"
#include "io_scheduler.hpp"
#include <cerrno>

namespace galay::kernel
{

namespace detail
{

/**
 * @brief 将 IO 事件注册分发到具体的 IOScheduler 后端
 *
 * @details 将通用 IOEventType 转换为对编译期选定的 IOScheduler 方法的调用（add_accept、add_recv 等）。
 *
 * @param scheduler  目标 IO 调度器（必须是 IOScheduler）
 * @param event      要注册的 IO 事件类型
 * @param controller 与 awaitable 关联的 IO 控制器
 * @return 1 表示 IO 立即完成，0 表示成功入队，负数表示错误
 */
int register_io_scheduler_event(Scheduler* scheduler,
                             IOEventType event,
                             IOController* controller) noexcept
{
    if (controller->m_track_owner_scheduler) {
        controller->m_owner_scheduler.store(scheduler, std::memory_order_release);
    }
    auto* io_scheduler = static_cast<IOSchedulerBackend*>(scheduler);
    switch (event) {
    case ACCEPT:
        return io_scheduler->add_accept(controller);
    case CONNECT:
        return io_scheduler->add_connect(controller);
    case RECV:
        return io_scheduler->add_recv(controller);
    case SEND:
        return io_scheduler->add_send(controller);
    case READV:
        return io_scheduler->add_readv(controller);
    case WRITEV:
        return io_scheduler->add_writev(controller);
    case SENDFILE:
        return io_scheduler->add_send_file(controller);
    case FILEREAD:
        return io_scheduler->add_file_read(controller);
    case FILEWRITE:
        return io_scheduler->add_file_write(controller);
    case FILEWATCH:
        return io_scheduler->add_file_watch(controller);
    case RECVFROM:
        return io_scheduler->add_recv_from(controller);
    case SENDTO:
        return io_scheduler->add_send_to(controller);
    case SEQUENCE:
        return io_scheduler->add_sequence(controller);
    default:
        return -EINVAL;
    }
}

/**
 * @brief 在 IO 调度器上注册关闭操作
 *
 * @param scheduler  目标 IO 调度器
 * @param controller 需要关闭句柄的 IO 控制器
 * @return 0 表示成功，负数表示错误
 */
int register_io_scheduler_close(Scheduler* scheduler,
                             IOController* controller) noexcept
{
    return static_cast<IOSchedulerBackend*>(scheduler)->add_close(controller);
}

std::expected<void, IOError> remove_timed_out_io_registration(
    Scheduler* scheduler, IOController* controller, uint8_t slot_mask) noexcept
{
    if (scheduler == nullptr || scheduler->type() != kIOScheduler ||
        controller == nullptr || slot_mask == 0) {
        return {};
    }
    auto* io_scheduler = static_cast<IOSchedulerBackend*>(scheduler);
    std::expected<void, IOError> first_result{};
    for (const auto slot : {IOController::READ, IOController::WRITE}) {
        if ((slot_mask & static_cast<uint8_t>(1u << static_cast<uint8_t>(slot))) == 0) {
            continue;
        }
        const int rc = io_scheduler->remove(controller, slot);
        if (rc < 0 && first_result.has_value()) {
            first_result = std::unexpected(
                IOError(kNotReady, static_cast<uint32_t>(-rc)));
        }
    }
    return first_result;
}

namespace
{

template <typename AwaitableT>
void abort_leaf_awaitable(IOController* controller,
                          AwaitableT* target,
                          IOEventType event,
                          std::vector<Waker>& wakers) noexcept
{
    if (target == nullptr) {
        return;
    }
    target->m_result = std::unexpected(IOError(kClosed, 0));
    target->cancel_bound_timeout_timer();
    controller->remove_awaitable(event);
    // 最后一个 socket 持有者可能在协程恢复前释放控制器。
    target->m_controller = nullptr;
    wakers.push_back(std::move(target->m_waker));
}

} // namespace

void fail_parked_controller_awaitables(IOController* controller,
                                       std::vector<Waker>& wakers) noexcept
{
    if (controller == nullptr) {
        return;
    }

    const uint32_t type_bits = static_cast<uint32_t>(controller->m_type);
    if (controller->m_awaitable[IOController::READ] != nullptr &&
        controller->m_awaitable[IOController::READ] != controller->m_sequence_owner[IOController::READ]) {
        if ((type_bits & RECV) != 0) {
            abort_leaf_awaitable(controller, controller->get_awaitable<RecvAwaitable>(), RECV, wakers);
        } else if ((type_bits & READV) != 0) {
            abort_leaf_awaitable(controller, controller->get_awaitable<ReadvAwaitable>(), READV, wakers);
        } else if ((type_bits & RECVFROM) != 0) {
            abort_leaf_awaitable(controller, controller->get_awaitable<RecvFromAwaitable>(), RECVFROM, wakers);
        } else if ((type_bits & FILEREAD) != 0) {
            abort_leaf_awaitable(controller, controller->get_awaitable<FileReadAwaitable>(), FILEREAD, wakers);
        } else if ((type_bits & FILEWATCH) != 0) {
            abort_leaf_awaitable(controller, controller->get_awaitable<FileWatchAwaitable>(), FILEWATCH, wakers);
        }
    }

    if (controller->m_awaitable[IOController::WRITE] != nullptr &&
        controller->m_awaitable[IOController::WRITE] != controller->m_sequence_owner[IOController::WRITE]) {
        if ((type_bits & CONNECT) != 0) {
            abort_leaf_awaitable(controller, controller->get_awaitable<ConnectAwaitable>(), CONNECT, wakers);
        } else if ((type_bits & SEND) != 0) {
            abort_leaf_awaitable(controller, controller->get_awaitable<SendAwaitable>(), SEND, wakers);
        } else if ((type_bits & WRITEV) != 0) {
            abort_leaf_awaitable(controller, controller->get_awaitable<WritevAwaitable>(), WRITEV, wakers);
        } else if ((type_bits & SENDFILE) != 0) {
            abort_leaf_awaitable(controller, controller->get_awaitable<SendFileAwaitable>(), SENDFILE, wakers);
        } else if ((type_bits & FILEWRITE) != 0) {
            abort_leaf_awaitable(controller, controller->get_awaitable<FileWriteAwaitable>(), FILEWRITE, wakers);
        } else if ((type_bits & SENDTO) != 0) {
            abort_leaf_awaitable(controller, controller->get_awaitable<SendToAwaitable>(), SENDTO, wakers);
        }
    }

    auto* seq_read = controller->m_sequence_owner[IOController::READ];
    auto* seq_write = controller->m_sequence_owner[IOController::WRITE];
    if (seq_read != nullptr) {
        seq_read->on_controller_closed(IOError(kClosed, 0));
        seq_read->on_completed();
        wakers.push_back(std::move(seq_read->m_waker));
    }
    if (seq_write != nullptr && seq_write != seq_read) {
        seq_write->on_controller_closed(IOError(kClosed, 0));
        seq_write->on_completed();
        wakers.push_back(std::move(seq_write->m_waker));
    }
}

} // namespace detail

/**
 * @brief 恢复 accept awaitable 并返回结果
 *
 * @details epoll/io_uring 从唯一 typed completion 取结果，不再借用 controller；
 * kqueue 在其迁移门禁完成前仍使用原有恢复入口。
 *
 * @return 成功时返回已接受的连接句柄，失败时返回 IOError
 */
std::expected<GHandle, IOError> AcceptAwaitable::await_resume() {
#if defined(USE_EPOLL) || defined(USE_IOURING)
    auto result = m_operation->take_result();
    if (!result) {
        return std::unexpected(IOError(kNotReady, EINVAL));
    }
    if (!*result) {
        return std::unexpected(result->error());
    }
    if (m_host) {
        *m_host = result->value().peer();
    }
    return result->value().release();
#else
    m_consumed = true;
    return detail::resume_io_awaitable<ACCEPT>(*this);
#endif
}

#if defined(USE_EPOLL) || defined(USE_IOURING)
bool AcceptAwaitable::suspend(Waker&& waker) {
    m_scheduler = waker.get_scheduler();
    if (!m_scheduler || m_scheduler->type() != kIOScheduler) {
        m_operation.emplace(OperationKey{}, std::move(waker));
        if (select_error(CompletionReason::kBackendError, IOError(kNotRunningOnIOScheduler, 0))) {
            const auto resume = detach(); // 同步继续，消费但不排队恢复权。
            if (!resume) { return false; }
        }
        return false;
    }
    if (m_controller != nullptr && m_controller->m_track_owner_scheduler) {
        m_controller->m_owner_scheduler.store(m_scheduler, std::memory_order_release);
    }
    ensure_timer();
    return static_cast<IOSchedulerBackend*>(m_scheduler)->submit_accept(*this, std::move(waker));
}

bool AcceptAwaitable::select_error(CompletionReason reason, IOError error) noexcept {
    return m_operation->try_complete(reason, std::unexpected(error));
}

bool AcceptAwaitable::select_ready(GHandle handle) {
#ifdef USE_IOURING
    // CQE/cache transfers ownership even if peer lookup or completion loses.
    Host peer;
    if (m_host) {
        Host::AddrStorage address{};
        socklen_t length = sizeof(address);
        if (::getpeername(handle.fd, &address.sa, &length) != 0) {
            const int saved_err = errno;
            bool allow_disconnected_peer = false;
            if (saved_err == ENOTCONN) {
                int accept_conn = 0;
                socklen_t opt_len = sizeof(accept_conn);
                Host::AddrStorage local_addr{};
                socklen_t local_len = sizeof(local_addr);
                if (::getsockopt(handle.fd, SOL_SOCKET, SO_ACCEPTCONN, &accept_conn, &opt_len) == 0 &&
                    accept_conn == 0 &&
                    ::getsockname(handle.fd, &local_addr.sa, &local_len) == 0) {
                    if (local_addr.sa.sa_family == AF_INET) {
                        allow_disconnected_peer = (local_addr.v4.sin_port != 0);
                    } else if (local_addr.sa.sa_family == AF_INET6) {
                        allow_disconnected_peer = (local_addr.v6.sin6_port != 0);
                    }
                }
            }
            if (!allow_disconnected_peer) {
                const auto error = static_cast<uint32_t>(saved_err);
                AcceptedConnection unconsumed(handle, std::move(peer));
                return select_error(CompletionReason::kBackendError, IOError(kAcceptFailed, error));
            }
        } else {
            peer = Host::from_sock_addr(&address.sa, length);
        }
    }
    return m_operation->try_complete(CompletionReason::kReady,
        AcceptedConnection(handle, std::move(peer)));
#else
    auto [result, peer] = io::handle_accept(handle);
    if (!result) {
        if (IOError::contains(result.error().code(), kNotReady)) { return false; }
        return select_error(CompletionReason::kBackendError, result.error());
    }
    return m_operation->try_complete(CompletionReason::kReady,
        AcceptedConnection(*result, std::move(peer)));
#endif
}

std::expected<ResumeCapability, OperationError> AcceptAwaitable::detach() {
    // Reactor 已解除所有能访问 frame 的入口。时间轮中的晚到节点不再借用 frame。
    if (m_timer) { m_timer->detach(); }
    if (m_timer_attached) {
        m_timer_attached = false;
        auto drained = m_operation->release_physical_reference();
        if (!drained) { return std::unexpected(drained.error()); }
    }
    m_controller = nullptr;
#ifdef USE_IOURING
    m_registration_state = nullptr;
#else
    m_registration_owner = nullptr;
#endif
    if (m_operation->state().physical_reference_count() != 0) {
        auto drained = m_operation->release_physical_reference();
        if (!drained) { return std::unexpected(drained.error()); }
    }
    return m_operation->take_resume();
}

void AcceptAwaitable::timeout_on_owner() noexcept {
    static_cast<IOSchedulerBackend*>(m_scheduler)->timeout_accept(*this);
}
#endif

bool RecvAwaitable::await_ready() {
    if (m_controller == nullptr ||
        m_controller->m_handle == GHandle::invalid() ||
        m_controller->m_sequence_owner[IOController::READ] != nullptr ||
        m_controller->m_awaitable[IOController::READ] != nullptr) {
        return false;
    }
    auto* scheduler = detail::current_scheduler();
    auto* task_state = detail::current_task_state();
    if (scheduler == nullptr ||
        scheduler->type() != kIOScheduler ||
        task_state == nullptr ||
        task_state->m_scheduler != scheduler) {
        return false;
    }
#ifdef USE_IOURING
    if (m_controller->try_consume_ready_recv(m_buffer, m_length, m_result)) {
        return true;
    }
    if (m_controller->m_ready_recvs.empty() && m_controller->m_buffer_recv_handle == nullptr) {
        const ssize_t received = ::recv(m_controller->m_handle.fd,
                                        m_buffer,
                                        m_length,
                                        MSG_DONTWAIT);
        if (received >= 0) {
            m_result = static_cast<size_t>(received);
            return true;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return false;
        }
        m_result = std::unexpected(IOError(kRecvFailed, static_cast<uint32_t>(errno)));
        return true;
    }
    return false;
#else
    if (handle_complete(m_controller->m_handle)) {
        return true;
    }
    m_optimistic_tried = true;
    return false;
#endif
}

/**
 * @brief 恢复 recv awaitable 并返回已接收字节数
 * @return 成功时返回已接收字节数，失败时返回 IOError
 */
std::expected<size_t, IOError> RecvAwaitable::await_resume() {
    return detail::resume_io_awaitable<RECV>(*this);
}

bool SendAwaitable::await_ready() {
    if (m_controller == nullptr ||
        m_controller->m_handle == GHandle::invalid() ||
        m_controller->m_sequence_owner[IOController::WRITE] != nullptr ||
        m_controller->m_awaitable[IOController::WRITE] != nullptr) {
        return false;
    }
    auto* scheduler = detail::current_scheduler();
    auto* task_state = detail::current_task_state();
    if (scheduler == nullptr ||
        scheduler->type() != kIOScheduler ||
        task_state == nullptr ||
        task_state->m_scheduler != scheduler) {
        return false;
    }
#ifdef USE_IOURING
    const ssize_t sent = ::send(m_controller->m_handle.fd,
                                m_buffer,
                                m_length,
                                MSG_NOSIGNAL | MSG_DONTWAIT);
    if (sent >= 0) {
        m_result = static_cast<size_t>(sent);
        return true;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        return false;
    }
    m_result = std::unexpected(IOError(kSendFailed, static_cast<uint32_t>(errno)));
    return true;
#else
    if (handle_complete(m_controller->m_handle)) {
        return true;
    }
    m_optimistic_tried = true;
    return false;
#endif
}

/**
 * @brief 恢复 send awaitable 并返回已发送字节数
 * @return 成功时返回已发送字节数，失败时返回 IOError
 */
std::expected<size_t, IOError> SendAwaitable::await_resume() {
    return detail::resume_io_awaitable<SEND>(*this);
}

bool ReadvAwaitable::await_ready() {
    if (m_immediate_result) {
        return true;
    }
    if (m_controller == nullptr ||
        m_controller->m_handle == GHandle::invalid() ||
        m_controller->m_sequence_owner[IOController::READ] != nullptr ||
        m_controller->m_awaitable[IOController::READ] != nullptr) {
        return false;
    }
    auto* scheduler = detail::current_scheduler();
    auto* task_state = detail::current_task_state();
    if (scheduler == nullptr ||
        scheduler->type() != kIOScheduler ||
        task_state == nullptr ||
        task_state->m_scheduler != scheduler) {
        return false;
    }
#ifdef USE_IOURING
    return m_controller->try_consume_ready_readv(m_iovecs.data(), m_iovecs.size(), m_result);
#else
    if (handle_complete(m_controller->m_handle)) {
        return true;
    }
    m_optimistic_tried = true;
    return false;
#endif
}

/**
 * @brief 恢复 readv awaitable 并返回已读取字节数
 * @return 成功时返回已读取字节数，失败时返回 IOError
 */
std::expected<size_t, IOError> ReadvAwaitable::await_resume() {
    return detail::resume_io_awaitable<READV>(*this);
}

bool WritevAwaitable::await_ready() {
    if (m_immediate_result) {
        return true;
    }
    if (m_controller == nullptr ||
        m_controller->m_handle == GHandle::invalid() ||
        m_controller->m_sequence_owner[IOController::WRITE] != nullptr ||
        m_controller->m_awaitable[IOController::WRITE] != nullptr) {
        return false;
    }
    auto* scheduler = detail::current_scheduler();
    auto* task_state = detail::current_task_state();
    if (scheduler == nullptr ||
        scheduler->type() != kIOScheduler ||
        task_state == nullptr ||
        task_state->m_scheduler != scheduler) {
        return false;
    }
#ifdef USE_IOURING
    struct msghdr msg{};
    msg.msg_iov = const_cast<struct iovec*>(m_iovecs.data());
    msg.msg_iovlen = m_iovecs.size();
    const ssize_t sent = ::sendmsg(m_controller->m_handle.fd,
                                   &msg,
                                   MSG_NOSIGNAL | MSG_DONTWAIT);
    if (sent >= 0) {
        m_result = static_cast<size_t>(sent);
        return true;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        return false;
    }
    m_result = std::unexpected(IOError(kSendFailed, static_cast<uint32_t>(errno)));
    return true;
#else
    if (handle_complete(m_controller->m_handle)) {
        return true;
    }
    m_optimistic_tried = true;
    return false;
#endif
}

/**
 * @brief 恢复 writev awaitable 并返回已写入字节数
 * @return 成功时返回已写入字节数，失败时返回 IOError
 */
std::expected<size_t, IOError> WritevAwaitable::await_resume() {
    return detail::resume_io_awaitable<WRITEV>(*this);
}

/**
 * @brief 恢复 connect awaitable 并返回连接结果
 * @return 成功或 IOError
 */
std::expected<void, IOError> ConnectAwaitable::await_resume() {
    return detail::resume_io_awaitable<CONNECT>(*this);
}

/**
 * @brief 恢复 close awaitable 并返回关闭结果
 * @details 直接返回预先计算的关闭结果；实际的关闭操作已在 await_suspend 中同步完成。
 * @return 成功或 IOError
 */
std::expected<void, IOError> CloseAwaitable::await_resume() {
    return std::move(m_result);
}

/**
 * @brief 恢复文件读 awaitable 并返回已读取字节数
 * @return 成功时返回已读取字节数，失败时返回 IOError
 */
std::expected<size_t, IOError> FileReadAwaitable::await_resume() {
    return detail::resume_io_awaitable<FILEREAD>(*this);
}

/**
 * @brief 恢复文件写 awaitable 并返回已写入字节数
 * @return 成功时返回已写入字节数，失败时返回 IOError
 */
std::expected<size_t, IOError> FileWriteAwaitable::await_resume() {
    return detail::resume_io_awaitable<FILEWRITE>(*this);
}

bool RecvFromAwaitable::await_ready() {
    if (m_controller == nullptr ||
        m_controller->m_handle == GHandle::invalid() ||
        m_controller->m_sequence_owner[IOController::READ] != nullptr ||
        m_controller->m_awaitable[IOController::READ] != nullptr) {
        return false;
    }
    auto* scheduler = detail::current_scheduler();
    auto* task_state = detail::current_task_state();
    if (scheduler == nullptr ||
        scheduler->type() != kIOScheduler ||
        task_state == nullptr ||
        task_state->m_scheduler != scheduler) {
        return false;
    }
#ifdef USE_IOURING
    return m_controller->try_consume_ready_recv_from(m_buffer, m_length, m_from, m_result);
#else
    if (m_controller->m_inline_udp_receives >= IOController::kInlineUdpReceiveLimit) {
        return false;
    }
    if (handle_complete(m_controller->m_handle)) {
        ++m_controller->m_inline_udp_receives;
        return true;
    }
    m_optimistic_tried = true;
    return false;
#endif
}

/**
 * @brief 恢复 recvfrom awaitable 并返回已接收字节数
 * @return 成功时返回已接收字节数，失败时返回 IOError
 */
std::expected<size_t, IOError> RecvFromAwaitable::await_resume() {
    return detail::resume_io_awaitable<RECVFROM>(*this);
}

bool SendToAwaitable::await_ready() {
    if (m_controller == nullptr ||
        m_controller->m_handle == GHandle::invalid() ||
        m_controller->m_sequence_owner[IOController::WRITE] != nullptr ||
        m_controller->m_awaitable[IOController::WRITE] != nullptr) {
        return false;
    }
    auto* scheduler = detail::current_scheduler();
    auto* task_state = detail::current_task_state();
    if (scheduler == nullptr ||
        scheduler->type() != kIOScheduler ||
        task_state == nullptr ||
        task_state->m_scheduler != scheduler) {
        return false;
    }
#ifdef USE_IOURING
    const ssize_t sent = ::sendto(m_controller->m_handle.fd,
                                  m_buffer,
                                  m_length,
                                  MSG_NOSIGNAL | MSG_DONTWAIT,
                                  m_to.sock_addr(),
                                  *m_to.addr_len());
    if (sent >= 0) {
        m_result = static_cast<size_t>(sent);
        return true;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        return false;
    }
    m_result = std::unexpected(IOError(kSendFailed, static_cast<uint32_t>(errno)));
    return true;
#else
    if (handle_complete(m_controller->m_handle)) {
        return true;
    }
    m_optimistic_tried = true;
    return false;
#endif
}

/**
 * @brief 恢复 sendto awaitable 并返回已发送字节数
 * @return 成功时返回已发送字节数，失败时返回 IOError
 */
std::expected<size_t, IOError> SendToAwaitable::await_resume() {
    return detail::resume_io_awaitable<SENDTO>(*this);
}

/**
 * @brief 恢复文件监控 awaitable 并返回监控结果
 * @return 包含触发事件详情的 FileWatchResult，失败时返回 IOError
 */
std::expected<FileWatchResult, IOError> FileWatchAwaitable::await_resume() {
    return detail::resume_io_awaitable<FILEWATCH>(*this);
}

bool SendFileAwaitable::await_ready() {
    if (m_controller == nullptr ||
        m_controller->m_handle == GHandle::invalid() ||
        m_controller->m_sequence_owner[IOController::WRITE] != nullptr ||
        m_controller->m_awaitable[IOController::WRITE] != nullptr) {
        return false;
    }
    auto* scheduler = detail::current_scheduler();
    auto* task_state = detail::current_task_state();
    if (scheduler == nullptr ||
        scheduler->type() != kIOScheduler ||
        task_state == nullptr ||
        task_state->m_scheduler != scheduler) {
        return false;
    }
#ifdef USE_IOURING
    struct io_uring_cqe dummy_cqe{};
    dummy_cqe.res = 0;
    return handle_complete(&dummy_cqe, m_controller->m_handle);
#else
    if (handle_complete(m_controller->m_handle)) {
        return true;
    }
    m_optimistic_tried = true;
    return false;
#endif
}

/**
 * @brief 恢复 sendfile awaitable 并返回已发送字节数
 * @return 成功时返回已发送字节数，失败时返回 IOError
 */
std::expected<size_t, IOError> SendFileAwaitable::await_resume() {
    return detail::resume_io_awaitable<SENDFILE>(*this);
}

}
