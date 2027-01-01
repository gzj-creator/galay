/**
 * @file uring_reactor.cc
 * @brief Linux io_uring reactor 实现
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 使用 Linux io_uring 实现 IO 事件注册、multishot accept/recv/recvmsg
 * （配合 provided buffer ring）、send_zc 门控、sequence SQE 提交和 CQE 处理。
 */

#include "uring_reactor.h"

#ifdef USE_IOURING

#include "awaitable.h"
#include "../common/log_macro.h"

#include <fcntl.h>
#include <sys/eventfd.h>
#include <sys/poll.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <bit>
#include <charconv>
#include <cerrno>
#include <cstring>
#include <expected>
#include <memory>
#include <string_view>
#include <thread>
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

inline auto wake_user_data() -> void* {
    return reinterpret_cast<void*>(static_cast<intptr_t>(-1));
}

inline int wait_for_io_uring_completion(struct io_uring* ring,
                                    struct io_uring_cqe** cqe,
                                    struct __kernel_timespec* timeout,
                                    uint64_t& submit_epoch) {
    if (io_uring_sq_ready(ring) == 0) {
        return io_uring_wait_cqe_timeout(ring, cqe, timeout);
    }

    ++submit_epoch;
    const int ret = io_uring_submit_and_wait_timeout(ring, cqe, 1, timeout, nullptr);
    if (ret == -EBUSY) {
        return io_uring_wait_cqe_timeout(ring, cqe, timeout);
    }
    return ret;
}

inline auto negative_ret_or_errno(int ret) -> uint32_t {
    return (ret < 0 && ret != -1)
        ? static_cast<uint32_t>(-ret)
        : static_cast<uint32_t>(errno);
}

inline auto system_code_from_error(const IOError& error) -> uint32_t {
    return static_cast<uint32_t>(error.code() >> 32);
}

inline auto io_error_code_from_error(const IOError& error) -> IOErrorCode {
    return static_cast<IOErrorCode>(error.code() & 0xffffffffu);
}

template <typename Awaitable>
requires requires(Awaitable& awaitable) {
    { awaitable.cancel_bound_timeout_timer() } noexcept;
    { awaitable.m_waker.wake_up() } noexcept;
}
inline void complete_and_wake(Awaitable* awaitable) noexcept
{
    awaitable->cancel_bound_timeout_timer();
    awaitable->m_waker.wake_up();
}

inline bool resolve_sequence_slot(IOEventType type, IOController::Index& slot) {
    if (detail::sequence_event_uses_slot(type, IOController::READ)) {
        slot = IOController::READ;
        return true;
    }
    if (detail::sequence_event_uses_slot(type, IOController::WRITE)) {
        slot = IOController::WRITE;
        return true;
    }
    return false;
}

#if GALAY_HAS_IO_URING_RECVMSG_MULTISHOT
inline bool kernel_at_least(unsigned required_major, unsigned required_minor) noexcept
{
    utsname info{};
    if (::uname(&info) != 0) {
        return false;
    }

    const std::string_view release(info.release);
    const size_t major_end = release.find('.');
    if (major_end == std::string_view::npos) {
        return false;
    }
    const size_t minor_end = release.find('.', major_end + 1);
    const size_t minor_length = (minor_end == std::string_view::npos ? release.size() : minor_end) -
                                (major_end + 1);

    unsigned major = 0;
    unsigned minor = 0;
    const auto major_result = std::from_chars(release.data(), release.data() + major_end, major);
    const auto minor_result = std::from_chars(release.data() + major_end + 1,
                                              release.data() + major_end + 1 + minor_length,
                                              minor);
    if (major_result.ec != std::errc{} || minor_result.ec != std::errc{}) {
        return false;
    }
    return major > required_major ||
           (major == required_major && minor >= required_minor);
}
#endif

struct HandleRecycleGuard {
    SqeRequestHandle* handle = nullptr;

    ~HandleRecycleGuard() {
        if (handle != nullptr) {
            handle->recycle();
        }
    }
};

struct RecvBufferPool {
    static constexpr uint32_t kRemoteEnd = UINT32_MAX;
    static constexpr uint32_t kRemoteClosed = UINT32_MAX - 1u;

    RecvBufferPool(struct io_uring* target_ring,
                   uint16_t entries,
                   uint16_t bgid,
                   size_t buf_size)
        : ring(target_ring)
        , owner_tag(detail::current_sqe_arena_tag())
        , ring_entries(entries)
        , buffer_group(bgid)
        , buffer_size(buf_size)
        , mask(io_uring_buf_ring_mask(entries)) {
    }

    std::expected<void, IOError> initialize() {
        owner_tag = detail::current_sqe_arena_tag();
        int ret = 0;
        buf_ring = io_uring_setup_buf_ring(ring, ring_entries, buffer_group, 0, &ret);
        if (buf_ring == nullptr || ret < 0) {
            const uint32_t system_code = ret < 0
                ? static_cast<uint32_t>(-ret)
                : static_cast<uint32_t>(errno);
            return std::unexpected(IOError(kOpenFailed, system_code));
        }

        io_uring_buf_ring_init(buf_ring);
        slab = std::unique_ptr<char[]>(new (std::nothrow) char[static_cast<size_t>(ring_entries) * buffer_size]);
        remote_next = std::unique_ptr<uint32_t[]>(new (std::nothrow) uint32_t[ring_entries]);
        if (!slab || !remote_next) {
            slab.reset();
            remote_next.reset();
            const int free_ret = io_uring_free_buf_ring(ring, buf_ring, ring_entries, buffer_group);
            if (free_ret < 0) {
                GALAY_KERNEL_LOG_WARN("[uring] [buf_ring]",
                                      "io_uring_free_buf_ring failed ret={}", free_ret);
            }
            buf_ring = nullptr;
            return std::unexpected(IOError(kOpenFailed, ENOMEM));
        }
        for (uint16_t bid = 0; bid < ring_entries; ++bid) {
            remote_next[bid] = kRemoteEnd;
            io_uring_buf_ring_add(buf_ring,
                                  slab.get() + static_cast<size_t>(bid) * buffer_size,
                                  static_cast<unsigned>(buffer_size),
                                  bid,
                                  mask,
                                  bid);
        }
        remote_head.store(kRemoteEnd, std::memory_order_relaxed);
        io_uring_buf_ring_advance(buf_ring, ring_entries);
        return {};
    }

    ~RecvBufferPool() = default;

    char* data(uint16_t bid) const noexcept {
        if (!slab || bid >= ring_entries) {
            return nullptr;
        }
        return slab.get() + static_cast<size_t>(bid) * buffer_size;
    }

    void recycle_local(uint16_t bid) noexcept {
        if (!active.load(std::memory_order_relaxed) || buf_ring == nullptr || !slab || bid >= ring_entries) {
            return;
        }
        io_uring_buf_ring_add(buf_ring,
                              slab.get() + static_cast<size_t>(bid) * buffer_size,
                              static_cast<unsigned>(buffer_size),
                              bid,
                              mask,
                              pending_advance++);
        if (pending_advance >= 64) {
            io_uring_buf_ring_advance(buf_ring, pending_advance);
            pending_advance = 0;
        }
    }

    void recycle(uint16_t bid) noexcept {
        if (bid >= ring_entries || !active.load(std::memory_order_acquire)) {
            return;
        }
        if (detail::current_sqe_arena_tag() == owner_tag) {
            recycle_local(bid);
            return;
        }
        if (!remote_next) {
            return;
        }
        uint32_t head = remote_head.load(std::memory_order_relaxed);
        do {
            if (head == kRemoteClosed) {
                return;
            }
            remote_next[bid] = head;
        } while (!remote_head.compare_exchange_weak(
            head,
            static_cast<uint32_t>(bid),
            std::memory_order_release,
            std::memory_order_relaxed));
    }

    void drain_remote_recycles() noexcept {
        if (!remote_next) {
            return;
        }
        uint32_t cur = remote_head.load(std::memory_order_relaxed);
        if (cur == kRemoteEnd || cur == kRemoteClosed) {
            return;
        }
        cur = remote_head.exchange(kRemoteEnd, std::memory_order_acq_rel);
        if (cur == kRemoteClosed) {
            remote_head.store(kRemoteClosed, std::memory_order_release);
            return;
        }
        while (cur != kRemoteEnd && cur != kRemoteClosed) {
            const uint32_t next = remote_next[cur];
            remote_next[cur] = kRemoteEnd;
            recycle_local(static_cast<uint16_t>(cur));
            cur = next;
        }
    }

    void flush() noexcept {
        if (!active.load(std::memory_order_relaxed) || buf_ring == nullptr) {
            return;
        }
        drain_remote_recycles();
        if (pending_advance > 0) {
            io_uring_buf_ring_advance(buf_ring, pending_advance);
            pending_advance = 0;
        }
    }

    void shutdown(std::atomic<uint64_t>& last_error_code) noexcept {
        active.store(false, std::memory_order_release);
        remote_head.store(kRemoteClosed, std::memory_order_release);
        pending_advance = 0;
        if (buf_ring != nullptr) {
            const int free_ret = io_uring_free_buf_ring(ring, buf_ring, ring_entries, buffer_group);
            if (free_ret < 0) {
                detail::store_backend_error(last_error_code, kNotReady, static_cast<uint32_t>(-free_ret));
                GALAY_KERNEL_LOG_WARN("[uring] [buf_ring]",
                                      "io_uring_free_buf_ring failed ret={}", free_ret);
            }
            buf_ring = nullptr;
        }
        ring = nullptr;
    }

    struct io_uring* ring = nullptr;
    struct io_uring_buf_ring* buf_ring = nullptr;
    uint64_t owner_tag = 0;
    uint16_t ring_entries = 0;
    uint16_t buffer_group = 0;
    size_t buffer_size = 0;
    int mask = 0;
    int pending_advance = 0;
    std::atomic<bool> active{true};
    std::atomic<uint32_t> remote_head{kRemoteEnd};
    std::unique_ptr<char[]> slab;
    std::unique_ptr<uint32_t[]> remote_next;
};

inline void flush_recv_buffer_pool(const std::shared_ptr<void>& owner) noexcept {
    if (owner) {
        static_cast<RecvBufferPool*>(owner.get())->flush();
    }
}

inline void recycle_recv_buffer(const std::shared_ptr<void>& owner, uint16_t bid) noexcept {
    if (!owner) {
        return;
    }
    static_cast<RecvBufferPool*>(owner.get())->recycle(bid);
}

inline auto recv_buffer_pool(const std::shared_ptr<void>& owner) -> RecvBufferPool* {
    return static_cast<RecvBufferPool*>(owner.get());
}

inline auto cqe_buffer_id(const struct io_uring_cqe* cqe) -> uint16_t {
    return static_cast<uint16_t>(cqe->flags >> IORING_CQE_BUFFER_SHIFT);
}

inline void attach_one_shot_request(struct io_uring_sqe* sqe,
                                    SqeRequestHandle* handle,
                                    uint64_t submit_epoch) noexcept {
    if (handle != nullptr) {
        handle->sqe_ptr = sqe;
        handle->submit_epoch = submit_epoch;
        if (handle->state != nullptr) {
            handle->state->in_flight_request = handle;
        }
    }
    io_uring_sqe_set_data(sqe, handle);
}

inline void prep_poll_one_shot_sqe(struct io_uring_sqe* sqe,
                                   int fd,
                                   unsigned poll_mask,
                                   SqeRequestHandle* handle) noexcept {
    io_uring_prep_poll_add(sqe, fd, poll_mask);
    if (handle != nullptr) {
        handle->poll_mode = true;
    }
}

inline int ready_result_to_cqe_res(const std::expected<size_t, IOError>& result) noexcept {
    if (result.has_value()) {
        return static_cast<int>(result.value());
    }
    if (IOError::contains(result.error().code(), kDisconnectError)) {
        return 0;
    }
    const uint32_t sys = system_code_from_error(result.error());
    return -static_cast<int>(sys != 0 ? sys : EIO);
}

inline bool consume_ready_for_sequence(IOController* controller,
                                       IOEventType type,
                                       IOContextBase* ctx,
                                       int& cqe_res) noexcept {
    std::expected<size_t, IOError> result;
    if (type == RECV) {
        auto* recv_ctx = static_cast<RecvIOContext*>(ctx);
        if (!controller->try_consume_ready_recv(recv_ctx->m_buffer, recv_ctx->m_length, result)) {
            return false;
        }
        cqe_res = ready_result_to_cqe_res(result);
        return true;
    }
    if (type == READV) {
        auto* readv_ctx = static_cast<ReadvIOContext*>(ctx);
        if (!controller->try_consume_ready_readv(
                readv_ctx->m_iovecs.data(), readv_ctx->m_iovecs.size(), result)) {
            return false;
        }
        cqe_res = ready_result_to_cqe_res(result);
        return true;
    }
    return false;
}

inline bool is_fd_nonblocking(int fd) noexcept {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    return flags >= 0 && (flags & O_NONBLOCK) != 0;
}

inline bool pop_next_cqe(struct io_uring* ring, struct io_uring_cqe& out_cqe) noexcept {
    unsigned head;
    struct io_uring_cqe* cqe = nullptr;
    io_uring_for_each_cqe(ring, head, cqe) {
        // Completion callbacks may drain the same ring recursively.
        out_cqe = *cqe;
        io_uring_cqe_seen(ring, cqe);
        return true;
    }
    return false;
}

