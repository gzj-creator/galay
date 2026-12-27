/**
 * @file kqueue_reactor.cc
 * @brief macOS/BSD kqueue reactor 实现
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 使用 BSD kqueue 实现 IO 事件注册、稳定注册入口管理、
 * sequence 感兴趣位同步和事件分发。
 */

#include "kqueue_reactor.h"

#ifdef USE_KQUEUE

#include "awaitable.h"
#include "../common/log_macro.h"

#include <algorithm>
#include <cerrno>
#include <expected>

namespace galay::kernel {

namespace {

inline bool sequence_mask_uses_slot(uint8_t mask, IOController::Index slot) {
    return (mask & detail::sequence_slot_mask(slot)) != 0;
}

inline uint8_t simple_event_mask(IOEventType type) {
    const uint32_t value = static_cast<uint32_t>(type);
    uint8_t mask = 0;
    if ((value & (ACCEPT | RECV | READV | RECVFROM | FILEREAD)) != 0) {
        mask = static_cast<uint8_t>(mask | detail::sequence_slot_mask(IOController::READ));
    }
    if ((value & (CONNECT | SEND | WRITEV | SENDTO | FILEWRITE | SENDFILE)) != 0) {
        mask = static_cast<uint8_t>(mask | detail::sequence_slot_mask(IOController::WRITE));
    }
    return mask;
}

inline unsigned int to_kqueue_vnode_fflags(uint32_t events) {
    unsigned int fflags = 0;
    constexpr uint32_t kWriteLikeEvents =
        static_cast<uint32_t>(FileWatchEvent::Modify) |
        static_cast<uint32_t>(FileWatchEvent::Create) |
        static_cast<uint32_t>(FileWatchEvent::Delete) |
        static_cast<uint32_t>(FileWatchEvent::MovedFrom) |
        static_cast<uint32_t>(FileWatchEvent::MovedTo);
    if ((events & kWriteLikeEvents) != 0) {
        fflags |= (NOTE_WRITE | NOTE_EXTEND);
    }
    if (events & static_cast<uint32_t>(FileWatchEvent::DeleteSelf)) {
        fflags |= NOTE_DELETE;
    }
    if (events & static_cast<uint32_t>(FileWatchEvent::MoveSelf)) {
        fflags |= NOTE_RENAME;
    }
    if (events & static_cast<uint32_t>(FileWatchEvent::Attrib)) {
        fflags |= NOTE_ATTRIB;
    }
    return fflags;
}

template <typename AwaitableT>
inline void fail_slot_leaf_awaitable(IOController* controller,
                                     AwaitableT* target,
                                     IOEventType event,
                                     IOErrorCode code,
                                     uint32_t sys_error,
                                     std::vector<Waker>& wakers) noexcept {
    if (target == nullptr) {
        return;
    }
    target->m_result = std::unexpected(IOError(code, sys_error));
    target->cancel_bound_timeout_timer();
    controller->remove_awaitable(event);
    target->m_controller = nullptr;
    wakers.push_back(std::move(target->m_waker));
}

inline void fail_controller_slot_on_register_error(IOController* controller,
                                                   IOController::Index slot,
                                                   uint32_t sys_error,
                                                   std::vector<Waker>& wakers) noexcept {
    if (controller == nullptr) {
        return;
    }
    const uint8_t slot_bit = detail::sequence_slot_mask(slot);
    controller->m_simple_armed_mask &= static_cast<uint8_t>(~slot_bit);
    controller->m_sequence_armed_mask &= static_cast<uint8_t>(~slot_bit);

    const uint32_t type_bits = static_cast<uint32_t>(controller->m_type);
    if (slot == IOController::READ) {
        if ((type_bits & ACCEPT) != 0) {
            fail_slot_leaf_awaitable(
                controller, controller->get_awaitable<AcceptAwaitable>(), ACCEPT, kAcceptFailed, sys_error, wakers);
        } else if (controller->m_awaitable[IOController::READ] != nullptr &&
                   controller->m_awaitable[IOController::READ] != controller->m_sequence_owner[IOController::READ]) {
            if ((type_bits & RECV) != 0) {
                fail_slot_leaf_awaitable(
                    controller, controller->get_awaitable<RecvAwaitable>(), RECV, kRecvFailed, sys_error, wakers);
            } else if ((type_bits & READV) != 0) {
                fail_slot_leaf_awaitable(
                    controller, controller->get_awaitable<ReadvAwaitable>(), READV, kRecvFailed, sys_error, wakers);
            } else if ((type_bits & RECVFROM) != 0) {
                fail_slot_leaf_awaitable(
                    controller, controller->get_awaitable<RecvFromAwaitable>(), RECVFROM, kRecvFailed, sys_error, wakers);
            } else if ((type_bits & FILEREAD) != 0) {
                fail_slot_leaf_awaitable(
                    controller, controller->get_awaitable<FileReadAwaitable>(), FILEREAD, kReadFailed, sys_error, wakers);
            } else if ((type_bits & FILEWATCH) != 0) {
                fail_slot_leaf_awaitable(
                    controller, controller->get_awaitable<FileWatchAwaitable>(), FILEWATCH, kReadFailed, sys_error, wakers);
            }
        }
    } else {
        if (controller->m_awaitable[IOController::WRITE] != nullptr &&
            controller->m_awaitable[IOController::WRITE] != controller->m_sequence_owner[IOController::WRITE]) {
            if ((type_bits & CONNECT) != 0) {
                fail_slot_leaf_awaitable(
                    controller, controller->get_awaitable<ConnectAwaitable>(), CONNECT, kConnectFailed, sys_error, wakers);
            } else if ((type_bits & SEND) != 0) {
                fail_slot_leaf_awaitable(
                    controller, controller->get_awaitable<SendAwaitable>(), SEND, kSendFailed, sys_error, wakers);
            } else if ((type_bits & WRITEV) != 0) {
                fail_slot_leaf_awaitable(
                    controller, controller->get_awaitable<WritevAwaitable>(), WRITEV, kSendFailed, sys_error, wakers);
            } else if ((type_bits & SENDFILE) != 0) {
                fail_slot_leaf_awaitable(
                    controller, controller->get_awaitable<SendFileAwaitable>(), SENDFILE, kSendFailed, sys_error, wakers);
            } else if ((type_bits & FILEWRITE) != 0) {
                fail_slot_leaf_awaitable(
                    controller, controller->get_awaitable<FileWriteAwaitable>(), FILEWRITE, kWriteFailed, sys_error, wakers);
            } else if ((type_bits & SENDTO) != 0) {
                fail_slot_leaf_awaitable(
                    controller, controller->get_awaitable<SendToAwaitable>(), SENDTO, kSendFailed, sys_error, wakers);
            }
        }
    }

    if (auto* seq_owner = controller->m_sequence_owner[slot];
        seq_owner != nullptr && seq_owner->waits_on(slot)) {
        seq_owner->m_error = IOError(kNotReady, sys_error);
        seq_owner->on_completed();
        (void)detail::sync_sequence_interest_mask(controller);
        wakers.push_back(std::move(seq_owner->m_waker));
    }
}

}  // namespace

KqueueReactor::RegistrationEntry* KqueueReactor::find_entry(int fd) noexcept {
    if (fd < 0) {
        return nullptr;
    }
    const size_t chunk = static_cast<size_t>(fd) >> kFdChunkShift;
    if (chunk >= m_fd_chunks.size() || !m_fd_chunks[chunk]) {
        return nullptr;
    }
    return &(*m_fd_chunks[chunk])[static_cast<size_t>(fd) & kFdChunkMask];
}

KqueueReactor::RegistrationEntry* KqueueReactor::ensure_entry(int fd) {
    if (fd < 0) {
        return nullptr;
    }
    const size_t chunk = static_cast<size_t>(fd) >> kFdChunkShift;
    if (chunk >= m_fd_chunks.size()) {
        m_fd_chunks.resize(chunk + 1);
    }
    if (!m_fd_chunks[chunk]) {
        m_fd_chunks[chunk] = std::make_unique<std::array<RegistrationEntry, kFdChunkSize>>();
    }
    return &(*m_fd_chunks[chunk])[static_cast<size_t>(fd) & kFdChunkMask];
}

KqueueReactor::RegistrationEntry* KqueueReactor::registration_entry_for_controller(IOController* controller) {
    if (controller == nullptr || controller->m_handle == GHandle::invalid()) {
        return nullptr;
    }

    auto* entry = ensure_entry(controller->m_handle.fd);
    if (entry == nullptr) {
        return nullptr;
    }
    if (entry->controller != controller) {
        entry->generation = entry->generation == UINT32_MAX ? 1u : (entry->generation + 1u);
    }
    controller->bind_registration_owner_slot(&entry->controller);
    return entry;
}

void KqueueReactor::retire_registration_entry(IOController* controller) {
    if (controller == nullptr || controller->m_handle == GHandle::invalid()) {
        return;
    }

    auto* entry = find_entry(controller->m_handle.fd);
    if (entry == nullptr || entry->controller != controller) {
        return;
    }

    controller->release_registration_owner_slot();
    entry->generation = entry->generation == UINT32_MAX ? 1u : (entry->generation + 1u);
}

KqueueReactor::KqueueReactor(int max_events, std::atomic<uint64_t>& last_error_code)
    : m_max_events(max_events)
    , m_last_error_code(last_error_code) {
    m_pending_changes.reserve(BATCH_THRESHOLD);
}

std::expected<void, IOError> KqueueReactor::start()
{
    m_accept_stopping = false;
    if (m_kqueue_fd != -1) {
        return {};
    }

    m_kqueue_fd = kqueue();
    if (m_kqueue_fd == -1) {
        detail::store_backend_error(m_last_error_code, kOpenFailed, static_cast<uint32_t>(errno));
        return std::unexpected(IOError(kOpenFailed, static_cast<uint32_t>(errno)));
    }

    struct kevent ev;
    EV_SET(&ev, WAKE_IDENT, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    if (kevent(m_kqueue_fd, &ev, 1, nullptr, 0, nullptr) < 0) {
        const uint32_t registration_errno = static_cast<uint32_t>(errno);
        const int close_result = galay_close(m_kqueue_fd);
        if (close_result != 0) {
            detail::store_backend_error(
                m_last_error_code, kDisconnectError, static_cast<uint32_t>(errno));
        } else {
            detail::store_backend_error(m_last_error_code, kOpenFailed, registration_errno);
        }
        m_kqueue_fd = -1;
        return std::unexpected(IOError(kOpenFailed, registration_errno));
    }

    m_events.resize(m_max_events);
    return {};
}

KqueueReactor::~KqueueReactor() {
    for (auto& chunk : m_fd_chunks) {
        if (!chunk) {
            continue;
        }
        for (auto& entry : *chunk) {
            if (entry.controller != nullptr) {
                if (auto* vstate = entry.controller->m_vnode_watch;
                    vstate != nullptr && vstate->armed_reactor == this) {
                    vstate->armed_events.clear();
                    vstate->armed_reactor = nullptr;
                    vstate->armed_scheduler = nullptr;
                    vstate->armed_generation = 0;
                    vstate->armed_anchor_fd = -1;
                }
                entry.controller->release_registration_owner_slot();
            }
        }
    }
    if (m_kqueue_fd != -1) {
        const int close_result = galay_close(m_kqueue_fd);
        if (close_result != 0) {
            detail::store_backend_error(
                m_last_error_code, kDisconnectError, static_cast<uint32_t>(errno));
        }
    }
}

void KqueueReactor::notify() {
    struct kevent ev;
    EV_SET(&ev, WAKE_IDENT, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
    if (kevent(m_kqueue_fd, &ev, 1, nullptr, 0, nullptr) < 0) {
        detail::store_backend_error(
            m_last_error_code, kNotReady, static_cast<uint32_t>(errno));
    }
}

GHandle KqueueReactor::get_handle() const {
    return {m_kqueue_fd};
}

int KqueueReactor::update_simple_interest(IOController* controller,
                                        IOController::Index slot,
                                        bool desired,
                                        bool rearm) {
    if (controller == nullptr || controller->m_handle == GHandle::invalid()) {
        return -1;
    }

    RegistrationEntry* entry = nullptr;
    if (desired) {
        if (const auto* existing = find_entry(controller->m_handle.fd);
            existing == nullptr || existing->controller != controller) {
            controller->m_simple_armed_mask = 0;
            controller->m_sequence_armed_mask = 0;
        }
        // controller 移动后 fd 不变，重复 arm 也必须把稳定入口重绑到新对象。
        entry = registration_entry_for_controller(controller);
        if (entry == nullptr) {
            return -1;
        }
    }

    const uint8_t slot_mask = detail::sequence_slot_mask(slot);
    const uint8_t old_simple = controller->m_simple_armed_mask;
    const uint8_t new_simple = desired
        ? static_cast<uint8_t>(old_simple | slot_mask)
        : static_cast<uint8_t>(old_simple & ~slot_mask);
    if (!rearm && new_simple == old_simple) {
        return 0;
    }

    const uint8_t old_combined =
        static_cast<uint8_t>(old_simple | controller->m_sequence_armed_mask);
    const uint8_t new_combined =
        static_cast<uint8_t>(new_simple | controller->m_sequence_armed_mask);
    if (rearm || (old_combined & slot_mask) != (new_combined & slot_mask)) {
        const int16_t filter = slot == IOController::READ ? EVFILT_READ : EVFILT_WRITE;
        const uint16_t flags = desired ? static_cast<uint16_t>(EV_ADD | EV_CLEAR)
                                       : static_cast<uint16_t>(EV_DELETE);
        m_pending_changes.push_back(PendingChange{
            .entry = desired ? entry : nullptr,
            .fd = controller->m_handle.fd,
            .filter = filter,
            .flags = flags,
            .fflags = 0,
            .data = 0,
        });
    }
    controller->m_simple_armed_mask = new_simple;

    if (m_pending_changes.size() >= BATCH_THRESHOLD) {
        // flush_pending_changes() 已逐条处理每个失败槽位的错误结果、解绑与唤醒；
        // 不得把整批错误码返回给当前单个调用方的 await_suspend / process_event。
        (void)flush_pending_changes();
    }
    return 0;
}

void KqueueReactor::delete_one_shot_registration(int fd, int16_t filter) {
    struct kevent delete_event;
    EV_SET(&delete_event, fd, filter, EV_DELETE, 0, 0, nullptr);
    const int delete_result = kevent(
        m_kqueue_fd, &delete_event, 1, nullptr, 0, nullptr);
    if (delete_result < 0 && errno != ENOENT) {
        detail::store_backend_error(
            m_last_error_code, kNotReady, static_cast<uint32_t>(errno));
    }
}

void KqueueReactor::discard_pending_changes(IOController* controller) {
    if (controller == nullptr || controller->m_handle == GHandle::invalid()) {
        return;
    }

    const int fd = controller->m_handle.fd;
    auto* entry = find_entry(fd);
    size_t index = 0;
    while (index < m_pending_changes.size()) {
        if (m_pending_changes[index].fd == fd ||
            (entry != nullptr && m_pending_changes[index].entry == entry)) {
            const auto next = m_pending_changes.erase(m_pending_changes.begin() + index);
            index = static_cast<size_t>(next - m_pending_changes.begin());
            continue;
        }
        ++index;
    }
}

void KqueueReactor::discard_pending_changes(IOController* controller, int16_t filter) {
    if (controller == nullptr || controller->m_handle == GHandle::invalid()) {
        return;
    }

    const int fd = controller->m_handle.fd;
    auto* entry = find_entry(fd);
    size_t index = 0;
    while (index < m_pending_changes.size()) {
        if ((m_pending_changes[index].fd == fd ||
             (entry != nullptr && m_pending_changes[index].entry == entry)) &&
            m_pending_changes[index].filter == filter) {
            const auto next = m_pending_changes.erase(m_pending_changes.begin() + index);
            index = static_cast<size_t>(next - m_pending_changes.begin());
            continue;
        }
        ++index;
    }
}

int KqueueReactor::add_accept(IOController* controller) {
    auto* awaitable = controller->get_awaitable<AcceptAwaitable>();
    if (awaitable == nullptr) return -1;
    if (m_accept_stopping) {
        awaitable->m_result = std::unexpected(IOError(kClosed, 0));
        return 1;
    }
    if (awaitable->handle_complete(controller->m_handle)) {
        return 1;
    }
    // 持久挂载 EVFILT_READ | EV_CLEAR，避免每次 accept 往返 EV_ADD / EV_DELETE 系统调用。
    return update_simple_interest(controller, IOController::READ, true);
}

void KqueueReactor::stop_accepts()
{
    m_accept_stopping = true;
    std::vector<Waker> pending;
    for (auto& chunk : m_fd_chunks) {
        if (!chunk) {
            continue;
        }
        for (auto& entry : *chunk) {
            auto* controller = entry.controller;
            if (controller == nullptr || (static_cast<uint32_t>(controller->m_type) & ACCEPT) == 0) {
                continue;
            }
            if (auto* awaitable = controller->get_awaitable<AcceptAwaitable>(); awaitable != nullptr) {
                awaitable->m_result = std::unexpected(IOError(kClosed, 0));
                awaitable->cancel_bound_timeout_timer();
                controller->remove_awaitable(ACCEPT);
                discard_pending_changes(controller);
                controller->m_simple_armed_mask = static_cast<uint8_t>(
                    controller->m_simple_armed_mask & ~detail::sequence_slot_mask(IOController::READ));
                delete_one_shot_registration(controller->m_handle.fd, EVFILT_READ);
                awaitable->m_controller = nullptr;
                if (controller->m_type == IOEventType::INVALID &&
                    (controller->m_simple_armed_mask | controller->m_sequence_armed_mask) == 0) {
                    retire_registration_entry(controller);
                }
                pending.push_back(std::move(awaitable->m_waker));
            }
        }
    }

    // Detach every frame before any wake can resume inline and destroy another listener.
    for (auto& waker : pending) {
        waker.wake_up();
    }
}

void KqueueReactor::stop_non_accepts()
{
    m_pending_changes.clear();
    std::vector<IOController*> controllers;
    for (auto& chunk : m_fd_chunks) {
        if (!chunk) {
            continue;
        }
        for (auto& entry : *chunk) {
            if (entry.controller != nullptr) {
                controllers.push_back(entry.controller);
            }
        }
    }

    std::vector<Waker> pending;
    for (auto* controller : controllers) {
        detail::fail_parked_controller_awaitables(controller, pending);
    }
    for (auto& waker : pending) {
        waker.wake_up();
    }
}

int KqueueReactor::add_connect(IOController* controller) {
    auto* awaitable = controller->get_awaitable<ConnectAwaitable>();
    if (awaitable == nullptr) return -1;
    if (awaitable->handle_complete(controller->m_handle)) {
        return 1;
    }
    auto* entry = registration_entry_for_controller(controller);
    if (entry == nullptr) return -1;
    struct kevent ev;
    EV_SET(&ev, controller->m_handle.fd, EVFILT_WRITE, EV_ADD | EV_CLEAR, 0, 0,
           encode_event_token(controller->m_handle.fd, entry->generation));
    return kevent(m_kqueue_fd, &ev, 1, nullptr, 0, nullptr);
}

int KqueueReactor::add_recv(IOController* controller) {
    auto* awaitable = controller->get_awaitable<RecvAwaitable>();
    if (awaitable == nullptr) return -1;
    if (!std::exchange(awaitable->m_optimistic_tried, false) &&
        awaitable->handle_complete(controller->m_handle)) {
        return 1;
    }
    return update_simple_interest(controller, IOController::READ, true);
}

int KqueueReactor::add_send(IOController* controller) {
    auto* awaitable = controller->get_awaitable<SendAwaitable>();
    if (awaitable == nullptr) return -1;
    if (!std::exchange(awaitable->m_optimistic_tried, false) &&
        awaitable->handle_complete(controller->m_handle)) {
        return 1;
    }
    return update_simple_interest(controller, IOController::WRITE, true);
}

int KqueueReactor::add_readv(IOController* controller) {
    auto* awaitable = controller->get_awaitable<ReadvAwaitable>();
    if (awaitable == nullptr) return -1;
    if (!std::exchange(awaitable->m_optimistic_tried, false) &&
        awaitable->handle_complete(controller->m_handle)) {
        return 1;
    }
    return update_simple_interest(controller, IOController::READ, true);
}

int KqueueReactor::add_writev(IOController* controller) {
    auto* awaitable = controller->get_awaitable<WritevAwaitable>();
    if (awaitable == nullptr) return -1;
    if (!std::exchange(awaitable->m_optimistic_tried, false) &&
        awaitable->handle_complete(controller->m_handle)) {
        return 1;
    }
    return update_simple_interest(controller, IOController::WRITE, true);
}

int KqueueReactor::add_close(IOController* controller) {
    if (controller == nullptr || controller->m_handle == GHandle::invalid()) {
        return 0;
    }

    const int fd = controller->m_handle.fd;
    discard_pending_changes(controller);

    Waker accept_waker;
    if ((static_cast<uint32_t>(controller->m_type) & ACCEPT) != 0) {
        if (auto* awaitable = controller->get_awaitable<AcceptAwaitable>(); awaitable != nullptr) {
            awaitable->m_result = std::unexpected(IOError(kClosed, 0));
            awaitable->cancel_bound_timeout_timer();
            controller->remove_awaitable(ACCEPT);
            awaitable->m_controller = nullptr;
            accept_waker = std::move(awaitable->m_waker);
        }
    }

    const bool has_filewatch = (static_cast<uint32_t>(controller->m_type) & FILEWATCH) != 0;
    const auto* filewatch_awaitable =
        has_filewatch ? controller->get_awaitable<FileWatchAwaitable>() : nullptr;

    retire_registration_entry(controller);
    const uint8_t armed_mask = static_cast<uint8_t>(
        controller->m_simple_armed_mask |
        controller->m_sequence_armed_mask |
        simple_event_mask(controller->m_type));
    std::vector<struct kevent> evs;
    evs.reserve(4);
    if (sequence_mask_uses_slot(armed_mask, IOController::READ)) {
        struct kevent ev{};
        EV_SET(&ev, fd, EVFILT_READ, EV_DELETE, 0, 0, nullptr);
        evs.push_back(ev);
    }
    if (sequence_mask_uses_slot(armed_mask, IOController::WRITE)) {
        struct kevent ev{};
        EV_SET(&ev, fd, EVFILT_WRITE, EV_DELETE, 0, 0, nullptr);
        evs.push_back(ev);
    }
    if (auto* vstate = controller->m_vnode_watch; vstate != nullptr) {
        if (!vstate->armed_events.empty()) {
            for (const auto& [watch_fd, _] : vstate->armed_events) {
                struct kevent ev{};
                EV_SET(&ev, watch_fd, EVFILT_VNODE, EV_DELETE, 0, 0, nullptr);
                evs.push_back(ev);
            }
        } else if (has_filewatch) {
            struct kevent ev{};
            EV_SET(&ev, fd, EVFILT_VNODE, EV_DELETE, 0, 0, nullptr);
            evs.push_back(ev);
        }
        vstate->armed_events.clear();
        vstate->armed_reactor = nullptr;
        vstate->armed_scheduler = nullptr;
        vstate->armed_generation = 0;
        vstate->armed_anchor_fd = -1;
    } else if (has_filewatch) {
        if (filewatch_awaitable != nullptr &&
            filewatch_awaitable->m_watch_events != nullptr &&
            !filewatch_awaitable->m_watch_events->empty()) {
            for (const auto& [watch_fd, _] : *filewatch_awaitable->m_watch_events) {
                struct kevent ev{};
                EV_SET(&ev, watch_fd, EVFILT_VNODE, EV_DELETE, 0, 0, nullptr);
                evs.push_back(ev);
            }
        } else {
            struct kevent ev{};
            EV_SET(&ev, fd, EVFILT_VNODE, EV_DELETE, 0, 0, nullptr);
            evs.push_back(ev);
        }
    }
    if (!evs.empty()) {
        for (const auto& ev : evs) {
            const int delete_result = kevent(m_kqueue_fd, &ev, 1, nullptr, 0, nullptr);
            if (delete_result < 0 && errno != ENOENT) {
                detail::store_backend_error(
                    m_last_error_code, kNotReady, static_cast<uint32_t>(errno));
            }
        }
    }

    std::vector<Waker> non_accept_wakers;
    detail::fail_parked_controller_awaitables(controller, non_accept_wakers);

    controller->m_type = IOEventType::INVALID;
    controller->m_awaitable[IOController::READ] = nullptr;
    controller->m_awaitable[IOController::WRITE] = nullptr;
    controller->m_sequence_owner[IOController::READ] = nullptr;
    controller->m_sequence_owner[IOController::WRITE] = nullptr;
    controller->m_simple_armed_mask = 0;
    detail::clear_sequence_interest_mask(controller);

    const int close_result = galay_close(fd);
    const uint32_t close_errno = close_result == 0 ? 0 : static_cast<uint32_t>(errno);
    if (close_result != 0) {
        detail::store_backend_error(m_last_error_code, kDisconnectError, close_errno);
    }
    controller->m_handle = GHandle::invalid();
    accept_waker.wake_up();
    for (auto& waker : non_accept_wakers) {
        waker.wake_up();
    }
    return close_result == 0 ? 0 : -static_cast<int>(close_errno);
}

int KqueueReactor::add_file_read(IOController* controller) {
    auto* awaitable = controller->get_awaitable<FileReadAwaitable>();
    if (awaitable == nullptr) return -1;
    if (awaitable->handle_complete(controller->m_handle)) {
        return 1;
    }
    auto* entry = registration_entry_for_controller(controller);
    if (entry == nullptr) return -1;
    struct kevent ev;
    EV_SET(&ev, controller->m_handle.fd, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0,
           encode_event_token(controller->m_handle.fd, entry->generation));
    return kevent(m_kqueue_fd, &ev, 1, nullptr, 0, nullptr);
}

int KqueueReactor::add_file_write(IOController* controller) {
    auto* awaitable = controller->get_awaitable<FileWriteAwaitable>();
    if (awaitable == nullptr) return -1;
    if (awaitable->handle_complete(controller->m_handle)) {
        return 1;
    }
    auto* entry = registration_entry_for_controller(controller);
    if (entry == nullptr) return -1;
    struct kevent ev;
    EV_SET(&ev, controller->m_handle.fd, EVFILT_WRITE, EV_ADD | EV_CLEAR, 0, 0,
           encode_event_token(controller->m_handle.fd, entry->generation));
    return kevent(m_kqueue_fd, &ev, 1, nullptr, 0, nullptr);
}

int KqueueReactor::add_recv_from(IOController* controller) {
    auto* awaitable = controller->get_awaitable<RecvFromAwaitable>();
    if (awaitable == nullptr) return -1;
    if (std::exchange(controller->m_inline_udp_receives, 0) >= IOController::kInlineUdpReceiveLimit) {
        // EV_CLEAR 下主动轮换没有读到 EAGAIN，重新提交 EV_ADD 检查剩余数据报。
        return update_simple_interest(controller, IOController::READ, true, true);
    }
    if (!std::exchange(awaitable->m_optimistic_tried, false) &&
        awaitable->handle_complete(controller->m_handle)) {
        return 1;
    }
    return update_simple_interest(controller, IOController::READ, true);
}

int KqueueReactor::add_send_to(IOController* controller) {
    auto* awaitable = controller->get_awaitable<SendToAwaitable>();
    if (awaitable == nullptr) return -1;
    if (!std::exchange(awaitable->m_optimistic_tried, false) &&
        awaitable->handle_complete(controller->m_handle)) {
        return 1;
    }
    return update_simple_interest(controller, IOController::WRITE, true);
}

int KqueueReactor::add_file_watch(IOController* controller) {
    auto* awaitable = controller->get_awaitable<FileWatchAwaitable>();
    if (awaitable == nullptr) return -1;
    auto* entry = registration_entry_for_controller(controller);
    if (entry == nullptr) return -1;

    void* udata = encode_event_token(controller->m_handle.fd, entry->generation);
    if (auto* vstate = controller->m_vnode_watch;
        vstate != nullptr && vstate->watch_events != nullptr && !vstate->watch_events->empty()) {
        if (vstate->armed_reactor != this ||
            vstate->armed_generation != entry->generation ||
            vstate->armed_anchor_fd != controller->m_handle.fd) {
            vstate->armed_events.clear();
        }
        std::vector<struct kevent> evs;
        evs.reserve(vstate->watch_events->size());
        for (const auto& [watch_fd, watch_ev] : *vstate->watch_events) {
            const auto armed_it = vstate->armed_events.find(watch_fd);
            if (armed_it != vstate->armed_events.end() && armed_it->second == watch_ev) {
                continue;
            }
            struct kevent ev{};
            EV_SET(&ev,
                   watch_fd,
                   EVFILT_VNODE,
                   EV_ADD | EV_CLEAR,
                   to_kqueue_vnode_fflags(static_cast<uint32_t>(watch_ev)),
                   0,
                   udata);
            evs.push_back(ev);
        }
        if (evs.empty()) {
            vstate->armed_reactor = this;
            vstate->armed_scheduler = detail::current_scheduler();
            return 0;
        }
        const int rc =
            kevent(m_kqueue_fd, evs.data(), static_cast<int>(evs.size()), nullptr, 0, nullptr);
        if (rc == 0) {
            for (const auto& [watch_fd, watch_ev] : *vstate->watch_events) {
                vstate->armed_events[watch_fd] = watch_ev;
            }
            vstate->armed_reactor = this;
            vstate->armed_scheduler = detail::current_scheduler();
            vstate->armed_generation = entry->generation;
            vstate->armed_anchor_fd = controller->m_handle.fd;
        }
        return rc;
    }

    if (awaitable->m_watch_events != nullptr && !awaitable->m_watch_events->empty()) {
        std::vector<struct kevent> evs;
        evs.reserve(awaitable->m_watch_events->size());
        for (const auto& [watch_fd, watch_ev] : *awaitable->m_watch_events) {
            struct kevent ev{};
            EV_SET(&ev,
                   watch_fd,
                   EVFILT_VNODE,
                   EV_ADD | EV_CLEAR,
                   to_kqueue_vnode_fflags(static_cast<uint32_t>(watch_ev)),
                   0,
                   udata);
            evs.push_back(ev);
        }
        return kevent(m_kqueue_fd, evs.data(), static_cast<int>(evs.size()), nullptr, 0, nullptr);
    }

    const unsigned int fflags =
        to_kqueue_vnode_fflags(static_cast<uint32_t>(awaitable->m_events));
    struct kevent ev;
    EV_SET(&ev, controller->m_handle.fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, fflags, 0, udata);
    return kevent(m_kqueue_fd, &ev, 1, nullptr, 0, nullptr);
}

int KqueueReactor::rebind_vnode_watches(IOController* controller) {
    if (controller == nullptr) {
        return -EINVAL;
    }
    auto* vstate = controller->m_vnode_watch;
    if (vstate == nullptr) {
        return -EINVAL;
    }
    vstate->armed_events.clear();
    vstate->armed_generation = 0;
    vstate->armed_anchor_fd = -1;
    if (controller->m_handle == GHandle::invalid() ||
        vstate->watch_events == nullptr ||
        vstate->watch_events->empty()) {
        controller->release_registration_owner_slot();
        vstate->armed_reactor = nullptr;
        vstate->armed_scheduler = nullptr;
        return 0;
    }
    if (m_kqueue_fd < 0) {
        controller->release_registration_owner_slot();
        vstate->armed_reactor = nullptr;
        vstate->armed_scheduler = nullptr;
        return -EBADF;
    }

    auto* entry = registration_entry_for_controller(controller);
    if (entry == nullptr) {
        vstate->armed_reactor = nullptr;
        vstate->armed_scheduler = nullptr;
        return -ENOMEM;
    }

    void* udata = encode_event_token(controller->m_handle.fd, entry->generation);
    std::vector<struct kevent> evs;
    evs.reserve(vstate->watch_events->size());
    for (const auto& [watch_fd, watch_ev] : *vstate->watch_events) {
        struct kevent ev{};
        EV_SET(&ev,
               watch_fd,
               EVFILT_VNODE,
               EV_ADD | EV_CLEAR,
               to_kqueue_vnode_fflags(static_cast<uint32_t>(watch_ev)),
               0,
               udata);
        evs.push_back(ev);
    }

    const int rc =
        kevent(m_kqueue_fd, evs.data(), static_cast<int>(evs.size()), nullptr, 0, nullptr);
    if (rc < 0) {
        const int saved_errno = errno;
        retire_registration_entry(controller);
        vstate->armed_reactor = nullptr;
        vstate->armed_scheduler = nullptr;
        detail::store_backend_error(
            m_last_error_code, kNotReady, static_cast<uint32_t>(saved_errno));
        return -saved_errno;
    }

    for (const auto& [watch_fd, watch_ev] : *vstate->watch_events) {
        vstate->armed_events[watch_fd] = watch_ev;
    }
    vstate->armed_reactor = this;
    vstate->armed_scheduler = detail::current_scheduler();
    vstate->armed_generation = entry->generation;
    vstate->armed_anchor_fd = controller->m_handle.fd;
    return 0;
}

int KqueueReactor::add_send_file(IOController* controller) {
    auto* awaitable = controller->get_awaitable<SendFileAwaitable>();
    if (awaitable == nullptr) return -1;
    if (!std::exchange(awaitable->m_optimistic_tried, false) &&
        awaitable->handle_complete(controller->m_handle)) {
        return 1;
    }
    return update_simple_interest(controller, IOController::WRITE, true);
}

int KqueueReactor::add_sequence(IOController* controller) {
    if (controller == nullptr) {
        return -1;
    }
    return sync_sequence_registration(controller);
}

int KqueueReactor::remove(IOController* controller, IOController::Index slot) {
    if (controller == nullptr || controller->m_handle == GHandle::invalid()) {
        return 0;
    }
    const int fd = controller->m_handle.fd;
    const int16_t filter = (slot == IOController::READ) ? EVFILT_READ : EVFILT_WRITE;
    discard_pending_changes(controller, filter);
    const uint8_t slot_bit = detail::sequence_slot_mask(slot);
    const uint8_t armed_mask = static_cast<uint8_t>(
        controller->m_simple_armed_mask |
        controller->m_sequence_armed_mask |
        simple_event_mask(controller->m_type));
    struct kevent evs[2];
    int ev_count = 0;
    if ((armed_mask & slot_bit) != 0) {
        EV_SET(&evs[ev_count++], fd, filter, EV_DELETE, 0, 0, nullptr);
    }
    if (slot == IOController::READ &&
        (static_cast<uint32_t>(controller->m_type) & FILEWATCH) != 0) {
        discard_pending_changes(controller, EVFILT_VNODE);
        if (auto* vstate = controller->m_vnode_watch; vstate != nullptr) {
            for (const auto& [watch_fd, _] : vstate->armed_events) {
                delete_one_shot_registration(watch_fd, EVFILT_VNODE);
            }
            vstate->armed_events.clear();
            vstate->armed_reactor = nullptr;
            vstate->armed_scheduler = nullptr;
            vstate->armed_generation = 0;
            vstate->armed_anchor_fd = -1;
        } else {
            const auto* awaitable = controller->get_awaitable<FileWatchAwaitable>();
            if (awaitable != nullptr &&
                awaitable->m_watch_events != nullptr &&
                !awaitable->m_watch_events->empty()) {
                for (const auto& [watch_fd, _] : *awaitable->m_watch_events) {
                    delete_one_shot_registration(watch_fd, EVFILT_VNODE);
                }
            } else {
                EV_SET(&evs[ev_count++], fd, EVFILT_VNODE, EV_DELETE, 0, 0, nullptr);
            }
        }
    }
    controller->m_simple_armed_mask &= static_cast<uint8_t>(~slot_bit);
    controller->m_sequence_armed_mask &= static_cast<uint8_t>(~slot_bit);
    if (ev_count == 0) {
        return 0;
    }
    const int result = kevent(m_kqueue_fd, evs, ev_count, nullptr, 0, nullptr);
    if (result == 0 || errno == ENOENT) {
        return 0;
    }
    detail::store_backend_error(
        m_last_error_code, kNotReady, static_cast<uint32_t>(errno));
    return -static_cast<int>(errno);
}

int KqueueReactor::flush_pending_changes() {
    if (m_pending_changes.empty()) {
        return 0;
    }
    int first_error = 0;
    std::vector<Waker> failed_wakers;
    const auto handle_failed_add = [&](const PendingChange& failed, uint32_t sys_err) {
        if ((failed.flags & EV_ADD) == 0 ||
            failed.entry == nullptr ||
            failed.entry->controller == nullptr ||
            failed.entry->controller->m_handle.fd != failed.fd) {
            return;
        }
        auto* controller = failed.entry->controller;
        const auto slot =
            failed.filter == EVFILT_READ ? IOController::READ : IOController::WRITE;
        fail_controller_slot_on_register_error(controller, slot, sys_err, failed_wakers);
        const uint8_t remaining_armed = static_cast<uint8_t>(
            controller->m_simple_armed_mask | controller->m_sequence_armed_mask);
        if (controller->m_type == IOEventType::INVALID &&
            remaining_armed == 0 &&
            controller->m_vnode_watch == nullptr) {
            retire_registration_entry(controller);
        }
    };
#ifdef EV_RECEIPT
    std::array<struct kevent, BATCH_THRESHOLD> changes{};
    std::array<struct kevent, BATCH_THRESHOLD> receipts{};
    std::array<PendingChange, BATCH_THRESHOLD> submitted{};
    const struct timespec zero_timeout{0, 0};
    size_t offset = 0;
    while (offset < m_pending_changes.size()) {
        const size_t chunk = std::min(BATCH_THRESHOLD, m_pending_changes.size() - offset);
        size_t count = 0;
        for (size_t i = 0; i < chunk; ++i) {
            const auto& pending = m_pending_changes[offset + i];
            void* udata = nullptr;
            if ((pending.flags & EV_ADD) != 0) {
                if (pending.entry == nullptr ||
                    pending.entry->controller == nullptr ||
                    pending.entry->controller->m_handle.fd != pending.fd) {
                    continue;
                }
                udata = encode_event_token(pending.fd, pending.entry->generation);
            }
            submitted[count] = pending;
            EV_SET(&changes[count++],
                   pending.fd,
                   pending.filter,
                   static_cast<uint16_t>(pending.flags | EV_RECEIPT),
                   pending.fflags,
                   pending.data,
                   udata);
        }
        if (count == 0) {
            offset += chunk;
            continue;
        }
        const int ret = kevent(m_kqueue_fd,
                               changes.data(),
                               static_cast<int>(count),
                               receipts.data(),
                               static_cast<int>(count),
                               &zero_timeout);
        if (ret < 0) {
            if (errno == EINTR) {
                continue;
            }
            first_error = errno;
            const uint32_t sys_err = static_cast<uint32_t>(first_error);
            for (size_t rem = offset; rem < m_pending_changes.size(); ++rem) {
                handle_failed_add(m_pending_changes[rem], sys_err);
            }
            break;
        }
        for (int i = 0; i < ret; ++i) {
            const auto& receipt = receipts[static_cast<size_t>(i)];
            if ((receipt.flags & EV_ERROR) != 0 &&
                receipt.data != 0 &&
                receipt.data != ENOENT) {
                const int err = static_cast<int>(receipt.data);
                if (first_error == 0) {
                    first_error = err;
                }
                if (static_cast<size_t>(i) < count) {
                    handle_failed_add(submitted[static_cast<size_t>(i)],
                                      static_cast<uint32_t>(err));
                }
            }
        }
        offset += chunk;
    }
#else
    const struct timespec zero_timeout{0, 0};
    size_t index = 0;
    while (index < m_pending_changes.size()) {
        const auto& pending = m_pending_changes[index];
        void* udata = nullptr;
        if ((pending.flags & EV_ADD) != 0) {
            if (pending.entry == nullptr ||
                pending.entry->controller == nullptr ||
                pending.entry->controller->m_handle.fd != pending.fd) {
                ++index;
                continue;
            }
            udata = encode_event_token(pending.fd, pending.entry->generation);
        }
        struct kevent ev{};
        EV_SET(&ev, pending.fd, pending.filter, pending.flags, pending.fflags, pending.data, udata);
        const int ret = kevent(m_kqueue_fd,
                               &ev,
                               1,
                               nullptr,
                               0,
                               &zero_timeout);
        if (ret < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno != ENOENT) {
                const int err = errno;
                if (first_error == 0) {
                    first_error = err;
                }
                handle_failed_add(pending, static_cast<uint32_t>(err));
            }
        }
        ++index;
    }
#endif
    m_pending_changes.clear();
    if (first_error != 0) {
        detail::store_backend_error(
            m_last_error_code, kNotReady, static_cast<uint32_t>(first_error));
    }
    for (auto& waker : failed_wakers) {
        waker.wake_up();
    }
    return first_error != 0 ? -1 : 0;
}

void KqueueReactor::poll(const struct timespec& timeout, WakeCoordinator& wake_coordinator) {
    // 先以零超时 EV_RECEIPT 提交待生效变更，避免阻塞等待期间被 EINTR 中断导致已生效变更重放。
    if (!m_pending_changes.empty()) {
        if (flush_pending_changes() < 0) {
            GALAY_KERNEL_LOG_WARN("[kqueue] [flush]",
                                  "flush_pending_changes failed before poll");
            return;
        }
    }
    const int nev = kevent(m_kqueue_fd, nullptr, 0,
                           m_events.data(), m_max_events, &timeout);
    if (nev < 0) {
        if (errno == EINTR) {
            return;
        }
        detail::store_backend_error(
            m_last_error_code, kNotReady, static_cast<uint32_t>(errno));
        return;
    }

    for (int i = 0; i < nev; ++i) {
        struct kevent& ev = m_events[i];
        if (ev.filter == EVFILT_USER && ev.ident == WAKE_IDENT) {
            wake_coordinator.cancel_pending_wake();
            continue;
        }
        if (ev.flags & EV_ERROR) {
            if (ev.data > 0 && ev.data != ENOENT) {
                detail::store_backend_error(
                    m_last_error_code, kNotReady, static_cast<uint32_t>(ev.data));
            }
            continue;
        }
        if (!ev.udata) {
            continue;
        }
        process_event(ev);
    }
}

void KqueueReactor::process_event(struct kevent& ev) {
    const uint64_t token = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ev.udata));
    const int token_fd = static_cast<int>(token & 0xffffffffULL);
    const uint32_t token_gen = static_cast<uint32_t>(token >> 32);
    auto* entry = find_entry(token_fd);
    auto* controller = (entry != nullptr && entry->generation == token_gen)
        ? entry->controller
        : nullptr;
    const bool has_persistent_vnode_watch =
        ev.filter == EVFILT_VNODE && controller != nullptr && controller->m_vnode_watch != nullptr;
    if (!controller ||
        (controller->m_type == IOEventType::INVALID && !has_persistent_vnode_watch) ||
        controller->m_handle == GHandle::invalid() ||
        controller->m_handle.fd != token_fd) {
        return;
    }
    const bool is_multi_vnode_watch =
        ev.filter == EVFILT_VNODE &&
        (has_persistent_vnode_watch ||
         (static_cast<uint32_t>(controller->m_type) & FILEWATCH) != 0);
    if (!is_multi_vnode_watch &&
        static_cast<uintptr_t>(controller->m_handle.fd) != ev.ident) {
        return;
    }

