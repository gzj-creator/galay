#ifndef GALAY_POLLER_URING_POLLER_H
#define GALAY_POLLER_URING_POLLER_H

#include "poller_defs.h"

#if POLLER_HAS_URING

#include <liburing.h>
#ifdef BLOCK_SIZE
#undef BLOCK_SIZE
#endif
#include <poll.h>
#ifndef POLLRDHUP
#define POLLRDHUP 0x2000
#endif

#if (IO_URING_VERSION_MAJOR > 2 || (IO_URING_VERSION_MAJOR == 2 && IO_URING_VERSION_MINOR >= 9)) && \
    defined(IORING_SETUP_R_DISABLED)
#define POLLER_URING_HAS_REG_WAIT 1
#else
#define POLLER_URING_HAS_REG_WAIT 0
#endif

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>

namespace galay::poller {

struct PollerTestAccess;

class IoUringPoller {
public:
    static constexpr uint32_t kStaticCaps =
        kCapReadiness | kCapNativeCompletion | kCapMultishotAccept |
        kCapProvidedBufferRing | kCapNativeAsyncFileIo;

    IoUringPoller() noexcept;
    ~IoUringPoller() noexcept;

    IoUringPoller(const IoUringPoller&) = delete;
    IoUringPoller& operator=(const IoUringPoller&) = delete;
    IoUringPoller(IoUringPoller&&) = delete;
    IoUringPoller& operator=(IoUringPoller&&) = delete;

    // 1. 生命周期、句柄、能力与错误
    [[nodiscard]] PollError open(const PollerConfig& cfg = {}) noexcept;
    void close() noexcept;
    /// 在 SINGLE_ISSUER owner 线程退出前提前释放 ring_fd 注册与提供缓冲环，使析构可安全跨线程执行
    void release_owner_resources() noexcept;
    [[nodiscard]] bool is_open() const noexcept { return m_ring_initialized && m_event_fd >= 0; }
    [[nodiscard]] int native_handle() const noexcept { return m_ring_initialized ? m_ring.ring_fd : -1; }
    [[nodiscard]] int wake_handle() const noexcept { return m_event_fd; }
    [[nodiscard]] uint32_t capabilities() const noexcept { return m_capabilities; }
    /// 查询 SQPOLL 实际绑定的核号（未启用 SQPOLL 或未绑核返回 -1）
    [[nodiscard]] int32_t sqpoll_cpu() const noexcept { return m_sqpoll_cpu; }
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
        m_fd_table.for_each([&](FdEntry& entry) noexcept {
            if (entry.user_data != nullptr) {
                fn(entry.user_data);
            }
        });
    }

    // 4. 原生异步操作提交（IoEngine 真实使用的 7 个 Proactor SQE 原语）
    [[nodiscard]] PollError submit_accept(int fd, sockaddr* addr, socklen_t* addr_len,
                                          uint32_t flags, void* user_data,
                                          PollReqToken* out_token = nullptr) noexcept;
    [[nodiscard]] PollError submit_connect(int fd, const sockaddr* addr, socklen_t addr_len,
                                           void* user_data,
                                           PollReqToken* out_token = nullptr) noexcept;
    [[nodiscard]] PollError submit_recv_multishot(int fd, size_t len, uint32_t flags,
                                                  void* user_data,
                                                  PollReqToken* out_token = nullptr) noexcept;
    [[nodiscard]] PollError submit_send(int fd, const void* buf, size_t len, int msg_flags,
                                        uint32_t flags, void* user_data,
                                        PollReqToken* out_token = nullptr) noexcept;
    [[nodiscard]] PollError submit_recvfrom_multishot(int fd, void* user_data,
                                                      PollReqToken* out_token = nullptr) noexcept;
    [[nodiscard]] PollError submit_file_read(int fd, void* buf, size_t len, int64_t offset,
                                             void* user_data,
                                             PollReqToken* out_token = nullptr) noexcept;
    [[nodiscard]] PollError submit_file_write(int fd, const void* buf, size_t len, int64_t offset,
                                              void* user_data,
                                              PollReqToken* out_token = nullptr) noexcept;

    // 5. 缓冲池内联归还与 UDP multishot 零拷贝解码
    void release_buffer(uint32_t buf_token) noexcept {
        uint16_t bgid = 0;
        uint16_t bid = 0;
        if (!detail::decode_buf_token(buf_token, bgid, bid)) [[unlikely]] {
            return;
        }
        UringBufPool* pool = nullptr;
        if (bgid == kRecvBufGroup) [[likely]] {
            pool = m_recv_pool;
        } else if (bgid == kRecvFromBufGroup) {
            pool = m_recvfrom_pool;
        }
        if (pool == nullptr || bid >= pool->entries) [[unlikely]] {
            return;
        }
        if (current_thread_tag() == pool->owner_tag) [[likely]] {
            pool->recycle_local_fast(bid);
            return;
        }
        pool->recycle_remote(bid);
    }

