#ifndef GALAY_POLLER_EPOLL_POLLER_H
#define GALAY_POLLER_EPOLL_POLLER_H

#include "poller_defs.h"

#if POLLER_HAS_EPOLL

#include <sys/epoll.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <unistd.h>

namespace galay::poller {

struct PollerTestAccess;

class EpollPoller {
public:
    static constexpr uint32_t kStaticCaps = kCapReadiness;

    EpollPoller() noexcept = default;
    ~EpollPoller() noexcept;

    EpollPoller(const EpollPoller&) = delete;
    EpollPoller& operator=(const EpollPoller&) = delete;
    EpollPoller(EpollPoller&&) = delete;
    EpollPoller& operator=(EpollPoller&&) = delete;

    // 1. 生命周期、句柄、能力与错误
    [[nodiscard]] PollError open(const PollerConfig& cfg = {}) noexcept;
    void close() noexcept;
    [[nodiscard]] bool is_open() const noexcept { return m_epoll_fd >= 0 && m_event_fd >= 0; }
    [[nodiscard]] int native_handle() const noexcept { return m_epoll_fd; }
    [[nodiscard]] int wake_handle() const noexcept { return m_event_fd; }
    [[nodiscard]] uint32_t capabilities() const noexcept { return kStaticCaps; }
    [[nodiscard]] PollError last_error() const noexcept {
        return PollErrorFactory::unpack(m_last_error.load(std::memory_order_acquire));
    }

    // 2. 跨线程唤醒
    [[nodiscard]] PollError notify() noexcept;
    [[nodiscard]] PollError force_notify() noexcept;

