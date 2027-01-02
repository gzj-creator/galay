#include "kqueue_poller.h"

#if POLLER_HAS_KQUEUE

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <new>

namespace galay::poller {

namespace {

inline uint32_t next_gen(uint32_t g) noexcept {
    return g == UINT32_MAX ? 1u : (g + 1u);
}

inline uint32_t vnode_mask_to_kqueue(uint32_t mask) noexcept {
    uint32_t fflags = 0;
    constexpr uint32_t kWriteLike =
        kVnodeModify | kVnodeCreate | kVnodeDelete | kVnodeMoveFrom | kVnodeMoveTo;
    if ((mask & kWriteLike) != 0) fflags |= (NOTE_WRITE | NOTE_EXTEND);
    if (mask & kVnodeDeleteSelf)  fflags |= NOTE_DELETE;
    if (mask & kVnodeMoveSelf)    fflags |= NOTE_RENAME;
    if (mask & kVnodeAttrib)      fflags |= NOTE_ATTRIB;
    return fflags;
}

}  // namespace

KqueuePoller::~KqueuePoller() noexcept {
    close();
}

PollError KqueuePoller::open(const PollerConfig& cfg) noexcept {
    if (detail::wait_mode_uses_sqpoll(cfg.wait_mode)) {
        return record_error(
            PollErrorFactory::from_code(PollErrorCode::kUnsupported, PollOp::kOpen, EOPNOTSUPP));
    }
    if (is_open()) {
        close();
    }
    detail::copy_config_scalars(m_config, cfg);
    m_busy_spin_ns = detail::resolve_busy_spin_ns(cfg.wait_mode, cfg.busy_spin_ns);
    m_max_events = cfg.max_events > 0 ? static_cast<int>(cfg.max_events) : 1024;
    if (m_config.batch_threshold == 0) {
        m_config.batch_threshold = 32;
    }
    m_last_error.store(0, std::memory_order_release);
    m_wake.clear_pending();

    m_kqueue_fd = ::kqueue();
    if (m_kqueue_fd < 0) {
        return record_error(PollErrorFactory::from_last_errno(PollOp::kOpen));
    }
    const int fdfl = ::fcntl(m_kqueue_fd, F_GETFD, 0);
    if (fdfl >= 0) {
        (void)::fcntl(m_kqueue_fd, F_SETFD, fdfl | FD_CLOEXEC);
    }

    struct kevent ev{};
    EV_SET(&ev, kWakeIdent, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    if (::kevent(m_kqueue_fd, &ev, 1, nullptr, 0, nullptr) < 0) {
        const PollError err = PollErrorFactory::from_last_errno(PollOp::kOpen);
        (void)::close(m_kqueue_fd);
        m_kqueue_fd = -1;
        return record_error(err);
    }

    m_pending_cap = std::max<size_t>(m_config.batch_threshold, 64);
    m_raw_events = new (std::nothrow) struct kevent[static_cast<size_t>(m_max_events)];
    m_pending_changes = new (std::nothrow) PendingChange[m_pending_cap];
    if (m_raw_events == nullptr || m_pending_changes == nullptr ||
        !m_event_queue.reserve(m_pending_cap)) {
        close();
        return record_error(PollErrorFactory::from_code(PollErrorCode::kNoMemory, PollOp::kOpen, ENOMEM));
    }
    m_pending_count = 0;
    return PollErrorFactory::ok();
}

void KqueuePoller::close() noexcept {
    if (m_kqueue_fd >= 0) {
        (void)::close(m_kqueue_fd);
        m_kqueue_fd = -1;
    }
    delete[] m_raw_events;
    m_raw_events = nullptr;
    delete[] m_pending_changes;
    m_pending_changes = nullptr;
    m_pending_count = 0;
    m_pending_cap = 0;
    m_event_queue.clear();
    m_fd_table.clear();
    m_busy_spin_ns = 0;
    m_wake.clear_pending();
}

PollError KqueuePoller::notify() noexcept {
    if (m_kqueue_fd < 0) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kClosed, PollOp::kWakeup));
    }
    if (!m_wake.try_acquire_wake()) {
        return PollErrorFactory::ok();
    }
    struct kevent ev{};
    EV_SET(&ev, kWakeIdent, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
    if (::kevent(m_kqueue_fd, &ev, 1, nullptr, 0, nullptr) < 0) {
        m_wake.clear_pending();
        return record_error(PollErrorFactory::from_last_errno(PollOp::kWakeup));
    }
    return PollErrorFactory::ok();
}

