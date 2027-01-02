/**
 * @file io_engine.cc
 * @brief 跨平台统一协程 I/O 编排引擎实现（Readiness 与 Proactor 合一）
 */

#include "io_engine.h"
#include "awaitable.h"
#include "../common/log_macro.h"

#ifdef USE_EPOLL
#include "../async/async_aio.h"
#include <sys/inotify.h>
#endif

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <utility>
#include <vector>

namespace galay::kernel {

namespace {

constexpr int kImmediateReady = 1;

constexpr int kSendNoSignalFlag =
#ifdef MSG_NOSIGNAL
    MSG_NOSIGNAL;
#elif defined(__linux__)
    0x4000;
#else
    0;
#endif

template <typename Awaitable>
requires requires(Awaitable& awaitable) {
    { awaitable.cancel_bound_timeout_timer() } noexcept;
    { awaitable.m_waker.wake_up() } noexcept;
}
inline void complete_and_wake(Awaitable* awaitable) noexcept {
    Waker waker = std::move(awaitable->m_waker);
    awaitable->cancel_bound_timeout_timer();
    waker.wake_up();
}

/// 同步唤醒后安全核验原 IOController 未被销毁且未同址重建
inline bool is_same_live_controller(void** owner_slot,
                                    const IOController* controller,
                                    uint64_t expected_id) noexcept {
    if (controller == nullptr || expected_id == 0) return false;
    if (owner_slot == nullptr || *owner_slot != controller) return false;
    return controller->m_instance_id == expected_id &&
           controller->m_handle != GHandle::invalid();
}

#if !defined(USE_IOURING)

inline uint8_t io_type_to_poll_mask(IOEventType type) noexcept {
    uint8_t mask = poller::kPollNone;
    const uint32_t t = static_cast<uint32_t>(type);
    if (t & (ACCEPT | RECV | READV | RECVFROM | FILEREAD | FILEWATCH | AIO)) {
        mask |= poller::kPollRead;
    }
    if (t & (CONNECT | SEND | WRITEV | SENDTO | SENDFILE | FILEWRITE)) {
        mask |= poller::kPollWrite;
    }
    return mask;
}

#ifdef USE_KQUEUE
inline uint32_t file_watch_event_to_vnode_mask(uint32_t events) noexcept {
    uint32_t mask = poller::kVnodeNone;
    if (events & static_cast<uint32_t>(FileWatchEvent::Modify))     mask |= poller::kVnodeModify;
    if (events & static_cast<uint32_t>(FileWatchEvent::Create))     mask |= poller::kVnodeCreate;
    if (events & static_cast<uint32_t>(FileWatchEvent::Delete))     mask |= poller::kVnodeDelete;
    if (events & static_cast<uint32_t>(FileWatchEvent::MovedFrom))  mask |= poller::kVnodeMoveFrom;
    if (events & static_cast<uint32_t>(FileWatchEvent::MovedTo))    mask |= poller::kVnodeMoveTo;
    if (events & static_cast<uint32_t>(FileWatchEvent::DeleteSelf)) mask |= poller::kVnodeDeleteSelf;
    if (events & static_cast<uint32_t>(FileWatchEvent::MoveSelf))   mask |= poller::kVnodeMoveSelf;
    if (events & static_cast<uint32_t>(FileWatchEvent::Attrib))     mask |= poller::kVnodeAttrib;
    return mask;
}

inline FileWatchEvent vnode_mask_to_file_watch_event(uint32_t vmask) noexcept {
    uint32_t out = 0;
    if (vmask & poller::kVnodeModify)     out |= static_cast<uint32_t>(FileWatchEvent::Modify);
    if (vmask & poller::kVnodeDeleteSelf) out |= static_cast<uint32_t>(FileWatchEvent::DeleteSelf);
    if (vmask & poller::kVnodeMoveSelf)   out |= static_cast<uint32_t>(FileWatchEvent::MoveSelf);
    if (vmask & poller::kVnodeAttrib)     out |= static_cast<uint32_t>(FileWatchEvent::Attrib);
    return static_cast<FileWatchEvent>(out);
}
#endif

#else  // USE_IOURING

inline bool is_fd_nonblocking(int fd) noexcept {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    return flags >= 0 && (flags & O_NONBLOCK) != 0;
}

inline bool resolve_sequence_slot(IOEventType type, IOController::Index& slot) noexcept {
    if (detail::sequence_event_uses_slot(type, IOController::READ))  { slot = IOController::READ;  return true; }
    if (detail::sequence_event_uses_slot(type, IOController::WRITE)) { slot = IOController::WRITE; return true; }
    return false;
}

inline int ready_result_to_cqe_res(const std::expected<size_t, IOError>& result) noexcept {
    if (result.has_value()) return static_cast<int>(result.value());
    if (IOError::contains(result.error().code(), kDisconnectError)) return 0;
    const uint32_t sys = static_cast<uint32_t>(result.error().code() >> 32);
    return -static_cast<int>(sys != 0 ? sys : EIO);
}

inline bool consume_ready_for_sequence(IOController* controller,
                                       IOEventType type,
                                       IOContextBase* ctx,
                                       int& cqe_res) noexcept {
    std::expected<size_t, IOError> result;
    if (type == RECV) {
        auto* recv_ctx = static_cast<RecvIOContext*>(ctx);
        if (!controller->try_consume_ready_recv(recv_ctx->m_buffer, recv_ctx->m_length, result)) return false;
        cqe_res = ready_result_to_cqe_res(result);
        return true;
    }
    if (type == READV) {
        auto* readv_ctx = static_cast<ReadvIOContext*>(ctx);
        if (!controller->try_consume_ready_readv(readv_ctx->m_iovecs.data(), readv_ctx->m_iovecs.size(), result)) {
            return false;
        }
        cqe_res = ready_result_to_cqe_res(result);
        return true;
    }
    return false;
}

inline constexpr io_uring_cqe make_synth_cqe(int32_t res) noexcept {
    io_uring_cqe cqe{};
    cqe.res = res;
    return cqe;
}

inline bool finish_nonblocking_rw(ssize_t n, int& res) noexcept {
    if (n >= 0) { res = static_cast<int>(n); return true; }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return false;
    res = -errno;
    return true;
}

template <typename SockOp, typename FdOp>
inline bool try_sock_or_fd_rw(int fd, int& res, SockOp&& sock_op, FdOp&& fd_op) noexcept {
    ssize_t n = sock_op();
    if (n < 0 && errno == ENOTSOCK) {
        if (!is_fd_nonblocking(fd)) { res = -ENOTSOCK; return true; }
        n = fd_op();
    }
    return finish_nonblocking_rw(n, res);
}

inline bool try_buf_recv(int fd, void* buf, size_t len, int& res) noexcept {
    return try_sock_or_fd_rw(
        fd, res,
        [&] { return ::recv(fd, buf, len, MSG_DONTWAIT); },
        [&] { return ::read(fd, buf, len); });
}

inline bool try_buf_send(int fd, const void* buf, size_t len, int& res) noexcept {
    return try_sock_or_fd_rw(
        fd, res,
        [&] { return ::send(fd, buf, len, kSendNoSignalFlag | MSG_DONTWAIT); },
        [&] { return ::write(fd, buf, len); });
}

inline bool try_immediate_recv(int fd, RecvIOContext* ctx, int& res) noexcept {
    if (ctx == nullptr) { res = -EINVAL; return true; }
    return try_buf_recv(fd, ctx->m_buffer, ctx->m_length, res);
}

inline bool try_immediate_readv(int fd, ReadvIOContext* ctx, int& res) noexcept {
    if (ctx == nullptr || ctx->m_iovecs.empty()) { res = 0; return true; }
    if (ctx->m_iovecs.size() == 1) return try_buf_recv(fd, ctx->m_iovecs[0].iov_base, ctx->m_iovecs[0].iov_len, res);
    return try_sock_or_fd_rw(
        fd, res,
        [&] { msghdr msg = ctx->m_msg; return ::recvmsg(fd, &msg, MSG_DONTWAIT); },
        [&] { return ::readv(fd, ctx->m_iovecs.data(), static_cast<int>(ctx->m_iovecs.size())); });
}

inline bool try_immediate_send(int fd, SendIOContext* ctx, int& res) noexcept {
    if (ctx == nullptr) { res = -EINVAL; return true; }
    return try_buf_send(fd, ctx->m_buffer, ctx->m_length, res);
}

inline bool try_immediate_writev(int fd, WritevIOContext* ctx, int& res) noexcept {
    if (ctx == nullptr || ctx->m_iovecs.empty()) { res = 0; return true; }
    if (ctx->m_iovecs.size() == 1) return try_buf_send(fd, ctx->m_iovecs[0].iov_base, ctx->m_iovecs[0].iov_len, res);
    return try_sock_or_fd_rw(
        fd, res,
        [&] { msghdr msg = ctx->m_msg; return ::sendmsg(fd, &msg, kSendNoSignalFlag | MSG_DONTWAIT); },
        [&] { return ::writev(fd, ctx->m_iovecs.data(), static_cast<int>(ctx->m_iovecs.size())); });
}

inline bool try_immediate_recv_from(int fd, RecvFromIOContext* ctx, int& res) noexcept {
    if (ctx == nullptr) { res = -EINVAL; return true; }
    std::memset(&ctx->m_addr, 0, sizeof(ctx->m_addr));
    socklen_t addr_len = sizeof(ctx->m_addr);
    return finish_nonblocking_rw(
        ::recvfrom(fd, ctx->m_buffer, ctx->m_length, MSG_DONTWAIT,
                   reinterpret_cast<sockaddr*>(&ctx->m_addr), &addr_len),
        res);
}

inline bool try_immediate_send_to(int fd, SendToIOContext* ctx, int& res) noexcept {
    if (ctx == nullptr) { res = -EINVAL; return true; }
    return finish_nonblocking_rw(
        ::sendto(fd, ctx->m_buffer, ctx->m_length, kSendNoSignalFlag | MSG_DONTWAIT,
                 ctx->m_to.sock_addr(), *ctx->m_to.addr_len()),
        res);
}

inline bool try_immediate_file_watch(int fd, FileWatchIOContext* ctx, int& res) noexcept {
    if (ctx == nullptr) { res = -EINVAL; return true; }
    return finish_nonblocking_rw(::read(fd, ctx->m_buffer, ctx->m_buffer_size), res);
}

inline bool copy_to_exact_reader(AwaitableBase* base, const uint8_t* data, size_t length) noexcept {
    if (base == nullptr || base->m_sqe_type != SEQUENCE || data == nullptr) return false;
    auto* task = static_cast<SequenceAwaitableBase*>(base)->front();
    if (!task || task->type != RECV || !task->context || !task->context->m_exact_stream) return false;
    auto* recv = static_cast<RecvIOContext*>(task->context);
    if (length > recv->m_length) return false;
    std::memcpy(recv->m_buffer, data, length);
    return true;
}

inline int poller_err_to_neg_errno(const poller::PollError& err) noexcept {
    if (err.ok()) return 0;
    const int e = poller::PollErrorFactory::to_errno(err);
    return e > 0 ? -e : -EIO;
}

#endif

}  // namespace

// ==================== 公共生命周期与跨平台核心 ====================

IoEngine::IoEngine(int capacity, std::atomic<uint64_t>& last_error_code) noexcept
    : m_capacity(capacity)
    , m_last_error_code(last_error_code) {}

IoEngine::~IoEngine() noexcept {
    detach_all_controllers();
    m_poller.close();
}

void IoEngine::detach_all_controllers() noexcept {
    m_poller.for_each_active_user_data([this](void* ud) noexcept {
        auto* controller = static_cast<IOController*>(ud);
        if (controller == nullptr) return;
#ifdef USE_KQUEUE
        if (auto* vstate = controller->m_vnode_watch;
            vstate != nullptr && vstate->armed_engine == this) {
            if (vstate->watch_events != nullptr) {
                for (const auto& [wfd, _] : *vstate->watch_events) {
                    (void)m_poller.unwatch_vnode(wfd);
                }
            }
            vstate->armed_engine = nullptr;
            vstate->armed_scheduler = nullptr;
        }
#endif
#ifdef USE_IOURING
        controller->m_uring_multishot_scheduler = nullptr;
        controller->m_accept_multishot_armed = false;
        controller->m_accept_multishot_token = {};
        controller->m_buffer_recv_token = {};
        controller->m_recvfrom_multishot_armed = false;
        controller->m_recvfrom_multishot_token = {};
        controller->m_slot_req_tokens[IOController::READ] = {};
        controller->m_slot_req_tokens[IOController::WRITE] = {};
#endif
        controller->release_registration_owner_slot();
    });
}

void IoEngine::notify() noexcept {
    const poller::PollError err = m_poller.force_notify();
    if (!err.ok()) detail::PollErrorBridge::store_poller_error(m_last_error_code, err);
}

GHandle IoEngine::get_handle() const noexcept { return {m_poller.wake_handle()}; }
GHandle IoEngine::get_poll_handle() const noexcept { return {m_poller.native_handle()}; }

std::expected<void, IOError> IoEngine::start() {
    m_accept_stopping = false;
    if constexpr (!kIsNativeCompletion) {
        if (m_poller.is_open()) return {};
    } else {
        detach_all_controllers();
    }

    poller::PollerConfig cfg{};
    if (m_capacity > 0) {
        if constexpr (kIsNativeCompletion) cfg.queue_depth = static_cast<uint32_t>(m_capacity);
        else                               cfg.max_events = static_cast<uint32_t>(m_capacity);
    }

    const poller::PollError err = m_poller.open(cfg);
    if (!err.ok()) {
        detail::PollErrorBridge::store_poller_error(m_last_error_code, err);
        return std::unexpected(detail::PollErrorBridge::to_io_error(err));
    }
    return {};
}

void IoEngine::poll(uint64_t timeout_ns, WakeCoordinator& wake_coordinator) {
#if !defined(USE_IOURING)
    if (flush_pending_changes() < 0) return;
#endif
    const poller::PollWaitResult wr = m_poller.poll_each(
        timeout_ns,
        [this](const poller::PollEvent& ev) noexcept {
#if !defined(USE_IOURING)
            dispatch_readiness_event(ev);
#else
            dispatch_uring_event(ev);
#endif
        });
    if (wr.woke_up()) wake_coordinator.cancel_pending_wake();
    if (!wr.ok()) detail::PollErrorBridge::store_poller_error(m_last_error_code, wr.error);
}

#if defined(USE_EPOLL) || defined(USE_IOURING)
bool IoEngine::submit_accept(AcceptAwaitable& awaitable, Waker&& waker) {
    auto* controller = awaitable.m_controller;
    const bool valid = controller && controller->m_handle != GHandle::invalid();
    const OperationKey key{valid ? static_cast<uint32_t>(controller->m_handle.fd) : 0,
                           m_next_accept_generation};
    awaitable.m_operation.emplace(key, std::move(waker));
    const auto fail = [&](IOError error) {
        if (awaitable.select_error(CompletionReason::kBackendError, error)) {
            const auto resume = detach_accept(awaitable);
            if (!resume) detail::store_backend_error(m_last_error_code, kNotReady, EINVAL);
        }
        return false;
    };
    if (!valid || m_accept_stopping) return fail(IOError(kClosed, 0));
#ifdef USE_IOURING
    if (!m_poller.is_open()) return fail(IOError(kNotReady, EBADF));
#endif
    if (m_next_accept_generation == 0) return fail(IOError(kNotReady, EOVERFLOW));
    ++m_next_accept_generation;
    if (controller->m_awaitable[IOController::READ] ||
        controller->m_sequence_owner[IOController::READ]) {
        return fail(IOError(kNotReady, EBUSY));
    }
    if (!awaitable.m_operation->mark_submitted()) return fail(IOError(kNotReady, EINVAL));
    if (!awaitable.m_operation->add_physical_reference()) return fail(IOError(kNotReady, EOVERFLOW));
#ifdef USE_IOURING
    awaitable.m_sqe_type = ACCEPT;
#endif
    if (!controller->fill_awaitable(ACCEPT, &awaitable)) return fail(IOError(kNotReady, EINVAL));
#ifdef USE_IOURING
    bind_controller_owner(controller);
    awaitable.m_registration_owner = controller->m_registration_owner_slot;
#endif
    const int result = add_accept(controller);
    if (result == kImmediateReady) {
        if (!awaitable.m_operation->release_physical_reference()) {
            detail::store_backend_error(m_last_error_code, kNotReady,
                                        static_cast<uint32_t>(OperationError::kNoPhysicalReference));
            return fail(IOError(kNotReady, EAGAIN));
        }
        const auto resume = detach_accept(awaitable);
        if (!resume) detail::store_backend_error(m_last_error_code, kNotReady, EINVAL);
        return false;
    }
    if (result != 0) {
        if (result < 0 && !awaitable.m_operation->state().completion_reason()) {
            (void)awaitable.select_error(
                CompletionReason::kBackendError,
                IOError(kAcceptFailed, detail::normalize_awaitable_errno(result)));
        }
        const auto resume = detach_accept(awaitable);
        if (!resume) detail::store_backend_error(m_last_error_code, kNotReady, EINVAL);
        return false;
    }
    awaitable.m_registration_owner = controller->m_registration_owner_slot;
    if (awaitable.m_timer) {
        if (!awaitable.m_operation->add_physical_reference()) return fail(IOError(kNotReady, EOVERFLOW));
        awaitable.m_timer_attached = true;
        awaitable.m_timer->bind(&awaitable, [](void* value) noexcept {
            static_cast<AcceptAwaitable*>(value)->timeout_on_owner();
        });
        awaitable.m_submitting = true;
        const bool added = awaitable.m_scheduler->add_timer(awaitable.m_timer);
        awaitable.m_submitting = false;
        if (awaitable.m_operation->state().completion_reason()) return false;
        if (!added) return fail(IOError(kNotReady, ENOMEM));
    }
    return true;
}

std::expected<ResumeCapability, OperationError>
IoEngine::detach_accept(AcceptAwaitable& awaitable) {
    auto* controller = awaitable.m_registration_owner
        ? static_cast<IOController*>(*awaitable.m_registration_owner)
        : awaitable.m_controller;
    if (controller && controller->m_awaitable[IOController::READ] == &awaitable) {
        controller->remove_awaitable(ACCEPT);
#ifdef USE_EPOLL
        const uint8_t mask = build_readiness_mask(controller);
        const int updated = apply_readiness_watch(controller, mask,
                                                  poller::kPollEdge | poller::kPollImmediate);
        if (updated < 0) {
            detail::store_backend_error(m_last_error_code, kNotReady, static_cast<uint32_t>(-updated));
        }
        if (controller->m_type == IOEventType::INVALID && controller->m_persistent_poll_mask == 0) {
            controller->release_registration_owner_slot();
        }
#endif
    }
    return awaitable.detach();
}

void IoEngine::timeout_accept(AcceptAwaitable& awaitable) {
    if (!awaitable.select_error(CompletionReason::kTimedOut, IOError(kTimeout, 0))) return;
    const bool submitting = awaitable.m_submitting;
    auto resume = detach_accept(awaitable);
    if (!resume) {
        detail::store_backend_error(m_last_error_code, kNotReady, EINVAL);
        return;
    }
    if (!submitting) std::move(*resume).resume();
}
#endif

// ==================== Readiness 策略实现（Epoll & Kqueue 统一零拷贝路径） ====================
#if !defined(USE_IOURING)

uint8_t IoEngine::build_readiness_mask(IOController* controller) const noexcept {
    if (controller == nullptr) return poller::kPollNone;
    uint8_t mask = io_type_to_poll_mask(controller->m_type) | controller->m_persistent_poll_mask;
    if ((static_cast<uint32_t>(controller->m_type) & SEQUENCE) != 0) {
        if ((controller->m_sequence_interest_mask & detail::sequence_slot_mask(IOController::READ)) != 0) {
            mask |= poller::kPollRead;
        }
        if ((controller->m_sequence_interest_mask & detail::sequence_slot_mask(IOController::WRITE)) != 0) {
            mask |= poller::kPollWrite;
        }
    }
    return mask;
}

int IoEngine::apply_readiness_watch(IOController* controller, uint8_t mask, uint32_t flags) {
    if (controller == nullptr || controller->m_handle == GHandle::invalid()) return -1;
    const int fd = controller->m_handle.fd;
    if (mask == poller::kPollNone) {
        const poller::PollError err = m_poller.unwatch(fd, poller::kPollRead | poller::kPollWrite);
        if (!err.ok()) return -poller::PollErrorFactory::to_errno(err);
        if ((flags & poller::kPollImmediate) != 0) {
            const poller::PollError ferr = m_poller.flush();
            controller->release_registration_owner_slot();
            if (!ferr.ok()) return -poller::PollErrorFactory::to_errno(ferr);
        }
        return 0;
    }

    const poller::PollError err = m_poller.watch(fd, mask, flags, controller);
    if (!err.ok()) {
        if ((flags & poller::kPollImmediate) == 0) {
            detail::PollErrorBridge::store_poller_error(m_last_error_code, err);
        }
        return -poller::PollErrorFactory::to_errno(err);
    }
    if (void** slot = m_poller.user_data_slot(fd); slot != nullptr && *slot == controller) {
        controller->bind_registration_owner_slot(slot);
    }
    return 0;
}

int IoEngine::arm_persistent_read(IOController* controller) {
    if (controller == nullptr || controller->m_handle == GHandle::invalid()) return -1;
    controller->m_persistent_poll_mask |= poller::kPollRead;
    return apply_readiness_watch(controller, build_readiness_mask(controller), poller::kPollEdge);
}

int IoEngine::arm_persistent_write(IOController* controller) {
    if (controller == nullptr || controller->m_handle == GHandle::invalid()) return -1;
    controller->m_persistent_poll_mask |= poller::kPollWrite;
    return apply_readiness_watch(controller, build_readiness_mask(controller), poller::kPollEdge);
}

void IoEngine::sync_readiness_events(IOController* controller) {
    if (controller == nullptr) return;
    if ((static_cast<uint32_t>(controller->m_type) & SEQUENCE) != 0) {
        if (detail::sync_sequence_interest_mask(controller) == 0) {
            controller->m_type = static_cast<IOEventType>(
                static_cast<uint32_t>(controller->m_type) & ~static_cast<uint32_t>(SEQUENCE));
        }
    } else {
        controller->m_sequence_interest_mask = 0;
    }
    const int rc = apply_readiness_watch(controller, build_readiness_mask(controller), poller::kPollEdge);
    if (rc < 0) {
        detail::store_backend_error(m_last_error_code, kNotReady,
                                    rc != -1 ? static_cast<uint32_t>(-rc) : EINVAL);
    }
}

void IoEngine::handle_deferred_registration_error(const poller::PollEvent& ev,
#if defined(USE_EPOLL)
                                                  std::vector<ResumeCapability>& resumes,
#endif
                                                  std::vector<Waker>& wakers) {
    auto* controller = static_cast<IOController*>(ev.user_data);
    const uint32_t err_no = ev.value < 0 ? static_cast<uint32_t>(-ev.value) : EIO;
    detail::store_backend_error(m_last_error_code, kNotReady, err_no);
    if (controller == nullptr) return;

#if defined(USE_EPOLL)
    if ((static_cast<uint32_t>(controller->m_type) & ACCEPT) != 0) {
        auto* awaitable = controller->get_awaitable<AcceptAwaitable>();
        if (awaitable && awaitable->select_error(CompletionReason::kBackendError,
                                                 IOError(kAcceptFailed, err_no))) {
            controller->remove_awaitable(ACCEPT);
            controller->release_registration_owner_slot();
            if (auto resume = awaitable->detach()) resumes.push_back(std::move(*resume));
            else detail::store_backend_error(m_last_error_code, kNotReady, EINVAL);
            return;
        }
    }
#endif
    detail::fail_parked_controller_awaitables(controller, wakers);
    controller->m_persistent_poll_mask = 0;
    controller->release_registration_owner_slot();
}

int IoEngine::flush_pending_changes() {
    const poller::PollError flush_err = m_poller.flush();
    int first_error = flush_err.ok() ? 0 : -poller::PollErrorFactory::to_errno(flush_err);
    if (!flush_err.ok()) detail::PollErrorBridge::store_poller_error(m_last_error_code, flush_err);

#if defined(USE_EPOLL)
    std::vector<ResumeCapability> resumes;
#endif
    std::vector<Waker> wakers;
    m_poller.drain_queued_events([&](const poller::PollEvent& ev) noexcept {
        if (!ev.ok()) {
            if (first_error == 0) first_error = ev.value < 0 ? ev.value : -EIO;
            try {
                handle_deferred_registration_error(
                    ev,
#if defined(USE_EPOLL)
                    resumes,
#endif
                    wakers);
            } catch (...) {
                detail::store_backend_error(m_last_error_code, kOutOfMemory, ENOMEM);
            }
        }
    });

#if defined(USE_EPOLL)
    for (auto& r : resumes) std::move(r).resume();
#endif
    for (auto& w : wakers) w.wake_up();
    return first_error;
}

int IoEngine::add_accept(IOController* controller) {
    auto* awaitable = controller->get_awaitable<AcceptAwaitable>();
    if (awaitable == nullptr) return -1;
#ifdef USE_EPOLL
    if (awaitable->select_ready(controller->m_handle)) return kImmediateReady;
    return apply_readiness_watch(controller, build_readiness_mask(controller), poller::kPollEdge);
#else
    if (awaitable->handle_complete(controller->m_handle)) return kImmediateReady;
    return arm_persistent_read(controller);
#endif
}

int IoEngine::add_connect(IOController* controller) {
    auto* aw = controller->get_awaitable<ConnectAwaitable>();
    if (aw == nullptr) return -1;
    if (aw->handle_complete(controller->m_handle)) return kImmediateReady;
    return apply_readiness_watch(controller, build_readiness_mask(controller), poller::kPollEdge);
}

int IoEngine::add_recv(IOController* controller) {
    auto* aw = controller->get_awaitable<RecvAwaitable>();
    if (aw == nullptr) return -1;
    if (!std::exchange(aw->m_optimistic_tried, false) && aw->handle_complete(controller->m_handle)) {
        return kImmediateReady;
    }
    return arm_persistent_read(controller);
}

int IoEngine::add_send(IOController* controller) {
    auto* aw = controller->get_awaitable<SendAwaitable>();
    if (aw == nullptr) return -1;
    if (!std::exchange(aw->m_optimistic_tried, false) && aw->handle_complete(controller->m_handle)) {
        return kImmediateReady;
    }
    return arm_persistent_write(controller);
}

int IoEngine::add_readv(IOController* controller) {
    auto* aw = controller->get_awaitable<ReadvAwaitable>();
    if (aw == nullptr) return -1;
    if (!std::exchange(aw->m_optimistic_tried, false) && aw->handle_complete(controller->m_handle)) {
        return kImmediateReady;
    }
    return arm_persistent_read(controller);
}

int IoEngine::add_writev(IOController* controller) {
    auto* aw = controller->get_awaitable<WritevAwaitable>();
    if (aw == nullptr) return -1;
    if (!std::exchange(aw->m_optimistic_tried, false) && aw->handle_complete(controller->m_handle)) {
        return kImmediateReady;
    }
    return arm_persistent_write(controller);
}

int IoEngine::add_send_file(IOController* controller) {
    auto* aw = controller->get_awaitable<SendFileAwaitable>();
    if (aw == nullptr) return -1;
    if (!std::exchange(aw->m_optimistic_tried, false) && aw->handle_complete(controller->m_handle)) {
        return kImmediateReady;
    }
    return arm_persistent_write(controller);
}

int IoEngine::add_file_read(IOController* controller) {
    return apply_readiness_watch(controller, poller::kPollRead, poller::kPollEdge);
}

int IoEngine::add_file_write(IOController* controller) {
    return apply_readiness_watch(controller, poller::kPollWrite, poller::kPollEdge);
}

int IoEngine::add_recv_from(IOController* controller) {
    auto* aw = controller->get_awaitable<RecvFromAwaitable>();
    if (aw == nullptr) return -1;
    if (std::exchange(controller->m_inline_udp_receives, 0) >= IOController::kInlineUdpReceiveLimit) {
        controller->m_persistent_poll_mask |= poller::kPollRead;
        const uint8_t mask = build_readiness_mask(controller);
#ifdef USE_EPOLL
        if (mask == poller::kPollRead) {
            return apply_readiness_watch(controller, poller::kPollRead, poller::kPollFlagNone);
        }
#endif
        return apply_readiness_watch(controller, mask,
                                     poller::kPollEdge | poller::kPollRearm | poller::kPollImmediate);
    }
    if (!std::exchange(aw->m_optimistic_tried, false) && aw->handle_complete(controller->m_handle)) {
        return kImmediateReady;
    }
    return arm_persistent_read(controller);
}

int IoEngine::add_send_to(IOController* controller) {
    auto* aw = controller->get_awaitable<SendToAwaitable>();
    if (aw == nullptr) return -1;
    if (!std::exchange(aw->m_optimistic_tried, false) && aw->handle_complete(controller->m_handle)) {
        return kImmediateReady;
    }
    return arm_persistent_write(controller);
}

#ifdef USE_KQUEUE
int IoEngine::rebind_vnode_watches(IOController* controller) {
    if (controller == nullptr || controller->m_vnode_watch == nullptr) return -EINVAL;
    auto* vstate = controller->m_vnode_watch;
    if (controller->m_handle == GHandle::invalid() ||
        vstate->watch_events == nullptr || vstate->watch_events->empty()) {
        controller->release_registration_owner_slot();
        vstate->armed_engine = nullptr;
        vstate->armed_scheduler = nullptr;
        return 0;
    }
    std::vector<int> armed_fds;
    armed_fds.reserve(vstate->watch_events->size());
    for (const auto& [wfd, wev] : *vstate->watch_events) {
        const auto err = m_poller.watch_vnode(
            wfd, file_watch_event_to_vnode_mask(static_cast<uint32_t>(wev)), controller);
        if (!err.ok()) {
            for (int prev_fd : armed_fds) (void)m_poller.unwatch_vnode(prev_fd);
            return -poller::PollErrorFactory::to_errno(err);
        }
        armed_fds.push_back(wfd);
    }
    if (void** slot = m_poller.user_data_slot(controller->m_handle.fd); slot != nullptr) {
        controller->bind_registration_owner_slot(slot);
    }
    vstate->armed_engine = this;
    vstate->armed_scheduler = detail::current_scheduler();
    return 0;
}

void IoEngine::unbind_vnode_watch_fd(IOController*, int fd) noexcept {
    if (fd >= 0) (void)m_poller.unwatch_vnode(fd);
}

void IoEngine::unbind_all_vnode_watches(IOController* controller) noexcept {
    if (controller == nullptr || controller->m_vnode_watch == nullptr) return;
    auto* vstate = controller->m_vnode_watch;
    if (vstate->watch_events != nullptr) {
        for (const auto& [wfd, _] : *vstate->watch_events) {
            (void)m_poller.unwatch_vnode(wfd);
        }
    }
    controller->release_registration_owner_slot();
    vstate->armed_engine = nullptr;
    vstate->armed_scheduler = nullptr;
}
#endif

int IoEngine::add_file_watch(IOController* controller) {
    auto* aw = controller->get_awaitable<FileWatchAwaitable>();
    if (aw == nullptr) return -1;
#ifdef USE_KQUEUE
    if (auto* vstate = controller->m_vnode_watch;
        vstate != nullptr && vstate->watch_events != nullptr && !vstate->watch_events->empty()) {
        return rebind_vnode_watches(controller);
    }
    const auto err = m_poller.watch_vnode(
        controller->m_handle.fd,
        file_watch_event_to_vnode_mask(static_cast<uint32_t>(aw->m_events)),
        controller);
    if (!err.ok()) return -poller::PollErrorFactory::to_errno(err);
    if (void** slot = m_poller.user_data_slot(controller->m_handle.fd); slot != nullptr) {
        controller->bind_registration_owner_slot(slot);
    }
    return 0;
#else
    return apply_readiness_watch(controller, build_readiness_mask(controller), poller::kPollEdge);
#endif
}

int IoEngine::add_sequence(IOController* controller) {
    if (controller == nullptr) return -1;
    const auto desired_mask = detail::sync_sequence_interest_mask(controller);
    if ((desired_mask & detail::sequence_slot_mask(IOController::READ)) != 0) {
        controller->m_persistent_poll_mask |= poller::kPollRead;
    }
    if ((desired_mask & detail::sequence_slot_mask(IOController::WRITE)) != 0) {
        controller->m_persistent_poll_mask |= poller::kPollWrite;
    }
    return apply_readiness_watch(controller, build_readiness_mask(controller), poller::kPollEdge);
}

int IoEngine::remove(IOController* controller, IOController::Index slot) {
    if (controller == nullptr || controller->m_handle == GHandle::invalid()) return 0;
    const uint8_t dir = (slot == IOController::READ) ? poller::kPollRead : poller::kPollWrite;
    const uint8_t preserved = static_cast<uint8_t>(controller->m_persistent_poll_mask & dir);
    const uint8_t next_mask = static_cast<uint8_t>((build_readiness_mask(controller) & ~dir) | preserved);
    const int rc = apply_readiness_watch(controller, next_mask, poller::kPollEdge);
    if (next_mask == poller::kPollNone) controller->release_registration_owner_slot();
    return rc;
}

int IoEngine::add_close(IOController* controller) {
    if (controller == nullptr || controller->m_handle == GHandle::invalid()) return 0;
    const int fd = controller->m_handle.fd;

#ifdef USE_EPOLL
    if ((controller->m_type & AIO) != 0) {
        auto* batch = static_cast<async::AioBatchState*>(controller->m_awaitable[IOController::READ]);
        batch->m_result = std::unexpected(IOError(kClosed, 0));
        detach_aio(controller).wake_up();
        return 0;
    }
    std::optional<ResumeCapability> accept_resume;
    if ((static_cast<uint32_t>(controller->m_type) & ACCEPT) != 0) {
        if (auto* aw = controller->get_awaitable<AcceptAwaitable>();
            aw && aw->select_error(CompletionReason::kResourceClosed, IOError(kClosed, 0))) {
            if (auto resume = detach_accept(*aw)) accept_resume.emplace(std::move(*resume));
            else detail::store_backend_error(m_last_error_code, kNotReady, EINVAL);
        }
    }
#else
    Waker accept_waker;
    if ((static_cast<uint32_t>(controller->m_type) & ACCEPT) != 0) {
        if (auto* aw = controller->get_awaitable<AcceptAwaitable>(); aw != nullptr) {
            aw->m_result = std::unexpected(IOError(kClosed, 0));
            aw->cancel_bound_timeout_timer();
            controller->remove_awaitable(ACCEPT);
            aw->m_controller = nullptr;
            accept_waker = std::move(aw->m_waker);
        }
    }
#endif

    std::vector<Waker> non_accept_wakers;
    detail::fail_parked_controller_awaitables(controller, non_accept_wakers);

#ifdef USE_KQUEUE
    unbind_all_vnode_watches(controller);
#endif
    controller->m_type = IOEventType::INVALID;
    controller->m_awaitable[IOController::READ] = nullptr;
    controller->m_awaitable[IOController::WRITE] = nullptr;
    controller->m_sequence_owner[IOController::READ] = nullptr;
    controller->m_sequence_owner[IOController::WRITE] = nullptr;
    controller->m_persistent_poll_mask = 0;
    detail::clear_sequence_interest_mask(controller);
    controller->release_registration_owner_slot();

    const poller::PollError close_err = m_poller.close_fd(fd);
    controller->m_handle = GHandle::invalid();

#ifdef USE_EPOLL
    if (accept_resume) std::move(*accept_resume).resume();
#else
    accept_waker.wake_up();
#endif
    for (auto& w : non_accept_wakers) w.wake_up();
    return close_err.ok() ? 0 : -poller::PollErrorFactory::to_errno(close_err);
}

#ifdef USE_EPOLL
int IoEngine::add_aio(IOController* controller, async::AioBatchState* batch) {
    if (m_accept_stopping) return -ESHUTDOWN;
    if (controller->m_awaitable[IOController::READ] || !controller->fill_awaitable(AIO, batch)) {
        return -EBUSY;
    }
    const int result = apply_readiness_watch(controller, poller::kPollRead,
                                             poller::kPollEdge | poller::kPollImmediate);
    if (result < 0) {
        controller->remove_awaitable(AIO);
        controller->release_registration_owner_slot();
    }
    return result;
}

Waker IoEngine::detach_aio(IOController* controller) {
    auto* batch = static_cast<async::AioBatchState*>(controller->m_awaitable[IOController::READ]);
    auto registration = std::move(batch->m_registration);
    controller->remove_awaitable(AIO);
    const int result = apply_readiness_watch(controller, poller::kPollNone,
                                             poller::kPollEdge | poller::kPollImmediate);
    if (result < 0) detail::store_backend_error(m_last_error_code, kNotReady, static_cast<uint32_t>(-result));
    controller->release_registration_owner_slot();
    if (batch->m_completed_count < batch->m_submitted_count) batch->m_context->reset_queue();
    batch->m_context->busy.store(false, std::memory_order_release);
    if (batch->m_abandoned.load(std::memory_order_acquire)) return {};
    return std::move(batch->m_waker);
}
#endif

void IoEngine::stop_accepts() {
    m_accept_stopping = true;
    std::vector<AcceptAwaitable*> pending_accepts;
    m_poller.for_each_active_user_data([&](void* ud) noexcept {
        auto* controller = static_cast<IOController*>(ud);
        if (controller && (static_cast<uint32_t>(controller->m_type) & ACCEPT)) {
            if (auto* aw = controller->get_awaitable<AcceptAwaitable>(); aw != nullptr) {
                try {
                    pending_accepts.push_back(aw);
                } catch (...) {
                    detail::store_backend_error(m_last_error_code, kOutOfMemory, ENOMEM);
                }
            }
        }
    });

#ifdef USE_EPOLL
    std::vector<ResumeCapability> resumes;
    try {
        resumes.reserve(pending_accepts.size());
    } catch (...) {
        detail::store_backend_error(m_last_error_code, kOutOfMemory, ENOMEM);
    }
    for (auto* pending : pending_accepts) {
        if (!pending->select_error(CompletionReason::kRuntimeStopped, IOError(kClosed, 0))) {
            detail::store_backend_error(m_last_error_code, kNotReady, EINVAL);
            continue;
        }
        if (auto resume = detach_accept(*pending)) {
            try {
                resumes.push_back(std::move(*resume));
            } catch (...) {
                detail::store_backend_error(m_last_error_code, kOutOfMemory, ENOMEM);
                std::move(*resume).resume();
            }
        } else {
            detail::store_backend_error(m_last_error_code, kNotReady, EINVAL);
        }
    }
    for (auto& r : resumes) std::move(r).resume();
#else
    std::vector<Waker> wakers;
    for (auto* pending : pending_accepts) {
        pending->m_result = std::unexpected(IOError(kClosed, 0));
        pending->cancel_bound_timeout_timer();
        if (pending->m_controller != nullptr) pending->m_controller->remove_awaitable(ACCEPT);
        pending->m_controller = nullptr;
        Waker w = std::move(pending->m_waker);
        try {
            wakers.push_back(std::move(w));
        } catch (...) {
            detail::store_backend_error(m_last_error_code, kOutOfMemory, ENOMEM);
            w.wake_up();
        }
    }
    for (auto& w : wakers) w.wake_up();
#endif
}

void IoEngine::stop_non_accepts() {
    std::vector<IOController*> controllers;
    m_poller.for_each_active_user_data([&](void* ud) noexcept {
        if (ud != nullptr) {
            try {
                controllers.push_back(static_cast<IOController*>(ud));
            } catch (...) {
                detail::store_backend_error(m_last_error_code, kOutOfMemory, ENOMEM);
            }
        }
    });

    std::vector<Waker> wakers;
    for (auto* controller : controllers) {
#ifdef USE_EPOLL
        if ((controller->m_type & AIO) != 0) {
            auto* batch = static_cast<async::AioBatchState*>(controller->m_awaitable[IOController::READ]);
            batch->m_result = std::unexpected(IOError(kClosed, 0));
            Waker w = detach_aio(controller);
            try {
                wakers.push_back(std::move(w));
            } catch (...) {
                detail::store_backend_error(m_last_error_code, kOutOfMemory, ENOMEM);
                w.wake_up();
            }
            continue;
        }
#endif
        detail::fail_parked_controller_awaitables(controller, wakers);
        sync_readiness_events(controller);
    }
    (void)flush_pending_changes();
    for (auto& w : wakers) w.wake_up();
}

void IoEngine::dispatch_readiness_event(const poller::PollEvent& ev) noexcept {
    if (!ev.ok()) {
        try {
#ifdef USE_EPOLL
            std::vector<ResumeCapability> resumes;
#endif
            std::vector<Waker> wakers;
            handle_deferred_registration_error(
                ev,
#ifdef USE_EPOLL
                resumes,
#endif
                wakers);
#ifdef USE_EPOLL
            for (auto& r : resumes) std::move(r).resume();
#endif
            for (auto& w : wakers) w.wake_up();
        } catch (...) {
            detail::store_backend_error(m_last_error_code, kOutOfMemory, ENOMEM);
        }
        return;
    }

    auto* controller = static_cast<IOController*>(ev.user_data);
    if (controller == nullptr || controller->m_handle == GHandle::invalid()) return;

#ifdef USE_KQUEUE
    if (ev.op == poller::PollOp::kVnodeWatch) {
        try {
            auto* vstate = controller->m_vnode_watch;
            const auto build_res = [&](const std::unordered_map<int, std::string>* paths) {
                FileWatchResult res{};
                if (paths != nullptr) {
                    if (auto it = paths->find(ev.fd); it != paths->end()) res.name = it->second;
                }
                res.event = vnode_mask_to_file_watch_event(static_cast<uint32_t>(ev.value));
                return res;
            };
            if (vstate != nullptr) {
                FileWatchResult res = build_res(vstate->watch_paths);
                if ((static_cast<uint32_t>(controller->m_type) & FILEWATCH) != 0) {
                    if (auto* aw = controller->get_awaitable<FileWatchAwaitable>(); aw != nullptr) {
                        aw->m_result = std::move(res);
                        const bool done = aw->handle_complete(controller->m_handle);
                        controller->remove_awaitable(FILEWATCH);
                        if (done) complete_and_wake(aw);
                        return;
                    }
                }
                if (vstate->ready_events != nullptr) vstate->ready_events->push_back(std::move(res));
                return;
            }
            if ((static_cast<uint32_t>(controller->m_type) & FILEWATCH) != 0) {
                if (auto* aw = controller->get_awaitable<FileWatchAwaitable>(); aw != nullptr) {
                    aw->m_result = build_res(aw->m_watch_paths);
                    const bool done = aw->handle_complete(controller->m_handle);
                    controller->remove_awaitable(FILEWATCH);
                    (void)m_poller.unwatch_vnode(ev.fd);
                    if (done) complete_and_wake(aw);
                }
            }
        } catch (...) {
            detail::store_backend_error(m_last_error_code, kOutOfMemory, ENOMEM);
        }
        return;
    }
#endif

    if (controller->m_type == IOEventType::INVALID || controller->m_handle.fd != ev.fd) return;

    const uint32_t t = static_cast<uint32_t>(controller->m_type);
    void** const owner_slot = controller->m_registration_owner_slot;
    const uint64_t saved_id = controller->m_instance_id;
    bool events_synced = false;

    const auto complete_one_shot = [this, controller, &events_synced](auto* awaitable,
                                                                      IOEventType event_type) {
        if (awaitable == nullptr || !awaitable->handle_complete(controller->m_handle)) return;
        Waker waker = std::move(awaitable->m_waker);
        awaitable->cancel_bound_timeout_timer();
        controller->remove_awaitable(event_type);
        sync_readiness_events(controller);
        events_synced = true;
        waker.wake_up();
    };

    const bool err_or_hup = (ev.mask & (poller::kPollError | poller::kPollHangup)) != 0;
    const bool read_ready = (ev.mask & poller::kPollRead) != 0 || err_or_hup;
    const bool write_ready = (ev.mask & poller::kPollWrite) != 0 || err_or_hup;

    if (read_ready) {
        if (t & ACCEPT) {
#ifdef USE_EPOLL
            auto* aw = controller->get_awaitable<AcceptAwaitable>();
            if (aw && aw->select_ready(controller->m_handle)) {
                if (auto resume = detach_accept(*aw)) std::move(*resume).resume();
                else detail::store_backend_error(m_last_error_code, kNotReady, EINVAL);
            }
            return;
#else
            complete_one_shot(controller->get_awaitable<AcceptAwaitable>(), ACCEPT);
#endif
        } else if (t & RECV) {
            complete_one_shot(controller->get_awaitable<RecvAwaitable>(), RECV);
        } else if (t & READV) {
            complete_one_shot(controller->get_awaitable<ReadvAwaitable>(), READV);
        } else if (t & RECVFROM) {
            complete_one_shot(controller->get_awaitable<RecvFromAwaitable>(), RECVFROM);
        } else if (t & FILEREAD) {
            complete_one_shot(controller->get_awaitable<FileReadAwaitable>(), FILEREAD);
        }
#ifdef USE_EPOLL
        else if (t & AIO) {
            auto* aio_awaitable =
                static_cast<galay::async::AioBatchState*>(controller->m_awaitable[IOController::READ]);
            if (aio_awaitable) {
                bool should_wake = false;
                uint64_t completed = 0;
                ssize_t n;
                do {
                    n = ::read(controller->m_handle.fd, &completed, sizeof(completed));
                } while (n < 0 && errno == EINTR);
                if (n == static_cast<ssize_t>(sizeof(completed)) && completed > 0) {
                    const size_t expected_events = aio_awaitable->m_pending_count;
                    struct io_event events[64];
                    for (;;) {
                        timespec timeout{0, 0};
                        const int num_events = io_getevents(aio_awaitable->m_aio_ctx, 0, 64, events, &timeout);
                        if (num_events < 0) {
                            if (num_events == -EINTR) continue;
                            aio_awaitable->m_result = std::unexpected(
                                IOError(kReadFailed, static_cast<uint32_t>(-num_events)));
                            should_wake = true;
                            break;
                        }
                        if (num_events == 0) break;
                        for (int i = 0; i < num_events; ++i) {
                            const auto& io_ev = events[static_cast<size_t>(i)];
                            const uintptr_t raw = reinterpret_cast<uintptr_t>(io_ev.data);
                            if (static_cast<uint32_t>(raw >> 32) != aio_awaitable->m_batch_gen) continue;
                            const size_t idx = static_cast<size_t>(raw & 0xFFFFFFFFu);
                            if (idx < expected_events) aio_awaitable->m_results[idx] = static_cast<ssize_t>(io_ev.res);
                            ++aio_awaitable->m_completed_count;
                        }
                    }
                    if (!should_wake && aio_awaitable->m_result &&
                        aio_awaitable->m_submitted_count < expected_events) {
                        const int sub_ret = aio_awaitable->submit_remaining();
                        if (sub_ret < 0) {
                            aio_awaitable->m_result = std::unexpected(
                                IOError(kWriteFailed, static_cast<uint32_t>(-sub_ret)));
                        }
                    }
                    if (!aio_awaitable->m_result) {
                        should_wake = should_wake ||
                            aio_awaitable->m_completed_count >= aio_awaitable->m_submitted_count;
                    } else if (!should_wake && aio_awaitable->m_completed_count >= expected_events) {
                        aio_awaitable->m_result = std::move(aio_awaitable->m_results);
                        should_wake = true;
                    }
                } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                    return;
                } else {
                    aio_awaitable->m_result = std::unexpected(IOError(kReadFailed, static_cast<uint32_t>(errno)));
                    should_wake = true;
                }
                if (!should_wake) return;
                detach_aio(controller).wake_up();
                return;
            }
        } else if (t & FILEWATCH) {
            auto* awaitable = controller->get_awaitable<FileWatchAwaitable>();
            if (awaitable) {
                try {
                    bool completed = false;
                    std::expected<FileWatchResult, IOError> first_result =
                        std::unexpected(IOError(kReadFailed, 0));
                    while (true) {
                        const ssize_t len = ::read(controller->m_handle.fd, awaitable->m_buffer, awaitable->m_buffer_size);
                        if (len > 0) {
                            if (!completed) {
                                auto parsed = io::parse_inotify_events(
                                    awaitable->m_buffer, static_cast<size_t>(len), awaitable->m_ready_events);
                                if (!parsed) {
                                    if (IOError::contains(parsed.error().code(), kNotReady)) continue;
                                    first_result = std::unexpected(parsed.error());
                                    completed = true;
                                    break;
                                }
                                first_result = std::move(parsed);
                                completed = true;
                            } else {
                                (void)io::append_inotify_events(
                                    awaitable->m_buffer, static_cast<size_t>(len), awaitable->m_ready_events);
                            }
                            continue;
                        }
                        if (len == 0) {
                            if (!completed) { first_result = std::unexpected(IOError(kReadFailed, 0)); completed = true; }
                            break;
                        }
                        const int saved_errno = errno;
                        if (saved_errno == EINTR) continue;
                        if (saved_errno == EAGAIN || saved_errno == EWOULDBLOCK) break;
                        if (!completed) {
                            first_result = std::unexpected(IOError(kReadFailed, static_cast<uint32_t>(saved_errno)));
                            completed = true;
                        }
                        break;
                    }
                    if (!completed) return;
                    awaitable->m_result = std::move(first_result);
                    Waker waker = std::move(awaitable->m_waker);
                    awaitable->cancel_bound_timeout_timer();
                    controller->remove_awaitable(FILEWATCH);
                    sync_readiness_events(controller);
                    (void)flush_pending_changes();
                    waker.wake_up();
                } catch (...) {
                    detail::store_backend_error(m_last_error_code, kOutOfMemory, ENOMEM);
                }
                return;
            }
        }
#endif
    }