    [[nodiscard]] PollBufPoolLease buffer_pool_lease(uint32_t buf_token) noexcept;
    [[nodiscard]] PollError decode_datagram(const PollEvent& ev,
                                            PollDatagramView* out_dgram) const noexcept;

    // 6. 取消、托管关闭、刷出变更与全内联零拷贝轮询
    [[nodiscard]] PollError cancel(int fd, uint8_t mask) noexcept;
    [[nodiscard]] PollError cancel_request(PollReqToken token) noexcept;
    [[nodiscard]] PollError close_fd(int fd) noexcept;
    [[nodiscard]] PollError flush() noexcept;

    template <typename Visitor>
    [[nodiscard]] PollWaitResult poll_each(uint64_t timeout_ns, Visitor&& on_event) noexcept {
        PollWaitResult result{};
        if (!is_open()) [[unlikely]] {
            result.error = record_error(PollErrorFactory::from_code(PollErrorCode::kClosed, PollOp::kPoll));
            return result;
        }

        if (!m_wake_read_armed) [[unlikely]] {
            ensure_wake_read_armed();
        }
        flush_buffer_pools_before_wait();

        // 1. 优先投递借用 DMA 排空期间暂存的 CQE
        if (!m_deferred_cqes.empty()) [[unlikely]] {
            const size_t n = m_deferred_cqes.count;
            for (size_t i = 0; i < n; ++i) {
                const io_uring_cqe cqe = m_deferred_cqes.pop_front();
                dispatch_cqe_inline(cqe, on_event, result);
            }
            flush_local_buffer_pools_after_harvest();
            if (result.woke_up()) [[unlikely]] {
                ensure_wake_read_armed();
            }
            if (!m_deferred_cqes.empty()) [[unlikely]] {
                result.wait_flags |= kPollWaitHasMore;
            }
            return result;
        }

        // 若唤醒通道未能挂上，绝不无限睡眠
        uint64_t eff_timeout_ns = timeout_ns;
        if (!m_wake_read_armed && eff_timeout_ns > 1'000'000ULL) [[unlikely]] {
            eff_timeout_ns = 1'000'000ULL;
        }

        // 2. 等待、短自旋或零系统调用快路径
        if (!wait_for_events_inline(eff_timeout_ns, result)) {
            return result;
        }

        // 3. 单遍内联收割 CQ，回调前推进 khead 保证重入 cancel/drain 安全
        unsigned harvested = 0;
        io_uring_cqe* cqe_ptr = nullptr;
        while (io_uring_peek_cqe(&m_ring, &cqe_ptr) == 0 && cqe_ptr != nullptr) {
            const io_uring_cqe local_cqe = *cqe_ptr;
            io_uring_cqe_seen(&m_ring, cqe_ptr);
            dispatch_cqe_inline(local_cqe, on_event, result);
            ++harvested;
        }

        // 4. 同轮内联归还回调中释放的本地 provided buffers 到内核 buf_ring
        if (harvested > 0) [[likely]] {
            flush_local_buffer_pools_after_harvest();
        }
        if (result.woke_up()) [[unlikely]] {
            ensure_wake_read_armed();
        }
        if (!m_deferred_cqes.empty()) [[unlikely]] {
            result.wait_flags |= kPollWaitHasMore;
        }
        return result;
    }

private:
    friend struct PollerTestAccess;

    static constexpr uint32_t  kNoSlot           = UINT32_MAX;
    static constexpr size_t    kInlineSlotCount  = 16;
    static constexpr uint16_t  kRecvBufGroup     = 0;
    static constexpr uint16_t  kRecvFromBufGroup = 1;
    static constexpr uintptr_t kWakeUserData     = ~uintptr_t{0};

    static uint64_t allocate_thread_tag() noexcept;

    static inline uint64_t current_thread_tag() noexcept {
        thread_local uint64_t t_tag = 0;
        if (t_tag == 0) [[unlikely]] {
            t_tag = allocate_thread_tag();
        }
        return t_tag;
    }