PollError KqueuePoller::force_notify() noexcept {
    if (m_kqueue_fd < 0) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kClosed, PollOp::kWakeup));
    }
    const bool newly_marked = m_wake.try_acquire_wake();
    struct kevent ev{};
    EV_SET(&ev, kWakeIdent, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
    if (::kevent(m_kqueue_fd, &ev, 1, nullptr, 0, nullptr) < 0) {
        if (newly_marked) {
            m_wake.clear_pending();
        }
        return record_error(PollErrorFactory::from_last_errno(PollOp::kWakeup));
    }
    return PollErrorFactory::ok();
}

void KqueuePoller::retire_entry(RegistrationEntry* entry) noexcept {
    if (entry == nullptr) {
        return;
    }
    entry->user_data = nullptr;
    entry->reg_bits = 0;
    entry->entry_flags = 0;
    entry->generation = next_gen(entry->generation);
}

void KqueuePoller::discard_pending_for_fd(int fd, int16_t filter) noexcept {
    size_t write_idx = 0;
    for (size_t i = 0; i < m_pending_count; ++i) {
        if (m_pending_changes[i].fd == fd && m_pending_changes[i].filter == filter) {
            continue;
        }
        if (write_idx != i) {
            m_pending_changes[write_idx] = m_pending_changes[i];
        }
        ++write_idx;
    }
    m_pending_count = write_idx;
}

void KqueuePoller::discard_all_pending_for_fd(int fd) noexcept {
    size_t write_idx = 0;
    for (size_t i = 0; i < m_pending_count; ++i) {
        if (m_pending_changes[i].fd == fd) {
            continue;
        }
        if (write_idx != i) {
            m_pending_changes[write_idx] = m_pending_changes[i];
        }
        ++write_idx;
    }
    m_pending_count = write_idx;
}

bool KqueuePoller::push_pending_change(const PendingChange& pc) noexcept {
    if (m_pending_count == m_pending_cap) [[unlikely]] {
        const size_t new_cap = m_pending_cap == 0 ? 64 : m_pending_cap * 2;
        auto* next = new (std::nothrow) PendingChange[new_cap];
        if (next == nullptr) {
            return false;
        }
        if (m_pending_changes != nullptr) {
            std::memcpy(next, m_pending_changes, m_pending_count * sizeof(PendingChange));
            delete[] m_pending_changes;
        }
        m_pending_changes = next;
        m_pending_cap = new_cap;
    }
    m_pending_changes[m_pending_count++] = pc;
    return true;
}

void** KqueuePoller::user_data_slot(int fd) noexcept {
    RegistrationEntry* entry = m_fd_table.ensure(fd);
    return entry != nullptr ? &entry->user_data : nullptr;
}