    if (!is_same_live_controller(owner_slot, controller, saved_id) ||
        controller->m_type == IOEventType::INVALID) {
        return;
    }

    const uint32_t after_read_type = static_cast<uint32_t>(controller->m_type);
    if (write_ready) {
        if (after_read_type & CONNECT)        complete_one_shot(controller->get_awaitable<ConnectAwaitable>(), CONNECT);
        else if (after_read_type & SEND)      complete_one_shot(controller->get_awaitable<SendAwaitable>(), SEND);
        else if (after_read_type & WRITEV)    complete_one_shot(controller->get_awaitable<WritevAwaitable>(), WRITEV);
        else if (after_read_type & SENDTO)    complete_one_shot(controller->get_awaitable<SendToAwaitable>(), SENDTO);
        else if (after_read_type & FILEWRITE) complete_one_shot(controller->get_awaitable<FileWriteAwaitable>(), FILEWRITE);
        else if (after_read_type & SENDFILE)  complete_one_shot(controller->get_awaitable<SendFileAwaitable>(), SENDFILE);
    }

    if (!is_same_live_controller(owner_slot, controller, saved_id) ||
        controller->m_type == IOEventType::INVALID) {
        return;
    }

    if ((static_cast<uint32_t>(controller->m_type) & SEQUENCE) != 0) {
        const auto dispatch_owner = [this, controller](SequenceAwaitableBase* owner) -> bool {
            if (owner == nullptr) return false;
            const auto progress = owner->on_active_event(controller->m_handle);
            if (progress == SequenceProgress::kCompleted) {
                Waker waker = std::move(owner->m_waker);
                owner->on_completed();
                sync_readiness_events(controller);
                (void)flush_pending_changes();
                waker.wake_up();
                return true;
            }
            const int ret = add_sequence(controller);
            if (ret == kImmediateReady) {
                Waker waker = std::move(owner->m_waker);
                owner->on_completed();
                sync_readiness_events(controller);
                (void)flush_pending_changes();
                waker.wake_up();
                return true;
            }
            if (ret < 0) {
                const uint32_t sys = ret != -1 ? static_cast<uint32_t>(-ret) : EINVAL;
                detail::store_backend_error(m_last_error_code, kNotReady, sys);
                if (!owner->m_error.has_value()) owner->m_error = IOError(kNotReady, sys);
                Waker waker = std::move(owner->m_waker);
                owner->on_completed();
                sync_readiness_events(controller);
                (void)flush_pending_changes();
                waker.wake_up();
                return true;
            }
            return false;
        };

        SequenceAwaitableBase* dispatched = nullptr;
        if (read_ready) {
            auto* owner = controller->m_sequence_owner[IOController::READ];
            if (owner != nullptr && owner->waits_on(IOController::READ)) {
                if (!dispatch_owner(owner)) dispatched = owner;
            }
        }
        if (!is_same_live_controller(owner_slot, controller, saved_id) ||
            controller->m_type == IOEventType::INVALID) {
            return;
        }
        if (write_ready) {
            auto* owner = controller->m_sequence_owner[IOController::WRITE];
            if (owner != nullptr && owner != dispatched && owner->waits_on(IOController::WRITE)) {
                if (dispatch_owner(owner)) return;
            }
        }
    }

