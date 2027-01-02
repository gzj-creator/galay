/**
 * @file io_engine.h
 * @brief 跨平台统一协程 I/O 编排引擎（同时覆盖 Readiness 与 Proactor 后端）
 */

#ifndef GALAY_KERNEL_IO_ENGINE_H
#define GALAY_KERNEL_IO_ENGINE_H

#include "../common/defn.hpp"
#include "../common/error.h"
#include "../common/poller/poller.h"
#include "io_controller.hpp"
#include "wake_coordinator.h"

#if defined(USE_EPOLL) || defined(USE_IOURING)
#include "operation_completion.hpp"
#endif

#include <atomic>
#include <concepts>
#include <cstdint>
#include <expected>
#include <optional>
#include <vector>

namespace galay::async { struct AioBatchState; }

namespace galay::kernel {

struct AwaitableBase;
struct IOContextBase;

namespace detail {

struct PollErrorBridge {
    static constexpr IOErrorCode map_io_code(const poller::PollError& err) noexcept {
        switch (err.code) {
            case poller::PollErrorCode::kTimeout:         return kTimeout;
            case poller::PollErrorCode::kClosed:          return kClosed;
            case poller::PollErrorCode::kNoMemory:        return kOutOfMemory;
            case poller::PollErrorCode::kInvalidArg:      return kParamInvalid;
            case poller::PollErrorCode::kAgain:
            case poller::PollErrorCode::kInterrupted:
            case poller::PollErrorCode::kQueueFull:
            case poller::PollErrorCode::kBusy:
            case poller::PollErrorCode::kBufferExhausted: return kNotReady;
            default:                                      break;
        }
        switch (err.op) {
            case poller::PollOp::kOpen:       return kOpenFailed;
            case poller::PollOp::kAccept:     return kAcceptFailed;
            case poller::PollOp::kConnect:    return kConnectFailed;
            case poller::PollOp::kRecv:
            case poller::PollOp::kRecvFrom:   return kRecvFailed;
            case poller::PollOp::kSend:       return kSendFailed;
            case poller::PollOp::kFileRead:
            case poller::PollOp::kVnodeWatch: return kReadFailed;
            case poller::PollOp::kFileWrite:  return kWriteFailed;
            case poller::PollOp::kClose:      return kDisconnectError;
            default:                          return kNotReady;
        }
    }

    static IOError to_io_error(const poller::PollError& err) noexcept {
        return IOError(map_io_code(err), static_cast<uint32_t>(poller::PollErrorFactory::to_errno(err)));
    }

    static void store_poller_error(std::atomic<uint64_t>& last_error_code,
                                   const poller::PollError& err) noexcept {
        if (err.ok()) return;
        IOError mapped = to_io_error(err);
        if (mapped.code() == 0) {
            mapped = IOError(kNotReady, static_cast<uint32_t>(poller::PollErrorFactory::to_errno(err)));
        }
        last_error_code.store(mapped.code(), std::memory_order_release);
    }
};

inline void store_backend_error(std::atomic<uint64_t>& last_error_code,
                                IOErrorCode error_code,
                                uint32_t system_code) noexcept {
    uint64_t code = IOError(error_code, system_code).code();
    if (code == 0) code = IOError(kNotReady, system_code).code();
    last_error_code.store(code, std::memory_order_release);
}

inline auto load_backend_error(const std::atomic<uint64_t>& last_error_code)
    -> std::optional<IOError> {
    const uint64_t code = last_error_code.load(std::memory_order_acquire);
    if (code == 0) return std::nullopt;
    return IOError(static_cast<IOErrorCode>(code & 0xffffffffu),
                   static_cast<uint32_t>(code >> 32));
}

}  // namespace detail

struct IoEngineTestAccess;

class IoEngine {
public:
#if defined(USE_IOURING)
    using PollerType = poller::IoUringPoller;
    static_assert(poller::CompletionPollerConcept<PollerType>);
#elif defined(USE_EPOLL)
    using PollerType = poller::EpollPoller;
    static_assert(poller::PollerConcept<PollerType>);
#elif defined(USE_KQUEUE)
    using PollerType = poller::KqueuePoller;
    static_assert(poller::PollerConcept<PollerType>);
#else
    using PollerType = poller::DefaultPoller;
    static_assert(poller::PollerConcept<PollerType>);
#endif
    static constexpr bool kIsNativeCompletion =
        (PollerType::kStaticCaps & poller::kCapNativeCompletion) != 0;