    static constexpr uint8_t linux_poll_to_mask_inline(int res, uint8_t subscribed_mask) noexcept {
        const uint8_t dir = (subscribed_mask & (kPollRead | kPollWrite)) != 0
            ? static_cast<uint8_t>(subscribed_mask & (kPollRead | kPollWrite))
            : static_cast<uint8_t>(kPollRead | kPollWrite);
        if (res < 0) {
            return static_cast<uint8_t>(dir | kPollError);
        }
        uint8_t out = kPollNone;
        const unsigned ev = static_cast<unsigned>(res);
        if ((ev & POLLIN) && (dir & kPollRead))   out |= kPollRead;
        if ((ev & POLLOUT) && (dir & kPollWrite)) out |= kPollWrite;
        if (ev & POLLRDHUP)                       out |= static_cast<uint8_t>(kPollHangup | (dir & kPollRead));
        if (ev & POLLHUP)                         out |= static_cast<uint8_t>(kPollHangup | dir);
        if (ev & (POLLERR | POLLNVAL))            out |= static_cast<uint8_t>(kPollError | dir);
        return out;
    }

    /// 2MB 大页对齐、跨线程无锁归还且跨生命周期安全的 io_uring provided buffer ring 池
    struct UringBufPool {
        static constexpr uint32_t kRemoteEnd    = UINT32_MAX;
        static constexpr uint32_t kRemoteClosed = UINT32_MAX - 1u;

        // ---- Owner 线程热缓存行 ----
        io_uring_buf_ring* buf_ring = nullptr;
        uint8_t*           slab = nullptr;
        uint32_t           buf_size = 0;
        int                mask = 0;
        int                pending_advance = 0;
        uint16_t           entries = 0;
        uint16_t           bgid = 0;
        uint64_t           owner_tag = 0;
        io_uring*          ring = nullptr;
        uint32_t*          remote_next = nullptr;

        // ---- 跨线程原子区（独立缓存行防伪共享） ----
        alignas(kPollerCacheLineSize) std::atomic<uint32_t> ref_count{1};
        alignas(kPollerCacheLineSize) std::atomic<uint32_t> remote_head{kRemoteEnd};
        std::atomic<bool> active{true};

        static UringBufPool* create(io_uring* target_ring, uint16_t count,
                                    uint16_t group_id, uint32_t single_size,
                                    PollError& out_err) noexcept;
        void destroy_storage() noexcept;
        void retain() noexcept;
        void release_ref() noexcept;
        void recycle_remote(uint16_t bid) noexcept;
        void recycle(uint16_t bid) noexcept;
        void drain_remote() noexcept;
        void flush() noexcept;
        void shutdown_and_detach() noexcept;
        PollBufPoolLease make_lease() noexcept;

        uint8_t* data(uint16_t bid) const noexcept {
            if (slab == nullptr || bid >= entries) [[unlikely]] {
                return nullptr;
            }
            return slab + static_cast<size_t>(bid) * static_cast<size_t>(buf_size);
        }

        void recycle_local_fast(uint16_t bid) noexcept {
            io_uring_buf_ring_add(buf_ring,
                                  slab + static_cast<size_t>(bid) * static_cast<size_t>(buf_size),
                                  static_cast<unsigned>(buf_size),
                                  bid,
                                  mask,
                                  pending_advance++);
            if (pending_advance >= 64) [[unlikely]] {
                io_uring_buf_ring_advance(buf_ring, pending_advance);
                pending_advance = 0;
            }
        }

        void recycle_local(uint16_t bid) noexcept {
            if (!active.load(std::memory_order_relaxed) || buf_ring == nullptr ||
                slab == nullptr || bid >= entries) [[unlikely]] {
                return;
            }
            recycle_local_fast(bid);
        }

        void flush_local_inline() noexcept {
            if (pending_advance > 0) [[unlikely]] {
                io_uring_buf_ring_advance(buf_ring, pending_advance);
                pending_advance = 0;
            }
        }

        void flush_before_wait_inline() noexcept {
            const uint32_t rh = remote_head.load(std::memory_order_relaxed);
            if (rh != kRemoteEnd && rh != kRemoteClosed) [[unlikely]] {
                drain_remote();
            }
            if (pending_advance > 0) [[unlikely]] {
                io_uring_buf_ring_advance(buf_ring, pending_advance);
                pending_advance = 0;
            }
        }
    };

    struct FdEntry {
        void*    user_data = nullptr;
        uint32_t generation = 1;
        uint32_t slot_gen[2] = {1, 1};       // 0 = Read, 1 = Write
        uint32_t active_slot[2] = {kNoSlot, kNoSlot};
        uint8_t  flags = 0;                  // bit0 = HasUserData
    };

    static constexpr uint8_t kFdFlagHasUserData = 1u << 0;