    const uint32_t t = static_cast<uint32_t>(controller->m_type);
    const auto complete_one_shot = [this, controller](auto* awaitable,
                                                      IOEventType event_type,
                                                      int16_t filter) {
        if (awaitable == nullptr || !awaitable->handle_complete(controller->m_handle)) {
            return;
        }

        controller->remove_awaitable(event_type);
        const bool uses_persistent_interest =
            event_type == ACCEPT || event_type == RECV || event_type == READV ||
            event_type == SEND || event_type == WRITEV || event_type == RECVFROM ||
            event_type == SENDTO || event_type == SENDFILE;
        if (!uses_persistent_interest) {
            delete_one_shot_registration(controller->m_handle.fd, filter);
        }

        const uint8_t armed_mask = static_cast<uint8_t>(
            controller->m_simple_armed_mask | controller->m_sequence_armed_mask);
        if (controller->m_type == IOEventType::INVALID &&
            armed_mask == 0 &&
            controller->m_vnode_watch == nullptr) {
            retire_registration_entry(controller);
        }
        awaitable->cancel_bound_timeout_timer();
        awaitable->m_waker.wake_up();
    };

    if (ev.filter == EVFILT_READ) {
        if (t & ACCEPT) {
            complete_one_shot(controller->get_awaitable<AcceptAwaitable>(), ACCEPT, EVFILT_READ);
        } else if (t & RECV) {
            complete_one_shot(controller->get_awaitable<RecvAwaitable>(), RECV, EVFILT_READ);
        } else if (t & READV) {
            complete_one_shot(controller->get_awaitable<ReadvAwaitable>(), READV, EVFILT_READ);
        } else if (t & RECVFROM) {
            complete_one_shot(controller->get_awaitable<RecvFromAwaitable>(), RECVFROM, EVFILT_READ);
        } else if (t & FILEREAD) {
            complete_one_shot(controller->get_awaitable<FileReadAwaitable>(), FILEREAD, EVFILT_READ);
        }
    } else if (ev.filter == EVFILT_WRITE) {
        if (t & CONNECT) {
            complete_one_shot(controller->get_awaitable<ConnectAwaitable>(), CONNECT, EVFILT_WRITE);
        } else if (t & SEND) {
            complete_one_shot(controller->get_awaitable<SendAwaitable>(), SEND, EVFILT_WRITE);
        } else if (t & WRITEV) {
            complete_one_shot(controller->get_awaitable<WritevAwaitable>(), WRITEV, EVFILT_WRITE);
        } else if (t & SENDTO) {
            complete_one_shot(controller->get_awaitable<SendToAwaitable>(), SENDTO, EVFILT_WRITE);
        } else if (t & FILEWRITE) {
            complete_one_shot(controller->get_awaitable<FileWriteAwaitable>(), FILEWRITE, EVFILT_WRITE);
        } else if (t & SENDFILE) {
            complete_one_shot(controller->get_awaitable<SendFileAwaitable>(), SENDFILE, EVFILT_WRITE);
        }
    } else if (ev.filter == EVFILT_VNODE) {
        const auto build_vnode_result = [&](const std::unordered_map<int, std::string>* paths) {
            const int fired_fd = static_cast<int>(ev.ident);
            FileWatchResult result;
            result.isDir = false;
            if (paths != nullptr) {
                if (const auto path_it = paths->find(fired_fd); path_it != paths->end()) {
                    result.name = path_it->second;
                }
            }
            uint32_t mask = 0;
            if (ev.fflags & NOTE_WRITE) mask |= static_cast<uint32_t>(FileWatchEvent::Modify);
            if (ev.fflags & NOTE_DELETE) mask |= static_cast<uint32_t>(FileWatchEvent::DeleteSelf);
            if (ev.fflags & NOTE_RENAME) mask |= static_cast<uint32_t>(FileWatchEvent::MoveSelf);
            if (ev.fflags & NOTE_ATTRIB) mask |= static_cast<uint32_t>(FileWatchEvent::Attrib);
            if (ev.fflags & NOTE_EXTEND) mask |= static_cast<uint32_t>(FileWatchEvent::Modify);
            result.event = static_cast<FileWatchEvent>(mask);
            return result;
        };

        if (auto* vstate = controller->m_vnode_watch; vstate != nullptr) {
            const int fired_fd = static_cast<int>(ev.ident);
            if (vstate->watch_events != nullptr &&
                !vstate->watch_events->empty() &&
                vstate->watch_events->find(fired_fd) == vstate->watch_events->end()) {
                return;
            }
            FileWatchResult result = build_vnode_result(vstate->watch_paths);
            if ((t & FILEWATCH) != 0) {
                if (auto* awaitable = controller->get_awaitable<FileWatchAwaitable>();
                    awaitable != nullptr) {
                    awaitable->m_result = std::move(result);
                    const bool completed = awaitable->handle_complete(controller->m_handle);
                    controller->remove_awaitable(FILEWATCH);
                    if (!completed) {
                        return;
                    }
                    awaitable->cancel_bound_timeout_timer();
                    awaitable->m_waker.wake_up();
                    return;
                }
            }
            if (vstate->ready_events != nullptr) {
                vstate->ready_events->push_back(std::move(result));
            }
        } else if (t & FILEWATCH) {
            auto* awaitable = controller->get_awaitable<FileWatchAwaitable>();
            if (awaitable) {
                const int fired_fd = static_cast<int>(ev.ident);
                if (awaitable->m_watch_events != nullptr &&
                    !awaitable->m_watch_events->empty() &&
                    awaitable->m_watch_events->find(fired_fd) == awaitable->m_watch_events->end()) {
                    return;
                }
                awaitable->m_result = build_vnode_result(awaitable->m_watch_paths);
                const bool completed = awaitable->handle_complete(controller->m_handle);
                controller->remove_awaitable(FILEWATCH);
                if (awaitable->m_watch_events != nullptr && !awaitable->m_watch_events->empty()) {
                    for (const auto& [watch_fd, _] : *awaitable->m_watch_events) {
                        delete_one_shot_registration(watch_fd, EVFILT_VNODE);
                    }
                } else {
                    delete_one_shot_registration(controller->m_handle.fd, EVFILT_VNODE);
                }
                const uint8_t armed_mask = static_cast<uint8_t>(
                    controller->m_simple_armed_mask | controller->m_sequence_armed_mask);
                if (controller->m_type == IOEventType::INVALID && armed_mask == 0) {
                    retire_registration_entry(controller);
                }
                if (!completed) {
                    return;
                }
                awaitable->cancel_bound_timeout_timer();
                awaitable->m_waker.wake_up();
            }
        }
    }