inline bool try_immediate_recv(int fd, RecvIOContext* ctx, int& res) {
    if (ctx == nullptr) {
        res = -EINVAL;
        return true;
    }
    ssize_t count = ::recv(fd, ctx->m_buffer, ctx->m_length, MSG_DONTWAIT);
    if (count < 0 && errno == ENOTSOCK) {
        if (!is_fd_nonblocking(fd)) {
            res = -ENOTSOCK;
            return true;
        }
        count = ::read(fd, ctx->m_buffer, ctx->m_length);
    }
    if (count >= 0) {
        res = static_cast<int>(count);
        return true;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        return false;
    }
    res = -errno;
    return true;
}

inline bool try_immediate_readv(int fd, ReadvIOContext* ctx, int& res) {
    if (ctx == nullptr || ctx->m_iovecs.empty()) {
        res = 0;
        return true;
    }

    ssize_t n = 0;
    if (ctx->m_iovecs.size() == 1) {
        const auto& iov = ctx->m_iovecs[0];
        n = ::recv(fd, iov.iov_base, iov.iov_len, MSG_DONTWAIT);
        if (n < 0 && errno == ENOTSOCK) {
            if (!is_fd_nonblocking(fd)) {
                res = -ENOTSOCK;
                return true;
            }
            n = ::read(fd, iov.iov_base, iov.iov_len);
        }
    } else {
        msghdr msg = ctx->m_msg;
        n = ::recvmsg(fd, &msg, MSG_DONTWAIT);
        if (n < 0 && errno == ENOTSOCK) {
            if (!is_fd_nonblocking(fd)) {
                res = -ENOTSOCK;
                return true;
            }
            n = ::readv(fd,
                        ctx->m_iovecs.data(),
                        static_cast<int>(ctx->m_iovecs.size()));
        }
    }

    if (n >= 0) {
        res = static_cast<int>(n);
        return true;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        return false;
    }
    res = -errno;
    return true;
}

inline bool try_immediate_send(int fd, SendIOContext* ctx, int& res) {
    if (ctx == nullptr) {
        res = -EINVAL;
        return true;
    }
    ssize_t count = ::send(fd, ctx->m_buffer, ctx->m_length, kSendNoSignalFlag | MSG_DONTWAIT);
    if (count < 0 && errno == ENOTSOCK) {
        if (!is_fd_nonblocking(fd)) {
            res = -ENOTSOCK;
            return true;
        }
        count = ::write(fd, ctx->m_buffer, ctx->m_length);
    }
    if (count >= 0) {
        res = static_cast<int>(count);
        return true;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        return false;
    }
    res = -errno;
    return true;
}

inline bool try_immediate_writev(int fd, WritevIOContext* ctx, int& res) {
    if (ctx == nullptr || ctx->m_iovecs.empty()) {
        res = 0;
        return true;
    }

    ssize_t n = 0;
    if (ctx->m_iovecs.size() == 1) {
        const auto& iov = ctx->m_iovecs[0];
        n = ::send(fd, iov.iov_base, iov.iov_len, kSendNoSignalFlag | MSG_DONTWAIT);
        if (n < 0 && errno == ENOTSOCK) {
            if (!is_fd_nonblocking(fd)) {
                res = -ENOTSOCK;
                return true;
            }
            n = ::write(fd, iov.iov_base, iov.iov_len);
        }
    } else {
        msghdr msg = ctx->m_msg;
        n = ::sendmsg(fd, &msg, kSendNoSignalFlag | MSG_DONTWAIT);
        if (n < 0 && errno == ENOTSOCK) {
            if (!is_fd_nonblocking(fd)) {
                res = -ENOTSOCK;
                return true;
            }
            n = ::writev(fd,
                         ctx->m_iovecs.data(),
                         static_cast<int>(ctx->m_iovecs.size()));
        }
    }

    if (n >= 0) {
        res = static_cast<int>(n);
        return true;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        return false;
    }
    res = -errno;
    return true;
}

inline bool try_immediate_recv_from(int fd, RecvFromIOContext* ctx, int& res) {
    if (ctx == nullptr) {
        res = -EINVAL;
        return true;
    }
    std::memset(&ctx->m_addr, 0, sizeof(ctx->m_addr));
    socklen_t addr_len = sizeof(ctx->m_addr);
    const ssize_t n = ::recvfrom(fd,
                                 ctx->m_buffer,
                                 ctx->m_length,
                                 MSG_DONTWAIT,
                                 reinterpret_cast<sockaddr*>(&ctx->m_addr),
                                 &addr_len);
    if (n >= 0) {
        res = static_cast<int>(n);
        return true;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        return false;
    }
    res = -errno;
    return true;
}

inline bool try_immediate_send_to(int fd, SendToIOContext* ctx, int& res) {
    if (ctx == nullptr) {
        res = -EINVAL;
        return true;
    }
    const ssize_t n = ::sendto(fd,
                               ctx->m_buffer,
                               ctx->m_length,
                               kSendNoSignalFlag | MSG_DONTWAIT,
                               ctx->m_to.sock_addr(),
                               *ctx->m_to.addr_len());
    if (n >= 0) {
        res = static_cast<int>(n);
        return true;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        return false;
    }
    res = -errno;
    return true;
}

inline bool try_immediate_file_watch(int fd, FileWatchIOContext* ctx, int& res) {
    if (ctx == nullptr) {
        res = -EINVAL;
        return true;
    }
    const ssize_t n = ::read(fd, ctx->m_buffer, ctx->m_buffer_size);
    if (n >= 0) {
        res = static_cast<int>(n);
        return true;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        return false;
    }
    res = -errno;
    return true;
}

template <typename Fn>
inline bool resolve_poll_cqe(const SqeRequestHandle* handle,
                             const struct io_uring_cqe* cqe,
                             Fn&& try_fn,
                             struct io_uring_cqe& out_cqe) {
    out_cqe = *cqe;
    out_cqe.flags = 0;
    if (handle == nullptr || !handle->poll_mode || cqe->res < 0) {
        return true;
    }
    int immediate_res = 0;
    if (!try_fn(immediate_res)) {
        return false;
    }
    out_cqe.res = immediate_res;
    return true;
}

}  // namespace

IOUringReactor::IOUringReactor(int queue_depth, std::atomic<uint64_t>& last_error_code)
    : m_queue_depth(queue_depth)
    , m_last_error_code(last_error_code) {}

std::expected<void, IOError> IOUringReactor::start()
{
    m_accept_stopping = false;
    // SINGLE_ISSUER 环与创建它的内核线程绑定；stop() 后再 start() 会在新线程运行，
    // 必须销毁旧环并重建，避免 io_uring_submit_and_wait_timeout 持续返回 -EEXIST。
    if (m_ring_initialized || m_event_fd != -1) {
        teardown_ring();
    }

    m_event_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (m_event_fd == -1) {
        detail::store_backend_error(m_last_error_code, kOpenFailed, static_cast<uint32_t>(errno));
        return std::unexpected(IOError(kOpenFailed, static_cast<uint32_t>(errno)));
    }

    // 优先使用 Linux 6.1+ SINGLE_ISSUER | COOP_TASKRUN | DEFER_TASKRUN（零额外 SQPOLL 线程、
    // 零 IPI、任务工作延迟到 poll 时批量执行）；旧内核按能力优雅降级。
    struct io_uring_params params;
    int init_result = -EINVAL;
    // 关闭文件描述符时需要同时预留撤销和关闭两个 SQE。
    const int queue_depth = m_queue_depth == 1 ? 2 : m_queue_depth;
    const unsigned flag_candidates[] = {
#if defined(IORING_SETUP_SINGLE_ISSUER) && defined(IORING_SETUP_DEFER_TASKRUN)
        // poll(0) checks IORING_SQ_TASKRUN when no new submissions are pending.
        IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_COOP_TASKRUN |
            IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_TASKRUN_FLAG,
#endif
#if defined(IORING_SETUP_SINGLE_ISSUER)
        IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_COOP_TASKRUN,
#endif
        IORING_SETUP_COOP_TASKRUN,
        0u,
    };
    for (unsigned flags : flag_candidates) {
        std::memset(&params, 0, sizeof(params));
        params.flags = flags;
        init_result = io_uring_queue_init_params(queue_depth, &m_ring, &params);
        if (init_result >= 0) {
            break;
        }
    }
    if (init_result < 0) {
        const uint32_t system_code = static_cast<uint32_t>(-init_result);
        close(m_event_fd);
        m_event_fd = -1;
        detail::store_backend_error(m_last_error_code, kOpenFailed, system_code);
        return std::unexpected(IOError(kOpenFailed, system_code));
    }
    m_ring_initialized = true;
    const int reg_ret = io_uring_register_ring_fd(&m_ring);
    if (reg_ret < 0 && reg_ret != -EEXIST && reg_ret != -EINVAL &&
        reg_ret != -ENOSYS && reg_ret != -ENFILE) {
        GALAY_KERNEL_LOG_DEBUG("[uring] [ring_fd]",
                               "io_uring_register_ring_fd skipped ret={}", reg_ret);
    }

    auto recv_pool = std::make_shared<RecvBufferPool>(&m_ring,
                                                      kRecvBufferCount,
                                                      kRecvBufferGroup,
                                                      kRecvBufferSize);
    auto recv_pool_ready = recv_pool->initialize();
    if (!recv_pool_ready) {
        const auto error = recv_pool_ready.error();
        detail::store_backend_error(
            m_last_error_code,
            io_error_code_from_error(error),
            system_code_from_error(error));
        io_uring_queue_exit(&m_ring);
        m_ring_initialized = false;
        close(m_event_fd);
        m_event_fd = -1;
        return std::unexpected(error);
    }
    m_recv_buffer_pool = std::static_pointer_cast<void>(std::move(recv_pool));

    [[maybe_unused]] bool recvmsg_opcode_supported = false;
    if (io_uring_probe* probe = io_uring_get_probe_ring(&m_ring); probe != nullptr) {
        m_send_zc_supported = io_uring_opcode_supported(probe, IORING_OP_SEND_ZC) != 0;
        recvmsg_opcode_supported = io_uring_opcode_supported(probe, IORING_OP_RECVMSG) != 0;
        io_uring_free_probe(probe);
    }

#if GALAY_HAS_IO_URING_RECVMSG_MULTISHOT
    m_recvmsg_multishot_supported = recvmsg_opcode_supported && kernel_at_least(6, 0);
#endif
    return {};
}

void IOUringReactor::teardown_ring() noexcept {
    if (m_recvfrom_buffer_pool) {
        recv_buffer_pool(m_recvfrom_buffer_pool)->shutdown(m_last_error_code);
    }
    if (m_recv_buffer_pool) {
        recv_buffer_pool(m_recv_buffer_pool)->shutdown(m_last_error_code);
    }
    if (m_ring_initialized) {
        io_uring_queue_exit(&m_ring);
        m_ring_initialized = false;
    }
    m_recvfrom_buffer_pool.reset();
    m_recv_buffer_pool.reset();
    // No CQE can be delivered after queue_exit(), so break all arena self-cycles
    // across both persistent and in-flight one-shot SqeRequestHandles in O(1) each.
    for (auto& entry : m_accept_registrations) {
        auto& registration = entry.second;
        if (registration.handle != nullptr && registration.handle->arena) {
            registration.handle->recycle();
        }
    }
    m_accept_registrations.clear();
    for (auto& weak_arena : m_tracked_arenas) {
        if (auto arena = weak_arena.lock()) {
            if (auto* ctrl = arena->state()->owner.load(std::memory_order_acquire); ctrl != nullptr) {
                ctrl->m_uring_multishot_scheduler = nullptr;
                ctrl->m_accept_multishot_armed = false;
                ctrl->m_buffer_recv_handle = nullptr;
                ctrl->m_recvfrom_multishot_armed = false;
            }
            arena->recycle_all_handles_on_teardown();
        }
    }
    m_tracked_arenas.clear();
    if (m_event_fd != -1) {
        if (::close(m_event_fd) < 0) {
            detail::store_backend_error(
                m_last_error_code, kNotReady, static_cast<uint32_t>(errno));
        }
        m_event_fd = -1;
    }
    m_wake_read_armed = false;
    m_send_zc_supported = false;
    m_recvmsg_multishot_supported = false;
    m_recvmsg_multishot_confirmed = false;
}

IOUringReactor::~IOUringReactor() {
    teardown_ring();
}

void IOUringReactor::notify() {
    uint64_t val = 1;
    if (write(m_event_fd, &val, sizeof(val)) < 0) {
        detail::store_backend_error(
            m_last_error_code, kNotReady, static_cast<uint32_t>(errno));
    }
}

GHandle IOUringReactor::get_handle() const {
    return {m_event_fd};
}

int IOUringReactor::submit_ring() noexcept {
    flush_recv_buffer_pool(m_recv_buffer_pool);
    flush_recv_buffer_pool(m_recvfrom_buffer_pool);
    ++m_submit_epoch;
    return io_uring_submit(&m_ring);
}

SqeRequestHandle* IOUringReactor::make_tracked_request(IOController* controller,
                                                       IOController::Index slot) {
    if (controller == nullptr) {
        return nullptr;
    }
    auto* handle = controller->make_sqe_request(slot);
    if (handle != nullptr && handle->arena && !handle->arena->reactor_tracked()) [[unlikely]] {
        handle->arena->mark_reactor_tracked(true);
        if (m_tracked_arenas.size() >= 1024 &&
            m_tracked_arenas.size() == m_tracked_arenas.capacity()) {
            std::erase_if(m_tracked_arenas, [](const std::weak_ptr<SqeHandleArena>& w) {
                return w.expired();
            });
        }
        m_tracked_arenas.emplace_back(handle->arena);
    }
    return handle;
}

