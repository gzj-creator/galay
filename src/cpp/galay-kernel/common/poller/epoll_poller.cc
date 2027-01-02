#include "epoll_poller.h"

#if POLLER_HAS_EPOLL

#include <sys/eventfd.h>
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

}  // namespace

EpollPoller::~EpollPoller() noexcept {
    close();
}

PollError EpollPoller::open(const PollerConfig& cfg) noexcept {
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
    if (m_config.batch_threshold >= kNoPending16) {
        m_config.batch_threshold = static_cast<uint16_t>(kNoPending16 - 1u);
    }
    m_pending_threshold = m_config.batch_threshold;
    m_last_error.store(0, std::memory_order_release);
    m_wake.clear_pending();

    m_epoll_fd = ::epoll_create1(EPOLL_CLOEXEC);
    if (m_epoll_fd < 0) {
        return record_error(PollErrorFactory::from_last_errno(PollOp::kOpen));
    }

    epoll_event probe{};
    constexpr timespec kZeroTs{0, 0};
    if (::epoll_pwait2(m_epoll_fd, &probe, 1, &kZeroTs, nullptr) < 0 && errno != EINTR) {
        const PollError err = PollErrorFactory::from_last_errno(PollOp::kOpen);
        ::close(m_epoll_fd);
        m_epoll_fd = -1;
        return record_error(err);
    }

    m_event_fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (m_event_fd < 0) {
        const PollError err = PollErrorFactory::from_last_errno(PollOp::kOpen);
        ::close(m_epoll_fd);
        m_epoll_fd = -1;
        return record_error(err);
    }

    epoll_event wake_ev{};
    wake_ev.events = EPOLLIN | EPOLLET;
    wake_ev.data.u64 = kWakeEventToken;
    if (::epoll_ctl(m_epoll_fd, EPOLL_CTL_ADD, m_event_fd, &wake_ev) < 0) {
        const PollError err = PollErrorFactory::from_last_errno(PollOp::kOpen);
        ::close(m_event_fd);
        ::close(m_epoll_fd);
        m_event_fd = -1;
        m_epoll_fd = -1;
        return record_error(err);
    }

    m_raw_events = new (std::nothrow) epoll_event[static_cast<size_t>(m_max_events)];
    m_pending_changes = new (std::nothrow) PendingChange[m_pending_threshold];
    if (m_raw_events == nullptr || m_pending_changes == nullptr ||
        !m_event_queue.reserve(std::max<size_t>(m_pending_threshold, 64))) {
        close();
        return record_error(PollErrorFactory::from_code(PollErrorCode::kNoMemory, PollOp::kOpen, ENOMEM));
    }
    m_pending_count = 0;
    return PollErrorFactory::ok();
}

void EpollPoller::close() noexcept {
    if (m_event_fd >= 0) {
        (void)::close(m_event_fd);
        m_event_fd = -1;
    }
    if (m_epoll_fd >= 0) {
        (void)::close(m_epoll_fd);
        m_epoll_fd = -1;
    }
    delete[] m_raw_events;
    m_raw_events = nullptr;
    delete[] m_pending_changes;
    m_pending_changes = nullptr;
    m_pending_count = 0;
    m_pending_threshold = 0;
    m_event_queue.clear();
    m_fd_table.clear();
    m_busy_spin_ns = 0;
    m_wake.clear_pending();
}

PollError EpollPoller::notify() noexcept {
    if (m_event_fd < 0) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kClosed, PollOp::kWakeup));
    }
    if (!m_wake.try_acquire_wake()) {
        return PollErrorFactory::ok();
    }
    const uint64_t val = 1;
    if (::write(m_event_fd, &val, sizeof(val)) < 0) {
        const int err = errno;
        if (err == EAGAIN || err == EWOULDBLOCK) {
            return PollErrorFactory::ok();
        }
        m_wake.clear_pending();
        return record_error(PollErrorFactory::from_errno(err, PollOp::kWakeup));
    }
    return PollErrorFactory::ok();
}

PollError EpollPoller::force_notify() noexcept {
    if (m_event_fd < 0) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kClosed, PollOp::kWakeup));
    }
    const bool newly_marked = m_wake.try_acquire_wake();
    const uint64_t val = 1;
    if (::write(m_event_fd, &val, sizeof(val)) < 0) {
        const int err = errno;
        if (err == EAGAIN || err == EWOULDBLOCK) {
            return PollErrorFactory::ok();
        }
        if (newly_marked) {
            m_wake.clear_pending();
        }
        return record_error(PollErrorFactory::from_errno(err, PollOp::kWakeup));
    }
    return PollErrorFactory::ok();
}