    if (t & SEQUENCE) {
        SequenceAwaitableBase* owner = nullptr;
        if (ev.filter == EVFILT_READ) {
            owner = controller->m_sequence_owner[IOController::READ];
            if (owner != nullptr && !owner->waits_on(IOController::READ)) {
                owner = nullptr;
            }
        } else if (ev.filter == EVFILT_WRITE) {
            owner = controller->m_sequence_owner[IOController::WRITE];
            if (owner != nullptr && !owner->waits_on(IOController::WRITE)) {
                owner = nullptr;
            }
        }

        if (owner == nullptr) {
            return;
        }

        const auto maybe_retire_controller = [&]() {
            const uint8_t armed_mask = static_cast<uint8_t>(
                controller->m_simple_armed_mask | controller->m_sequence_armed_mask);
            if (controller->m_type == IOEventType::INVALID &&
                armed_mask == 0 &&
                controller->m_vnode_watch == nullptr) {
                retire_registration_entry(controller);
            }
        };

        const auto progress = owner->on_active_event(controller->m_handle);
        if (progress == SequenceProgress::kCompleted) {
            owner->on_completed();
            (void)detail::sync_sequence_interest_mask(controller);
            maybe_retire_controller();
            owner->m_waker.wake_up();
            return;
        }

        const int ret = add_sequence(controller);
        if (ret == 1) {
            owner->on_completed();
            (void)detail::sync_sequence_interest_mask(controller);
            maybe_retire_controller();
            owner->m_waker.wake_up();
        } else if (ret < 0) {
            const uint32_t sys = (ret != -1)
                ? static_cast<uint32_t>(-ret)
                : static_cast<uint32_t>(errno);
            detail::store_backend_error(m_last_error_code, kNotReady, sys);
            if (!owner->m_error.has_value()) {
                owner->m_error = IOError(kNotReady, sys);
            }
            owner->on_completed();
            (void)detail::sync_sequence_interest_mask(controller);
            maybe_retire_controller();
            owner->m_waker.wake_up();
        }
    }
}