PollError KqueuePoller::watch(int fd, uint8_t mask, uint32_t flags, void* user_data) noexcept {
    if (!is_open()) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kClosed, PollOp::kWatch));
    }
    if (fd < 0) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kBadFd, PollOp::kWatch, EBADF));
    }
    RegistrationEntry* entry = m_fd_table.ensure(fd);
    if (entry == nullptr) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kNoMemory, PollOp::kWatch, ENOMEM));
    }

    const uint8_t want_mode_bits = static_cast<uint8_t>(
        ((flags & kPollEdge) ? kRegBitEdge : 0u) |
        ((flags & kPollOneShot) ? kRegBitOneShot : 0u));
    const uint8_t prev_mode_bits = static_cast<uint8_t>(entry->reg_bits & (kRegBitEdge | kRegBitOneShot));
    const bool mode_changed = (prev_mode_bits != want_mode_bits);

    const bool had_pending_err = (entry->entry_flags & kEntryFlagPendingError) != 0;
    const bool owner_changed =
        had_pending_err ||
        is_owner_detached(*entry) ||
        (entry->user_data != user_data && (entry->reg_bits & (kRegBitRead | kRegBitWrite)) != 0);

    void* const prev_ud = entry->user_data;
    const uint8_t prev_flags = entry->entry_flags;
    const uint32_t prev_gen = entry->generation;
    const uint8_t prev_reg = entry->reg_bits;

    if (owner_changed) {
        discard_pending_for_fd(fd, EVFILT_READ);
        discard_pending_for_fd(fd, EVFILT_WRITE);
        entry->generation = next_gen(entry->generation);
        entry->reg_bits = static_cast<uint8_t>(entry->reg_bits & kRegBitVnode);
    }
    entry->user_data = user_data;
    entry->entry_flags = user_data != nullptr ? kEntryFlagHasUserData : uint8_t{0};

    const bool rearm = owner_changed || mode_changed || ((flags & kPollRearm) != 0);
    const bool immediate = (flags & kPollImmediate) != 0;
    uint16_t kflags = EV_ADD;
    if (flags & kPollEdge)    kflags |= EV_CLEAR;
    if (flags & kPollOneShot) kflags |= EV_ONESHOT;

    const bool want_r = (mask & kPollRead) != 0;
    const bool want_w = (mask & kPollWrite) != 0;
    const bool had_r  = (entry->reg_bits & kRegBitRead) != 0;
    const bool had_w  = (entry->reg_bits & kRegBitWrite) != 0;

    auto rollback_immediate = [&](PollError err) noexcept -> PollError {
        if ((prev_reg & (kRegBitRead | kRegBitWrite | kRegBitVnode)) != 0 &&
            err.sys_code != EBADF && err.sys_code != ENOENT) {
            entry->user_data = prev_ud;
            entry->entry_flags = static_cast<uint8_t>(prev_flags & ~kEntryFlagPendingError);
            entry->generation = prev_gen;
        } else if ((entry->reg_bits & (kRegBitRead | kRegBitWrite | kRegBitVnode)) == 0) {
            retire_entry(entry);
        }
        return err;
    };

    auto apply_or_queue = [&](int16_t filter, bool want, bool had) noexcept -> PollError {
        if (want) {
            if (!rearm && had) {
                return PollErrorFactory::ok();
            }
            const uint32_t fflags = (filter == EVFILT_WRITE) ? NOTE_LOWAT : 0u;
            const intptr_t data = (filter == EVFILT_WRITE) ? 1 : 0;
            if (immediate) {
                discard_pending_for_fd(fd, filter);
                struct kevent kev{};
                EV_SET(&kev, fd, filter, kflags, fflags, data, encode_event_token(fd, entry->generation));
                if (::kevent(m_kqueue_fd, &kev, 1, nullptr, 0, nullptr) < 0) {
                    return rollback_immediate(record_error(PollErrorFactory::from_last_errno(PollOp::kWatch)));
                }
            } else {
                discard_pending_for_fd(fd, filter);
                if (!push_pending_change(
                        PendingChange{entry, entry->generation, fd, filter, kflags, fflags, data})) {
                    return record_error(PollErrorFactory::from_code(PollErrorCode::kNoMemory, PollOp::kWatch, ENOMEM));
                }
            }
            if (filter == EVFILT_READ) entry->reg_bits |= kRegBitRead;
            else                       entry->reg_bits |= kRegBitWrite;
        } else if (had) {
            if (immediate) {
                discard_pending_for_fd(fd, filter);
                struct kevent kev{};
                EV_SET(&kev, fd, filter, EV_DELETE, 0, 0, nullptr);
                if (::kevent(m_kqueue_fd, &kev, 1, nullptr, 0, nullptr) < 0 && errno != ENOENT) {
                    return rollback_immediate(record_error(PollErrorFactory::from_last_errno(PollOp::kWatch)));
                }
            } else {
                discard_pending_for_fd(fd, filter);
                if (!push_pending_change(PendingChange{nullptr, 0, fd, filter, EV_DELETE, 0, 0})) {
                    return record_error(PollErrorFactory::from_code(PollErrorCode::kNoMemory, PollOp::kWatch, ENOMEM));
                }
            }
            if (filter == EVFILT_READ) entry->reg_bits &= static_cast<uint8_t>(~kRegBitRead);
            else                       entry->reg_bits &= static_cast<uint8_t>(~kRegBitWrite);
        }
        return PollErrorFactory::ok();
    };

    if (const PollError err = apply_or_queue(EVFILT_READ, want_r, had_r); !err.ok()) return err;
    if (const PollError err = apply_or_queue(EVFILT_WRITE, want_w, had_w); !err.ok()) return err;

    entry->reg_bits = static_cast<uint8_t>(
        (entry->reg_bits & (kRegBitRead | kRegBitWrite | kRegBitVnode)) | want_mode_bits);
    if ((entry->reg_bits & (kRegBitRead | kRegBitWrite | kRegBitVnode)) == 0) {
        retire_entry(entry);
    }

    if (!immediate && m_pending_count >= m_config.batch_threshold) {
        (void)flush();
    }
    return PollErrorFactory::ok();
}