void EpollPoller::drain_wakeup_fd() noexcept {
    uint64_t val = 0;
    while (::read(m_event_fd, &val, sizeof(val)) > 0) {}
    m_wake.clear_pending();
}

void EpollPoller::retire_entry(RegistrationEntry* entry) noexcept {
    if (entry == nullptr) {
        return;
    }
    discard_pending_change(entry);
    entry->user_data = nullptr;
    entry->reg_bits = 0;
    entry->entry_flags = 0;
    entry->generation = next_gen(entry->generation);
}

void EpollPoller::erase_pending_change(size_t index) noexcept {
    if (index >= m_pending_count) {
        return;
    }
    if (m_pending_changes[index].entry != nullptr) {
        m_pending_changes[index].entry->pending_index = kNoPending16;
    }
    if (index + 1 < m_pending_count) {
        m_pending_changes[index] = m_pending_changes[m_pending_count - 1];
        if (m_pending_changes[index].entry != nullptr) {
            m_pending_changes[index].entry->pending_index = static_cast<uint16_t>(index);
        }
    }
    --m_pending_count;
}

void EpollPoller::discard_pending_change(RegistrationEntry* entry) noexcept {
    if (entry == nullptr || entry->pending_index == kNoPending16) {
        return;
    }
    const size_t idx = entry->pending_index;
    if (idx < m_pending_count && m_pending_changes[idx].entry == entry) {
        erase_pending_change(idx);
    } else {
        entry->pending_index = kNoPending16;
    }
}

PollError EpollPoller::apply_epoll_ctl(int fd, RegistrationEntry* entry,
                                       uint8_t target_bits, bool rearm) noexcept {
    const uint8_t desired_io = static_cast<uint8_t>(target_bits & (kRegBitRead | kRegBitWrite));
    const bool is_registered = (entry->reg_bits & kRegBitRegistered) != 0;

    if (desired_io == 0) {
        if (!is_registered) {
            entry->reg_bits = 0;
            return PollErrorFactory::ok();
        }
        int ret = 0;
        do {
            ret = ::epoll_ctl(m_epoll_fd, EPOLL_CTL_DEL, fd, nullptr);
        } while (ret < 0 && errno == EINTR);
        if (ret == 0 || errno == ENOENT || errno == EBADF) {
            entry->reg_bits = 0;
            return PollErrorFactory::ok();
        }
        return PollErrorFactory::from_last_errno(PollOp::kWatch);
    }

    const uint8_t desired_full = static_cast<uint8_t>(target_bits | kRegBitRegistered);
    if (!rearm && is_registered && entry->reg_bits == desired_full) {
        return PollErrorFactory::ok();
    }

    epoll_event ev{};
    ev.events = reg_bits_to_epoll(target_bits);
    ev.data.u64 = encode_event_token(fd, entry->generation);
    const int action = is_registered ? EPOLL_CTL_MOD : EPOLL_CTL_ADD;
    int ret = 0;
    do {
        ret = ::epoll_ctl(m_epoll_fd, action, fd, &ev);
    } while (ret < 0 && errno == EINTR);
    if (ret < 0 && action == EPOLL_CTL_MOD && errno == ENOENT) {
        do {
            ret = ::epoll_ctl(m_epoll_fd, EPOLL_CTL_ADD, fd, &ev);
        } while (ret < 0 && errno == EINTR);
    }
    if (ret < 0 && action == EPOLL_CTL_ADD && errno == EEXIST) {
        do {
            ret = ::epoll_ctl(m_epoll_fd, EPOLL_CTL_MOD, fd, &ev);
        } while (ret < 0 && errno == EINTR);
    }
    if (ret < 0) {
        return PollErrorFactory::from_last_errno(PollOp::kWatch);
    }
    entry->reg_bits = desired_full;
    return PollErrorFactory::ok();
}