    // UringReqSlot::state_bits 位定义（单字节位掩码替代分散 bool）
    static constexpr uint8_t kSlotInUse           = 1u << 0;
    static constexpr uint8_t kSlotPersistent      = 1u << 1;
    static constexpr uint8_t kSlotCancelled       = 1u << 2;
    static constexpr uint8_t kSlotBorrowedDma     = 1u << 3;
    static constexpr uint8_t kSlotNotifyExpected  = 1u << 4;
    static constexpr uint8_t kSlotNotifyReceived  = 1u << 5;
    static constexpr uint8_t kSlotResultCompleted = 1u << 6;

    /// CQE 分发热字段紧凑聚合在前 64B 内
    struct UringReqSlot {
        // ---- 热区（64B） ----
        void*            user_data = nullptr;
        FdEntry*         fd_entry = nullptr;
        int              fd = -1;
        uint32_t         fd_gen = 0;
        uint32_t         slot_gen = 0;
        uint32_t         slot_id = 0;
        uint32_t         generation = 1;
        uint32_t         flags = 0;
        PollOp           op = PollOp::kNone;
        uint8_t          fd_slot = 0;        // 0 = Read, 1 = Write
        uint8_t          state_bits = 0;
        uint8_t          watch_mask = 0;     // kWatch 原请求方向掩码
        UringReqSlot*    next_free = nullptr;
        io_uring_sqe*    sqe_ptr = nullptr;

        // ---- 冷区（提交期 / SEND_ZC / 单次带地址 Accept / UDP 模板 / Staged Send） ----
        uint64_t         submit_epoch = 0;
        int32_t          result_value = 0;
        uint32_t         result_flags = 0;
        sockaddr*        out_addr = nullptr;
        socklen_t*       out_addr_len = nullptr;
        sockaddr_storage addr_storage{};
        socklen_t        addr_len = 0;
        msghdr           msg_hdr{};
        uint8_t*         staged_buf = nullptr;
        uint32_t         staged_cap = 0;

        bool has_state(uint8_t bit) const noexcept { return (state_bits & bit) != 0; }
        void set_state(uint8_t bit) noexcept { state_bits = static_cast<uint8_t>(state_bits | bit); }
        void clear_state(uint8_t bit) noexcept { state_bits = static_cast<uint8_t>(state_bits & ~bit); }

        ~UringReqSlot() noexcept {
            delete[] staged_buf;
        }
    };
    static_assert(offsetof(UringReqSlot, submit_epoch) == 64, "UringReqSlot hot region must stay 64B");

    struct SlotBlock {
        static constexpr size_t kBlockSize = 64;
        SlotBlock*   next = nullptr;
        UringReqSlot slots[kBlockSize]{};
    };

    static constexpr bool is_owner_detached(const FdEntry& entry) noexcept {
        return (entry.flags & kFdFlagHasUserData) != 0 && entry.user_data == nullptr;
    }

    PollError record_error(PollError err) noexcept {
        if (!err.ok()) {
            m_last_error.store(PollErrorFactory::pack(err), std::memory_order_release);
        }
        return err;
    }

    FdEntry* find_fd_entry(int fd) const noexcept { return m_fd_table.find(fd); }
    FdEntry* ensure_fd_entry(int fd) noexcept { return m_fd_table.ensure(fd); }
    void bind_fd_owner(FdEntry* entry, void* user_data) noexcept;

    void init_inline_slots() noexcept;
    bool grow_req_slots() noexcept;
    UringReqSlot* slot_by_id(uint32_t id) noexcept {
        if (id >= m_slot_count) {
            return nullptr;
        }
        return m_slot_table != nullptr ? m_slot_table[id]
                                       : (id < kInlineSlotCount ? &m_inline_slots[id] : nullptr);
    }
    bool has_active_borrowed_slot(const FdEntry& entry, uint8_t fd_slot) noexcept {
        const uint32_t id = entry.active_slot[fd_slot];
        if (id == kNoSlot) {
            return false;
        }
        UringReqSlot* prev = slot_by_id(id);
        return prev != nullptr && prev->has_state(kSlotInUse) && !prev->has_state(kSlotCancelled) &&
               (prev->has_state(kSlotBorrowedDma) || prev->has_state(kSlotNotifyExpected));
    }
    UringReqSlot* acquire_req_slot(int fd, uint8_t fd_slot, FdEntry* entry,
                                   PollOp op, uint32_t flags, void* user_data) noexcept;
    PollError prepare_sqe_submission(int fd, uint8_t fd_slot, PollOp op, uint32_t flags,
                                     void* user_data, bool raw_sqe,
                                     FdEntry*& out_entry, UringReqSlot*& out_slot,
                                     io_uring_sqe*& out_sqe) noexcept;
    void commit_sqe_submission(FdEntry* entry, uint8_t fd_slot, UringReqSlot* slot,
                               io_uring_sqe* sqe, void* user_data, bool bump_slot_gen,
                               PollReqToken* out_token) noexcept;
    UringReqSlot* find_req_slot(PollReqToken token) noexcept;