PollError KqueuePoller::unwatch(int fd, uint8_t mask) noexcept {
    if (!is_open()) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kClosed, PollOp::kWatch));
    }
    if (fd < 0) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kBadFd, PollOp::kWatch, EBADF));
    }
    RegistrationEntry* entry = m_fd_table.find(fd);
    if (entry == nullptr) {
        return PollErrorFactory::ok();
    }

    if ((mask & kPollRead) != 0 && (entry->reg_bits & kRegBitRead) != 0) {
        discard_pending_for_fd(fd, EVFILT_READ);
        (void)push_pending_change(PendingChange{nullptr, 0, fd, EVFILT_READ, EV_DELETE, 0, 0});
        entry->reg_bits &= static_cast<uint8_t>(~kRegBitRead);
    }
    if ((mask & kPollWrite) != 0 && (entry->reg_bits & kRegBitWrite) != 0) {
        discard_pending_for_fd(fd, EVFILT_WRITE);
        (void)push_pending_change(PendingChange{nullptr, 0, fd, EVFILT_WRITE, EV_DELETE, 0, 0});
        entry->reg_bits &= static_cast<uint8_t>(~kRegBitWrite);
    }
    if ((entry->reg_bits & (kRegBitRead | kRegBitWrite | kRegBitVnode)) == 0) {
        retire_entry(entry);
    }
    return PollErrorFactory::ok();
}