    if (!events_synced && is_same_live_controller(owner_slot, controller, saved_id)) {
        sync_readiness_events(controller);
    }
}

#else  // ==================== Native Completion 策略实现（IoUringPoller） ====================

void IoEngine::bind_controller_owner(IOController* controller) noexcept {
    if (controller == nullptr || controller->m_handle == GHandle::invalid()) return;
    if (void** slot = m_poller.user_data_slot(controller->m_handle.fd); slot != nullptr) {
        controller->bind_registration_owner_slot(slot);
    }
}

int IoEngine::flush_pending_changes() {
    return poller_err_to_neg_errno(m_poller.flush());
}

int IoEngine::add_accept(IOController* controller) {
    auto* aw = controller->get_awaitable<AcceptAwaitable>();
    if (aw == nullptr) return -EINVAL;
    if (const auto accepted = controller->take_accepted_handle()) {
        return aw->select_ready(*accepted) ? kImmediateReady : -EINVAL;
    }
    if (controller->m_accept_multishot_armed) return 0;
    return submit_multishot_accept(controller);
}

int IoEngine::submit_multishot_accept(IOController* controller) {
    if (controller == nullptr || controller->m_handle == GHandle::invalid()) return -EINVAL;
    poller::PollReqToken token{};
    const poller::PollError err = m_poller.submit_accept(
        controller->m_handle.fd, nullptr, nullptr, poller::kPollMultishot, controller, &token);
    if (!err.ok()) return poller_err_to_neg_errno(err);
    bind_controller_owner(controller);
    controller->m_accept_multishot_token = token;
    controller->m_uring_multishot_scheduler = detail::current_scheduler();
    controller->m_accept_multishot_armed = true;
    return 0;
}