struct io_uring_sqe* IOUringReactor::acquire_sqe() noexcept {
    if (struct io_uring_sqe* sqe = io_uring_get_sqe(&m_ring); sqe != nullptr) {
        return sqe;
    }
    if (submit_ring() < 0) {
        return nullptr;
    }
    return io_uring_get_sqe(&m_ring);
}

bool IOUringReactor::should_use_send_zc(size_t length) const noexcept {
    return m_send_zc_supported && length >= kSendZcThreshold;
}

void IOUringReactor::prepare_send_sqe(struct io_uring_sqe* sqe,
                                    SqeRequestHandle* handle,
                                    int fd,
                                    const void* buffer,
                                    size_t length,
                                    int flags,
                                    bool buffer_owned) {
    if (handle != nullptr) {
        handle->notify_expected = false;
        handle->notify_received = false;
        handle->result_completed = false;
    }

    const int send_flags = flags | kSendNoSignalFlag;
    if (buffer_owned && should_use_send_zc(length)) {
        io_uring_prep_send_zc(sqe,
                              fd,
                              buffer,
                              length,
                              send_flags,
                              IORING_SEND_ZC_REPORT_USAGE);
        if (handle != nullptr) {
            handle->notify_expected = true;
        }
        return;
    }

    io_uring_prep_send(sqe, fd, buffer, length, send_flags);
}

bool IOUringReactor::submit_accept(AcceptAwaitable& awaitable, Waker&& waker) {
    auto* controller = awaitable.m_controller;
    const bool valid = controller && controller->m_handle != GHandle::invalid();
    const OperationKey key{valid ? static_cast<uint32_t>(controller->m_handle.fd) : 0,
                           m_next_accept_generation};
    // emplace 返回内部可写别名；这里只构造存储，不向 adapter 暴露该别名。
    awaitable.m_operation.emplace(key, std::move(waker));
    const auto fail = [&](IOError error) {
        if (awaitable.select_error(CompletionReason::kBackendError, error)) {
            const auto resume = detach_accept(awaitable); // 同步继续，不调用恢复回调。
            if (!resume) { detail::store_backend_error(m_last_error_code, kNotReady, EINVAL); }
        }
        return false;
    };
    if (!valid || m_accept_stopping) { return fail(IOError(kClosed, 0)); }
    if (!m_ring_initialized) { return fail(IOError(kNotReady, EBADF)); }
    if (m_next_accept_generation == 0) { return fail(IOError(kNotReady, EOVERFLOW)); }
    ++m_next_accept_generation; // 耗尽后拒绝新 key；不改变持久 SQE 的 generation。
    if (controller->m_awaitable[IOController::READ] ||
        controller->m_sequence_owner[IOController::READ]) {
        return fail(IOError(kNotReady, EBUSY));
    }
    if (!awaitable.m_operation->mark_submitted()) { return fail(IOError(kNotReady, EINVAL)); }
    const auto retained = awaitable.m_operation->add_physical_reference();
    if (!retained) { return fail(IOError(kNotReady, EOVERFLOW)); }
    awaitable.m_sqe_type = ACCEPT;
    if (!controller->fill_awaitable(ACCEPT, &awaitable)) { return fail(IOError(kNotReady, EINVAL)); }
    awaitable.m_registration_state = controller->ensure_sqe_state(IOController::READ);
    if (awaitable.m_registration_state == nullptr) { return fail(IOError(kNotReady, ENOMEM)); }
    const int result = add_accept(controller);
    if (result < 0) { return fail(IOError(kAcceptFailed, negative_ret_or_errno(result))); }
    if (result == kImmediateReady) {
        // FIX: 同步完成路径必须立即释放 physical reference
        const auto release_result = awaitable.m_operation->release_physical_reference();
        if (!release_result) {
            detail::store_backend_error(m_last_error_code, kNotReady,
                                       static_cast<uint32_t>(OperationError::kNoPhysicalReference));
            return fail(IOError(kNotReady, EAGAIN));
        }
        const auto resume = detach_accept(awaitable);
        if (!resume) { detail::store_backend_error(m_last_error_code, kNotReady, EINVAL); }
        return false;
    }
    if (awaitable.m_timer) {
        const auto retained_timer = awaitable.m_operation->add_physical_reference();
        if (!retained_timer) { return fail(IOError(kNotReady, EOVERFLOW)); }
        awaitable.m_timer_attached = true;
        awaitable.m_timer->bind(&awaitable, [](void* value) noexcept {
            static_cast<AcceptAwaitable*>(value)->timeout_on_owner();
        });
        // 时间轮 push 可同步到期；此时只允许 await_suspend 返回 false，不能内联恢复。
        awaitable.m_submitting = true;
        const bool added = awaitable.m_scheduler->add_timer(awaitable.m_timer);
        awaitable.m_submitting = false;
        if (awaitable.m_operation->state().completion_reason()) { return false; }
        if (!added) { return fail(IOError(kNotReady, ENOMEM)); }
    }
    return true;
}

std::expected<ResumeCapability, OperationError>
IOUringReactor::detach_accept(AcceptAwaitable& awaitable) {
    auto* controller = awaitable.m_registration_state
        ? awaitable.m_registration_state->owner.load(std::memory_order_acquire)
        : awaitable.m_controller;
    if (controller && controller->m_awaitable[IOController::READ] == &awaitable) {
        // 只解除当前 frame 的入口。持久 SQE 无 frame 指针，后续 fd 仍归资源缓存。
        controller->remove_awaitable(ACCEPT);
    }
    return awaitable.detach();
}

void IOUringReactor::timeout_accept(AcceptAwaitable& awaitable) {
    if (!awaitable.select_error(CompletionReason::kTimedOut, IOError(kTimeout, 0))) { return; }
    const bool submitting = awaitable.m_submitting;
    auto resume = detach_accept(awaitable);
    if (!resume) {
        detail::store_backend_error(m_last_error_code, kNotReady, EINVAL);
        return;
    }
    if (!submitting) { std::move(*resume).resume(); }
}

int IOUringReactor::add_accept(IOController* controller) {
    auto* awaitable = controller->get_awaitable<AcceptAwaitable>();
    if (awaitable == nullptr) { return -EINVAL; }
    if (const auto accepted = controller->take_accepted_handle()) {
        if (awaitable->select_ready(*accepted)) { return kImmediateReady; }
        return -EINVAL; // 已有 winner 不应再次发布同一个 awaiter。
    }
    if (controller->m_accept_multishot_armed) { return 0; }
    return submit_multishot_accept(controller);
}

int IOUringReactor::submit_multishot_accept(IOController* controller) {
    if (controller == nullptr || controller->m_handle == GHandle::invalid()) {
        return -EINVAL;
    }

    // 每次重新挂载 multishot 请求都切换一次 request epoch，
    // 让旧 request 的晚到 CQE 无法误命中新 handle。
    controller->advance_sqe_generation(IOController::READ);
    auto* handle = make_tracked_request(controller, IOController::READ);
    if (handle == nullptr) {
        return -ENOMEM;
    }

    // Keep raw io_uring_get_sqe here so SQ exhaustion surfaces -EAGAIN
    // synchronously to submit_accept()/terminal rearm without mid-batch flushing.
    struct io_uring_sqe* sqe = io_uring_get_sqe(&m_ring);
    if (!sqe) {
        handle->recycle();
        return -EAGAIN;
    }

    auto* state = controller->m_sqe_state[IOController::READ];
    if (state != nullptr) {
        // PERF: O(1) 查找和插入，使用 unordered_map
        auto& registration = m_accept_registrations[state];
        registration.arena = controller->m_sqe_handle_pool[IOController::READ];
        registration.state = state;
        registration.handle = handle;
    }

    io_uring_prep_multishot_accept(sqe,
                                   controller->m_handle.fd,
                                   nullptr,
                                   nullptr,
                                   SOCK_NONBLOCK | SOCK_CLOEXEC);
    io_uring_sqe_set_data(sqe, handle);
    handle->sqe_ptr = sqe;
    handle->submit_epoch = m_submit_epoch;
    handle->multishot_type = ACCEPT;
    handle->persistent = true;
    controller->m_accept_multishot_handle = handle;
    controller->m_uring_multishot_scheduler = detail::current_scheduler();
    controller->m_accept_multishot_armed = true;
    return 0;
}

void IOUringReactor::stop_accepts() {
    m_accept_stopping = true;
    std::vector<ResumeCapability> accept_resumes;
    accept_resumes.reserve(m_accept_registrations.size());
    std::vector<Waker> non_accept_wakers;
    // 先全量解绑并清空登记表，再统一执行恢复，避免内联回调销毁同 reactor 上尚未遍历的其他监听器。
    for (auto& [state_key, registration] : m_accept_registrations) {
        auto* state = registration.state;
        if (state == nullptr) {
            continue;
        }
        auto* controller = state->owner.load(std::memory_order_acquire);
        if (controller == nullptr ||
            (static_cast<uint32_t>(controller->m_type) & ACCEPT) == 0) {
            continue;
        }
        // close_controller_detached() is the owner-side logical completion boundary. It
        // invalidates generation before waking the task; late accept CQEs
        // close undelivered fds and retain the handle until terminal. Ring
        // cancellation/drain remain a separate physical-shutdown gate.
        const int closed = close_controller_detached(controller, accept_resumes, non_accept_wakers);
        if (closed < 0) {
            detail::store_backend_error(m_last_error_code, kDisconnectError, negative_ret_or_errno(closed));
        }
    }
    m_accept_registrations.clear();

    for (auto& resume : accept_resumes) {
        std::move(resume).resume();
    }
    for (auto& waker : non_accept_wakers) {
        waker.wake_up();
    }
}

void IOUringReactor::stop_non_accepts() {
    std::vector<IOController*> controllers;
    for (auto& weak_arena : m_tracked_arenas) {
        auto arena = weak_arena.lock();
        if (!arena) {
            continue;
        }
        auto* controller = arena->state()->owner.load(std::memory_order_acquire);
        if (controller == nullptr) {
            continue;
        }
        if (std::find(controllers.begin(), controllers.end(), controller) == controllers.end()) {
            controllers.push_back(controller);
        }
    }

    std::vector<Waker> wakers;
    for (auto* controller : controllers) {
        discard_pending_send(controller);
        detail::fail_parked_controller_awaitables(controller, wakers);
    }
    for (auto& waker : wakers) {
        waker.wake_up();
    }
    if (!m_ring_initialized) {
        return;
    }
    if (io_uring_sq_ready(&m_ring) > 0) {
        // Flush any pending close/cancel SQEs on the SINGLE_ISSUER owner thread before loop exit.
        const int submitted = submit_ring();
        if (submitted < 0) {
            detail::store_backend_error(m_last_error_code, kNotReady, static_cast<uint32_t>(-submitted));
        }
    }
    if (m_recvfrom_buffer_pool) {
        recv_buffer_pool(m_recvfrom_buffer_pool)->shutdown(m_last_error_code);
    }
    if (m_recv_buffer_pool) {
        recv_buffer_pool(m_recv_buffer_pool)->shutdown(m_last_error_code);
    }
    const int unregistered = io_uring_unregister_ring_fd(&m_ring);
    if (unregistered < 0 && (unregistered != -EINVAL || m_ring.enter_ring_fd != m_ring.ring_fd)) {
        detail::store_backend_error(m_last_error_code, kNotReady, static_cast<uint32_t>(-unregistered));
    }
}

int IOUringReactor::add_connect(IOController* controller) {
    auto* awaitable = controller->get_awaitable<ConnectAwaitable>();
    if (awaitable == nullptr) return -1;
    auto* handle = make_tracked_request(controller, IOController::WRITE);
    if (handle == nullptr) {
        return -ENOMEM;
    }

    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) {
        handle->recycle();
        return -EAGAIN;
    }

    const socklen_t len = std::min<socklen_t>(
        *awaitable->m_host.addr_len(), sizeof(handle->addr_storage));
    handle->addr_len = len;
    std::memcpy(&handle->addr_storage, awaitable->m_host.sock_addr(), len);
    io_uring_prep_connect(sqe,
                          controller->m_handle.fd,
                          reinterpret_cast<const sockaddr*>(&handle->addr_storage),
                          handle->addr_len);
    attach_one_shot_request(sqe, handle, m_submit_epoch);
    return 0;
}

int IOUringReactor::add_recv_one_shot(IOController* controller, RecvAwaitable* awaitable) {
    if (controller == nullptr || awaitable == nullptr) {
        return -EINVAL;
    }
    controller->advance_sqe_generation(IOController::READ);
    auto* handle = make_tracked_request(controller, IOController::READ);
    if (handle == nullptr) {
        return -ENOMEM;
    }

    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) {
        handle->recycle();
        return -EAGAIN;
    }

    prep_poll_one_shot_sqe(sqe, controller->m_handle.fd, POLLIN, handle);
    attach_one_shot_request(sqe, handle, m_submit_epoch);
    return 0;
}

int IOUringReactor::add_recv(IOController* controller) {
    auto* awaitable = controller->get_awaitable<RecvAwaitable>();
    if (awaitable == nullptr) return -1;
    if (controller->try_consume_ready_recv(awaitable->m_buffer,
                                        awaitable->m_length,
                                        awaitable->m_result)) {
        return kImmediateReady;
    }
    if (controller->m_buffer_recv_handle != nullptr) {
        return 0;
    }
    if (controller->m_recv_buffer_exhausted || !m_recv_buffer_pool) {
        controller->m_recv_buffer_exhausted = false;
        return add_recv_one_shot(controller, awaitable);
    }
    return submit_buffer_recv(controller);
}