PollError KqueuePoller::watch_vnode(int fd, uint32_t vnode_mask, void* user_data) noexcept {
    if (!is_open()) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kClosed, PollOp::kVnodeWatch));
    }
    if (fd < 0 || vnode_mask == kVnodeNone) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kInvalidArg, PollOp::kVnodeWatch, EINVAL));
    }
    RegistrationEntry* entry = m_fd_table.ensure(fd);
    if (entry == nullptr) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kNoMemory, PollOp::kVnodeWatch, ENOMEM));
    }
    void* const prev_ud = entry->user_data;
    const uint8_t prev_flags = entry->entry_flags;
    const uint8_t prev_reg = entry->reg_bits;
    entry->user_data = user_data;
    entry->entry_flags = user_data != nullptr ? kEntryFlagHasUserData : uint8_t{0};
    struct kevent ev{};
    EV_SET(&ev, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, vnode_mask_to_kqueue(vnode_mask), 0,
           encode_event_token(fd, entry->generation));
    if (::kevent(m_kqueue_fd, &ev, 1, nullptr, 0, nullptr) < 0) {
        const PollError err = record_error(PollErrorFactory::from_last_errno(PollOp::kVnodeWatch));
        if ((prev_reg & (kRegBitRead | kRegBitWrite | kRegBitVnode)) != 0) {
            entry->user_data = prev_ud;
            entry->entry_flags = prev_flags;
        } else {
            retire_entry(entry);
        }
        return err;
    }
    entry->reg_bits |= kRegBitVnode;
    return PollErrorFactory::ok();
}

PollError KqueuePoller::unwatch_vnode(int fd) noexcept {
    if (!is_open() || fd < 0) {
        return PollErrorFactory::ok();
    }
    if (RegistrationEntry* entry = m_fd_table.find(fd); entry != nullptr) {
        entry->reg_bits &= static_cast<uint8_t>(~kRegBitVnode);
        if ((entry->reg_bits & (kRegBitRead | kRegBitWrite | kRegBitVnode)) == 0) {
            retire_entry(entry);
        }
    }
    struct kevent ev{};
    EV_SET(&ev, fd, EVFILT_VNODE, EV_DELETE, 0, 0, nullptr);
    if (::kevent(m_kqueue_fd, &ev, 1, nullptr, 0, nullptr) < 0 && errno != ENOENT && errno != EBADF) {
        return record_error(PollErrorFactory::from_last_errno(PollOp::kVnodeWatch));
    }
    return PollErrorFactory::ok();
}

PollError KqueuePoller::flush() noexcept {
    if (!is_open()) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kClosed, PollOp::kWatch));
    }
    if (m_pending_count == 0) {
        return PollErrorFactory::ok();
    }

    PollError first_err = PollErrorFactory::ok();
    auto report_failed_add = [&](const PendingChange& pc, PollError err) noexcept {
        if ((pc.flags & EV_ADD) == 0 || pc.entry == nullptr ||
            pc.entry->generation != pc.generation || is_owner_detached(*pc.entry)) {
            return;
        }
        if (first_err.ok()) {
            first_err = err;
        }
        (void)record_error(err);
        if (pc.filter == EVFILT_READ)  pc.entry->reg_bits &= static_cast<uint8_t>(~kRegBitRead);
        if (pc.filter == EVFILT_WRITE) pc.entry->reg_bits &= static_cast<uint8_t>(~kRegBitWrite);
        pc.entry->entry_flags = static_cast<uint8_t>(pc.entry->entry_flags | kEntryFlagPendingError);

        PollEvent fail_ev{};
        fail_ev.user_data = pc.entry->user_data;
        fail_ev.fd = pc.fd;
        fail_ev.op = PollOp::kWatch;
        fail_ev.mask = kPollError;
        fail_ev.error_code = err.code;
        fail_ev.value = -PollErrorFactory::to_errno(err);
        if (!m_event_queue.push(DeferredEvent{.ev = fail_ev, .generation = pc.entry->generation})) {
            const PollError oom = PollErrorFactory::from_code(PollErrorCode::kNoMemory, PollOp::kWatch, ENOMEM);
            (void)record_error(oom);
            if (first_err.ok()) {
                first_err = oom;
            }
        }
    };