    // 3. 就绪监听与 O(1) 稳定槽位
    [[nodiscard]] PollError watch(int fd, uint8_t mask, uint32_t flags, void* user_data) noexcept;
    [[nodiscard]] PollError unwatch(int fd, uint8_t mask) noexcept;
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
                    (entry->reg_bits & kRegBitRegistered) == 0 &&
                    entry->pending_index == kNoPending16) {
                    retire_entry(entry);
                }
                continue;
            }
            entry->entry_flags = static_cast<uint8_t>(entry->entry_flags & ~kEntryFlagPendingError);
            if ((entry->reg_bits & kRegBitRegistered) == 0 && entry->pending_index == kNoPending16) {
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

        // 1. 优先排空延迟注册失败事件；若有存活错误事件已投递则绝不阻塞等待。
        if (!m_event_queue.empty()) [[unlikely]] {
            result.count += drain_queued_events(on_event);
            if (result.count > 0) {
                return result;
            }
        }

        // 2. 刷出待提交 epoll_ctl 变更；若产生有效注册失败事件则立即投递不睡眠。
        if (m_pending_count > 0) [[unlikely]] {
            (void)flush();
            if (!m_event_queue.empty()) [[unlikely]] {
                result.count += drain_queued_events(on_event);
                if (result.count > 0) {
                    return result;
                }
            }
        }

        // 3. 可选阻塞前短自旋（kBusySpin，共用单一单调截止时间）
        uint64_t remaining_ns = timeout_ns;
        const bool finite_wait = (timeout_ns != 0 && timeout_ns != kPollWaitInfinite);
        int nev = 0;
        bool spun_ready = false;
        if (m_busy_spin_ns > 0 && remaining_ns != 0) [[unlikely]] {
            nev = ::epoll_wait(m_epoll_fd, m_raw_events, m_max_events, 0);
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
                const uint64_t spin_deadline = start_ns + budget;
                for (;;) {
                    for (int k = 0; k < 8; ++k) {
                        detail::cpu_relax();
                        nev = ::epoll_wait(m_epoll_fd, m_raw_events, m_max_events, 0);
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
                    if (now >= spin_deadline) {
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

        // 4. 等待就绪事件（0 与无限等待走 epoll_wait 免内核 timespec 拷贝，有限亚毫秒走 epoll_pwait2）
        if (!spun_ready) {
            if (remaining_ns == 0) {
                nev = ::epoll_wait(m_epoll_fd, m_raw_events, m_max_events, 0);
            } else if (remaining_ns == kPollWaitInfinite) {
                nev = ::epoll_wait(m_epoll_fd, m_raw_events, m_max_events, -1);
            } else {
                timespec ts{};
                ts.tv_sec = static_cast<::time_t>(remaining_ns / 1'000'000'000ULL);
                ts.tv_nsec = static_cast<long>(remaining_ns % 1'000'000'000ULL);
                nev = ::epoll_pwait2(m_epoll_fd, m_raw_events, m_max_events, &ts, nullptr);
            }
            if (nev < 0) [[unlikely]] {
                const int err = errno;
                if (err == EINTR) {
                    return result;
                }
                result.error = record_error(PollErrorFactory::from_errno(err, PollOp::kPoll));
                return result;
            }
        }

        // 5. 单遍内联收割并回调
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

    static constexpr uint16_t kNoPending16    = 0xFFFFu;
    static constexpr uint64_t kWakeEventToken = 0ULL;

    static constexpr uint8_t kRegBitRead       = 1u << 0;
    static constexpr uint8_t kRegBitWrite      = 1u << 1;
    static constexpr uint8_t kRegBitEdge       = 1u << 2;
    static constexpr uint8_t kRegBitOneShot    = 1u << 3;
    static constexpr uint8_t kRegBitRegistered = 1u << 7;

    static constexpr uint8_t kEntryFlagHasUserData  = 1u << 1;
    static constexpr uint8_t kEntryFlagPendingError = 1u << 2;

    /// 严格 16 字节注册表项（1 条 64B Cache Line 容纳 4 个 fd 槽位）
    struct RegistrationEntry {
        void*    user_data     = nullptr;      ///< 调用方绑定的上下文指针
        uint32_t generation    = 1;            ///< fd 复用代次，防同批过期事件串扰
        uint16_t pending_index = kNoPending16; ///< 在 m_pending_changes 中的 O(1) 槽位下标
        uint8_t  reg_bits      = 0;            ///< 当前内核已注册状态位（免追指针 O(1) 去重）
        uint8_t  entry_flags   = 0;            ///< kEntryFlag*
    };
    static_assert(sizeof(RegistrationEntry) == 16, "EpollPoller RegistrationEntry must be 16 bytes");

    struct PendingChange {
        RegistrationEntry* entry       = nullptr;
        uint32_t           generation  = 0;
        int                fd          = -1;
        uint8_t            target_bits = 0;  ///< 0 表示 EPOLL_CTL_DEL
        uint8_t            rearm       = 0;  ///< 非 0 强制执行 EPOLL_CTL_MOD
    };

    struct DeferredEvent {
        PollEvent ev{};
        uint32_t  generation = 0;
    };

    static constexpr uint64_t encode_event_token(int fd, uint32_t generation) noexcept {
        return (static_cast<uint64_t>(generation) << 32) | static_cast<uint32_t>(fd);
    }

    static constexpr bool is_owner_detached(const RegistrationEntry& entry) noexcept {
        return (entry.entry_flags & kEntryFlagHasUserData) != 0 && entry.user_data == nullptr;
    }

    static constexpr uint32_t reg_bits_to_epoll(uint8_t bits) noexcept {
        uint32_t ev = 0;
        if (bits & kRegBitRead)    ev |= EPOLLIN | EPOLLRDHUP;
        if (bits & kRegBitWrite)   ev |= EPOLLOUT;
        if (bits & kRegBitEdge)    ev |= EPOLLET;
        if (bits & kRegBitOneShot) ev |= EPOLLONESHOT;
        return ev;
    }

    static constexpr uint8_t epoll_to_poll_mask(uint32_t events) noexcept {
        uint8_t mask = kPollNone;
        if (events & EPOLLIN)    mask |= kPollRead;
        if (events & EPOLLOUT)   mask |= kPollWrite;
        if (events & EPOLLRDHUP) mask |= (kPollRead | kPollHangup);
        if (events & EPOLLHUP)   mask |= (kPollHangup | kPollRead | kPollWrite);
        if (events & EPOLLERR)   mask |= (kPollError | kPollRead | kPollWrite);
        return mask;
    }

    PollError record_error(PollError err) noexcept {
        if (!err.ok()) {
            m_last_error.store(PollErrorFactory::pack(err), std::memory_order_release);
        }
        return err;
    }

    RegistrationEntry* find_entry(int fd) const noexcept { return m_fd_table.find(fd); }
    void retire_entry(RegistrationEntry* entry) noexcept;
    void erase_pending_change(size_t index) noexcept;
    void discard_pending_change(RegistrationEntry* entry) noexcept;
    PollError apply_epoll_ctl(int fd, RegistrationEntry* entry, uint8_t target_bits, bool rearm) noexcept;
    PollError queue_or_apply_change(int fd, RegistrationEntry* entry,
                                    uint8_t target_bits, bool rearm, bool immediate) noexcept;
    void drain_wakeup_fd() noexcept;

    template <typename Visitor>
    void dispatch_raw_event(const epoll_event& ev, Visitor&& on_event, PollWaitResult& result) noexcept {
        const uint64_t token = ev.data.u64;
        if (token == kWakeEventToken) [[unlikely]] {
            drain_wakeup_fd();
            result.wait_flags |= kPollWaitWokeUp;
            return;
        }

        const int token_fd = static_cast<int>(token & 0xFFFFFFFFULL);
        const uint32_t token_gen = static_cast<uint32_t>(token >> 32);
        RegistrationEntry* entry = m_fd_table.find(token_fd);
        if (entry == nullptr || entry->generation != token_gen || is_owner_detached(*entry)) [[unlikely]] {
            return;
        }

        if ((entry->reg_bits & kRegBitOneShot) != 0) [[unlikely]] {
            entry->reg_bits = static_cast<uint8_t>(entry->reg_bits & ~(kRegBitRead | kRegBitWrite));
        }
        PollEvent out{};
        out.user_data = entry->user_data;
        out.fd = token_fd;
        out.op = PollOp::kWatch;
        out.mask = epoll_to_poll_mask(ev.events);
        on_event(out);
        ++result.count;
    }

    // ================= 跨线程热原子区（独占缓存行防伪共享） =================
    WakeSignalState m_wake{};
    alignas(kPollerCacheLineSize) std::atomic<uint64_t> m_last_error{0};

    // ================= Owner 线程独占热字段区 =================
    alignas(kPollerCacheLineSize) int m_epoll_fd = -1;
    int      m_event_fd = -1;
    int      m_max_events = 0;
    uint32_t m_busy_spin_ns = 0;
    PollerConfig m_config{};

    epoll_event* m_raw_events = nullptr;

    detail::FdChunkTable<RegistrationEntry> m_fd_table{};

    PendingChange* m_pending_changes = nullptr;
    size_t         m_pending_count = 0;
    size_t         m_pending_threshold = 0;

    detail::Pow2RingQueue<DeferredEvent> m_event_queue{};
};

static_assert(PollerConcept<EpollPoller>, "EpollPoller must satisfy PollerConcept");

}  // namespace galay::poller

#endif  // POLLER_HAS_EPOLL
#endif  // GALAY_POLLER_EPOLL_POLLER_H