int IOUringReactor::submit_buffer_recv(IOController* controller, size_t length) {
    if (controller == nullptr || controller->m_handle == GHandle::invalid()) {
        return -EINVAL;
    }
    if (!m_recv_buffer_pool) {
        return -EINVAL;
    }

    // 变更等待者不影响在途读取，只有提交新请求时才切换代次。
    controller->advance_sqe_generation(IOController::READ);
    auto* handle = make_tracked_request(controller, IOController::READ);
    if (handle == nullptr) {
        return -ENOMEM;
    }

    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) {
        handle->recycle();
        return -EAGAIN;
    }

    if (length != 0) {
        io_uring_prep_recv(sqe, controller->m_handle.fd, nullptr, length, 0);
        // 请求刚发出时对端通常尚未回复，先等可读再取 provided buffer。
        sqe->ioprio |= IORING_RECVSEND_POLL_FIRST;
    } else {
        io_uring_prep_recv_multishot(sqe, controller->m_handle.fd, nullptr, 0, 0);
    }
    sqe->flags |= IOSQE_BUFFER_SELECT;
    sqe->buf_group = kRecvBufferGroup;
    io_uring_sqe_set_data(sqe, handle);
    handle->sqe_ptr = sqe;
    handle->submit_epoch = m_submit_epoch;
    handle->multishot_type = RECV;
    // 单次读取也由 socket 持有。超时只撤销等待，晚到的数据仍按顺序交给下一位读者。
    handle->persistent = true;
    controller->m_buffer_recv_handle = handle;
    controller->m_uring_multishot_scheduler = detail::current_scheduler();
    return 0;
}

int IOUringReactor::add_send(IOController* controller) {
    auto* awaitable = controller->get_awaitable<SendAwaitable>();
    if (awaitable == nullptr) return -1;
    auto* handle = make_tracked_request(controller, IOController::WRITE);
    if (handle == nullptr) {
        return -ENOMEM;
    }

    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) {
        handle->recycle();
        return -EAGAIN;
    }

    prep_poll_one_shot_sqe(sqe, controller->m_handle.fd, POLLOUT, handle);
    attach_one_shot_request(sqe, handle, m_submit_epoch);
    return 0;
}

int IOUringReactor::add_readv_one_shot(IOController* controller, ReadvAwaitable* awaitable) {
    if (controller == nullptr || awaitable == nullptr) {
        return -EINVAL;
    }
    controller->advance_sqe_generation(IOController::READ);
    auto* handle = make_tracked_request(controller, IOController::READ);
    if (handle == nullptr) {
        return -ENOMEM;
    }

    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) {
        handle->recycle();
        return -EAGAIN;
    }

    prep_poll_one_shot_sqe(sqe, controller->m_handle.fd, POLLIN, handle);
    attach_one_shot_request(sqe, handle, m_submit_epoch);
    return 0;
}

int IOUringReactor::add_readv(IOController* controller) {
    auto* awaitable = controller->get_awaitable<ReadvAwaitable>();
    if (awaitable == nullptr) return -1;
    if (controller->try_consume_ready_readv(awaitable->m_iovecs.data(),
                                            awaitable->m_iovecs.size(),
                                            awaitable->m_result)) {
        return kImmediateReady;
    }
    if (controller->m_buffer_recv_handle != nullptr) {
        return 0;
    }
    size_t total_capacity = 0;
    for (const auto& iov : awaitable->m_iovecs) {
        total_capacity += iov.iov_len;
    }
    if (total_capacity > 0 && m_recv_buffer_pool && !controller->m_recv_buffer_exhausted) {
        return submit_buffer_recv(controller);
    }
    controller->m_recv_buffer_exhausted = false;
    return add_readv_one_shot(controller, awaitable);
}

int IOUringReactor::add_writev(IOController* controller) {
    auto* awaitable = controller->get_awaitable<WritevAwaitable>();
    if (awaitable == nullptr) return -1;
    auto* handle = make_tracked_request(controller, IOController::WRITE);
    if (handle == nullptr) {
        return -ENOMEM;
    }

    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) {
        handle->recycle();
        return -EAGAIN;
    }

    prep_poll_one_shot_sqe(sqe, controller->m_handle.fd, POLLOUT, handle);
    attach_one_shot_request(sqe, handle, m_submit_epoch);
    return 0;
}

int IOUringReactor::add_send_file(IOController* controller) {
    auto* awaitable = controller->get_awaitable<SendFileAwaitable>();
    if (awaitable == nullptr) return -1;
    controller->advance_sqe_generation(IOController::WRITE);
    auto* handle = make_tracked_request(controller, IOController::WRITE);
    if (handle == nullptr) {
        return -ENOMEM;
    }

    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) {
        handle->recycle();
        return -EAGAIN;
    }

    io_uring_prep_poll_multishot(sqe, controller->m_handle.fd, POLLOUT);
    io_uring_sqe_set_data(sqe, handle);
    handle->sqe_ptr = sqe;
    handle->submit_epoch = m_submit_epoch;
    handle->poll_mode = true;
    handle->persistent = true;
    handle->multishot_type = SENDFILE;
    if (auto* state = controller->m_sqe_state[IOController::WRITE]; state != nullptr) {
        state->in_flight_request = handle;
    }
    return 0;
}

void IOUringReactor::discard_pending_send(IOController* controller) noexcept {
    auto* state = controller->m_sqe_state[IOController::WRITE];
    auto* request = state ? state->in_flight_request : nullptr;
    // 关闭和停机都会刷新 SQ。未提交的 SEND 必须先撤掉，不能在返回 kClosed 后再发出。
    if (request != nullptr && request->submit_epoch == m_submit_epoch &&
        request->sqe_ptr != nullptr && request->sqe_ptr->opcode == IORING_OP_SEND) {
        const int ret = remove(controller, IOController::WRITE);
        if (ret < 0) {
            detail::store_backend_error(m_last_error_code, kNotReady, negative_ret_or_errno(ret));
        }
    }
}

int IOUringReactor::close_controller_detached(IOController* controller,
                                              std::vector<ResumeCapability>& accept_resumes,
                                              std::vector<Waker>& non_accept_wakers) {
    if (controller == nullptr || controller->m_handle == GHandle::invalid()) {
        return 0;
    }

    const int fd = controller->m_handle.fd;

    if ((static_cast<uint32_t>(controller->m_type) & ACCEPT) != 0) {
        if (auto* awaitable = controller->get_awaitable<AcceptAwaitable>();
            awaitable && awaitable->select_error(m_accept_stopping
                ? CompletionReason::kRuntimeStopped : CompletionReason::kResourceClosed,
                IOError(kClosed, 0))) {
            auto resume = detach_accept(*awaitable);
            // 仅在资源记账完成后由调用方统一消费恢复权。
            if (resume) { accept_resumes.push_back(std::move(*resume)); }
            else { detail::store_backend_error(m_last_error_code, kNotReady, EINVAL); }
        }
    }

    discard_pending_send(controller);
    detail::fail_parked_controller_awaitables(controller, non_accept_wakers);

    // Ensure any in-flight borrowed-DMA SQEs (e.g., regular-file read/write) are cancelled and
    // drained before resuming parked coroutines so stack/borrowed buffers remain safe.
    for (const auto slot : {IOController::READ, IOController::WRITE}) {
        if (auto* state = controller->m_sqe_state[slot];
            state != nullptr && state->in_flight_request != nullptr &&
            !state->in_flight_request->persistent && state->in_flight_request->borrowed_dma) {
            (void)remove(controller, slot);
        }
    }

    // 同时预留两个 SQE，否则排队的撤销可能在同步关闭或 fd 复用之后才提交。
    constexpr unsigned kCloseSqeCount = 2;
    int result = 0;
    if (m_ring_initialized && io_uring_sq_space_left(&m_ring) < kCloseSqeCount) {
        const int submitted = submit_ring();
        if (submitted < 0) { result = submitted; }
    }
    if (result == 0 && m_ring_initialized && io_uring_sq_space_left(&m_ring) >= kCloseSqeCount) {
        // 单生产者已检查空位，内核只会推进 SQ head 并释放更多空位。
        auto* cancel_sqe = io_uring_get_sqe(&m_ring);
        auto* close_sqe = io_uring_get_sqe(&m_ring);
        io_uring_prep_cancel_fd(cancel_sqe, fd, IORING_ASYNC_CANCEL_ALL);
        io_uring_sqe_set_data(cancel_sqe, nullptr);
        io_uring_prep_close(close_sqe, fd);
        io_uring_sqe_set_data(close_sqe, nullptr);
    } else {
        if (m_ring_initialized && result == 0) { result = -EAGAIN; }
        if (::close(fd) != 0) { result = -errno; }
        if (result < 0) {
            detail::store_backend_error(m_last_error_code, kDisconnectError,
                                        static_cast<uint32_t>(-result));
        }
    }

    if (!m_accept_stopping) {
        if (auto* read_state = controller->m_sqe_state[IOController::READ]; read_state != nullptr) {
            m_accept_registrations.erase(read_state);
        }
    }

    controller->m_type = IOEventType::INVALID;
    controller->m_awaitable[IOController::READ] = nullptr;
    controller->m_awaitable[IOController::WRITE] = nullptr;
    controller->m_sequence_owner[IOController::READ] = nullptr;
    controller->m_sequence_owner[IOController::WRITE] = nullptr;
    detail::clear_sequence_interest_mask(controller);
    controller->invalidate_sqe_requests();
    controller->m_handle = GHandle::invalid();
    return result;
}

int IOUringReactor::add_close(IOController* controller) {
    std::vector<ResumeCapability> accept_resumes;
    std::vector<Waker> non_accept_wakers;
    const int result = close_controller_detached(controller, accept_resumes, non_accept_wakers);
    for (auto& resume : accept_resumes) {
        std::move(resume).resume();
    }
    for (auto& waker : non_accept_wakers) {
        waker.wake_up();
    }
    return result;
}

int IOUringReactor::add_file_read(IOController* controller) {
    auto* awaitable = controller->get_awaitable<FileReadAwaitable>();
    if (awaitable == nullptr) return -1;
    auto* handle = make_tracked_request(controller, IOController::READ);
    if (handle == nullptr) {
        return -ENOMEM;
    }

    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) {
        handle->recycle();
        return -EAGAIN;
    }

    handle->borrowed_dma = true;
    io_uring_prep_read(sqe,
                       controller->m_handle.fd,
                       awaitable->m_buffer,
                       awaitable->m_length,
                       awaitable->m_offset);
    attach_one_shot_request(sqe, handle, m_submit_epoch);
    return 0;
}

int IOUringReactor::add_file_write(IOController* controller) {
    auto* awaitable = controller->get_awaitable<FileWriteAwaitable>();
    if (awaitable == nullptr) return -1;
    auto* handle = make_tracked_request(controller, IOController::WRITE);
    if (handle == nullptr) {
        return -ENOMEM;
    }

    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) {
        handle->recycle();
        return -EAGAIN;
    }

    handle->borrowed_dma = true;
    io_uring_prep_write(sqe,
                        controller->m_handle.fd,
                        awaitable->m_buffer,
                        awaitable->m_length,
                        awaitable->m_offset);
    attach_one_shot_request(sqe, handle, m_submit_epoch);
    return 0;
}

int IOUringReactor::add_recv_from(IOController* controller) {
    auto* awaitable = controller->get_awaitable<RecvFromAwaitable>();
    if (awaitable == nullptr) return -1;
    controller->m_inline_udp_receives = 0;
    if (controller->try_consume_ready_recv_from(awaitable->m_buffer,
                                            awaitable->m_length,
                                            awaitable->m_from,
                                            awaitable->m_result)) {
        return kImmediateReady;
    }
    if (m_recvmsg_multishot_supported) {
        if (!m_recvfrom_buffer_pool) {
            auto pool_ready = initialize_recv_from_buffer_pool();
            if (!pool_ready) {
                const auto error = pool_ready.error();
                detail::store_backend_error(
                    m_last_error_code,
                    io_error_code_from_error(error),
                    system_code_from_error(error));
                m_recvmsg_multishot_supported = false;
                m_recvmsg_multishot_confirmed = false;
            }
        }
        if (controller->m_recvfrom_multishot_armed) {
            return 0;
        }
        if (m_recvmsg_multishot_supported) {
            return submit_multishot_recv_from(controller);
        }
    }
    return add_recv_from_one_shot(controller, awaitable);
}

std::expected<void, IOError> IOUringReactor::initialize_recv_from_buffer_pool()
{
    auto recvfrom_pool = std::make_shared<RecvBufferPool>(&m_ring,
                                                          kRecvFromBufferCount,
                                                          kRecvFromBufferGroup,
                                                          kRecvFromBufferSize);
    auto pool_ready = recvfrom_pool->initialize();
    if (!pool_ready) {
        return std::unexpected(pool_ready.error());
    }
    m_recvfrom_buffer_pool = std::static_pointer_cast<void>(std::move(recvfrom_pool));
    return {};
}