int IoEngine::submit_buffer_recv(IOController* controller, size_t length) {
    if (controller == nullptr || controller->m_handle == GHandle::invalid()) return -EINVAL;
    poller::PollReqToken token{};
    const poller::PollError err = m_poller.submit_recv_multishot(
        controller->m_handle.fd, length, poller::kPollFlagNone, controller, &token);
    if (!err.ok()) return poller_err_to_neg_errno(err);
    bind_controller_owner(controller);
    controller->m_buffer_recv_token = token;
    controller->m_uring_multishot_scheduler = detail::current_scheduler();
    return 0;
}

int IoEngine::submit_multishot_recv_from(IOController* controller) {
    if (controller == nullptr || controller->m_handle == GHandle::invalid()) return -EINVAL;
    poller::PollReqToken token{};
    const poller::PollError err = m_poller.submit_recvfrom_multishot(
        controller->m_handle.fd, controller, &token);
    if (!err.ok()) return poller_err_to_neg_errno(err);
    bind_controller_owner(controller);
    controller->m_recvfrom_multishot_token = token;
    controller->m_uring_multishot_scheduler = detail::current_scheduler();
    controller->m_recvfrom_multishot_armed = true;
    return 0;
}

int IoEngine::submit_poll_one_shot(IOController* controller, IOController::Index slot, uint8_t mask) {
    if (controller == nullptr || controller->m_handle == GHandle::invalid()) return -EINVAL;
    const poller::PollError err = m_poller.watch(
        controller->m_handle.fd, mask, poller::kPollOneShot, controller);
    if (!err.ok()) return poller_err_to_neg_errno(err);
    bind_controller_owner(controller);
    controller->m_persistent_poll_mask |=
        (slot == IOController::READ) ? poller::kPollRead : poller::kPollWrite;
    return 0;
}