    void recycle_req_slot_fast(UringReqSlot* s) noexcept {
        if (s->fd_entry != nullptr && s->fd_entry->active_slot[s->fd_slot] == s->slot_id) {
            s->fd_entry->active_slot[s->fd_slot] = kNoSlot;
        }
        s->state_bits = 0;
        s->watch_mask = 0;
        s->fd = -1;
        s->fd_entry = nullptr;
        s->user_data = nullptr;
        s->sqe_ptr = nullptr;
        s->op = PollOp::kNone;
        s->generation = (s->generation == UINT32_MAX) ? 1u : (s->generation + 1u);
        s->next_free = m_free_slots;
        m_free_slots = s;
    }

    void recycle_req_slot(UringReqSlot* slot) noexcept;

    io_uring_sqe* acquire_sqe() noexcept;
    int submit_ring_internal() noexcept;
    int wait_for_cqe(__kernel_timespec* timeout, io_uring_cqe** out_cqe) noexcept;
    bool pop_next_cqe(io_uring_cqe& out_cqe) noexcept;

    void ensure_wake_read_armed() noexcept;
    void flush_buffer_pools() noexcept;
    PollError ensure_recvfrom_pool() noexcept;

    int try_init_ring(unsigned queue_depth, unsigned flags,
                      bool sqpoll, uint32_t sqpoll_idle_ms, int32_t sqpoll_cpu) noexcept;

    void flush_buffer_pools_before_wait() noexcept {
        if (m_recv_pool != nullptr) [[likely]] {
            m_recv_pool->flush_before_wait_inline();
        }
        if (m_recvfrom_pool != nullptr) [[unlikely]] {
            m_recvfrom_pool->flush_before_wait_inline();
        }
    }

    void flush_local_buffer_pools_after_harvest() noexcept {
        if (m_recv_pool != nullptr) [[likely]] {
            m_recv_pool->flush_local_inline();
        }
        if (m_recvfrom_pool != nullptr) [[unlikely]] {
            m_recvfrom_pool->flush_local_inline();
        }
    }

    bool has_unflushed_sqes() const noexcept {
        return m_ring.sq.sqe_tail != m_ring.sq.sqe_head;
    }

    bool sq_need_wakeup() const noexcept {
#ifdef IORING_SQ_NEED_WAKEUP
        return m_ring.sq.kflags != nullptr &&
               (std::atomic_ref<unsigned>(*m_ring.sq.kflags).load(std::memory_order_acquire) &
                IORING_SQ_NEED_WAKEUP) != 0;
#else
        return false;
#endif
    }

    bool sq_has_taskrun() const noexcept {
#ifdef IORING_SQ_TASKRUN
        return m_ring.sq.kflags != nullptr &&
               (std::atomic_ref<unsigned>(*m_ring.sq.kflags).load(std::memory_order_acquire) &
                IORING_SQ_TASKRUN) != 0;
#else
        return false;
#endif
    }