int IOUringReactor::submit_multishot_recv_from([[maybe_unused]] IOController* controller)
{
#if !GALAY_HAS_IO_URING_RECVMSG_MULTISHOT
    return -EOPNOTSUPP;
#else
    if (controller == nullptr || controller->m_handle == GHandle::invalid() ||
        !m_recvfrom_buffer_pool) {
        return -EINVAL;
    }

    controller->advance_sqe_generation(IOController::READ);
    auto* handle = make_tracked_request(controller, IOController::READ);
    if (handle == nullptr) {
        return -ENOMEM;
    }

    auto* message = handle->arena != nullptr ? handle->arena->recv_from_message() : nullptr;
    if (message == nullptr) {
        handle->recycle();
        return -EINVAL;
    }

    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) {
        handle->recycle();
        return -EAGAIN;
    }

    std::memset(message, 0, sizeof(*message));
    message->msg_namelen = sizeof(sockaddr_storage);

    io_uring_prep_recvmsg_multishot(sqe, controller->m_handle.fd, message, 0);
    sqe->flags |= IOSQE_BUFFER_SELECT;
    sqe->buf_group = kRecvFromBufferGroup;
    io_uring_sqe_set_data(sqe, handle);
    handle->sqe_ptr = sqe;
    handle->submit_epoch = m_submit_epoch;
    handle->multishot_type = RECVFROM;
    handle->persistent = true;
    controller->m_recvfrom_multishot_handle = handle;
    controller->m_uring_multishot_scheduler = detail::current_scheduler();
    controller->m_recvfrom_multishot_armed = true;
    return 0;
#endif
}

int IOUringReactor::add_recv_from_one_shot(IOController* controller,
                                       RecvFromAwaitable* awaitable)
{
    if (controller == nullptr || awaitable == nullptr) {
        return -EINVAL;
    }
    controller->advance_sqe_generation(IOController::READ);
    auto* handle = make_tracked_request(controller, IOController::READ);
    if (handle == nullptr) {
        return -ENOMEM;
    }

    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) {
        handle->recycle();
        return -EAGAIN;
    }

    prep_poll_one_shot_sqe(sqe, controller->m_handle.fd, POLLIN, handle);
    attach_one_shot_request(sqe, handle, m_submit_epoch);
    return 0;
}

int IOUringReactor::add_send_to(IOController* controller) {
    auto* awaitable = controller->get_awaitable<SendToAwaitable>();
    if (awaitable == nullptr) return -1;
    auto* handle = make_tracked_request(controller, IOController::WRITE);
    if (handle == nullptr) {
        return -ENOMEM;
    }

    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) {
        handle->recycle();
        return -EAGAIN;
    }

    prep_poll_one_shot_sqe(sqe, controller->m_handle.fd, POLLOUT, handle);
    attach_one_shot_request(sqe, handle, m_submit_epoch);
    return 0;
}

int IOUringReactor::add_file_watch(IOController* controller) {
    auto* awaitable = controller->get_awaitable<FileWatchAwaitable>();
    if (awaitable == nullptr) return -1;
    auto* handle = make_tracked_request(controller, IOController::READ);
    if (handle == nullptr) {
        return -ENOMEM;
    }

    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) {
        handle->recycle();
        return -EAGAIN;
    }

    prep_poll_one_shot_sqe(sqe, controller->m_handle.fd, POLLIN, handle);
    attach_one_shot_request(sqe, handle, m_submit_epoch);
    return 0;
}

int IOUringReactor::add_sequence(IOController* controller) {
    if (controller == nullptr) {
        return -1;
    }

    bool immediate_suspend_ready = false;
    const auto submit_owner = [this, controller, &immediate_suspend_ready](SequenceAwaitableBase* owner) -> int {
        if (owner == nullptr) {
            return 0;
        }

        auto* task = owner->front();
        if (task == nullptr) {
            return 0;
        }
        if (task->context == nullptr) {
            return -EINVAL;
        }

        const IOEventType type = task->type;
        IOController::Index slot = IOController::READ;
        if (!resolve_sequence_slot(type, slot)) {
            return -EINVAL;
        }
        if (controller->m_awaitable[slot] == owner) {
            return 0;
        }
        if (controller->m_awaitable[slot] != nullptr) {
            return -EBUSY;
        }
        const int ret = submit_sequence_sqe(slot, type, task->context, controller, owner);
        if (ret == kImmediateReady) {
            owner->on_completed();
            if (owner->m_in_await_suspend) {
                immediate_suspend_ready = true;
            } else {
                owner->m_waker.wake_up();
            }
            return 0;
        }
        return ret;
    };

    auto* read_owner = controller->m_sequence_owner[IOController::READ];
    if (const int ret = submit_owner(read_owner); ret != 0) {
        return ret;
    }

    auto* write_owner = controller->m_sequence_owner[IOController::WRITE];
    if (write_owner != read_owner) {
        if (const int ret = submit_owner(write_owner); ret != 0) {
            return ret;
        }
    }

    return immediate_suspend_ready ? kImmediateReady : 0;
}

int IOUringReactor::submit_sequence_sqe(IOController::Index slot,
                                      IOEventType type,
                                      IOContextBase* ctx,
                                      IOController* controller,
                                      SequenceAwaitableBase* owner) {
    while ((slot == IOController::READ && (type == RECV || type == READV)) ||
           (slot == IOController::WRITE && (type == SEND || type == WRITEV))) {
        if (slot == IOController::READ) {
            int ready_res = 0;
            if (consume_ready_for_sequence(controller, type, ctx, ready_res)) {
                io_uring_cqe ready_cqe{};
                ready_cqe.res = ready_res;
                if (owner->on_active_event(&ready_cqe, controller->m_handle) == SequenceProgress::kCompleted) {
                    return kImmediateReady;
                }
            } else if (controller->m_buffer_recv_handle != nullptr) {
                // 上次请求的最终 CQE 仍可能携带数据，不能再提交竞争读。
                owner->m_sqe_type = SEQUENCE;
                controller->m_awaitable[IOController::READ] = owner;
                return 0;
            } else if (type == RECV) {
                auto* recv_ctx = static_cast<RecvIOContext*>(ctx);
                if (ctx->m_exact_stream && m_recv_buffer_pool && !controller->m_recv_buffer_exhausted &&
                    recv_ctx->m_length <= kRecvBufferSize) {
                    break;
                }
                int immediate_res = 0;
                if (std::exchange(recv_ctx->m_optimistic_tried, false) ||
                    !try_immediate_recv(controller->m_handle.fd, recv_ctx, immediate_res)) {
                    break;
                }
                io_uring_cqe ready_cqe{};
                ready_cqe.res = immediate_res;
                if (owner->on_active_event(&ready_cqe, controller->m_handle) == SequenceProgress::kCompleted) {
                    return kImmediateReady;
                }
            } else {
                auto* readv_ctx = static_cast<ReadvIOContext*>(ctx);
                int immediate_res = 0;
                if (std::exchange(readv_ctx->m_optimistic_tried, false) ||
                    !try_immediate_readv(controller->m_handle.fd, readv_ctx, immediate_res)) {
                    break;
                }
                io_uring_cqe ready_cqe{};
                ready_cqe.res = immediate_res;
                if (owner->on_active_event(&ready_cqe, controller->m_handle) == SequenceProgress::kCompleted) {
                    return kImmediateReady;
                }
            }
        } else if (type == SEND) {
            auto* send_ctx = static_cast<SendIOContext*>(ctx);
            int immediate_res = 0;
            if (std::exchange(send_ctx->m_optimistic_tried, false)) {
                send_ctx->m_optimistic_tried = true;
                break;
            }
            if (!try_immediate_send(controller->m_handle.fd, send_ctx, immediate_res)) {
                send_ctx->m_optimistic_tried = true;
                break;
            }
            io_uring_cqe ready_cqe{};
            ready_cqe.res = immediate_res;
            if (owner->on_active_event(&ready_cqe, controller->m_handle) == SequenceProgress::kCompleted) {
                return kImmediateReady;
            }
        } else {
            auto* writev_ctx = static_cast<WritevIOContext*>(ctx);
            int immediate_res = 0;
            if (std::exchange(writev_ctx->m_optimistic_tried, false) ||
                !try_immediate_writev(controller->m_handle.fd, writev_ctx, immediate_res)) {
                break;
            }
            io_uring_cqe ready_cqe{};
            ready_cqe.res = immediate_res;
            if (owner->on_active_event(&ready_cqe, controller->m_handle) == SequenceProgress::kCompleted) {
                return kImmediateReady;
            }
        }

        auto* next_task = owner->front();
        if (next_task == nullptr) {
            return kImmediateReady;
        }
        if (next_task->context == nullptr) {
            return -EINVAL;
        }
        type = next_task->type;
        ctx = next_task->context;
        if (!resolve_sequence_slot(type, slot)) {
            return -EINVAL;
        }
        if (controller->m_awaitable[slot] == owner) {
            return 0;
        }
        if (controller->m_awaitable[slot] != nullptr) {
            return -EBUSY;
        }
    }

    // 普通 RECV（如 TLS BIO）须保留套接字原始字节。只有 read_exact 和 READV 使用缓冲池。
    const bool exact_read = type == RECV && ctx->m_exact_stream;
    if (slot == IOController::READ && (exact_read || type == READV) && m_recv_buffer_pool &&
        !controller->m_recv_buffer_exhausted) {
        size_t wanted = 0;
        if (exact_read) {
            wanted = static_cast<RecvIOContext*>(ctx)->m_length;
        } else {
            for (const auto& iov : static_cast<ReadvIOContext*>(ctx)->m_iovecs) {
                wanted += iov.iov_len;
            }
        }
        if (wanted > 0) {
            owner->m_sqe_type = SEQUENCE;
            controller->m_awaitable[IOController::READ] = owner;
            const auto limit = exact_read && wanted <= kRecvBufferSize ? wanted : 0;
            const int ret = submit_buffer_recv(controller, limit);
            if (ret == 0) {
                return 0;
            }
            controller->m_awaitable[IOController::READ] = nullptr;
            return ret;
        }
    }
    if (slot == IOController::READ && (exact_read || type == READV)) {
        controller->m_recv_buffer_exhausted = false;
    }

    auto* handle = make_tracked_request(controller, slot);
    if (handle == nullptr) {
        return -ENOMEM;
    }

    // 只给短 write_all 暂存数据。取消后用户可立即释放源缓冲，物理请求独占副本直到 CQE。
    size_t staged = 0;
    if (type == SEND && ctx->m_exact_stream && !ctx->m_optimistic_tried) {
        const auto* send = static_cast<SendIOContext*>(ctx);
        if (send->m_length > 0 && send->m_length <= kStagedSendLimit) {
            staged = send->m_length;
            if (staged > handle->send_capacity) {
                const auto capacity = std::bit_ceil(staged);
                auto* buffer = new (std::nothrow) char[capacity];
                if (!buffer) {
                    handle->recycle();
                    return -ENOMEM;
                }
                handle->send_buffer.reset(buffer);
                handle->send_capacity = static_cast<uint16_t>(capacity);
            }
            std::memcpy(handle->send_buffer.get(), send->m_buffer, staged);
        }
    }

    auto* sqe = acquire_sqe();
    if (!sqe) {
        handle->recycle();
        return -EAGAIN;
    }

    switch (type) {
    case RECV: {
        // Timed sequences must not let a stale CQE consume bytes into a freed buffer.
        prep_poll_one_shot_sqe(sqe, controller->m_handle.fd, POLLIN, handle);
        break;
    }
    case SEND: {
        if (staged != 0) {
            prepare_send_sqe(sqe, handle, controller->m_handle.fd,
                             handle->send_buffer.get(), staged, MSG_DONTWAIT, true);
        } else {
            prep_poll_one_shot_sqe(sqe, controller->m_handle.fd, POLLOUT, handle);
        }
        break;
    }
    case ACCEPT: {
        auto* c = static_cast<AcceptIOContext*>(ctx);
        sockaddr* peer_addr = nullptr;
        socklen_t* peer_len = nullptr;
        if (c->m_host != nullptr) {
            handle->addr_len = sizeof(handle->addr_storage);
            std::memset(&handle->addr_storage, 0, sizeof(handle->addr_storage));
            peer_addr = reinterpret_cast<sockaddr*>(&handle->addr_storage);
            peer_len = &handle->addr_len;
        }
        handle->multishot_type = ACCEPT;
        io_uring_prep_accept(sqe,
                             controller->m_handle.fd,
                             peer_addr,
                             peer_len,
                             SOCK_NONBLOCK | SOCK_CLOEXEC);
        break;
    }
    case CONNECT: {
        auto* c = static_cast<ConnectIOContext*>(ctx);
        const socklen_t len = std::min<socklen_t>(
            *c->m_host.addr_len(), sizeof(handle->addr_storage));
        handle->addr_len = len;
        std::memcpy(&handle->addr_storage, c->m_host.sock_addr(), len);
        io_uring_prep_connect(sqe,
                              controller->m_handle.fd,
                              reinterpret_cast<const sockaddr*>(&handle->addr_storage),
                              handle->addr_len);
        break;
    }
    case READV: {
        prep_poll_one_shot_sqe(sqe, controller->m_handle.fd, POLLIN, handle);
        break;
    }
    case WRITEV: {
        prep_poll_one_shot_sqe(sqe, controller->m_handle.fd, POLLOUT, handle);
        break;
    }
    case FILEREAD: {
        auto* c = static_cast<FileReadIOContext*>(ctx);
        handle->borrowed_dma = true;
        io_uring_prep_read(sqe, controller->m_handle.fd, c->m_buffer, c->m_length, c->m_offset);
        break;
    }
    case FILEWRITE: {
        auto* c = static_cast<FileWriteIOContext*>(ctx);
        handle->borrowed_dma = true;
        io_uring_prep_write(sqe, controller->m_handle.fd, c->m_buffer, c->m_length, c->m_offset);
        break;
    }
    case RECVFROM: {
        prep_poll_one_shot_sqe(sqe, controller->m_handle.fd, POLLIN, handle);
        break;
    }
    case SENDTO: {
        prep_poll_one_shot_sqe(sqe, controller->m_handle.fd, POLLOUT, handle);
        break;
    }
    case SENDFILE:
        prep_poll_one_shot_sqe(sqe, controller->m_handle.fd, POLLOUT, handle);
        break;
    case FILEWATCH: {
        prep_poll_one_shot_sqe(sqe, controller->m_handle.fd, POLLIN, handle);
        break;
    }
    default:
        handle->recycle();
        return -EINVAL;
    }

    owner->m_sqe_type = SEQUENCE;
    controller->m_awaitable[slot] = owner;
    attach_one_shot_request(sqe, handle, m_submit_epoch);
    return 0;
}