int IoEngine::add_connect(IOController* controller) {
    auto* aw = controller->get_awaitable<ConnectAwaitable>();
    if (aw == nullptr) return -1;
    poller::PollReqToken token{};
    const poller::PollError err = m_poller.submit_connect(
        controller->m_handle.fd, aw->m_host.sock_addr(), *aw->m_host.addr_len(), controller, &token);
    if (!err.ok()) return poller_err_to_neg_errno(err);
    bind_controller_owner(controller);
    controller->m_slot_req_tokens[IOController::WRITE] = token;
    return 0;
}

int IoEngine::add_recv(IOController* controller) {
    auto* aw = controller->get_awaitable<RecvAwaitable>();
    if (aw == nullptr) return -1;
    if (controller->try_consume_ready_recv(aw->m_buffer, aw->m_length, aw->m_result)) {
        return kImmediateReady;
    }
    if (controller->m_buffer_recv_token.valid()) return 0;
    if (controller->m_recv_buffer_exhausted) {
        controller->m_recv_buffer_exhausted = false;
        return submit_poll_one_shot(controller, IOController::READ, poller::kPollRead);
    }
    return submit_buffer_recv(controller, 0);
}

int IoEngine::add_send(IOController* controller) {
    return controller->get_awaitable<SendAwaitable>()
        ? submit_poll_one_shot(controller, IOController::WRITE, poller::kPollWrite) : -1;
}

int IoEngine::add_readv(IOController* controller) {
    auto* aw = controller->get_awaitable<ReadvAwaitable>();
    if (aw == nullptr) return -1;
    if (controller->try_consume_ready_readv(aw->m_iovecs.data(), aw->m_iovecs.size(), aw->m_result)) {
        return kImmediateReady;
    }
    if (controller->m_buffer_recv_token.valid()) return 0;
    size_t total_cap = 0;
    for (const auto& iov : aw->m_iovecs) total_cap += iov.iov_len;
    if (total_cap > 0 && !controller->m_recv_buffer_exhausted) return submit_buffer_recv(controller, 0);
    controller->m_recv_buffer_exhausted = false;
    return submit_poll_one_shot(controller, IOController::READ, poller::kPollRead);
}

int IoEngine::add_writev(IOController* controller) {
    return controller->get_awaitable<WritevAwaitable>()
        ? submit_poll_one_shot(controller, IOController::WRITE, poller::kPollWrite) : -1;
}

int IoEngine::add_send_file(IOController* controller) {
    if (controller->get_awaitable<SendFileAwaitable>() == nullptr) return -1;
    const poller::PollError err = m_poller.watch(
        controller->m_handle.fd, poller::kPollWrite, poller::kPollMultishot, controller);
    if (!err.ok()) return poller_err_to_neg_errno(err);
    bind_controller_owner(controller);
    return 0;
}

int IoEngine::add_file_read(IOController* controller) {
    auto* aw = controller->get_awaitable<FileReadAwaitable>();
    if (aw == nullptr) return -1;
    poller::PollReqToken token{};
    const poller::PollError err = m_poller.submit_file_read(
        controller->m_handle.fd, aw->m_buffer, aw->m_length, aw->m_offset, controller, &token);
    if (!err.ok()) return poller_err_to_neg_errno(err);
    bind_controller_owner(controller);
    controller->m_slot_req_tokens[IOController::READ] = token;
    return 0;
}

int IoEngine::add_file_write(IOController* controller) {
    auto* aw = controller->get_awaitable<FileWriteAwaitable>();
    if (aw == nullptr) return -1;
    poller::PollReqToken token{};
    const poller::PollError err = m_poller.submit_file_write(
        controller->m_handle.fd, aw->m_buffer, aw->m_length, aw->m_offset, controller, &token);
    if (!err.ok()) return poller_err_to_neg_errno(err);
    bind_controller_owner(controller);
    controller->m_slot_req_tokens[IOController::WRITE] = token;
    return 0;
}

int IoEngine::add_recv_from(IOController* controller) {
    auto* aw = controller->get_awaitable<RecvFromAwaitable>();
    if (aw == nullptr) return -1;
    controller->m_inline_udp_receives = 0;
    if (controller->try_consume_ready_recv_from(aw->m_buffer, aw->m_length, aw->m_from, aw->m_result)) {
        return kImmediateReady;
    }
    if ((m_poller.capabilities() & poller::kCapMultishotRecvMsg) != 0) {
        if (controller->m_recvfrom_multishot_armed) return 0;
        const int rc = submit_multishot_recv_from(controller);
        if (rc == 0) return 0;
        // 仅在明确不支持 multishot 时降级到单次监听，真实错误（如 ENOMEM / kQueueFull）原样上报
        if (rc != -EOPNOTSUPP && rc != -ENOSYS &&
            !(rc == -EINVAL && (m_poller.capabilities() & poller::kCapMultishotRecvMsg) == 0)) {
            detail::store_backend_error(m_last_error_code,
                                        rc == -ENOMEM ? kOutOfMemory : kRecvFailed,
                                        static_cast<uint32_t>(-rc));
            return rc;
        }
    }
    return submit_poll_one_shot(controller, IOController::READ, poller::kPollRead);
}

int IoEngine::add_send_to(IOController* controller) {
    return controller->get_awaitable<SendToAwaitable>()
        ? submit_poll_one_shot(controller, IOController::WRITE, poller::kPollWrite) : -1;
}

int IoEngine::add_file_watch(IOController* controller) {
    return controller->get_awaitable<FileWatchAwaitable>()
        ? submit_poll_one_shot(controller, IOController::READ, poller::kPollRead) : -1;
}

int IoEngine::add_sequence(IOController* controller) {
    if (controller == nullptr) return -1;
    bind_controller_owner(controller);
    void** const owner_slot = controller->m_registration_owner_slot;
    const uint64_t saved_id = controller->m_instance_id;
    bool immediate_suspend_ready = false;
    bool woke_synchronously = false;

    const auto submit_owner = [&](SequenceAwaitableBase* owner) -> int {
        if (owner == nullptr) return 0;
        auto* task = owner->front();
        if (task == nullptr) return 0;
        if (task->context == nullptr) return -EINVAL;
        IOController::Index slot = IOController::READ;
        if (!resolve_sequence_slot(task->type, slot)) return -EINVAL;
        if (controller->m_awaitable[slot] == owner) return 0;
        if (controller->m_awaitable[slot] != nullptr) return -EBUSY;
        const int ret = submit_sequence_step(slot, task->type, task->context, controller, owner);
        if (ret == kImmediateReady) {
            if (owner->m_in_await_suspend) {
                owner->on_completed();
                immediate_suspend_ready = true;
            } else {
                Waker waker = std::move(owner->m_waker);
                owner->on_completed();
                woke_synchronously = true;
                waker.wake_up();
            }
            return 0;
        }
        return ret;
    };

    auto* read_owner = controller->m_sequence_owner[IOController::READ];
    if (const int ret = submit_owner(read_owner); ret != 0) return ret;
    if (woke_synchronously && !is_same_live_controller(owner_slot, controller, saved_id)) {
        return 0;
    }
    auto* write_owner = controller->m_sequence_owner[IOController::WRITE];
    if (write_owner != read_owner) {
        if (const int ret = submit_owner(write_owner); ret != 0) return ret;
    }
    return immediate_suspend_ready ? kImmediateReady : 0;
}