#ifdef EV_RECEIPT
    constexpr size_t kChunkMax = 64;
    struct kevent changes[kChunkMax]{};
    struct kevent receipts[kChunkMax]{};
    PendingChange submitted[kChunkMax]{};
    constexpr struct timespec kZeroTs{0, 0};
    size_t offset = 0;
    while (offset < m_pending_count) {
        const size_t chunk = std::min(kChunkMax, m_pending_count - offset);
        size_t count = 0;
        for (size_t i = 0; i < chunk; ++i) {
            const PendingChange& pc = m_pending_changes[offset + i];
            void* udata = nullptr;
            if ((pc.flags & EV_ADD) != 0) {
                if (pc.entry == nullptr || pc.entry->generation != pc.generation ||
                    is_owner_detached(*pc.entry)) {
                    submitted[count] = PendingChange{nullptr, 0, pc.fd, pc.filter, EV_DELETE, 0, 0};
                    EV_SET(&changes[count++], pc.fd, pc.filter,
                           static_cast<uint16_t>(EV_DELETE | EV_RECEIPT), 0, 0, nullptr);
                    continue;
                }
                udata = encode_event_token(pc.fd, pc.entry->generation);
            }
            submitted[count] = pc;
            EV_SET(&changes[count++], pc.fd, pc.filter,
                   static_cast<uint16_t>(pc.flags | EV_RECEIPT), pc.fflags, pc.data, udata);
        }
        if (count == 0) {
            offset += chunk;
            continue;
        }
        const int ret = ::kevent(m_kqueue_fd, changes, static_cast<int>(count),
                                 receipts, static_cast<int>(count), &kZeroTs);
        if (ret < 0) {
            if (errno == EINTR) continue;
            const PollError err = PollErrorFactory::from_last_errno(PollOp::kWatch);
            for (size_t rem = offset; rem < m_pending_count; ++rem) {
                report_failed_add(m_pending_changes[rem], err);
            }
            break;
        }
        for (int i = 0; i < ret; ++i) {
            if ((receipts[i].flags & EV_ERROR) != 0 &&
                receipts[i].data != 0 && receipts[i].data != ENOENT &&
                static_cast<size_t>(i) < count) {
                report_failed_add(submitted[i],
                                  PollErrorFactory::from_kqueue_data(receipts[i].data, PollOp::kWatch));
            }
        }
        offset += chunk;
    }
#else
    constexpr struct timespec kZeroTs{0, 0};
    for (size_t i = 0; i < m_pending_count; ++i) {
        const PendingChange& pc = m_pending_changes[i];
        void* udata = nullptr;
        uint16_t flags = pc.flags;
        if ((flags & EV_ADD) != 0) {
            if (pc.entry == nullptr || pc.entry->generation != pc.generation ||
                is_owner_detached(*pc.entry)) {
                flags = EV_DELETE;
            } else {
                udata = encode_event_token(pc.fd, pc.entry->generation);
            }
        }
        struct kevent kev{};
        EV_SET(&kev, pc.fd, pc.filter, flags, (flags == EV_DELETE ? 0u : pc.fflags),
               (flags == EV_DELETE ? 0 : pc.data), udata);
        int ret = 0;
        do {
            ret = ::kevent(m_kqueue_fd, &kev, 1, nullptr, 0, &kZeroTs);
        } while (ret < 0 && errno == EINTR);
        if (ret < 0 && errno != ENOENT && (flags & EV_ADD) != 0) {
            report_failed_add(pc, PollErrorFactory::from_last_errno(PollOp::kWatch));
        }
    }
#endif
    m_pending_count = 0;
    return first_err;
}

PollError KqueuePoller::close_fd(int fd) noexcept {
    if (fd < 0) {
        return PollErrorFactory::ok();
    }
    discard_all_pending_for_fd(fd);
    if (RegistrationEntry* entry = m_fd_table.find(fd); entry != nullptr) {
        retire_entry(entry);
    }
    if (::close(fd) != 0) {
        return record_error(PollErrorFactory::from_last_errno(PollOp::kClose));
    }
    return PollErrorFactory::ok();
}

}  // namespace galay::poller

#endif  // POLLER_HAS_KQUEUE