int IOUringReactor::remove(IOController* controller, IOController::Index slot) {
    if (controller == nullptr || controller->m_handle == GHandle::invalid()) {
        return 0;
    }

    auto* state = controller->m_sqe_state[slot];
    SqeRequestHandle* target = nullptr;
    if (slot == IOController::READ) {
        if (controller->m_recvfrom_multishot_armed &&
            controller->m_recvfrom_multishot_handle != nullptr) {
            target = controller->m_recvfrom_multishot_handle;
        } else if (state != nullptr && state->in_flight_request != nullptr) {
            target = state->in_flight_request;
        } else if (controller->m_buffer_recv_handle != nullptr) {
            target = controller->m_buffer_recv_handle;
        }
    } else if (state != nullptr) {
        target = state->in_flight_request;
    }
    if (target == nullptr) {
        return 0;
    }

    if (!m_ring_initialized) {
        return 0;
    }

    // If a one-shot SQE has not yet been flushed to the kernel in the current submit
    // epoch, convert it directly into IORING_OP_NOP in place.
    if (!target->persistent && target->sqe_ptr != nullptr) {
        if (target->submit_epoch == m_submit_epoch) {
            const unsigned mask = m_ring.sq.ring_mask;
            for (unsigned idx = m_ring.sq.sqe_head; idx != m_ring.sq.sqe_tail; ++idx) {
                if (&m_ring.sq.sqes[idx & mask] == target->sqe_ptr) {
                    // 新版 liburing 仅在获取 SQE 时清标志。原位改成 NOP 时不能保留 SEND 等参数。
                    *target->sqe_ptr = {};
                    io_uring_prep_nop(target->sqe_ptr);
                    io_uring_sqe_set_data(target->sqe_ptr, target);
                    target->sqe_ptr = nullptr;
                    target->cancelled = true;
                    target->borrowed_dma = false;
                    return 0;
                }
            }
        }
        target->sqe_ptr = nullptr;
    }

    const bool must_drain_dma = !target->persistent && target->borrowed_dma;
    if ((must_drain_dma || (target->persistent && target->submit_epoch == m_submit_epoch)) &&
        io_uring_sq_ready(&m_ring) > 0) {
        const int flush_ret = submit_ring();
        if (flush_ret < 0) {
            detail::store_backend_error(
                m_last_error_code, kNotReady, negative_ret_or_errno(flush_ret));
            return flush_ret;
        }
    }

    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) {
        detail::store_backend_error(m_last_error_code, kNotReady, EAGAIN);
        return -EAGAIN;
    }

    if (!target->persistent) {
        target->cancelled = true;
    }
    io_uring_prep_cancel64(sqe, reinterpret_cast<uint64_t>(target), 0);
    io_uring_sqe_set_data(sqe, nullptr);
    if (must_drain_dma) {
        const int cancel_ret = submit_ring();
        if (cancel_ret < 0) {
            detail::store_backend_error(
                m_last_error_code, kNotReady, negative_ret_or_errno(cancel_ret));
            return cancel_ret;
        }

        // Only regular-file read/write SQEs pass raw user buffers to io-wq;
        // socket/inotify operations use POLL_ADD/multishot/arena storage and never block here.
        bool wake_seen = false;
        while (state != nullptr && state->in_flight_request == target) {
            struct io_uring_cqe* cqe = nullptr;
            const int wait_ret = io_uring_wait_cqe(&m_ring, &cqe);
            if (wait_ret == -EINTR) {
                continue;
            }
            if (wait_ret < 0 || cqe == nullptr) {
                detail::store_backend_error(
                    m_last_error_code, kNotReady, negative_ret_or_errno(wait_ret));
                return wait_ret < 0 ? wait_ret : -EIO;
            }
            unsigned count = 0;
            struct io_uring_cqe local_cqe{};
            while (pop_next_cqe(&m_ring, local_cqe)) {
                void* user_data = io_uring_cqe_get_data(&local_cqe);
                if (user_data == wake_user_data()) {
                    wake_seen = true;
                    m_wake_read_armed = false;
                } else if (user_data != nullptr) {
                    process_completion(&local_cqe);
                }
                ++count;
            }
            if (count > 0) {
                flush_recv_buffer_pool(m_recv_buffer_pool);
                flush_recv_buffer_pool(m_recvfrom_buffer_pool);
            }
        }
        if (wake_seen) {
            ensure_wake_read_armed();
            notify();
        }
    }
    return 0;
}

void IOUringReactor::ensure_wake_read_armed() {
    if (m_wake_read_armed) {
        return;
    }

    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) {
        return;
    }

    io_uring_prep_read(sqe, m_event_fd, &m_eventfd_buf, sizeof(m_eventfd_buf), 0);
    io_uring_sqe_set_data(sqe, wake_user_data());
    m_wake_read_armed = true;
}

void IOUringReactor::poll(uint64_t timeout_ns, WakeCoordinator& wake_coordinator) {
    ensure_wake_read_armed();
    flush_recv_buffer_pool(m_recv_buffer_pool);
    flush_recv_buffer_pool(m_recvfrom_buffer_pool);

    struct io_uring_cqe* cqe = nullptr;
    if (timeout_ns == 0) {
        const bool has_sq = io_uring_sq_ready(&m_ring) > 0;
#ifdef IORING_SQ_TASKRUN
        const bool has_taskrun =
            m_ring.sq.kflags != nullptr &&
            (std::atomic_ref<unsigned>(*m_ring.sq.kflags).load(std::memory_order_acquire) &
             IORING_SQ_TASKRUN) != 0;
#else
        constexpr bool has_taskrun = false;
#endif
        if (!has_sq && !has_taskrun) {
            if (io_uring_cq_ready(&m_ring) == 0) {
                return;
            }
        } else {
            const int ret = submit_ring();
            if (ret < 0 && ret != -EINTR && ret != -EBUSY) {
                detail::store_backend_error(
                    m_last_error_code, kNotReady, static_cast<uint32_t>(-ret));
                return;
            }
        }
    } else {
        struct __kernel_timespec timeout{};
        struct __kernel_timespec* timeout_ptr = nullptr;
        if (timeout_ns != UINT64_MAX) {
            timeout.tv_sec = static_cast<__kernel_time64_t>(timeout_ns / 1000000000ULL);
            timeout.tv_nsec = static_cast<long long>(timeout_ns % 1000000000ULL);
            timeout_ptr = &timeout;
        }
        const int ret = wait_for_io_uring_completion(
            &m_ring, &cqe, timeout_ptr, m_submit_epoch);
        if (ret < 0) {
            if (ret == -EINTR || ret == -ETIME) {
                return;
            }
            detail::store_backend_error(
                m_last_error_code, kNotReady, static_cast<uint32_t>(-ret));
            return;
        }
    }

    unsigned count = 0;
    bool wake_triggered = false;
    struct io_uring_cqe local_cqe{};

    while (pop_next_cqe(&m_ring, local_cqe)) {
        void* user_data = io_uring_cqe_get_data(&local_cqe);
        if (user_data == wake_user_data()) {
            wake_triggered = true;
            m_wake_read_armed = false;
        } else if (user_data != nullptr) {
            process_completion(&local_cqe);
        }
        ++count;
    }

    if (count > 0) {
        flush_recv_buffer_pool(m_recv_buffer_pool);
        flush_recv_buffer_pool(m_recvfrom_buffer_pool);
    }

    if (wake_triggered) {
        wake_coordinator.cancel_pending_wake();
        ensure_wake_read_armed();
    }
}