int IoEngine::submit_sequence_step(IOController::Index slot,
                                   IOEventType type,
                                   IOContextBase* ctx,
                                   IOController* controller,
                                   SequenceAwaitableBase* owner) {
    const auto notify_seq_res = [&](int res) noexcept {
        io_uring_cqe ready_cqe = make_synth_cqe(res);
        return owner->on_active_event(&ready_cqe, controller->m_handle) == SequenceProgress::kCompleted;
    };

    while ((slot == IOController::READ && (type == RECV || type == READV)) ||
           (slot == IOController::WRITE && (type == SEND || type == WRITEV))) {
        if (slot == IOController::READ) {
            int ready_res = 0;
            if (consume_ready_for_sequence(controller, type, ctx, ready_res)) {
                if (notify_seq_res(ready_res)) return kImmediateReady;
            } else if (controller->m_buffer_recv_token.valid()) {
                owner->m_sqe_type = SEQUENCE;
                controller->m_awaitable[IOController::READ] = owner;
                return 0;
            } else if (type == RECV) {
                auto* recv_ctx = static_cast<RecvIOContext*>(ctx);
                if (ctx->m_exact_stream && !controller->m_recv_buffer_exhausted &&
                    recv_ctx->m_length <= kRecvBufferSize) {
                    break;
                }
                int immediate_res = 0;
                if (std::exchange(recv_ctx->m_optimistic_tried, false) ||
                    !try_immediate_recv(controller->m_handle.fd, recv_ctx, immediate_res)) {
                    break;
                }
                if (notify_seq_res(immediate_res)) return kImmediateReady;
            } else {
                auto* readv_ctx = static_cast<ReadvIOContext*>(ctx);
                int immediate_res = 0;
                if (std::exchange(readv_ctx->m_optimistic_tried, false) ||
                    !try_immediate_readv(controller->m_handle.fd, readv_ctx, immediate_res)) {
                    break;
                }
                if (notify_seq_res(immediate_res)) return kImmediateReady;
            }
        } else if (type == SEND) {
            auto* send_ctx = static_cast<SendIOContext*>(ctx);
            if (ctx->m_exact_stream && !ctx->m_optimistic_tried &&
                send_ctx->m_length > 0 && send_ctx->m_length <= kStagedSendLimit) {
                break;
            }
            int immediate_res = 0;
            if (std::exchange(send_ctx->m_optimistic_tried, false) ||
                !try_immediate_send(controller->m_handle.fd, send_ctx, immediate_res)) {
                send_ctx->m_optimistic_tried = true;
                break;
            }
            if (notify_seq_res(immediate_res)) return kImmediateReady;
        } else {
            auto* writev_ctx = static_cast<WritevIOContext*>(ctx);
            int immediate_res = 0;
            if (std::exchange(writev_ctx->m_optimistic_tried, false) ||
                !try_immediate_writev(controller->m_handle.fd, writev_ctx, immediate_res)) {
                break;
            }
            if (notify_seq_res(immediate_res)) return kImmediateReady;
        }

        auto* next_task = owner->front();
        if (next_task == nullptr) return kImmediateReady;
        if (next_task->context == nullptr) return -EINVAL;
        type = next_task->type;
        ctx = next_task->context;
        if (!resolve_sequence_slot(type, slot)) return -EINVAL;
        if (controller->m_awaitable[slot] == owner) return 0;
        if (controller->m_awaitable[slot] != nullptr) return -EBUSY;
    }

    const bool exact_read = (type == RECV && ctx->m_exact_stream);
    if (slot == IOController::READ && (exact_read || type == READV) && !controller->m_recv_buffer_exhausted) {
        size_t wanted = 0;
        if (exact_read) wanted = static_cast<RecvIOContext*>(ctx)->m_length;
        else for (const auto& iov : static_cast<ReadvIOContext*>(ctx)->m_iovecs) wanted += iov.iov_len;
        if (wanted > 0) {
            owner->m_sqe_type = SEQUENCE;
            controller->m_awaitable[IOController::READ] = owner;
            const size_t limit = (exact_read && wanted <= kRecvBufferSize) ? wanted : 0;
            const int ret = submit_buffer_recv(controller, limit);
            if (ret == 0) return 0;
            controller->m_awaitable[IOController::READ] = nullptr;
            return ret;
        }
    }
    if (slot == IOController::READ && (exact_read || type == READV)) {
        controller->m_recv_buffer_exhausted = false;
    }

    owner->m_sqe_type = SEQUENCE;
    controller->m_awaitable[slot] = owner;

    int rc = 0;
    poller::PollReqToken token{};
    const int fd = controller->m_handle.fd;
    const auto bind_seq_token = [&](const poller::PollError& err, IOController::Index s) noexcept {
        const int code = poller_err_to_neg_errno(err);
        if (code == 0) {
            bind_controller_owner(controller);
            controller->m_slot_req_tokens[s] = token;
        }
        return code;
    };
    switch (type) {
        case SEND: {
            const auto* send_ctx = static_cast<SendIOContext*>(ctx);
            if (ctx->m_exact_stream && !ctx->m_optimistic_tried &&
                send_ctx->m_length > 0 && send_ctx->m_length <= kStagedSendLimit) {
                rc = bind_seq_token(
                    m_poller.submit_send(fd, send_ctx->m_buffer, send_ctx->m_length, MSG_DONTWAIT,
                                         poller::kPollSendOwnedCopy, controller, &token),
                    IOController::WRITE);
            } else {
                ctx->m_optimistic_tried = false;
                rc = submit_poll_one_shot(controller, IOController::WRITE, poller::kPollWrite);
            }
            break;
        }
        case ACCEPT: {
            auto* a = static_cast<AcceptIOContext*>(ctx);
            sockaddr* addr = (a->m_host != nullptr) ? a->m_host->sock_addr() : nullptr;
            socklen_t* addr_len = (a->m_host != nullptr) ? a->m_host->addr_len() : nullptr;
            rc = bind_seq_token(
                m_poller.submit_accept(fd, addr, addr_len, poller::kPollFlagNone, controller, &token),
                IOController::READ);
            break;
        }
        case CONNECT: {
            auto* c = static_cast<ConnectIOContext*>(ctx);
            rc = bind_seq_token(
                m_poller.submit_connect(fd, c->m_host.sock_addr(), *c->m_host.addr_len(), controller, &token),
                IOController::WRITE);
            break;
        }
        case FILEREAD: {
            auto* c = static_cast<FileReadIOContext*>(ctx);
            rc = bind_seq_token(
                m_poller.submit_file_read(fd, c->m_buffer, c->m_length, c->m_offset, controller, &token),
                IOController::READ);
            break;
        }
        case FILEWRITE: {
            auto* c = static_cast<FileWriteIOContext*>(ctx);
            rc = bind_seq_token(
                m_poller.submit_file_write(fd, c->m_buffer, c->m_length, c->m_offset, controller, &token),
                IOController::WRITE);
            break;
        }
        case RECV:
        case READV:
        case RECVFROM:
        case FILEWATCH:
            rc = submit_poll_one_shot(controller, IOController::READ, poller::kPollRead);
            break;
        case WRITEV:
        case SENDTO:
        case SENDFILE:
            rc = submit_poll_one_shot(controller, IOController::WRITE, poller::kPollWrite);
            break;
        default:
            rc = -EINVAL;
            break;
    }

    if (rc < 0) controller->m_awaitable[slot] = nullptr;
    return rc;
}

int IoEngine::remove(IOController* controller, IOController::Index slot) {
    if (controller == nullptr || controller->m_handle == GHandle::invalid()) return 0;
    const uint8_t mask = (slot == IOController::READ) ? poller::kPollRead : poller::kPollWrite;
    poller::PollError err = poller::PollErrorFactory::ok();
    if (controller->m_slot_req_tokens[slot].valid()) {
        err = m_poller.cancel_request(controller->m_slot_req_tokens[slot]);
        if (err.ok() || err.code == poller::PollErrorCode::kNotFound) {
            controller->m_slot_req_tokens[slot] = {};
        }
    } else if (slot == IOController::READ && controller->m_recvfrom_multishot_token.valid()) {
        err = m_poller.cancel_request(controller->m_recvfrom_multishot_token);
    } else if (slot == IOController::READ && controller->m_buffer_recv_token.valid()) {
        err = m_poller.cancel_request(controller->m_buffer_recv_token);
    } else {
        err = m_poller.cancel(controller->m_handle.fd, mask);
    }
    if (!err.ok() && err.code != poller::PollErrorCode::kNotFound) {
        detail::PollErrorBridge::store_poller_error(m_last_error_code, err);
        return poller_err_to_neg_errno(err);
    }
    controller->m_persistent_poll_mask &= static_cast<uint8_t>(~mask);
    return 0;
}

int IoEngine::add_close(IOController* controller) {
    if (controller == nullptr || controller->m_handle == GHandle::invalid()) return 0;
    const int fd = controller->m_handle.fd;

    const poller::PollError err = m_poller.close_fd(fd);
    if (!err.ok()) {
        detail::PollErrorBridge::store_poller_error(m_last_error_code, err);
        return poller_err_to_neg_errno(err);
    }

    std::optional<ResumeCapability> accept_resume;
    if ((static_cast<uint32_t>(controller->m_type) & ACCEPT) != 0) {
        if (auto* aw = controller->get_awaitable<AcceptAwaitable>();
            aw && aw->select_error(m_accept_stopping
                ? CompletionReason::kRuntimeStopped : CompletionReason::kResourceClosed,
                IOError(kClosed, 0))) {
            if (auto resume = detach_accept(*aw)) accept_resume = std::move(*resume);
            else detail::store_backend_error(m_last_error_code, kNotReady, EINVAL);
        }
    }

    std::vector<Waker> non_accept_wakers;
    detail::fail_parked_controller_awaitables(controller, non_accept_wakers);

    controller->m_type = IOEventType::INVALID;
    controller->m_awaitable[IOController::READ] = nullptr;
    controller->m_awaitable[IOController::WRITE] = nullptr;
    controller->m_sequence_owner[IOController::READ] = nullptr;
    controller->m_sequence_owner[IOController::WRITE] = nullptr;
    controller->m_persistent_poll_mask = 0;
    detail::clear_sequence_interest_mask(controller);
    controller->invalidate_sqe_requests();
    controller->m_handle = GHandle::invalid();

    if (accept_resume) std::move(*accept_resume).resume();
    for (auto& w : non_accept_wakers) w.wake_up();
    return 0;
}

void IoEngine::stop_accepts() {
    m_accept_stopping = true;
    std::vector<IOController*> listeners;
    m_poller.for_each_active_user_data([&](void* ud) noexcept {
        auto* c = static_cast<IOController*>(ud);
        if (c && ((static_cast<uint32_t>(c->m_type) & ACCEPT) || c->m_accept_multishot_armed)) {
            try {
                listeners.push_back(c);
            } catch (...) {
                detail::store_backend_error(m_last_error_code, kOutOfMemory, ENOMEM);
            }
        }
    });
    std::vector<ResumeCapability> resumes;
    try {
        resumes.reserve(listeners.size());
    } catch (...) {
        detail::store_backend_error(m_last_error_code, kOutOfMemory, ENOMEM);
    }
    for (auto* c : listeners) {
        if ((static_cast<uint32_t>(c->m_type) & ACCEPT) != 0) {
            if (auto* aw = c->get_awaitable<AcceptAwaitable>();
                aw && aw->select_error(CompletionReason::kRuntimeStopped, IOError(kClosed, 0))) {
                if (auto resume = detach_accept(*aw)) {
                    try {
                        resumes.push_back(std::move(*resume));
                    } catch (...) {
                        detail::store_backend_error(m_last_error_code, kOutOfMemory, ENOMEM);
                        std::move(*resume).resume();
                    }
                } else {
                    detail::store_backend_error(m_last_error_code, kNotReady, EINVAL);
                }
            }
        }
        if (c->m_accept_multishot_token.valid()) {
            (void)m_poller.cancel_request(c->m_accept_multishot_token);
            c->m_accept_multishot_token = {};
        }
        c->m_accept_multishot_armed = false;
        c->clear_accepted_handles();
    }
    if (m_poller.is_open()) (void)m_poller.flush();
    for (auto& r : resumes) std::move(r).resume();
}

void IoEngine::stop_non_accepts() {
    std::vector<IOController*> controllers;
    m_poller.for_each_active_user_data([&](void* ud) noexcept {
        if (ud != nullptr) {
            try {
                controllers.push_back(static_cast<IOController*>(ud));
            } catch (...) {
                detail::store_backend_error(m_last_error_code, kOutOfMemory, ENOMEM);
            }
        }
    });
    std::vector<Waker> wakers;
    for (auto* c : controllers) {
        (void)remove(c, IOController::READ);
        (void)remove(c, IOController::WRITE);
        detail::fail_parked_controller_awaitables(c, wakers);
    }
    if (m_poller.is_open()) (void)m_poller.flush();
    for (auto& w : wakers) w.wake_up();
    if (m_poller.is_open()) m_poller.release_owner_resources();
}