PollError EpollPoller::queue_or_apply_change(int fd, RegistrationEntry* entry,
                                             uint8_t target_bits, bool rearm,
                                             bool immediate) noexcept {
    if (immediate) {
        discard_pending_change(entry);
        const PollError err = apply_epoll_ctl(fd, entry, target_bits, rearm);
        if (!err.ok()) {
            return record_error(err);
        }
        if ((target_bits & (kRegBitRead | kRegBitWrite)) == 0) {
            retire_entry(entry);
        }
        return PollErrorFactory::ok();
    }

    const uint8_t desired_io = static_cast<uint8_t>(target_bits & (kRegBitRead | kRegBitWrite));
    const bool is_registered = (entry->reg_bits & kRegBitRegistered) != 0;
    const uint8_t desired_full = desired_io == 0 ? 0u : static_cast<uint8_t>(target_bits | kRegBitRegistered);

    if (desired_io == 0 && !is_registered) {
        discard_pending_change(entry);
        retire_entry(entry);
        return PollErrorFactory::ok();
    }

    if (entry->pending_index != kNoPending16 && entry->pending_index < m_pending_count) {
        PendingChange& pc = m_pending_changes[entry->pending_index];
        const bool effective_rearm = rearm || (pc.rearm != 0);
        if (!effective_rearm && entry->reg_bits == desired_full) {
            erase_pending_change(entry->pending_index);
            return PollErrorFactory::ok();
        }
        pc.generation = entry->generation;
        pc.target_bits = target_bits;
        pc.rearm = effective_rearm ? uint8_t{1} : uint8_t{0};
        return PollErrorFactory::ok();
    }

    if (!rearm && entry->reg_bits == desired_full) {
        return PollErrorFactory::ok();
    }

    const size_t idx = m_pending_count++;
    m_pending_changes[idx] = PendingChange{
        .entry = entry,
        .generation = entry->generation,
        .fd = fd,
        .target_bits = target_bits,
        .rearm = rearm ? uint8_t{1} : uint8_t{0},
    };
    entry->pending_index = static_cast<uint16_t>(idx);

    if (m_pending_count >= m_config.batch_threshold) {
        (void)flush();
    }
    return PollErrorFactory::ok();
}

PollError EpollPoller::watch(int fd, uint8_t mask, uint32_t flags, void* user_data) noexcept {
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

    uint8_t target_bits = 0;
    if (mask & kPollRead)     target_bits |= kRegBitRead;
    if (mask & kPollWrite)    target_bits |= kRegBitWrite;
    if (flags & kPollEdge)    target_bits |= kRegBitEdge;
    if (flags & kPollOneShot) target_bits |= kRegBitOneShot;

    const bool had_pending_err = (entry->entry_flags & kEntryFlagPendingError) != 0;
    const bool owner_changed =
        had_pending_err ||
        is_owner_detached(*entry) ||
        (entry->user_data != user_data && ((entry->reg_bits & kRegBitRegistered) != 0 ||
                                           entry->pending_index != kNoPending16));

    bool inherited_rearm = false;
    if (entry->pending_index != kNoPending16 && entry->pending_index < m_pending_count &&
        m_pending_changes[entry->pending_index].entry == entry) {
        inherited_rearm = (m_pending_changes[entry->pending_index].rearm != 0);
    }

    const bool immediate = (flags & kPollImmediate) != 0;
    const bool rearm = owner_changed || inherited_rearm || ((flags & kPollRearm) != 0);

    if (immediate) {
        const void* prev_ud = entry->user_data;
        const uint8_t prev_flags = entry->entry_flags;
        const uint32_t prev_gen = entry->generation;
        const uint8_t prev_reg = entry->reg_bits;
        if (owner_changed) {
            entry->generation = next_gen(entry->generation);
        }
        entry->user_data = user_data;
        entry->entry_flags = user_data != nullptr ? kEntryFlagHasUserData : uint8_t{0};

        const PollError err = queue_or_apply_change(fd, entry, target_bits, rearm, true);
        if (!err.ok()) {
            if ((prev_reg & kRegBitRegistered) != 0 && !is_owner_detached(*entry) &&
                err.sys_code != EBADF && err.sys_code != ENOENT) {
                entry->user_data = const_cast<void*>(prev_ud);
                entry->entry_flags = static_cast<uint8_t>(prev_flags & ~kEntryFlagPendingError);
                entry->generation = prev_gen;
            } else {
                retire_entry(entry);
            }
            return err;
        }
        return PollErrorFactory::ok();
    }

    if (owner_changed) {
        discard_pending_change(entry);
        entry->generation = next_gen(entry->generation);
    }
    entry->user_data = user_data;
    entry->entry_flags = user_data != nullptr ? kEntryFlagHasUserData : uint8_t{0};
    return queue_or_apply_change(fd, entry, target_bits, rearm, false);
}