    bool wait_for_events_inline(uint64_t timeout_ns, PollWaitResult& result) noexcept {
        if (timeout_ns == 0) {
            if (m_sqpoll_enabled) [[unlikely]] {
                if (has_unflushed_sqes() || sq_need_wakeup()) {
                    const int ret = submit_ring_internal();
                    if (ret < 0 && ret != -EINTR && ret != -EBUSY) [[unlikely]] {
                        result.error = record_error(PollErrorFactory::from_uring_res(ret, PollOp::kPoll));
                        return false;
                    }
                }
                return io_uring_cq_ready(&m_ring) > 0;
            }
            const bool has_sq = has_unflushed_sqes();
            const bool has_taskrun = sq_has_taskrun();
            if (!has_sq && !has_taskrun) {
                return io_uring_cq_ready(&m_ring) > 0;
            }
            const int ret = submit_ring_internal();
            if (ret < 0 && ret != -EINTR && ret != -EBUSY) [[unlikely]] {
                result.error = record_error(PollErrorFactory::from_uring_res(ret, PollOp::kPoll));
                return false;
            }
            return true;
        }

        // 可选阻塞前短自旋（kBusySpin / kSqPollBusySpin）
        uint64_t remaining_ns = timeout_ns;
        if (m_busy_spin_ns > 0) [[unlikely]] {
            if (has_unflushed_sqes() || (m_sqpoll_enabled && sq_need_wakeup())) {
                const int ret = submit_ring_internal();
                if (ret < 0 && ret != -EINTR && ret != -EBUSY) [[unlikely]] {
                    result.error = record_error(PollErrorFactory::from_uring_res(ret, PollOp::kPoll));
                    return false;
                }
            }
            if (io_uring_cq_ready(&m_ring) > 0) {
                return true;
            }
            if (m_sqpoll_enabled || !sq_has_taskrun()) {
                const uint64_t spin_budget =
                    (remaining_ns == kPollWaitInfinite || m_busy_spin_ns < remaining_ns)
                        ? static_cast<uint64_t>(m_busy_spin_ns)
                        : remaining_ns;
                const uint64_t start_ns = detail::monotonic_ns();
                const uint64_t deadline = start_ns + spin_budget;
                bool taskrun_ready = false;
                for (;;) {
                    for (int k = 0; k < 16; ++k) {
                        if (io_uring_cq_ready(&m_ring) > 0) {
                            return true;
                        }
                        if (!m_sqpoll_enabled && sq_has_taskrun()) {
                            taskrun_ready = true;
                            break;
                        }
                        detail::cpu_relax();
                    }
                    if (taskrun_ready) {
                        break;
                    }
                    const uint64_t now = detail::monotonic_ns();
                    if (now >= deadline) {
                        if (remaining_ns != kPollWaitInfinite) {
                            const uint64_t elapsed = now - start_ns;
                            if (elapsed >= remaining_ns) {
                                return false;
                            }
                            remaining_ns -= elapsed;
                        }
                        break;
                    }
                }
            }
        }

        // 无限阻塞等待快路径
        if (remaining_ns == kPollWaitInfinite) {
            io_uring_cqe* cqe_ptr = nullptr;
            int ret = 0;
            if (!has_unflushed_sqes() && (!m_sqpoll_enabled || !sq_need_wakeup())) [[likely]] {
                ret = io_uring_wait_cqe(&m_ring, &cqe_ptr);
            } else {
                ++m_submit_epoch;
                ret = io_uring_submit_and_wait(&m_ring, 1);
                if (ret == -EBUSY) [[unlikely]] {
                    ret = io_uring_wait_cqe(&m_ring, &cqe_ptr);
                }
            }
            if (ret < 0) [[unlikely]] {
                if (ret == -EINTR || ret == -ETIME) {
                    return false;
                }
                result.error = record_error(PollErrorFactory::from_uring_res(ret, PollOp::kPoll));
                return false;
            }
            return true;
        }

        // 有限超时等待：若已有待收割 CQE 且无未提交 SQE 直接零 syscall 返回
        if (!has_unflushed_sqes() && io_uring_cq_ready(&m_ring) > 0) {
            return true;
        }

#if POLLER_URING_HAS_REG_WAIT
        if (m_reg_wait_enabled) [[likely]] {
            m_reg_wait->ts.tv_sec = static_cast<__kernel_time64_t>(remaining_ns / 1'000'000'000ULL);
            m_reg_wait->ts.tv_nsec = static_cast<long long>(remaining_ns % 1'000'000'000ULL);
            m_reg_wait->min_wait_usec = 0;
            m_reg_wait->flags = IORING_REG_WAIT_TS;
            std::atomic_signal_fence(std::memory_order_release);

            unsigned to_submit = 0;
            if (has_unflushed_sqes() || (m_sqpoll_enabled && sq_need_wakeup())) {
                if (!m_sqpoll_enabled && (m_ring.flags & IORING_SETUP_NO_SQARRAY) != 0) [[likely]] {
                    ++m_submit_epoch;
                    const unsigned tail = m_ring.sq.sqe_tail;
                    if (m_ring.sq.sqe_head != tail) {
                        m_ring.sq.sqe_head = tail;
                        std::atomic_ref<unsigned>(*m_ring.sq.ktail).store(tail, std::memory_order_release);
                    }
                    to_submit = tail - std::atomic_ref<unsigned>(*m_ring.sq.khead).load(std::memory_order_acquire);
                } else {
                    const int sret = submit_ring_internal();
                    if (sret < 0 && sret != -EINTR && sret != -EBUSY) [[unlikely]] {
                        result.error = record_error(PollErrorFactory::from_uring_res(sret, PollOp::kPoll));
                        return false;
                    }
                    if (io_uring_cq_ready(&m_ring) > 0) {
                        return true;
                    }
                }
            }

            // 直接调用 io_uring_enter2 + IORING_ENTER_EXT_ARG_REG（偏移 0），绕过上游
            // liburing 2.14 io_uring_submit_and_wait_reg 在超时无 CQE 时把偏移当指针解引用的缺陷
            const bool use_reg_fd = m_ring_fd_registered && m_ring.enter_ring_fd >= 0;
            const unsigned enter_fd =
                static_cast<unsigned>(use_reg_fd ? m_ring.enter_ring_fd : m_ring.ring_fd);
            const unsigned enter_flags =
                IORING_ENTER_GETEVENTS | IORING_ENTER_EXT_ARG | IORING_ENTER_EXT_ARG_REG |
                (use_reg_fd ? IORING_ENTER_REGISTERED_RING : 0u);
            const int ret = io_uring_enter2(enter_fd, to_submit, 1u, enter_flags,
                                            nullptr, sizeof(io_uring_reg_wait));
            if (io_uring_cq_ready(&m_ring) > 0) [[likely]] {
                return true;
            }
            if (ret >= 0 || ret == -EINTR || ret == -ETIME) [[likely]] {
                return false;
            }
            if (ret == -EINVAL || ret == -EOPNOTSUPP || ret == -ENOSYS) [[unlikely]] {
                m_reg_wait_enabled = false;
                m_capabilities &= ~kCapRegisteredWait;
                if (to_submit > 0) {
                    (void)io_uring_submit(&m_ring);
                }
            } else {
                result.error = record_error(PollErrorFactory::from_uring_res(ret, PollOp::kPoll));
                return false;
            }
        }
#endif

        __kernel_timespec ts{};
        ts.tv_sec = static_cast<__kernel_time64_t>(remaining_ns / 1'000'000'000ULL);
        ts.tv_nsec = static_cast<long long>(remaining_ns % 1'000'000'000ULL);
        io_uring_cqe* cqe_ptr = nullptr;
        const int ret = wait_for_cqe(&ts, &cqe_ptr);
        if (ret < 0) [[unlikely]] {
            if (ret == -EINTR || ret == -ETIME) {
                return false;
            }
            result.error = record_error(PollErrorFactory::from_uring_res(ret, PollOp::kPoll));
            return false;
        }
        return true;
    }

    PollError cancel_slot_internal(UringReqSlot* slot) noexcept;
    PollError drain_borrowed_dma_slot(UringReqSlot* slot) noexcept;
    bool process_cqe_to_event(const io_uring_cqe& raw_cqe, PollEvent& out) noexcept;

    template <typename Visitor>
    void dispatch_cqe_inline(const io_uring_cqe& cqe, Visitor&& on_event,
                             PollWaitResult& result) noexcept {
        const uintptr_t raw = static_cast<uintptr_t>(cqe.user_data);
        if (raw == 0) [[unlikely]] {
            return;
        }
        if (raw == kWakeUserData) [[unlikely]] {
            m_wake_read_armed = false;
            m_wake.clear_pending();
            if (cqe.res >= 0) {
                result.wait_flags |= kPollWaitWokeUp;
            } else if (cqe.res != -EAGAIN && cqe.res != -EINTR && cqe.res != -ECANCELED) {
                result.error = record_error(PollErrorFactory::from_uring_res(cqe.res, PollOp::kWakeup));
            }
            return;
        }

        // 内联三条高频干净完成快路径：零跨 TU 调用、零间接函数指针、支持 PollEvent 全 SROA
        auto* slot = reinterpret_cast<UringReqSlot*>(raw);
        constexpr uint8_t kFastStateMask =
            kSlotInUse | kSlotCancelled | kSlotNotifyExpected;
        if ((slot->state_bits & kFastStateMask) == kSlotInUse &&
            (cqe.flags & IORING_CQE_F_NOTIF) == 0 &&
            cqe.res >= 0) [[likely]] {
            const FdEntry* fe = slot->fd_entry;
            const bool fresh = (fe == nullptr) ||
                               (!is_owner_detached(*fe) &&
                                fe->generation == slot->fd_gen &&
                                fe->slot_gen[slot->fd_slot] == slot->slot_gen);
            if (fresh) [[likely]] {
                const PollOp op = slot->op;
                // 快路径 1：持久 multishot kRecv + provided buffer
                if (op == PollOp::kRecv &&
                    (slot->state_bits & kSlotPersistent) != 0 &&
                    (cqe.flags & (IORING_CQE_F_MORE | IORING_CQE_F_BUFFER)) ==
                        (IORING_CQE_F_MORE | IORING_CQE_F_BUFFER) &&
                    cqe.res > 0 &&
                    m_recv_pool != nullptr) [[likely]] {
                    const uint16_t bid = static_cast<uint16_t>(cqe.flags >> IORING_CQE_BUFFER_SHIFT);
                    PollEvent out{};
                    out.user_data = slot->user_data;
                    out.buffer = m_recv_pool->data(bid);
                    out.value = cqe.res;
                    out.fd = slot->fd;
                    out.buf_token = detail::encode_buf_token(kRecvBufGroup, bid);
                    out.error_code = PollErrorCode::kOk;
                    out.op = PollOp::kRecv;
                    out.mask = kPollNone;
                    out.flags = static_cast<uint8_t>(kEventMore | kEventHasBuffer);
                    on_event(out);
                    ++result.count;
                    return;
                }
                // 快路径 2：kWatch 就绪事件（按原请求方向路由，保留错误/挂断）
                if (op == PollOp::kWatch) {
                    PollEvent out{};
                    out.user_data = slot->user_data;
                    out.fd = slot->fd;
                    out.error_code = PollErrorCode::kOk;
                    out.op = PollOp::kWatch;
                    out.mask = linux_poll_to_mask_inline(cqe.res, slot->watch_mask);
                    if ((slot->state_bits & kSlotPersistent) != 0 &&
                        (cqe.flags & IORING_CQE_F_MORE) != 0) {
                        out.flags = kEventMore;
                    } else {
                        recycle_req_slot_fast(slot);
                    }
                    on_event(out);
                    ++result.count;
                    return;
                }
                // 快路径 3：一次性无缓冲常规完成（send / connect / file io / 无地址单次 accept）
                if ((slot->state_bits & kSlotPersistent) == 0 &&
                    (cqe.flags & IORING_CQE_F_BUFFER) == 0 &&
                    op != PollOp::kRecvFrom &&
                    (op != PollOp::kAccept || slot->out_addr == nullptr)) {
                    PollEvent out{};
                    out.user_data = slot->user_data;
                    out.value = cqe.res;
                    out.fd = slot->fd;
                    out.error_code = PollErrorCode::kOk;
                    out.op = op;
                    recycle_req_slot_fast(slot);
                    on_event(out);
                    ++result.count;
                    return;
                }
            }
        }

        PollEvent slow_ev{};
        if (process_cqe_to_event(cqe, slow_ev)) {
            on_event(slow_ev);
            ++result.count;
        }
    }

    // ================= 跨线程热原子区（独占缓存行防伪共享） =================
    WakeSignalState m_wake{};
    alignas(kPollerCacheLineSize) std::atomic<uint64_t> m_last_error{0};

    // ================= Owner 线程独占热字段区 =================
    alignas(kPollerCacheLineSize) io_uring m_ring{};
    uint64_t m_submit_epoch = 1;
    uint32_t m_capabilities = kStaticCaps;
    uint32_t m_busy_spin_ns = 0;
    int32_t  m_sqpoll_cpu = -1;
    int      m_event_fd = -1;
    uint64_t m_eventfd_buf = 0;
    bool     m_ring_initialized = false;
    bool     m_ring_fd_registered = false;
    bool     m_wake_read_armed = false;
    bool     m_sqpoll_enabled = false;
    bool     m_reg_wait_enabled = false;
    bool     m_send_zc_supported = false;
    bool     m_recvmsg_multishot_supported = false;
    bool     m_recvmsg_multishot_confirmed = false;
#if POLLER_URING_HAS_REG_WAIT
    io_uring_reg_wait* m_reg_wait = nullptr;
#endif
    PollerConfig m_config{};

    UringBufPool* m_recv_pool = nullptr;
    UringBufPool* m_recvfrom_pool = nullptr;

    detail::FdChunkTable<FdEntry> m_fd_table{};

    // 单线程非原子请求句柄 Slab 池（16 个内联槽位 + 64 槽位扩展块）
    UringReqSlot   m_inline_slots[kInlineSlotCount]{};
    SlotBlock*     m_slot_blocks = nullptr;
    UringReqSlot** m_slot_table = nullptr;
    uint32_t       m_slot_count = 0;
    uint32_t       m_slot_cap = 0;
    UringReqSlot*  m_free_slots = nullptr;

    detail::Pow2RingQueue<io_uring_cqe> m_deferred_cqes{};
};

static_assert(CompletionPollerConcept<IoUringPoller>,
              "IoUringPoller must satisfy CompletionPollerConcept");

}  // namespace galay::poller

#endif  // POLLER_HAS_URING
#endif  // GALAY_POLLER_URING_POLLER_H