    IoEngine(int capacity, std::atomic<uint64_t>& last_error_code) noexcept;
    ~IoEngine() noexcept;

    IoEngine(const IoEngine&) = delete;
    IoEngine& operator=(const IoEngine&) = delete;

    void notify() noexcept;
    GHandle get_handle() const noexcept;
    GHandle get_poll_handle() const noexcept;
    std::expected<void, IOError> start();

    int add_accept(IOController* controller);
#if defined(USE_EPOLL) || defined(USE_IOURING)
    bool submit_accept(AcceptAwaitable& awaitable, Waker&& waker);
    std::expected<ResumeCapability, OperationError> detach_accept(AcceptAwaitable& awaitable);
    void timeout_accept(AcceptAwaitable& awaitable);
#endif
    void stop_accepts();
    void stop_non_accepts();

    int add_connect(IOController* controller);
    int add_recv(IOController* controller);
    int add_send(IOController* controller);
    int add_readv(IOController* controller);
    int add_writev(IOController* controller);
    int add_close(IOController* controller);
    int add_file_read(IOController* controller);
    int add_file_write(IOController* controller);
    int add_recv_from(IOController* controller);
    int add_send_to(IOController* controller);
    int add_file_watch(IOController* controller);
    int add_send_file(IOController* controller);
    int add_sequence(IOController* controller);
    int remove(IOController* controller, IOController::Index slot);
    int flush_pending_changes();

#ifdef USE_EPOLL
    int add_aio(IOController* controller, async::AioBatchState* batch);
    Waker detach_aio(IOController* controller);
#endif
#ifdef USE_KQUEUE
    int rebind_vnode_watches(IOController* controller);
    void unbind_vnode_watch_fd(IOController* controller, int fd) noexcept;
    void unbind_all_vnode_watches(IOController* controller) noexcept;
#endif

    void poll(uint64_t timeout_ns, WakeCoordinator& wake_coordinator);

private:
    friend struct IoEngineTestAccess;

    void detach_all_controllers() noexcept;

#if !defined(USE_IOURING)
    uint8_t build_readiness_mask(IOController* controller) const noexcept;
    int apply_readiness_watch(IOController* controller, uint8_t mask, uint32_t flags);
    int arm_persistent_read(IOController* controller);
    int arm_persistent_write(IOController* controller);
    void sync_readiness_events(IOController* controller);
    void dispatch_readiness_event(const poller::PollEvent& ev) noexcept;
    void handle_deferred_registration_error(const poller::PollEvent& ev,
#if defined(USE_EPOLL)
                                            std::vector<ResumeCapability>& resumes,
#endif
                                            std::vector<Waker>& wakers);
#else
    static constexpr size_t kRecvBufferSize         = 4096;
    static constexpr size_t kStagedSendLimit        = 2048;
    static constexpr size_t kReadyRecvHighWaterMark = 16;

    int close_controller_detached(IOController* controller,
                                  std::vector<ResumeCapability>& accept_resumes,
                                  std::vector<Waker>& non_accept_wakers);
    int submit_multishot_accept(IOController* controller);
    int submit_buffer_recv(IOController* controller, size_t length = 0);
    int submit_multishot_recv_from(IOController* controller);
    int submit_poll_one_shot(IOController* controller, IOController::Index slot, uint8_t mask);
    int submit_sequence_step(IOController::Index slot,
                             IOEventType type,
                             IOContextBase* ctx,
                             IOController* controller,
                             SequenceAwaitableBase* owner);
    void dispatch_uring_event(const poller::PollEvent& ev) noexcept;
    void process_uring_accept(IOController* controller,
                              AcceptAwaitable* awaitable,
                              const poller::PollEvent& ev) noexcept;
    void process_uring_recv(IOController* controller,
                            AwaitableBase* base,
                            const poller::PollEvent& ev) noexcept;
    void process_uring_recv_from(IOController* controller,
                                 RecvFromAwaitable* awaitable,
                                 const poller::PollEvent& ev) noexcept;
    void bind_controller_owner(IOController* controller) noexcept;
#endif

    PollerType m_poller{};
    int m_capacity = 0;
    std::atomic<uint64_t>& m_last_error_code;
    uint32_t m_next_accept_generation = 1;
    bool m_accept_stopping = false;
};

}  // namespace galay::kernel

#endif  // GALAY_KERNEL_IO_ENGINE_H