int KqueueReactor::sync_sequence_registration(IOController* controller) {
    if (controller == nullptr || controller->m_handle == GHandle::invalid()) {
        return -1;
    }
    const auto desired_mask = detail::sync_sequence_interest_mask(controller);
    return apply_sequence_interest(controller, desired_mask);
}

int KqueueReactor::apply_sequence_interest(IOController* controller, uint8_t desired_mask) {
    if (controller == nullptr || controller->m_handle == GHandle::invalid()) {
        return -1;
    }

    const int fd = controller->m_handle.fd;
    if (desired_mask != 0) {
        if (const auto* existing = find_entry(fd);
            existing == nullptr || existing->controller != controller) {
            controller->m_simple_armed_mask = 0;
            controller->m_sequence_armed_mask = 0;
        }
    }

    const uint8_t armed_mask = controller->m_sequence_armed_mask;
    const uint8_t effective_desired = static_cast<uint8_t>(armed_mask | desired_mask);
    const uint8_t old_combined =
        static_cast<uint8_t>(controller->m_simple_armed_mask | armed_mask);
    const uint8_t new_combined =
        static_cast<uint8_t>(controller->m_simple_armed_mask | effective_desired);
    const uint8_t to_delete = static_cast<uint8_t>(old_combined & ~new_combined);
    const uint8_t to_add = static_cast<uint8_t>(new_combined & ~old_combined);

    if ((to_delete | to_add) == 0) {
        if (new_combined != 0 && registration_entry_for_controller(controller) == nullptr) {
            return -1;
        }
        controller->m_sequence_armed_mask = effective_desired;
        return 0;
    }

    RegistrationEntry* entry = nullptr;
    if (to_add != 0) {
        entry = registration_entry_for_controller(controller);
        if (entry == nullptr) {
            return -1;
        }
    }

    const auto append_change = [&](IOController::Index slot, uint16_t flags) {
        const int16_t filter = slot == IOController::READ ? EVFILT_READ : EVFILT_WRITE;
        const uint32_t fflags =
            (slot == IOController::WRITE && (flags & EV_ADD) != 0) ? NOTE_LOWAT : 0;
        const intptr_t data =
            (slot == IOController::WRITE && (flags & EV_ADD) != 0) ? 1 : 0;
        m_pending_changes.push_back(PendingChange{
            .entry = (flags & EV_ADD) != 0 ? entry : nullptr,
            .fd = fd,
            .filter = filter,
            .flags = flags,
            .fflags = fflags,
            .data = data,
        });
    };

    if (sequence_mask_uses_slot(to_delete, IOController::READ)) {
        append_change(IOController::READ, EV_DELETE);
    }
    if (sequence_mask_uses_slot(to_delete, IOController::WRITE)) {
        append_change(IOController::WRITE, EV_DELETE);
    }
    if (sequence_mask_uses_slot(to_add, IOController::READ)) {
        append_change(IOController::READ, EV_ADD | EV_CLEAR);
    }
    if (sequence_mask_uses_slot(to_add, IOController::WRITE)) {
        append_change(IOController::WRITE, EV_ADD | EV_CLEAR);
    }

    controller->m_sequence_armed_mask = effective_desired;
    if (m_pending_changes.size() >= BATCH_THRESHOLD) {
        // flush_pending_changes() 已逐条处理每个失败槽位的错误结果、解绑与唤醒；
        // 不得把整批错误码返回给当前单个调用方的 await_suspend / process_event。
        (void)flush_pending_changes();
    }
    return 0;
}

}  // namespace galay::kernel

#endif  // USE_KQUEUE
