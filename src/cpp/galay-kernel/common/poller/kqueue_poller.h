#ifndef GALAY_POLLER_KQUEUE_POLLER_H
#define GALAY_POLLER_KQUEUE_POLLER_H

#include "poller_defs.h"

#if POLLER_HAS_KQUEUE

#include <sys/event.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <ctime>

namespace galay::poller {

struct PollerTestAccess;

class KqueuePoller {
public:
    static constexpr uint32_t kStaticCaps = kCapReadiness;

    KqueuePoller() noexcept = default;
    ~KqueuePoller() noexcept;

    KqueuePoller(const KqueuePoller&) = delete;
    KqueuePoller& operator=(const KqueuePoller&) = delete;
    KqueuePoller(KqueuePoller&&) = delete;
    KqueuePoller& operator=(KqueuePoller&&) = delete;

    // 1. 生命周期、句柄、能力与错误
    [[nodiscard]] PollError open(const PollerConfig& cfg = {}) noexcept;
    void close() noexcept;
    [[nodiscard]] bool is_open() const noexcept { return m_kqueue_fd >= 0; }
    [[nodiscard]] int native_handle() const noexcept { return m_kqueue_fd; }
    [[nodiscard]] int wake_handle() const noexcept { return m_kqueue_fd; }
    [[nodiscard]] uint32_t capabilities() const noexcept { return kStaticCaps; }
    [[nodiscard]] PollError last_error() const noexcept {
        return PollErrorFactory::unpack(m_last_error.load(std::memory_order_acquire));
    }

    // 2. 跨线程唤醒
    [[nodiscard]] PollError notify() noexcept;
    [[nodiscard]] PollError force_notify() noexcept;

    // 3. 就绪监听、原生 EVFILT_VNODE 监听与 O(1) 稳定槽位
    [[nodiscard]] PollError watch(int fd, uint8_t mask, uint32_t flags, void* user_data) noexcept;
    [[nodiscard]] PollError unwatch(int fd, uint8_t mask) noexcept;
    [[nodiscard]] PollError watch_vnode(int fd, uint32_t vnode_mask, void* user_data) noexcept;
    [[nodiscard]] PollError unwatch_vnode(int fd) noexcept;
    [[nodiscard]] void** user_data_slot(int fd) noexcept;

    template <typename Fn>
    void for_each_active_user_data(Fn&& fn) noexcept {
        m_fd_table.for_each([&](RegistrationEntry& entry) noexcept {
            if (entry.user_data != nullptr) {
                fn(entry.user_data);
            }
        });
    }

    // 4. 取消、托管关闭、刷出变更与零拷贝轮询
    [[nodiscard]] PollError cancel(int fd, uint8_t mask) noexcept { return unwatch(fd, mask); }
    [[nodiscard]] PollError close_fd(int fd) noexcept;
    [[nodiscard]] PollError flush() noexcept;

    template <typename Visitor>
    uint32_t drain_queued_events(Visitor&& on_event) noexcept {
        uint32_t count = 0;
        while (!m_event_queue.empty()) {
            const DeferredEvent item = m_event_queue.pop_front();
            RegistrationEntry* entry = m_fd_table.find(item.ev.fd);
            if (entry == nullptr || entry->generation != item.generation ||
                is_owner_detached(*entry) || entry->user_data != item.ev.user_data) {
                if (entry != nullptr && is_owner_detached(*entry) &&
                    (entry->reg_bits & (kRegBitRead | kRegBitWrite | kRegBitVnode)) == 0) {
                    retire_entry(entry);
                }
                continue;
            }
            entry->entry_flags = static_cast<uint8_t>(entry->entry_flags & ~kEntryFlagPendingError);
            if ((entry->reg_bits & (kRegBitRead | kRegBitWrite | kRegBitVnode)) == 0) {
                retire_entry(entry);
            }
            on_event(item.ev);
            ++count;
        }
        return count;
    }