void IOUringReactor::process_completion(struct io_uring_cqe* cqe) {
    void* data = io_uring_cqe_get_data(cqe);
    if (!data) {
        return;
    }

    auto* handle = static_cast<SqeRequestHandle*>(data);
    HandleRecycleGuard recycle_guard{handle};
    const bool notification = (cqe->flags & IORING_CQE_F_NOTIF) != 0;
    const bool more = (cqe->flags & IORING_CQE_F_MORE) != 0;
    io_uring_cqe dispatch_cqe = *cqe;
    if (notification) {
        handle->notify_received = true;
        if (!handle->result_completed) {
            recycle_guard.handle = nullptr;
            return;
        }
        dispatch_cqe.res = handle->result_value;
        dispatch_cqe.flags = handle->result_flags;
    } else if (handle->persistent) {
        if (more) {
            recycle_guard.handle = nullptr;
        } else {
            handle->persistent = false;
        }
    } else if (handle->notify_expected) {
        handle->result_value = cqe->res;
        handle->result_flags = cqe->flags & ~IORING_CQE_F_NOTIF;
        handle->result_completed = true;
        // send_zc with REPORT_USAGE returns a result CQE followed by a
        // notification CQE. Do not wake the awaitable while the kernel may
        // still read its borrowed buffer. A terminal result without MORE
        // cannot produce a notification, so it is safe to deliver directly.
        if (!handle->notify_received && more) {
            recycle_guard.handle = nullptr;
            return;
        }
    }
    cqe = &dispatch_cqe;
    auto* state = handle->state;
    auto* controller = (!handle->cancelled && state != nullptr &&
            state->generation.load(std::memory_order_acquire) == handle->generation)
        ? state->owner.load(std::memory_order_acquire) : nullptr;
    if (!controller) {
        // A stale accept still transfers a process fd, and stale multishot
        // recv/recvfrom CQEs may still hold provided buffers. Resolve type
        // from the physical request and release kernel resources before drop.
        if (!notification) {
            if (handle->multishot_type == ACCEPT && cqe->res >= 0) {
                if (::close(cqe->res) != 0) {
                    detail::store_backend_error(
                        m_last_error_code, kDisconnectError, static_cast<uint32_t>(errno));
                }
            } else if ((cqe->flags & IORING_CQE_F_BUFFER) != 0) {
                const uint16_t bid = cqe_buffer_id(cqe);
                if (handle->multishot_type == RECV) {
                    recycle_recv_buffer(m_recv_buffer_pool, bid);
                } else if (handle->multishot_type == RECVFROM) {
                    recycle_recv_buffer(m_recvfrom_buffer_pool, bid);
                }
            }
            if (!more && handle->multishot_type == ACCEPT && state != nullptr) {
                m_accept_registrations.erase(state);
            }
        }
        return;
    }

    const auto slot = static_cast<IOController::Index>(handle->state->slot);
    auto* base = static_cast<AwaitableBase*>(controller->m_awaitable[slot]);
    if (slot == IOController::READ && handle->multishot_type == RECV) {
        process_recv_completion(controller, base, cqe);
        return;
    }
    if (!base) {
        if (slot == IOController::READ) {
            if (controller->m_recvfrom_multishot_armed) {
                process_recv_from_completion(controller, nullptr, handle, cqe);
            } else if (controller->m_accept_multishot_armed) {
                process_accept_completion(controller, nullptr, cqe);
            }
        }
        return;
    }

    switch (base->m_sqe_type) {
    case ACCEPT: {
        auto* awaitable = static_cast<AcceptAwaitable*>(base);
        process_accept_completion(controller, awaitable, cqe);
        break;
    }
    case CONNECT: {
        auto* awaitable = static_cast<ConnectAwaitable*>(base);
        if (awaitable->handle_complete(cqe, controller->m_handle)) {
            controller->remove_awaitable(CONNECT);
            complete_and_wake(awaitable);
        } else {
            const int ret = add_connect(controller);
            if (ret < 0) {
                awaitable->m_result =
                    std::unexpected(IOError(kConnectFailed, negative_ret_or_errno(ret)));
                controller->remove_awaitable(CONNECT);
                complete_and_wake(awaitable);
            }
        }
        break;
    }
    case RECV: {
        auto* awaitable = static_cast<RecvAwaitable*>(base);
        controller->m_recv_buffer_exhausted = false;
        io_uring_cqe ready_cqe{};
        const bool delivered = resolve_poll_cqe(
            handle,
            cqe,
            [&](int& r) { return try_immediate_recv(controller->m_handle.fd, awaitable, r); },
            ready_cqe);
        if (delivered && awaitable->handle_complete(&ready_cqe, controller->m_handle)) {
            controller->remove_awaitable(RECV);
            complete_and_wake(awaitable);
        } else {
            const int ret = add_recv_one_shot(controller, awaitable);
            if (ret < 0) {
                awaitable->m_result =
                    std::unexpected(IOError(kRecvFailed, negative_ret_or_errno(ret)));
                controller->remove_awaitable(RECV);
                complete_and_wake(awaitable);
            }
        }
        break;
    }
    case SEND: {
        auto* awaitable = static_cast<SendAwaitable*>(base);
        io_uring_cqe ready_cqe{};
        const bool delivered = resolve_poll_cqe(
            handle,
            cqe,
            [&](int& r) { return try_immediate_send(controller->m_handle.fd, awaitable, r); },
            ready_cqe);
        if (delivered && awaitable->handle_complete(&ready_cqe, controller->m_handle)) {
            controller->remove_awaitable(SEND);
            complete_and_wake(awaitable);
        } else {
            const int ret = add_send(controller);
            if (ret < 0) {
                awaitable->m_result =
                    std::unexpected(IOError(kSendFailed, negative_ret_or_errno(ret)));
                controller->remove_awaitable(SEND);
                complete_and_wake(awaitable);
            }
        }
        break;
    }
    case READV: {
        auto* awaitable = static_cast<ReadvAwaitable*>(base);
        controller->m_recv_buffer_exhausted = false;
        io_uring_cqe ready_cqe{};
        const bool delivered = resolve_poll_cqe(
            handle,
            cqe,
            [&](int& r) { return try_immediate_readv(controller->m_handle.fd, awaitable, r); },
            ready_cqe);
        if (delivered && awaitable->handle_complete(&ready_cqe, controller->m_handle)) {
            controller->remove_awaitable(READV);
            complete_and_wake(awaitable);
        } else {
            const int ret = add_readv(controller);
            if (ret < 0) {
                awaitable->m_result =
                    std::unexpected(IOError(kRecvFailed, negative_ret_or_errno(ret)));
                controller->remove_awaitable(READV);
                complete_and_wake(awaitable);
            }
        }
        break;
    }
    case WRITEV: {
        auto* awaitable = static_cast<WritevAwaitable*>(base);
        io_uring_cqe ready_cqe{};
        const bool delivered = resolve_poll_cqe(
            handle,
            cqe,
            [&](int& r) { return try_immediate_writev(controller->m_handle.fd, awaitable, r); },
            ready_cqe);
        if (delivered && awaitable->handle_complete(&ready_cqe, controller->m_handle)) {
            controller->remove_awaitable(WRITEV);
            complete_and_wake(awaitable);
        } else {
            const int ret = add_writev(controller);
            if (ret < 0) {
                awaitable->m_result =
                    std::unexpected(IOError(kSendFailed, negative_ret_or_errno(ret)));
                controller->remove_awaitable(WRITEV);
                complete_and_wake(awaitable);
            }
        }
        break;
    }
    case FILEREAD: {
        auto* awaitable = static_cast<FileReadAwaitable*>(base);
        if (awaitable->handle_complete(cqe, controller->m_handle)) {
            controller->remove_awaitable(FILEREAD);
            complete_and_wake(awaitable);
        } else {
            const int ret = add_file_read(controller);
            if (ret < 0) {
                awaitable->m_result =
                    std::unexpected(IOError(kReadFailed, negative_ret_or_errno(ret)));
                controller->remove_awaitable(FILEREAD);
                complete_and_wake(awaitable);
            }
        }
        break;
    }
    case FILEWRITE: {
        auto* awaitable = static_cast<FileWriteAwaitable*>(base);
        if (awaitable->handle_complete(cqe, controller->m_handle)) {
            controller->remove_awaitable(FILEWRITE);
            complete_and_wake(awaitable);
        } else {
            const int ret = add_file_write(controller);
            if (ret < 0) {
                awaitable->m_result =
                    std::unexpected(IOError(kWriteFailed, negative_ret_or_errno(ret)));
                controller->remove_awaitable(FILEWRITE);
                complete_and_wake(awaitable);
            }
        }
        break;
    }
    case RECVFROM: {
        auto* awaitable = static_cast<RecvFromAwaitable*>(base);
        if (controller->m_recvfrom_multishot_armed) {
            process_recv_from_completion(controller, awaitable, handle, cqe);
        } else {
            io_uring_cqe ready_cqe{};
            const bool delivered = resolve_poll_cqe(
                handle,
                cqe,
                [&](int& r) {
                    return try_immediate_recv_from(controller->m_handle.fd, awaitable, r);
                },
                ready_cqe);
            if (delivered && awaitable->handle_complete(&ready_cqe, controller->m_handle)) {
                controller->remove_awaitable(RECVFROM);
                complete_and_wake(awaitable);
            } else {
                const int ret = add_recv_from(controller);
                if (ret < 0) {
                    awaitable->m_result =
                        std::unexpected(IOError(kRecvFailed, negative_ret_or_errno(ret)));
                    controller->remove_awaitable(RECVFROM);
                    complete_and_wake(awaitable);
                }
            }
        }
        break;
    }
    case SENDTO: {
        auto* awaitable = static_cast<SendToAwaitable*>(base);
        io_uring_cqe ready_cqe{};
        const bool delivered = resolve_poll_cqe(
            handle,
            cqe,
            [&](int& r) { return try_immediate_send_to(controller->m_handle.fd, awaitable, r); },
            ready_cqe);
        if (delivered && awaitable->handle_complete(&ready_cqe, controller->m_handle)) {
            controller->remove_awaitable(SENDTO);
            complete_and_wake(awaitable);
        } else {
            const int ret = add_send_to(controller);
            if (ret < 0) {
                awaitable->m_result =
                    std::unexpected(IOError(kSendFailed, negative_ret_or_errno(ret)));
                controller->remove_awaitable(SENDTO);
                complete_and_wake(awaitable);
            }
        }
        break;
    }
    case FILEWATCH: {
        auto* awaitable = static_cast<FileWatchAwaitable*>(base);
        io_uring_cqe ready_cqe{};
        const bool delivered = resolve_poll_cqe(
            handle,
            cqe,
            [&](int& r) { return try_immediate_file_watch(controller->m_handle.fd, awaitable, r); },
            ready_cqe);
        if (delivered && awaitable->handle_complete(&ready_cqe, controller->m_handle)) {
            controller->remove_awaitable(FILEWATCH);
            complete_and_wake(awaitable);
        } else {
            const int ret = add_file_watch(controller);
            if (ret < 0) {
                awaitable->m_result =
                    std::unexpected(IOError(kReadFailed, negative_ret_or_errno(ret)));
                controller->remove_awaitable(FILEWATCH);
                complete_and_wake(awaitable);
            }
        }
        break;
    }
    case SENDFILE: {
        auto* awaitable = static_cast<SendFileAwaitable*>(base);
        if (awaitable->handle_complete(cqe, controller->m_handle)) {
            if (more) {
                (void)remove(controller, IOController::WRITE);
                if (auto* write_state = controller->m_sqe_state[IOController::WRITE];
                    write_state != nullptr && write_state->in_flight_request == handle) {
                    write_state->in_flight_request = nullptr;
                }
            }
            controller->remove_awaitable(SENDFILE);
            complete_and_wake(awaitable);
        } else if (!more) {
            const int ret = add_send_file(controller);
            if (ret < 0) {
                awaitable->m_result =
                    std::unexpected(IOError(kSendFailed, negative_ret_or_errno(ret)));
                controller->remove_awaitable(SENDFILE);
                complete_and_wake(awaitable);
            }
        }
        break;
    }
    case SEQUENCE: {
        auto* sequence = static_cast<SequenceAwaitableBase*>(base);
        const auto event_type = sequence->active_event_type();
        controller->m_awaitable[slot] = nullptr;
        controller->advance_sqe_generation(slot);

        SequenceProgress progress = SequenceProgress::kNeedWait;
        const int fd = controller->m_handle.fd;
        if (event_type == RECV || event_type == READV || event_type == SEND ||
            event_type == WRITEV || event_type == RECVFROM || event_type == SENDTO ||
            event_type == FILEWATCH) {
            auto* task = sequence->front();
            io_uring_cqe ready_cqe{};
            const bool delivered = task != nullptr && resolve_poll_cqe(
                handle,
                cqe,
                [&](int& r) {
                    switch (event_type) {
                    case RECV:
                        return try_immediate_recv(fd, static_cast<RecvIOContext*>(task->context), r);
                    case READV:
                        return try_immediate_readv(fd, static_cast<ReadvIOContext*>(task->context), r);
                    case SEND:
                        return try_immediate_send(fd, static_cast<SendIOContext*>(task->context), r);
                    case WRITEV:
                        return try_immediate_writev(fd, static_cast<WritevIOContext*>(task->context), r);
                    case RECVFROM:
                        return try_immediate_recv_from(
                            fd, static_cast<RecvFromIOContext*>(task->context), r);
                    case SENDTO:
                        return try_immediate_send_to(
                            fd, static_cast<SendToIOContext*>(task->context), r);
                    case FILEWATCH:
                        return try_immediate_file_watch(
                            fd, static_cast<FileWatchIOContext*>(task->context), r);
                    default:
                        return false;
                    }
                },
                ready_cqe);
            if (delivered && event_type == SEND && !handle->poll_mode &&
                (cqe->res == -EAGAIN || cqe->res == -EINTR || cqe->res == -ENOTSOCK)) {
                // 背压时只挂一次 POLLOUT，等待可写后按原有路径推进偏移量。
                task->context->m_optimistic_tried = true;
            } else if (delivered) {
                progress = sequence->on_active_event(&ready_cqe, controller->m_handle);
            }
        } else {
            if (event_type == ACCEPT && cqe->res >= 0) {
                if (auto* task = sequence->front();
                    task != nullptr && task->context != nullptr) {
                    auto* accept_ctx = static_cast<AcceptIOContext*>(task->context);
                    if (accept_ctx->m_host != nullptr && handle->addr_len > 0) {
                        *accept_ctx->m_host = Host::from_sock_addr(
                            reinterpret_cast<const sockaddr*>(&handle->addr_storage),
                            handle->addr_len);
                    }
                }
            }
            progress = sequence->on_active_event(cqe, controller->m_handle);
        }
        if (progress == SequenceProgress::kCompleted) {
            sequence->on_completed();
            sequence->m_waker.wake_up();
        } else {
            const int ret = add_sequence(controller);
            if (ret < 0) {
                const uint32_t sys = negative_ret_or_errno(ret);
                detail::store_backend_error(m_last_error_code, kNotReady, sys);
                if (!sequence->m_error.has_value()) {
                    sequence->m_error = IOError(kNotReady, sys);
                }
                sequence->on_completed();
                sequence->m_waker.wake_up();
            }
        }
        break;
    }
    default:
        break;
    }
}

void IOUringReactor::process_accept_completion(IOController* controller,
                                             AcceptAwaitable* awaitable,
                                             struct io_uring_cqe* cqe) {
    const bool more = (cqe->flags & IORING_CQE_F_MORE) != 0;
    auto result = io::handle_accept(cqe);
    bool completed = false; // 本次 try_complete 的返回值，不是第二个持久完成 gate。
    if (result) {
        if (awaitable) { completed = awaitable->select_ready(*result); }
        else { controller->enqueue_accepted_handle(*result); }
    } else if (!IOError::contains(result.error().code(), kNotReady)) {
        if (awaitable) {
            completed = awaitable->select_error(CompletionReason::kBackendError, result.error());
        } else {
            detail::store_backend_error(m_last_error_code,
                io_error_code_from_error(result.error()), system_code_from_error(result.error()));
        }
    }

    if (!more) {
        controller->m_accept_multishot_handle = nullptr;
        controller->m_accept_multishot_armed = false;
        bool rearmed = false;
        if (controller->m_handle != GHandle::invalid() && !m_accept_stopping) {
            const int ret = submit_multishot_accept(controller);
            if (ret == 0) {
                rearmed = true;
            } else {
                if (awaitable && awaitable->select_error(CompletionReason::kBackendError,
                        IOError(kAcceptFailed, negative_ret_or_errno(ret)))) {
                    completed = true;
                } else {
                    detail::store_backend_error(m_last_error_code, kAcceptFailed, negative_ret_or_errno(ret));
                }
            }
        }
        if (!rearmed && controller->m_sqe_state[IOController::READ] != nullptr) {
            m_accept_registrations.erase(controller->m_sqe_state[IOController::READ]);
        }
    }
    // 先完成资源重挂/错误记账，再断开 frame 入口。原请求由 terminal guard
    // 独立 recycle；MORE 完成单次 accept 不等待、更不回收持久请求。
    if (completed) {
        auto resume = detach_accept(*awaitable);
        if (!resume) {
            detail::store_backend_error(m_last_error_code, kNotReady, EINVAL);
            return;
        }
        std::move(*resume).resume();
    }
}

// 等待者可能在提交后被替换。仅当当前读能接收整块且没有更早的数据时直接交付。
static bool copy_to_exact_reader(AwaitableBase* base, const char* data, size_t length) noexcept {
    if (base == nullptr || base->m_sqe_type != SEQUENCE || data == nullptr) {
        return false;
    }
    auto* task = static_cast<SequenceAwaitableBase*>(base)->front();
    if (!task || task->type != RECV || !task->context || !task->context->m_exact_stream) {
        return false;
    }
    auto* recv = static_cast<RecvIOContext*>(task->context);
    if (length > recv->m_length) {
        return false;
    }
    std::memcpy(recv->m_buffer, data, length);
    return true;
}