void IoEngine::process_uring_accept(IOController* controller,
                                    AcceptAwaitable* awaitable,
                                    const poller::PollEvent& ev) noexcept {
    const bool more = (ev.flags & poller::kEventMore) != 0;
    if (!more) {
        controller->m_accept_multishot_token = {};
        controller->m_accept_multishot_armed = false;
    }

    if (m_accept_stopping) {
        if (ev.ok() && ev.value >= 0) galay_close(ev.value);
        return;
    }

    io_uring_cqe synth = make_synth_cqe(ev.value);
    auto result = io::handle_accept(&synth);
    bool completed = false;
    if (result) {
        if (awaitable) {
            completed = awaitable->select_ready(*result);
            if (!completed) galay_close(result->fd);
        } else if (!controller->enqueue_accepted_handle(*result)) {
            galay_close(result->fd);
            detail::store_backend_error(m_last_error_code, kOutOfMemory, ENOMEM);
        }
    } else if (!IOError::contains(result.error().code(), kNotReady)) {
        if (awaitable) completed = awaitable->select_error(CompletionReason::kBackendError, result.error());
        else detail::store_backend_error(m_last_error_code,
                 static_cast<IOErrorCode>(result.error().code() & 0xffffffffu),
                 static_cast<uint32_t>(result.error().code() >> 32));
    }
    if (!more && controller->m_handle != GHandle::invalid() && !m_accept_stopping) {
        const int ret = submit_multishot_accept(controller);
        if (ret < 0) {
            if (awaitable && awaitable->select_error(
                    CompletionReason::kBackendError,
                    IOError(kAcceptFailed, static_cast<uint32_t>(-ret)))) {
                completed = true;
            } else {
                detail::store_backend_error(m_last_error_code, kAcceptFailed, static_cast<uint32_t>(-ret));
            }
        }
    }
    if (completed) {
        if (auto resume = detach_accept(*awaitable)) std::move(*resume).resume();
        else detail::store_backend_error(m_last_error_code, kNotReady, EINVAL);
    }
}

void IoEngine::process_uring_recv(IOController* controller,
                                  AwaitableBase* base,
                                  const poller::PollEvent& ev) noexcept {
    if (controller == nullptr) return;
    void** const owner_slot = controller->m_registration_owner_slot;
    const uint64_t saved_id = controller->m_instance_id;

    const bool more = (ev.flags & poller::kEventMore) != 0;
    const bool cancelled = (ev.flags & poller::kEventCancelled) != 0 ||
                           ev.error_code == poller::PollErrorCode::kCancelled;
    const bool buffer_exhausted = (ev.flags & poller::kEventBufferExhausted) != 0 ||
                                  ev.error_code == poller::PollErrorCode::kBufferExhausted;
    const bool transient = ev.error_code == poller::PollErrorCode::kAgain ||
                           ev.error_code == poller::PollErrorCode::kInterrupted;

    // 唤醒前先清理已终止的旧 multishot token，防止同步回调新建请求被旧完成清零
    if (!more) controller->m_buffer_recv_token = {};

    bool copied = false;
    bool queue_oom = false;
    if (ev.ok() && ev.value > 0) {
        controller->m_recv_buffer_exhausted = false;
        if ((ev.flags & poller::kEventHasBuffer) == 0 || ev.buffer == nullptr) {
            ReadyRecvChunk chunk;
            chunk.kind = ReadyRecvChunk::Kind::Error;
            chunk.result = std::unexpected(IOError(kRecvFailed, EINVAL));
            queue_oom = !controller->enqueue_ready_recv(std::move(chunk));
        } else {
            const size_t len = static_cast<size_t>(ev.value);
            copied = controller->m_ready_recvs.empty() && copy_to_exact_reader(base, ev.buffer, len);
            if (copied) {
                m_poller.release_buffer(ev.buf_token);
            } else {
                ReadyRecvChunk chunk;
                chunk.pool_lease = m_poller.buffer_pool_lease(ev.buf_token);
                chunk.pool_lease.retain();
                chunk.data = reinterpret_cast<const char*>(ev.buffer);
                chunk.buf_token = ev.buf_token;
                chunk.length = len;
                chunk.kind = ReadyRecvChunk::Kind::Buffer;
                queue_oom = !controller->enqueue_ready_recv(std::move(chunk));
            }
        }
    } else {
        if ((ev.flags & poller::kEventHasBuffer) != 0) m_poller.release_buffer(ev.buf_token);
        if (buffer_exhausted) controller->m_recv_buffer_exhausted = true;
        if (ev.ok() && ev.value == 0) {
            ReadyRecvChunk chunk;
            chunk.kind = ReadyRecvChunk::Kind::Eof;
            chunk.result = size_t{0};
            queue_oom = !controller->enqueue_ready_recv(std::move(chunk));
        } else if (!ev.ok() && !transient && !buffer_exhausted && !cancelled) {
            ReadyRecvChunk chunk;
            chunk.kind = ReadyRecvChunk::Kind::Error;
            chunk.result = std::unexpected(
                IOError(kRecvFailed, static_cast<uint32_t>(ev.value < 0 ? -ev.value : EIO)));
            queue_oom = !controller->enqueue_ready_recv(std::move(chunk));
        }
    }

    const auto fail_seq = [&](SequenceAwaitableBase* seq, int neg_ret) noexcept {
        io_uring_cqe err_cqe = make_synth_cqe(neg_ret);
        if (seq->on_active_event(&err_cqe, controller->m_handle) != SequenceProgress::kCompleted) {
            const uint32_t sys = static_cast<uint32_t>(-neg_ret);
            detail::store_backend_error(m_last_error_code, sys == ENOMEM ? kOutOfMemory : kNotReady, sys);
            if (!seq->m_error.has_value()) {
                seq->m_error = IOError(sys == ENOMEM ? kOutOfMemory : kNotReady, sys);
            }
        }
        Waker waker = std::move(seq->m_waker);
        seq->on_completed();
        waker.wake_up();
    };

    if (queue_oom) {
        detail::store_backend_error(m_last_error_code, kOutOfMemory, ENOMEM);
        if (base != nullptr) {
            if (base->m_sqe_type == RECV) {
                auto* aw = static_cast<RecvAwaitable*>(base);
                aw->m_result = std::unexpected(IOError(kOutOfMemory, ENOMEM));
                controller->remove_awaitable(RECV);
                complete_and_wake(aw);
            } else if (base->m_sqe_type == READV) {
                auto* aw = static_cast<ReadvAwaitable*>(base);
                aw->m_result = std::unexpected(IOError(kOutOfMemory, ENOMEM));
                controller->remove_awaitable(READV);
                complete_and_wake(aw);
            } else if (base->m_sqe_type == SEQUENCE) {
                controller->m_awaitable[IOController::READ] = nullptr;
                fail_seq(static_cast<SequenceAwaitableBase*>(base), -ENOMEM);
            }
        }
        return;
    }

    if (base != nullptr && !cancelled) {
        if (base->m_sqe_type == RECV) {
            auto* aw = static_cast<RecvAwaitable*>(base);
            io_uring_cqe synth = make_synth_cqe(ev.value);
            if ((buffer_exhausted || aw->handle_complete(&synth, controller->m_handle)) &&
                controller->try_consume_ready_recv(aw->m_buffer, aw->m_length, aw->m_result)) {
                controller->remove_awaitable(RECV);
                complete_and_wake(aw);
            }
        } else if (base->m_sqe_type == READV) {
            auto* aw = static_cast<ReadvAwaitable*>(base);
            if (controller->try_consume_ready_readv(aw->m_iovecs.data(), aw->m_iovecs.size(), aw->m_result)) {
                controller->remove_awaitable(READV);
                complete_and_wake(aw);
            }
        } else if (base->m_sqe_type == SEQUENCE) {
            auto* seq = static_cast<SequenceAwaitableBase*>(base);
            auto* task = seq->front();
            const auto event_type = seq->active_event_type();
            int ready_res = ev.value;
            if (task != nullptr && task->context != nullptr &&
                (event_type == RECV || event_type == READV) &&
                (copied || consume_ready_for_sequence(controller, event_type, task->context, ready_res))) {
                controller->m_awaitable[IOController::READ] = nullptr;
                io_uring_cqe ready_cqe = make_synth_cqe(ready_res);
                if (seq->on_active_event(&ready_cqe, controller->m_handle) == SequenceProgress::kCompleted) {
                    Waker waker = std::move(seq->m_waker);
                    seq->on_completed();
                    waker.wake_up();
                } else if (more) {
                    if (const int ret = add_sequence(controller); ret < 0) fail_seq(seq, ret);
                } else {
                    controller->m_awaitable[IOController::READ] = seq;
                }
            }
        }
    }

    if (!is_same_live_controller(owner_slot, controller, saved_id)) return;

    if (more) {
        if (controller->m_awaitable[IOController::READ] == nullptr &&
            controller->m_sequence_owner[IOController::READ] == nullptr &&
            controller->m_ready_recvs.size() >= kReadyRecvHighWaterMark &&
            controller->m_buffer_recv_token.valid()) {
            (void)m_poller.cancel_request(controller->m_buffer_recv_token);
        }
        return;
    }

    if (controller->m_buffer_recv_token.valid()) return;
    auto* current_base = static_cast<AwaitableBase*>(controller->m_awaitable[IOController::READ]);
    if (current_base == nullptr) return;

    const auto rearm_stream_read = [&](auto* aw, IOEventType ev_type, auto&& add_fn) {
        const int ret = buffer_exhausted
            ? submit_poll_one_shot(controller, IOController::READ, poller::kPollRead)
            : add_fn();
        if (buffer_exhausted) controller->m_recv_buffer_exhausted = false;
        if (ret == kImmediateReady) { controller->remove_awaitable(ev_type); complete_and_wake(aw); }
        else if (ret < 0) {
            aw->m_result = std::unexpected(IOError(kRecvFailed, static_cast<uint32_t>(-ret)));
            controller->remove_awaitable(ev_type);
            complete_and_wake(aw);
        }
    };

    if (current_base->m_sqe_type == RECV) {
        rearm_stream_read(static_cast<RecvAwaitable*>(current_base), RECV, [&] { return add_recv(controller); });
    } else if (current_base->m_sqe_type == READV) {
        rearm_stream_read(static_cast<ReadvAwaitable*>(current_base), READV, [&] { return add_readv(controller); });
    } else if (current_base->m_sqe_type == SEQUENCE) {
        auto* seq = static_cast<SequenceAwaitableBase*>(current_base);
        controller->m_awaitable[IOController::READ] = nullptr;
        if (const int ret = add_sequence(controller); ret < 0) fail_seq(seq, ret);
    }
}

void IoEngine::process_uring_recv_from(IOController* controller,
                                       RecvFromAwaitable* awaitable,
                                       const poller::PollEvent& ev) noexcept {
    if (controller == nullptr) return;
    void** const owner_slot = controller->m_registration_owner_slot;
    const uint64_t saved_id = controller->m_instance_id;

    const bool more = (ev.flags & poller::kEventMore) != 0;
    const bool cancelled = (ev.flags & poller::kEventCancelled) != 0 ||
                           ev.error_code == poller::PollErrorCode::kCancelled;
    const bool buffer_exhausted = (ev.flags & poller::kEventBufferExhausted) != 0 ||
                                  ev.error_code == poller::PollErrorCode::kBufferExhausted;
    const bool transient = ev.error_code == poller::PollErrorCode::kAgain ||
                           ev.error_code == poller::PollErrorCode::kInterrupted;
    const bool unsupported = ev.error_code == poller::PollErrorCode::kUnsupported ||
                             (ev.error_code == poller::PollErrorCode::kInvalidArg &&
                              (m_poller.capabilities() & poller::kCapMultishotRecvMsg) == 0);

    // 唤醒前先清理已终止的旧 multishot 状态，避免同步回调新建请求被覆盖
    if (!more) {
        controller->m_recvfrom_multishot_token = {};
        controller->m_recvfrom_multishot_armed = false;
    }

    bool queue_oom = false;
    if (ev.ok() && ev.value >= 0) {
        ReadyRecvDatagram dg;
        poller::PollDatagramView view{};
        if ((ev.flags & poller::kEventHasBuffer) != 0 && m_poller.decode_datagram(ev, &view).ok() &&
            view.addr != nullptr && view.addr_len >= sizeof(sa_family_t)) {
            dg.pool_lease = m_poller.buffer_pool_lease(ev.buf_token);
            dg.pool_lease.retain();
            dg.buf_token = ev.buf_token;
            std::memset(&dg.source, 0, sizeof(dg.source));
            std::memcpy(&dg.source, view.addr, std::min<size_t>(view.addr_len, sizeof(dg.source)));
            dg.data = reinterpret_cast<const char*>(view.payload);
            dg.length = view.length;
            dg.kind = ReadyRecvDatagram::Kind::Buffer;
        } else {
            if ((ev.flags & poller::kEventHasBuffer) != 0) m_poller.release_buffer(ev.buf_token);
            dg.kind = ReadyRecvDatagram::Kind::Error;
            dg.result = std::unexpected(IOError(kRecvFailed, EINVAL));
        }
        queue_oom = !controller->enqueue_ready_recv_from(std::move(dg));
    } else {
        if ((ev.flags & poller::kEventHasBuffer) != 0) m_poller.release_buffer(ev.buf_token);
        if (!transient && !buffer_exhausted && !cancelled && !unsupported) {
            ReadyRecvDatagram dg;
            dg.kind = ReadyRecvDatagram::Kind::Error;
            dg.result = std::unexpected(
                IOError(kRecvFailed, static_cast<uint32_t>(ev.value < 0 ? -ev.value : EIO)));
            queue_oom = !controller->enqueue_ready_recv_from(std::move(dg));
        }
    }

    if (queue_oom) {
        detail::store_backend_error(m_last_error_code, kOutOfMemory, ENOMEM);
        if (awaitable != nullptr) {
            awaitable->m_result = std::unexpected(IOError(kOutOfMemory, ENOMEM));
            controller->remove_awaitable(RECVFROM);
            complete_and_wake(awaitable);
        }
        return;
    }

    if (awaitable != nullptr && !cancelled &&
        controller->try_consume_ready_recv_from(
            awaitable->m_buffer, awaitable->m_length, awaitable->m_from, awaitable->m_result)) {
        controller->remove_awaitable(RECVFROM);
        complete_and_wake(awaitable);
    }

    if (more || !is_same_live_controller(owner_slot, controller, saved_id)) return;
    if (controller->m_recvfrom_multishot_armed) return;

    auto* current = controller->get_awaitable<RecvFromAwaitable>();
    if (current == nullptr) return;

    const int ret = (buffer_exhausted || unsupported)
        ? submit_poll_one_shot(controller, IOController::READ, poller::kPollRead)
        : add_recv_from(controller);
    if (ret == kImmediateReady) {
        controller->remove_awaitable(RECVFROM);
        complete_and_wake(current);
    } else if (ret < 0) {
        current->m_result = std::unexpected(IOError(
            ret == -ENOMEM ? kOutOfMemory : kRecvFailed, static_cast<uint32_t>(-ret)));
        controller->remove_awaitable(RECVFROM);
        complete_and_wake(current);
    }
}