    template <typename Visitor>
    [[nodiscard]] PollWaitResult poll_each(uint64_t timeout_ns, Visitor&& on_event) noexcept {
        PollWaitResult result{};
        if (!is_open()) [[unlikely]] {
            result.error = record_error(PollErrorFactory::from_code(PollErrorCode::kClosed, PollOp::kPoll));
            return result;
        }

        if (!m_event_queue.empty()) [[unlikely]] {
            result.count += drain_queued_events(on_event);
            if (result.count > 0) {
                return result;
            }
        }

        if (m_pending_count > 0) [[unlikely]] {
            (void)flush();
            if (!m_event_queue.empty()) [[unlikely]] {
                result.count += drain_queued_events(on_event);
                if (result.count > 0) {
                    return result;
                }
            }
        }

        static constexpr struct timespec kZeroTs{0, 0};
        uint64_t remaining_ns = timeout_ns;
        const bool finite_wait = (timeout_ns != 0 && timeout_ns != kPollWaitInfinite);
        int nev = 0;
        bool spun_ready = false;

        if (m_busy_spin_ns > 0 && remaining_ns != 0) [[unlikely]] {
            nev = ::kevent(m_kqueue_fd, nullptr, 0, m_raw_events, m_max_events, &kZeroTs);
            if (nev > 0) {
                spun_ready = true;
            } else if (nev < 0 && errno != EINTR) [[unlikely]] {
                result.error = record_error(PollErrorFactory::from_last_errno(PollOp::kPoll));
                return result;
            } else {
                const uint64_t start_ns = detail::monotonic_ns();
                const uint64_t budget = (!finite_wait || m_busy_spin_ns < remaining_ns)
                    ? static_cast<uint64_t>(m_busy_spin_ns)
                    : remaining_ns;
                const uint64_t deadline = start_ns + budget;
                for (;;) {
                    for (int k = 0; k < 8; ++k) {
                        detail::cpu_relax();
                        nev = ::kevent(m_kqueue_fd, nullptr, 0, m_raw_events, m_max_events, &kZeroTs);
                        if (nev > 0) {
                            spun_ready = true;
                            break;
                        }
                        if (nev < 0 && errno != EINTR) [[unlikely]] {
                            result.error = record_error(PollErrorFactory::from_last_errno(PollOp::kPoll));
                            return result;
                        }
                    }
                    if (spun_ready) {
                        break;
                    }
                    const uint64_t now = detail::monotonic_ns();
                    if (now >= deadline) {
                        if (finite_wait) {
                            const uint64_t elapsed = now - start_ns;
                            if (elapsed >= remaining_ns) {
                                return result;
                            }
                            remaining_ns -= elapsed;
                        }
                        break;
                    }
                }
            }
        }

        if (!spun_ready) {
            struct timespec ts{};
            const struct timespec* ts_ptr = nullptr;
            if (remaining_ns == 0) {
                ts_ptr = &kZeroTs;
            } else if (remaining_ns != kPollWaitInfinite) {
                ts.tv_sec = static_cast<::time_t>(remaining_ns / 1'000'000'000ULL);
                ts.tv_nsec = static_cast<long>(remaining_ns % 1'000'000'000ULL);
                ts_ptr = &ts;
            }

            nev = ::kevent(m_kqueue_fd, nullptr, 0, m_raw_events, m_max_events, ts_ptr);
            if (nev < 0) [[unlikely]] {
                const int err = errno;
                if (err == EINTR) {
                    return result;
                }
                result.error = record_error(PollErrorFactory::from_errno(err, PollOp::kPoll));
                return result;
            }
        }

        for (int i = 0; i < nev; ++i) {
            dispatch_raw_event(m_raw_events[i], on_event, result);
        }
        if (!m_event_queue.empty()) [[unlikely]] {
            result.wait_flags |= kPollWaitHasMore;
        }
        return result;
    }

private:
    friend struct PollerTestAccess;

    static constexpr uintptr_t kWakeIdent = 1;

    static constexpr uint8_t kRegBitRead    = 1u << 0;
    static constexpr uint8_t kRegBitWrite   = 1u << 1;
    static constexpr uint8_t kRegBitVnode   = 1u << 2;
    static constexpr uint8_t kRegBitEdge    = 1u << 3;
    static constexpr uint8_t kRegBitOneShot = 1u << 4;

    static constexpr uint8_t kEntryFlagHasUserData  = 1u << 1;
    static constexpr uint8_t kEntryFlagPendingError = 1u << 2;

    /// 严格 16 字节注册表项
    struct RegistrationEntry {
        void*    user_data   = nullptr;
        uint32_t generation  = 1;
        uint16_t reserved    = 0;
        uint8_t  reg_bits    = 0;
        uint8_t  entry_flags = 0;
    };
    static_assert(sizeof(RegistrationEntry) == 16, "KqueuePoller RegistrationEntry must be 16 bytes");

    struct PendingChange {
        RegistrationEntry* entry = nullptr;
        uint32_t generation = 0;
        int      fd = -1;
        int16_t  filter = 0;
        uint16_t flags = 0;
        uint32_t fflags = 0;
        intptr_t data = 0;
    };

    struct DeferredEvent {
        PollEvent ev{};
        uint32_t  generation = 0;
    };

    static void* encode_event_token(int fd, uint32_t generation) noexcept {
        const uint64_t token = (static_cast<uint64_t>(generation) << 32) | static_cast<uint32_t>(fd);
        return reinterpret_cast<void*>(static_cast<uintptr_t>(token));
    }

    static constexpr bool is_owner_detached(const RegistrationEntry& entry) noexcept {
        return (entry.entry_flags & kEntryFlagHasUserData) != 0 && entry.user_data == nullptr;
    }

    static constexpr uint32_t kqueue_fflags_to_vnode(uint32_t fflags) noexcept {
        uint32_t mask = kVnodeNone;
        if (fflags & (NOTE_WRITE | NOTE_EXTEND)) mask |= kVnodeModify;
        if (fflags & NOTE_DELETE)                mask |= kVnodeDeleteSelf;
        if (fflags & NOTE_RENAME)                mask |= kVnodeMoveSelf;
        if (fflags & NOTE_ATTRIB)                mask |= kVnodeAttrib;
        return mask;
    }

    PollError record_error(PollError err) noexcept {
        if (!err.ok()) {
            m_last_error.store(PollErrorFactory::pack(err), std::memory_order_release);
        }
        return err;
    }

    void retire_entry(RegistrationEntry* entry) noexcept;
    void discard_pending_for_fd(int fd, int16_t filter) noexcept;
    void discard_all_pending_for_fd(int fd) noexcept;
    bool push_pending_change(const PendingChange& pc) noexcept;

    template <typename Visitor>
    void dispatch_raw_event(const struct kevent& ev, Visitor&& on_event,
                            PollWaitResult& result) noexcept {
        if (ev.filter == EVFILT_USER && ev.ident == kWakeIdent) [[unlikely]] {
            m_wake.clear_pending();
            result.wait_flags |= kPollWaitWokeUp;
            return;
        }
        if ((ev.flags & EV_ERROR) != 0) [[unlikely]] {
            if (ev.data > 0 && ev.data != ENOENT) {
                (void)record_error(PollErrorFactory::from_kqueue_data(ev.data, PollOp::kPoll));
            }
            return;
        }
        if (ev.udata == nullptr) [[unlikely]] {
            return;
        }

        const uint64_t token = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ev.udata));
        const int token_fd = static_cast<int>(token & 0xFFFFFFFFULL);
        const uint32_t token_gen = static_cast<uint32_t>(token >> 32);
        RegistrationEntry* entry = m_fd_table.find(token_fd);
        if (entry == nullptr || entry->generation != token_gen || is_owner_detached(*entry)) [[unlikely]] {
            return;
        }

        PollEvent out{};
        out.user_data = entry->user_data;
        out.fd = static_cast<int>(ev.ident);
        if (ev.filter == EVFILT_VNODE) [[unlikely]] {
            out.op = PollOp::kVnodeWatch;
            out.mask = kPollVnode;
            out.value = static_cast<int32_t>(kqueue_fflags_to_vnode(ev.fflags));
        } else {
            out.op = PollOp::kWatch;
            if (ev.filter == EVFILT_READ) {
                out.mask |= kPollRead;
                if ((entry->reg_bits & kRegBitOneShot) != 0) {
                    entry->reg_bits = static_cast<uint8_t>(entry->reg_bits & ~kRegBitRead);
                }
            } else if (ev.filter == EVFILT_WRITE) {
                out.mask |= kPollWrite;
                if ((entry->reg_bits & kRegBitOneShot) != 0) {
                    entry->reg_bits = static_cast<uint8_t>(entry->reg_bits & ~kRegBitWrite);
                }
            }
            if ((ev.flags & EV_EOF) != 0) {
                out.mask |= kPollHangup;
                if (ev.fflags != 0) {
                    out.mask |= kPollError;
                }
            }
        }
        on_event(out);
        ++result.count;
    }

    // ================= 跨线程热原子区 =================
    WakeSignalState m_wake{};
    alignas(kPollerCacheLineSize) std::atomic<uint64_t> m_last_error{0};

    // ================= Owner 线程独占热字段区 =================
    alignas(kPollerCacheLineSize) int m_kqueue_fd = -1;
    int      m_max_events = 0;
    uint32_t m_busy_spin_ns = 0;
    PollerConfig m_config{};

    struct kevent* m_raw_events = nullptr;

    detail::FdChunkTable<RegistrationEntry> m_fd_table{};

    PendingChange* m_pending_changes = nullptr;
    size_t         m_pending_count = 0;
    size_t         m_pending_cap = 0;

    detail::Pow2RingQueue<DeferredEvent> m_event_queue{};
};

static_assert(PollerConcept<KqueuePoller>, "KqueuePoller must satisfy PollerConcept");

}  // namespace galay::poller

#endif  // POLLER_HAS_KQUEUE
#endif  // GALAY_POLLER_KQUEUE_POLLER_H