void IOUringReactor::process_recv_completion(IOController* controller,
                                           AwaitableBase* base,
                                           struct io_uring_cqe* cqe) {
    if (controller == nullptr) {
        return;
    }

    const bool more = (cqe->flags & IORING_CQE_F_MORE) != 0;
    const bool cancelled = (-cqe->res == ECANCELED);
    const bool buffer_exhausted = (-cqe->res == ENOBUFS);
    const bool transient =
        (-cqe->res == EAGAIN || -cqe->res == EWOULDBLOCK || -cqe->res == EINTR);

    bool copied = false;
    if (cqe->res > 0) {
        controller->m_recv_buffer_exhausted = false;
        if ((cqe->flags & IORING_CQE_F_BUFFER) == 0) {
            ReadyRecvChunk chunk;
            chunk.kind = ReadyRecvChunk::Kind::Error;
            chunk.result = std::unexpected(IOError(kRecvFailed, static_cast<uint32_t>(EINVAL)));
            controller->enqueue_ready_recv(std::move(chunk));
        } else {
            const uint16_t bid = cqe_buffer_id(cqe);
            auto* pool = recv_buffer_pool(m_recv_buffer_pool);
            auto* data = pool != nullptr ? pool->data(bid) : nullptr;
            const auto length = static_cast<size_t>(cqe->res);
            copied = controller->m_ready_recvs.empty() &&
                     copy_to_exact_reader(base, data, length);
            if (copied) {
                pool->recycle(bid);
            } else {
                ReadyRecvChunk chunk;
                chunk.owner = m_recv_buffer_pool;
                chunk.data = data;
                chunk.bid = bid;
                chunk.length = length;
                chunk.kind = ReadyRecvChunk::Kind::Buffer;
                chunk.recycle = recycle_recv_buffer;
                if (chunk.data == nullptr) {
                    chunk.release();
                    chunk.kind = ReadyRecvChunk::Kind::Error;
                    chunk.result = std::unexpected(IOError(kRecvFailed, static_cast<uint32_t>(EINVAL)));
                }
                controller->enqueue_ready_recv(std::move(chunk));
            }
        }
    } else {
        if ((cqe->flags & IORING_CQE_F_BUFFER) != 0) {
            recycle_recv_buffer(m_recv_buffer_pool, cqe_buffer_id(cqe));
        }
        if (buffer_exhausted) {
            controller->m_recv_buffer_exhausted = true;
        }
        if (cqe->res == 0) {
            ReadyRecvChunk chunk;
            chunk.kind = ReadyRecvChunk::Kind::Eof;
            chunk.result = static_cast<size_t>(0);
            controller->enqueue_ready_recv(std::move(chunk));
        } else if (!transient && !buffer_exhausted && !cancelled) {
            ReadyRecvChunk chunk;
            chunk.kind = ReadyRecvChunk::Kind::Error;
            chunk.result = std::unexpected(IOError(kRecvFailed, static_cast<uint32_t>(-cqe->res)));
            controller->enqueue_ready_recv(std::move(chunk));
        }
    }

    if (base != nullptr && !cancelled) {
        if (base->m_sqe_type == RECV) {
            auto* awaitable = static_cast<RecvAwaitable*>(base);
            if (controller->try_consume_ready_recv(awaitable->m_buffer,
                                                   awaitable->m_length,
                                                   awaitable->m_result)) {
                controller->remove_awaitable(RECV);
                complete_and_wake(awaitable);
            }
        } else if (base->m_sqe_type == READV) {
            auto* awaitable = static_cast<ReadvAwaitable*>(base);
            if (controller->try_consume_ready_readv(awaitable->m_iovecs.data(),
                                                    awaitable->m_iovecs.size(),
                                                    awaitable->m_result)) {
                controller->remove_awaitable(READV);
                complete_and_wake(awaitable);
            }
        } else if (base->m_sqe_type == SEQUENCE) {
            auto* sequence = static_cast<SequenceAwaitableBase*>(base);
            auto* task = sequence->front();
            const auto event_type = sequence->active_event_type();
            int ready_res = cqe->res;
            if (task != nullptr && task->context != nullptr &&
                (event_type == RECV || event_type == READV) &&
                (copied || consume_ready_for_sequence(controller, event_type, task->context, ready_res))) {
                controller->m_awaitable[IOController::READ] = nullptr;
                io_uring_cqe ready_cqe{};
                ready_cqe.res = ready_res;
                const auto progress = sequence->on_active_event(&ready_cqe, controller->m_handle);
                if (progress == SequenceProgress::kCompleted) {
                    sequence->on_completed();
                    sequence->m_waker.wake_up();
                } else if (more) {
                    const int ret = add_sequence(controller);
                    if (ret < 0) {
                        io_uring_cqe err_cqe{};
                        err_cqe.res = ret;
                        const auto err_progress =
                            sequence->on_active_event(&err_cqe, controller->m_handle);
                        if (err_progress != SequenceProgress::kCompleted) {
                            const uint32_t sys = negative_ret_or_errno(ret);
                            detail::store_backend_error(m_last_error_code, kNotReady, sys);
                            if (!sequence->m_error.has_value()) {
                                sequence->m_error = IOError(kNotReady, sys);
                            }
                        }
                        sequence->on_completed();
                        sequence->m_waker.wake_up();
                    }
                } else {
                    controller->m_awaitable[IOController::READ] = sequence;
                }
            }
        }
    }

    if (more) {
        if (controller->m_awaitable[IOController::READ] == nullptr &&
            controller->m_sequence_owner[IOController::READ] == nullptr &&
            controller->m_ready_recvs.size() >= kReadyRecvHighWaterMark &&
            controller->m_buffer_recv_handle != nullptr) {
            if (struct io_uring_sqe* cancel_sqe = acquire_sqe(); cancel_sqe != nullptr) {
                io_uring_prep_cancel64(
                    cancel_sqe,
                    reinterpret_cast<uint64_t>(controller->m_buffer_recv_handle),
                    0);
                io_uring_sqe_set_data(cancel_sqe, nullptr);
            }
        }
        return;
    }

    controller->m_buffer_recv_handle = nullptr;
    // multishot recv 终止（超时撤销、缓冲区耗尽或内核结束请求）时，若读槽位仍有等待方，
    // 立即按当前等待方类型重挂；若因 -ENOBUFS 耗尽，则直接回退到调用方缓冲区的单次读，避免 100% CPU 活锁！
    auto* current_base = static_cast<AwaitableBase*>(controller->m_awaitable[IOController::READ]);
    if (current_base == nullptr ||
        controller->m_handle == GHandle::invalid()) {
        return;
    }

    if (current_base->m_sqe_type == RECV) {
        auto* awaitable = static_cast<RecvAwaitable*>(current_base);
        int ret = 0;
        if (buffer_exhausted || !m_recv_buffer_pool) {
            controller->m_recv_buffer_exhausted = false;
            ret = add_recv_one_shot(controller, awaitable);
        } else {
            ret = add_recv(controller);
        }
        if (ret == kImmediateReady) {
            controller->remove_awaitable(RECV);
            complete_and_wake(awaitable);
        } else if (ret < 0) {
            awaitable->m_result =
                std::unexpected(IOError(kRecvFailed, negative_ret_or_errno(ret)));
            controller->remove_awaitable(RECV);
            complete_and_wake(awaitable);
        }
    } else if (current_base->m_sqe_type == READV) {
        auto* awaitable = static_cast<ReadvAwaitable*>(current_base);
        int ret = 0;
        if (buffer_exhausted) {
            controller->m_recv_buffer_exhausted = false;
            ret = add_readv_one_shot(controller, awaitable);
        } else {
            ret = add_readv(controller);
        }
        if (ret == kImmediateReady) {
            controller->remove_awaitable(READV);
            complete_and_wake(awaitable);
        } else if (ret < 0) {
            awaitable->m_result =
                std::unexpected(IOError(kRecvFailed, negative_ret_or_errno(ret)));
            controller->remove_awaitable(READV);
            complete_and_wake(awaitable);
        }
    } else if (current_base->m_sqe_type == SEQUENCE) {
        auto* sequence = static_cast<SequenceAwaitableBase*>(current_base);
        controller->m_awaitable[IOController::READ] = nullptr;
        const int ret = add_sequence(controller);
        if (ret < 0) {
            io_uring_cqe err_cqe{};
            err_cqe.res = ret;
            const auto err_progress = sequence->on_active_event(&err_cqe, controller->m_handle);
            if (err_progress != SequenceProgress::kCompleted) {
                const uint32_t sys = negative_ret_or_errno(ret);
                detail::store_backend_error(m_last_error_code, kNotReady, sys);
                if (!sequence->m_error.has_value()) {
                    sequence->m_error = IOError(kNotReady, sys);
                }
            }
            sequence->on_completed();
            sequence->m_waker.wake_up();
        }
    }
}

void IOUringReactor::process_recv_from_completion(
    [[maybe_unused]] IOController* controller,
    [[maybe_unused]] RecvFromAwaitable* awaitable,
    [[maybe_unused]] SqeRequestHandle* handle,
    [[maybe_unused]] struct io_uring_cqe* cqe)
{
#if !GALAY_HAS_IO_URING_RECVMSG_MULTISHOT
    return;
#else
    if (controller == nullptr || handle == nullptr || cqe == nullptr) {
        return;
    }

    const bool more = (cqe->flags & IORING_CQE_F_MORE) != 0;
    const bool cancelled = cqe->res == -ECANCELED;
    const bool buffer_exhausted = cqe->res == -ENOBUFS;
    const bool transient = cqe->res == -EAGAIN || cqe->res == -EWOULDBLOCK ||
                           cqe->res == -EINTR;
    const bool unsupported = cqe->res == -EOPNOTSUPP ||
                             (cqe->res == -EINVAL && !m_recvmsg_multishot_confirmed);

    if (cqe->res >= 0) {
        m_recvmsg_multishot_confirmed = true;
        ReadyRecvDatagram datagram;
        if ((cqe->flags & IORING_CQE_F_BUFFER) == 0 || !m_recvfrom_buffer_pool) {
            datagram.kind = ReadyRecvDatagram::Kind::Error;
            datagram.result = std::unexpected(
                IOError(kRecvFailed, static_cast<uint32_t>(EINVAL)));
        } else {
            const uint16_t bid = cqe_buffer_id(cqe);
            auto* pool = recv_buffer_pool(m_recvfrom_buffer_pool);
            datagram.owner = m_recvfrom_buffer_pool;
            datagram.recycle = recycle_recv_buffer;
            datagram.bid = bid;
            datagram.data = pool != nullptr ? pool->data(bid) : nullptr;

            auto* message = handle->arena != nullptr
                ? handle->arena->recv_from_message()
                : nullptr;
            auto* output = datagram.data != nullptr && message != nullptr
                ? io_uring_recvmsg_validate(datagram.data, cqe->res, message)
                : nullptr;
            if (output == nullptr || output->namelen < sizeof(sa_family_t)) {
                datagram.release();
                datagram.kind = ReadyRecvDatagram::Kind::Error;
                datagram.result = std::unexpected(
                    IOError(kRecvFailed, static_cast<uint32_t>(EINVAL)));
            } else {
                const size_t source_length = std::min(
                    {static_cast<size_t>(output->namelen),
                     static_cast<size_t>(message->msg_namelen),
                     sizeof(datagram.source)});
                std::memset(&datagram.source, 0, sizeof(datagram.source));
                std::memcpy(&datagram.source,
                            io_uring_recvmsg_name(output),
                            source_length);
                datagram.data = static_cast<char*>(io_uring_recvmsg_payload(output, message));
                datagram.length = io_uring_recvmsg_payload_length(output, cqe->res, message);
            }
        }
        controller->enqueue_ready_recv_from(std::move(datagram));
    } else {
        if ((cqe->flags & IORING_CQE_F_BUFFER) != 0) {
            recycle_recv_buffer(m_recvfrom_buffer_pool, cqe_buffer_id(cqe));
        }
        if (!transient && !buffer_exhausted && !cancelled && !unsupported) {
            ReadyRecvDatagram datagram;
            datagram.kind = ReadyRecvDatagram::Kind::Error;
            datagram.result = std::unexpected(
                IOError(kRecvFailed, static_cast<uint32_t>(-cqe->res)));
            controller->enqueue_ready_recv_from(std::move(datagram));
        }
    }

    bool delivered = false;
    if (awaitable != nullptr && !cancelled && !controller->m_recvfrom_result_assigned &&
        controller->try_consume_ready_recv_from(awaitable->m_buffer,
                                            awaitable->m_length,
                                            awaitable->m_from,
                                            awaitable->m_result)) {
        delivered = true;
        controller->remove_awaitable(RECVFROM);
        complete_and_wake(awaitable);
    }

    if (more) {
        if (controller->m_awaitable[IOController::READ] == nullptr &&
            controller->m_sequence_owner[IOController::READ] == nullptr &&
            controller->m_ready_recvfrom.size() >= kReadyRecvHighWaterMark &&
            controller->m_recvfrom_multishot_handle != nullptr) {
            if (struct io_uring_sqe* cancel_sqe = acquire_sqe(); cancel_sqe != nullptr) {
                io_uring_prep_cancel64(
                    cancel_sqe,
                    reinterpret_cast<uint64_t>(controller->m_recvfrom_multishot_handle),
                    0);
                io_uring_sqe_set_data(cancel_sqe, nullptr);
            }
        }
        return;
    }

    controller->m_recvfrom_multishot_handle = nullptr;
    controller->m_recvfrom_multishot_armed = false;
    if (unsupported) {
        m_recvmsg_multishot_supported = false;
        m_recvmsg_multishot_confirmed = false;
    }
    // multishot recvmsg 终止（含超时撤销或 -ENOBUFS）时，若当前仍有新的 recvfrom 在等待，必须立即重挂。
    if (controller->m_handle == GHandle::invalid() || awaitable == nullptr || delivered ||
        controller->m_awaitable[IOController::READ] != awaitable) {
        return;
    }

    int ret = 0;
    if (m_recvmsg_multishot_supported && !buffer_exhausted) {
        ret = submit_multishot_recv_from(controller);
    } else {
        ret = add_recv_from_one_shot(controller, awaitable);
    }
    if (ret < 0) {
        awaitable->m_result =
            std::unexpected(IOError(kRecvFailed, negative_ret_or_errno(ret)));
        controller->remove_awaitable(RECVFROM);
        complete_and_wake(awaitable);
    }
#endif
}

}  // namespace galay::kernel

#endif  // USE_IOURING