void IoEngine::dispatch_uring_event(const poller::PollEvent& ev) noexcept {
    auto* controller = static_cast<IOController*>(ev.user_data);
    if (controller == nullptr) {
        if (ev.op == poller::PollOp::kAccept && ev.ok() && ev.value >= 0) galay_close(ev.value);
        if ((ev.flags & poller::kEventHasBuffer) != 0) m_poller.release_buffer(ev.buf_token);
        return;
    }

    bool is_read_op =
        (ev.op == poller::PollOp::kAccept || ev.op == poller::PollOp::kRecv ||
         ev.op == poller::PollOp::kRecvFrom || ev.op == poller::PollOp::kFileRead);
    if (ev.op == poller::PollOp::kWatch) {
        if ((ev.mask & poller::kPollRead) != 0 && (ev.mask & poller::kPollWrite) == 0) {
            is_read_op = true;
            controller->m_persistent_poll_mask &= static_cast<uint8_t>(~poller::kPollRead);
        } else if ((ev.mask & poller::kPollWrite) != 0 && (ev.mask & poller::kPollRead) == 0) {
            is_read_op = false;
            controller->m_persistent_poll_mask &= static_cast<uint8_t>(~poller::kPollWrite);
        } else if ((ev.mask & poller::kPollWrite) != 0 &&
                   controller->m_awaitable[IOController::READ] == nullptr &&
                   controller->m_awaitable[IOController::WRITE] != nullptr) {
            is_read_op = false;
            controller->m_persistent_poll_mask &= static_cast<uint8_t>(~poller::kPollWrite);
        } else if ((ev.mask & poller::kPollRead) != 0 ||
                   (controller->m_persistent_poll_mask & poller::kPollRead) != 0) {
            is_read_op = true;
            controller->m_persistent_poll_mask &= static_cast<uint8_t>(~poller::kPollRead);
        } else {
            is_read_op = false;
            controller->m_persistent_poll_mask &= static_cast<uint8_t>(~poller::kPollWrite);
        }
    }
    const IOController::Index slot = is_read_op ? IOController::READ : IOController::WRITE;
    auto* base = static_cast<AwaitableBase*>(controller->m_awaitable[slot]);

    if (ev.op == poller::PollOp::kRecv &&
        ((ev.flags & poller::kEventHasBuffer) != 0 || controller->m_buffer_recv_token.valid())) {
        process_uring_recv(controller, base, ev);
        return;
    }
    if (ev.op == poller::PollOp::kAccept) {
        if (controller->m_accept_multishot_armed ||
            (base != nullptr && base->m_sqe_type == ACCEPT)) {
            process_uring_accept(
                controller,
                base && base->m_sqe_type == ACCEPT ? static_cast<AcceptAwaitable*>(base) : nullptr,
                ev);
            return;
        }
        if (base == nullptr || base->m_sqe_type != SEQUENCE) {
            if (ev.ok() && ev.value >= 0) galay_close(ev.value);
            return;
        }
    }
    if (ev.op == poller::PollOp::kRecvFrom && controller->m_recvfrom_multishot_armed) {
        process_uring_recv_from(
            controller,
            base && base->m_sqe_type == RECVFROM ? static_cast<RecvFromAwaitable*>(base) : nullptr,
            ev);
        return;
    }

    if (base == nullptr) {
        if ((ev.flags & poller::kEventHasBuffer) != 0) m_poller.release_buffer(ev.buf_token);
        return;
    }

    const bool poll_mode = (ev.op == poller::PollOp::kWatch);
    const auto resolve_poll = [&](auto&& try_fn, io_uring_cqe& out_cqe) noexcept -> bool {
        out_cqe = {};
        if (!ev.ok()) { out_cqe.res = ev.value < 0 ? ev.value : -EIO; return true; }
        if (!poll_mode) { out_cqe.res = ev.value; return true; }
        int imm = 0;
        if (!try_fn(imm)) return false;
        out_cqe.res = imm;
        return true;
    };

    const auto complete_direct_op = [&](auto* aw, IOEventType ev_type, IOController::Index op_slot,
                                        IOErrorCode err_code, auto&& rearm_fn) {
        io_uring_cqe cqe = make_synth_cqe(ev.value);
        controller->m_slot_req_tokens[op_slot] = {};
        if (aw->handle_complete(&cqe, controller->m_handle)) {
            controller->remove_awaitable(ev_type);
            complete_and_wake(aw);
        } else if (const int ret = rearm_fn(); ret < 0) {
            aw->m_result = std::unexpected(IOError(err_code, static_cast<uint32_t>(-ret)));
            controller->remove_awaitable(ev_type);
            complete_and_wake(aw);
        }
    };

    const auto complete_pollable_op = [&](auto* aw, IOEventType ev_type, IOErrorCode err_code,
                                          auto&& try_fn, auto&& rearm_fn) {
        io_uring_cqe cqe{};
        if (resolve_poll(try_fn, cqe) && aw->handle_complete(&cqe, controller->m_handle)) {
            controller->remove_awaitable(ev_type);
            complete_and_wake(aw);
        } else if (const int ret = rearm_fn(); ret < 0) {
            aw->m_result = std::unexpected(IOError(
                ret == -ENOMEM ? kOutOfMemory : err_code, static_cast<uint32_t>(-ret)));
            controller->remove_awaitable(ev_type);
            complete_and_wake(aw);
        }
    };

    const int fd = controller->m_handle.fd;
    switch (base->m_sqe_type) {
        case CONNECT:
            complete_direct_op(static_cast<ConnectAwaitable*>(base), CONNECT, IOController::WRITE,
                               kConnectFailed, [&] { return add_connect(controller); });
            break;
        case FILEREAD:
            complete_direct_op(static_cast<FileReadAwaitable*>(base), FILEREAD, IOController::READ,
                               kReadFailed, [&] { return add_file_read(controller); });
            break;
        case FILEWRITE:
            complete_direct_op(static_cast<FileWriteAwaitable*>(base), FILEWRITE, IOController::WRITE,
                               kWriteFailed, [&] { return add_file_write(controller); });
            break;
        case RECV: {
            auto* aw = static_cast<RecvAwaitable*>(base);
            controller->m_recv_buffer_exhausted = false;
            complete_pollable_op(
                aw, RECV, kRecvFailed,
                [&](int& r) { return try_immediate_recv(fd, aw, r); },
                [&] { return submit_poll_one_shot(controller, IOController::READ, poller::kPollRead); });
            break;
        }
        case SEND: {
            auto* aw = static_cast<SendAwaitable*>(base);
            complete_pollable_op(
                aw, SEND, kSendFailed,
                [&](int& r) { return try_immediate_send(fd, aw, r); },
                [&] { return add_send(controller); });
            break;
        }
        case READV: {
            auto* aw = static_cast<ReadvAwaitable*>(base);
            controller->m_recv_buffer_exhausted = false;
            complete_pollable_op(
                aw, READV, kRecvFailed,
                [&](int& r) { return try_immediate_readv(fd, aw, r); },
                [&] { return add_readv(controller); });
            break;
        }
        case WRITEV: {
            auto* aw = static_cast<WritevAwaitable*>(base);
            complete_pollable_op(
                aw, WRITEV, kSendFailed,
                [&](int& r) { return try_immediate_writev(fd, aw, r); },
                [&] { return add_writev(controller); });
            break;
        }
        case RECVFROM: {
            auto* aw = static_cast<RecvFromAwaitable*>(base);
            complete_pollable_op(
                aw, RECVFROM, kRecvFailed,
                [&](int& r) { return try_immediate_recv_from(fd, aw, r); },
                [&] { return add_recv_from(controller); });
            break;
        }
        case SENDTO: {
            auto* aw = static_cast<SendToAwaitable*>(base);
            complete_pollable_op(
                aw, SENDTO, kSendFailed,
                [&](int& r) { return try_immediate_send_to(fd, aw, r); },
                [&] { return add_send_to(controller); });
            break;
        }
        case FILEWATCH: {
            auto* aw = static_cast<FileWatchAwaitable*>(base);
            complete_pollable_op(
                aw, FILEWATCH, kReadFailed,
                [&](int& r) { return try_immediate_file_watch(fd, aw, r); },
                [&] { return add_file_watch(controller); });
            break;
        }
        case SENDFILE: {
            auto* aw = static_cast<SendFileAwaitable*>(base);
            io_uring_cqe cqe = make_synth_cqe(ev.ok() ? 0 : ev.value);
            const bool more = (ev.flags & poller::kEventMore) != 0;
            if (aw->handle_complete(&cqe, controller->m_handle)) {
                if (more) (void)m_poller.unwatch(fd, poller::kPollWrite);
                controller->remove_awaitable(SENDFILE);
                complete_and_wake(aw);
            } else if (!more) {
                if (const int ret = add_send_file(controller); ret < 0) {
                    aw->m_result = std::unexpected(IOError(kSendFailed, static_cast<uint32_t>(-ret)));
                    controller->remove_awaitable(SENDFILE);
                    complete_and_wake(aw);
                }
            }
            break;
        }
        case SEQUENCE: {
            auto* seq = static_cast<SequenceAwaitableBase*>(base);
            const auto event_type = seq->active_event_type();
            controller->m_awaitable[slot] = nullptr;
            controller->m_slot_req_tokens[slot] = {};

            SequenceProgress progress = SequenceProgress::kNeedWait;
            if (event_type == RECV || event_type == READV || event_type == SEND ||
                event_type == WRITEV || event_type == RECVFROM || event_type == SENDTO ||
                event_type == FILEWATCH) {
                auto* task = seq->front();
                io_uring_cqe ready_cqe{};
                const bool delivered = task != nullptr && resolve_poll([&](int& r) {
                    switch (event_type) {
                        case RECV:      return try_immediate_recv(fd, static_cast<RecvIOContext*>(task->context), r);
                        case READV:     return try_immediate_readv(fd, static_cast<ReadvIOContext*>(task->context), r);
                        case SEND:      return try_immediate_send(fd, static_cast<SendIOContext*>(task->context), r);
                        case WRITEV:    return try_immediate_writev(fd, static_cast<WritevIOContext*>(task->context), r);
                        case RECVFROM:  return try_immediate_recv_from(fd, static_cast<RecvFromIOContext*>(task->context), r);
                        case SENDTO:    return try_immediate_send_to(fd, static_cast<SendToIOContext*>(task->context), r);
                        case FILEWATCH: return try_immediate_file_watch(fd, static_cast<FileWatchIOContext*>(task->context), r);
                        default:        return false;
                    }
                }, ready_cqe);
                if (delivered && event_type == SEND && !poll_mode &&
                    (ev.error_code == poller::PollErrorCode::kAgain ||
                     ev.error_code == poller::PollErrorCode::kInterrupted)) {
                    task->context->m_optimistic_tried = true;
                } else if (delivered) {
                    progress = seq->on_active_event(&ready_cqe, controller->m_handle);
                }
            } else {
                io_uring_cqe cqe = make_synth_cqe(ev.value);
                progress = seq->on_active_event(&cqe, controller->m_handle);
            }
            if (progress == SequenceProgress::kCompleted) {
                Waker waker = std::move(seq->m_waker);
                seq->on_completed();
                waker.wake_up();
            } else if (const int ret = add_sequence(controller); ret < 0) {
                const uint32_t sys = static_cast<uint32_t>(-ret);
                detail::store_backend_error(m_last_error_code, kNotReady, sys);
                if (!seq->m_error.has_value()) seq->m_error = IOError(kNotReady, sys);
                Waker waker = std::move(seq->m_waker);
                seq->on_completed();
                waker.wake_up();
            }
            break;
        }
        default:
            break;
    }
}

#endif

}  // namespace galay::kernel