PollError EpollPoller::unwatch(int fd, uint8_t mask) noexcept {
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

    uint8_t current_bits = entry->reg_bits;
    if (entry->pending_index != kNoPending16 && entry->pending_index < m_pending_count) {
        current_bits = m_pending_changes[entry->pending_index].target_bits;
    }
    uint8_t next_bits = static_cast<uint8_t>(current_bits & ~kRegBitRegistered);
    if (mask & kPollRead)  next_bits = static_cast<uint8_t>(next_bits & ~kRegBitRead);
    if (mask & kPollWrite) next_bits = static_cast<uint8_t>(next_bits & ~kRegBitWrite);

    if ((next_bits & (kRegBitRead | kRegBitWrite)) == 0) {
        next_bits = 0;
    }
    return queue_or_apply_change(fd, entry, next_bits, false, false);
}

void** EpollPoller::user_data_slot(int fd) noexcept {
    RegistrationEntry* entry = m_fd_table.ensure(fd);
    return entry != nullptr ? &entry->user_data : nullptr;
}

PollError EpollPoller::flush() noexcept {
    if (!is_open()) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kClosed, PollOp::kWatch));
    }
    PollError first_err = PollErrorFactory::ok();
    while (m_pending_count > 0) {
        const PendingChange change = m_pending_changes[0];
        RegistrationEntry* entry = change.entry;
        erase_pending_change(0);

        if (entry == nullptr || change.fd < 0 || change.generation != entry->generation) {
            continue;
        }

        const uint8_t desired_io = static_cast<uint8_t>(change.target_bits & (kRegBitRead | kRegBitWrite));
        if (is_owner_detached(*entry)) {
            // owner 已解绑：若内核仍持有旧注册则必须执行 EPOLL_CTL_DEL 撤销内核兴趣，避免残留唤醒
            if ((entry->reg_bits & kRegBitRegistered) != 0) {
                const PollError del_err = apply_epoll_ctl(change.fd, entry, 0, false);
                if (!del_err.ok() && first_err.ok()) {
                    first_err = del_err;
                    (void)record_error(del_err);
                }
            }
            retire_entry(entry);
            continue;
        }

        const PollError err = apply_epoll_ctl(change.fd, entry, change.target_bits, change.rearm != 0);
        if (err.ok()) {
            if (desired_io == 0) {
                retire_entry(entry);
            }
            continue;
        }

        if (first_err.ok()) {
            first_err = err;
        }
        (void)record_error(err);
        if (desired_io == 0) {
            retire_entry(entry);
            continue;
        }

        // 保留 entry 当前 owner/generation 绑定关系直至投递时刻再校验存活，确保解绑/同址重建零旧回调
        if (err.sys_code == EBADF || err.sys_code == ENOENT) {
            entry->reg_bits = 0;
        }
        entry->entry_flags = static_cast<uint8_t>(entry->entry_flags | kEntryFlagPendingError);
        PollEvent fail_ev{};
        fail_ev.user_data = entry->user_data;
        fail_ev.fd = change.fd;
        fail_ev.op = PollOp::kWatch;
        fail_ev.mask = kPollError;
        fail_ev.error_code = err.code;
        fail_ev.value = -PollErrorFactory::to_errno(err);
        if (!m_event_queue.push(DeferredEvent{.ev = fail_ev, .generation = entry->generation})) {
            const PollError oom = PollErrorFactory::from_code(PollErrorCode::kNoMemory, PollOp::kWatch, ENOMEM);
            (void)record_error(oom);
            if (first_err.ok()) {
                first_err = oom;
            }
        }
    }
    return first_err;
}

PollError EpollPoller::close_fd(int fd) noexcept {
    if (fd < 0) {
        return PollErrorFactory::ok();
    }
    if (RegistrationEntry* entry = m_fd_table.find(fd); entry != nullptr) {
        retire_entry(entry);
    }
    if (::close(fd) != 0) {
        return record_error(PollErrorFactory::from_last_errno(PollOp::kClose));
    }
    return PollErrorFactory::ok();
}

}  // namespace galay::poller

#endif  // POLLER_HAS_EPOLL
