#ifndef GALAY_POLLER_DEFS_H
#define GALAY_POLLER_DEFS_H

#include "poller_error.h"

#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <new>
#include <sys/socket.h>
#include <type_traits>
#include <vector>

// ================= 100% 独立平台与能力探测（零外部框架宏耦合） =================
#if defined(__linux__)
    #if !defined(POLLER_DISABLE_URING) && __has_include(<liburing.h>)
        #define POLLER_HAS_URING 1
    #else
        #define POLLER_HAS_URING 0
    #endif
    #if !defined(POLLER_DISABLE_EPOLL) && __has_include(<sys/epoll.h>)
        #define POLLER_HAS_EPOLL 1
    #else
        #define POLLER_HAS_EPOLL 0
    #endif
    #define POLLER_HAS_KQUEUE 0
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    #define POLLER_HAS_URING  0
    #define POLLER_HAS_EPOLL  0
    #if !defined(POLLER_DISABLE_KQUEUE) && __has_include(<sys/event.h>)
        #define POLLER_HAS_KQUEUE 1
    #else
        #define POLLER_HAS_KQUEUE 0
    #endif
#else
    #define POLLER_HAS_URING  0
    #define POLLER_HAS_EPOLL  0
    #define POLLER_HAS_KQUEUE 0
#endif

namespace galay::poller {

/// 跨架构伪共享隔离缓存行尺寸（Apple Silicon / AArch64 128B，x86-64/其他 64B）
#if defined(__aarch64__) || defined(_M_ARM64)
inline constexpr size_t kPollerCacheLineSize = 128;
#else
inline constexpr size_t kPollerCacheLineSize = 64;
#endif

/// 无限等待超时哨兵值
inline constexpr uint64_t kPollWaitInfinite = UINT64_MAX;

/// 单次读写系统调用字节上限（Linux rw_verify_area MAX_RW_COUNT，防 int32 截断）
inline constexpr size_t kPollMaxRwCount = 0x7ffff000u;

/// 就绪事件掩码（Readiness 位掩码）
enum PollMask : uint8_t {
    kPollNone   = 0,
    kPollRead   = 1u << 0,  ///< 可读 / 新连接到达 / 对端半关闭
    kPollWrite  = 1u << 1,  ///< 可写 / 非阻塞 connect 就绪
    kPollError  = 1u << 2,  ///< 错误 (EPOLLERR / EV_ERROR)
    kPollHangup = 1u << 3,  ///< 挂断 / EOF (EPOLLHUP / EPOLLRDHUP / EV_EOF)
    kPollVnode  = 1u << 4,  ///< 文件节点事件 (EVFILT_VNODE)
};

/// 监听与提交行为标志
enum PollFlags : uint32_t {
    kPollFlagNone      = 0,
    kPollEdge          = 1u << 0,  ///< 边沿触发 (EPOLLET / EV_CLEAR)
    kPollOneShot       = 1u << 1,  ///< 单次触发后自动失效 (EPOLLONESHOT / EV_ONESHOT / 单次 POLL_ADD)
    kPollMultishot     = 1u << 2,  ///< 持久多发 (multishot accept / recv / recvfrom / poll_multishot)
    kPollSendZeroCopy  = 1u << 3,  ///< 允许零拷贝发送 (SEND_ZC)，完成事件返回前调用方保证源缓冲有效
    kPollSendOwnedCopy = 1u << 4,  ///< 由 Poller 内部拷贝短报文暂存（提交返回后调用方可立即释放/覆写源缓冲）
    kPollRecvPollFirst = 1u << 5,  ///< 先等可读再取内部 provided buffer (IORING_RECVSEND_POLL_FIRST)
    kPollRearm         = 1u << 6,  ///< 即使掩码未变也强制重提内核重探就绪态（如双工 UDP 主动轮换）
    kPollImmediate     = 1u << 7,  ///< 绕过延迟变更队列立即执行系统调用并同步返回结果
    kPollProvidedBuf   = 1u << 8,  ///< 从内部缓冲池分配接收缓冲
};

/// 文件监控事件位（供原生 EVFILT_VNODE 使用）
enum PollVnodeMask : uint32_t {
    kVnodeNone       = 0,
    kVnodeModify     = 1u << 0,
    kVnodeCreate     = 1u << 1,
    kVnodeDelete     = 1u << 2,
    kVnodeMoveFrom   = 1u << 3,
    kVnodeMoveTo     = 1u << 4,
    kVnodeDeleteSelf = 1u << 5,
    kVnodeMoveSelf   = 1u << 6,
    kVnodeAttrib     = 1u << 7,
};

/// 完成事件附加标志
enum PollEventFlags : uint8_t {
    kEventFlagNone        = 0,
    kEventMore            = 1u << 0,  ///< Multishot 请求仍存活，后续将继续产出事件
    kEventHasBuffer       = 1u << 1,  ///< buffer 指向内部缓冲池内存，用完须调用 release_buffer(buf_token)
    kEventBufferExhausted = 1u << 2,  ///< 内部缓冲池耗尽 (-ENOBUFS)，multishot 已终止
    kEventCancelled       = 1u << 3,  ///< 请求因取消而终止 (-ECANCELED)
};

/// 后端静态/运行期能力位
enum PollerCapBits : uint32_t {
    kCapReadiness          = 1u << 0,  ///< 支持 watch/unwatch 就绪模型
    kCapNativeCompletion   = 1u << 1,  ///< 内核原生异步完成 (io_uring SQE/CQE)
    kCapMultishotAccept    = 1u << 2,  ///< 内核原生 multishot accept
    kCapProvidedBufferRing = 1u << 3,  ///< 内核原生 provided buffer ring
    kCapMultishotRecvMsg   = 1u << 4,  ///< 内核原生 UDP multishot recvmsg
    kCapSendZeroCopy       = 1u << 5,  ///< 内核原生 SEND_ZC + 自动 NOTIF 合并
    kCapNativeAsyncFileIo  = 1u << 6,  ///< 真正不阻塞调用线程的异步文件 DMA 读写
    kCapSqPoll             = 1u << 7,  ///< io_uring SQPOLL 内核轮询线程已激活
    kCapRegisteredWait     = 1u << 8,  ///< io_uring registered wait 零拷贝定时等待已激活
};

/// 轮询等待与内核提交模式
enum class PollWaitMode : uint8_t {
    kDefault = 0,       ///< 默认模式：正常阻塞，io_uring 自动启用 DEFER_TASKRUN + registered wait（零额外 CPU）
    kBusySpin,          ///< 混合模式：阻塞前执行用户态短自旋（busy_spin_ns），三后端通用
    kSqPoll,            ///< io_uring SQPOLL 内核轮询线程模式（与 DEFER_TASKRUN 互斥；非 io_uring 返回 kUnsupported）
    kSqPollBusySpin,    ///< io_uring SQPOLL + 阻塞前用户态短自旋（独核极限低延迟，热路径零 io_uring_enter）
};

/// 默认阻塞前用户态短自旋预算（50µs，仅 kBusySpin / kSqPollBusySpin 且 busy_spin_ns==0 时生效）
inline constexpr uint32_t kDefaultBusySpinNs = 50'000u;

/// 统一初始化配置（默认值对齐线上已验证基线）
struct PollerConfig {
    uint32_t              max_events         = 1024;   ///< epoll/kqueue 单批事件数组容量
    uint32_t              queue_depth        = 4096;   ///< io_uring SQ 深度（自动保底 >= 2，epoll/kqueue 忽略）
    uint16_t              recv_buf_count     = 1024;   ///< io_uring 流式接收缓冲池块数（0 表示禁用缓冲池）
    uint32_t              recv_buf_size      = 4096;   ///< io_uring 流式接收缓冲池单块字节数
    uint16_t              recvfrom_buf_count = 256;    ///< io_uring UDP multishot 缓冲池块数（按需惰性初始化）
    uint32_t              recvfrom_buf_size  = 65792;  ///< io_uring UDP multishot 单块字节数（覆盖 64KB 报文 + 头）
    uint32_t              send_zc_threshold  = 4096;   ///< SEND_ZC 启用阈值
    uint16_t              staged_send_limit  = 2048;   ///< kPollSendOwnedCopy 最大内联拷贝阈值
    uint16_t              batch_threshold    = 32;     ///< epoll/kqueue 延迟变更队列自动刷出阈值
    PollWaitMode          wait_mode          = PollWaitMode::kDefault; ///< 等待与提交模式（默认零额外 CPU）
    uint32_t              busy_spin_ns       = kDefaultBusySpinNs;     ///< kBusySpin* 短自旋预算（纳秒）
    uint32_t              sqpoll_idle_ms     = 1000;   ///< kSqPoll* 内核轮询线程空闲休眠阈值（毫秒）
    std::vector<unsigned> sqpoll_cpus{};               ///< kSqPoll* 候选绑核列表（空=不绑核；同型移动接收 CPU::*）
};

namespace detail {

inline constexpr uint32_t kBufTokenValidBit  = 1u << 31;
inline constexpr uint32_t kBufTokenPoolShift = 16u;
inline constexpr uint32_t kBufTokenBidMask   = 0xFFFFu;

inline constexpr size_t clamp_rw_len(size_t len) noexcept {
    return len > kPollMaxRwCount ? kPollMaxRwCount : len;
}

inline constexpr uint32_t encode_buf_token(uint16_t bgid, uint16_t bid) noexcept {
    return kBufTokenValidBit | (static_cast<uint32_t>(bgid) << kBufTokenPoolShift) |
           static_cast<uint32_t>(bid);
}

inline constexpr bool decode_buf_token(uint32_t token, uint16_t& bgid, uint16_t& bid) noexcept {
    if ((token & kBufTokenValidBit) == 0) {
        return false;
    }
    bgid = static_cast<uint16_t>((token >> kBufTokenPoolShift) & 0x7FFFu);
    bid = static_cast<uint16_t>(token & kBufTokenBidMask);
    return true;
}

inline void cpu_relax() noexcept {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(_M_ARM64)
    asm volatile("yield" ::: "memory");
#endif
}

inline uint64_t monotonic_ns() noexcept {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
           static_cast<uint64_t>(ts.tv_nsec);
}

inline constexpr bool wait_mode_uses_spin(PollWaitMode mode) noexcept {
    return mode == PollWaitMode::kBusySpin || mode == PollWaitMode::kSqPollBusySpin;
}

inline constexpr bool wait_mode_uses_sqpoll(PollWaitMode mode) noexcept {
    return mode == PollWaitMode::kSqPoll || mode == PollWaitMode::kSqPollBusySpin;
}

inline constexpr uint32_t resolve_busy_spin_ns(PollWaitMode mode, uint32_t configured_ns) noexcept {
    if (!wait_mode_uses_spin(mode)) {
        return 0;
    }
    return configured_ns > 0 ? configured_ns : kDefaultBusySpinNs;
}

inline void copy_config_scalars(PollerConfig& dst, const PollerConfig& src) noexcept {
    dst.max_events         = src.max_events;
    dst.queue_depth        = src.queue_depth;
    dst.recv_buf_count     = src.recv_buf_count;
    dst.recv_buf_size      = src.recv_buf_size;
    dst.recvfrom_buf_count = src.recvfrom_buf_count;
    dst.recvfrom_buf_size  = src.recvfrom_buf_size;
    dst.send_zc_threshold  = src.send_zc_threshold;
    dst.staged_send_limit  = src.staged_send_limit;
    dst.batch_threshold    = src.batch_threshold;
    dst.wait_mode          = src.wait_mode;
    dst.busy_spin_ns       = src.busy_spin_ns;
    dst.sqpoll_idle_ms     = src.sqpoll_idle_ms;
    dst.sqpoll_cpus.clear();
}

/// 三后端共用的 256-fd 分块指针表（按需 std::nothrow 扩容，稳态 O(1) 零哈希查找）
template <typename Entry, size_t ChunkShift = 8>
struct FdChunkTable {
    static constexpr size_t kChunkSize = size_t{1} << ChunkShift;
    static constexpr size_t kChunkMask = kChunkSize - 1;

    struct Chunk {
        Entry entries[kChunkSize]{};
    };

    Chunk** chunks = nullptr;
    size_t  count  = 0;
    size_t  cap    = 0;

    FdChunkTable() noexcept = default;
    ~FdChunkTable() noexcept { clear(); }
    FdChunkTable(const FdChunkTable&) = delete;
    FdChunkTable& operator=(const FdChunkTable&) = delete;
    FdChunkTable(FdChunkTable&&) = delete;
    FdChunkTable& operator=(FdChunkTable&&) = delete;

    Entry* find(int fd) const noexcept {
        if (fd < 0) [[unlikely]] {
            return nullptr;
        }
        const size_t idx = static_cast<size_t>(fd) >> ChunkShift;
        if (idx >= count || chunks[idx] == nullptr) [[unlikely]] {
            return nullptr;
        }
        return &chunks[idx]->entries[static_cast<size_t>(fd) & kChunkMask];
    }

    Entry* ensure(int fd) noexcept {
        if (fd < 0) [[unlikely]] {
            return nullptr;
        }
        const size_t idx = static_cast<size_t>(fd) >> ChunkShift;
        if (idx >= cap) [[unlikely]] {
            size_t new_cap = cap == 0 ? 4 : cap;
            while (new_cap <= idx) {
                new_cap *= 2;
            }
            auto** next = new (std::nothrow) Chunk*[new_cap];
            if (next == nullptr) {
                return nullptr;
            }
            if (chunks != nullptr) {
                std::memcpy(next, chunks, count * sizeof(Chunk*));
                delete[] chunks;
            }
            for (size_t i = count; i < new_cap; ++i) {
                next[i] = nullptr;
            }
            chunks = next;
            cap = new_cap;
        }
        if (idx >= count) {
            count = idx + 1;
        }
        if (chunks[idx] == nullptr) [[unlikely]] {
            chunks[idx] = new (std::nothrow) Chunk();
            if (chunks[idx] == nullptr) {
                return nullptr;
            }
        }
        return &chunks[idx]->entries[static_cast<size_t>(fd) & kChunkMask];
    }

    void clear() noexcept {
        if (chunks != nullptr) {
            for (size_t i = 0; i < count; ++i) {
                delete chunks[i];
            }
            delete[] chunks;
            chunks = nullptr;
            count = 0;
            cap = 0;
        }
    }

    template <typename Fn>
    void for_each(Fn&& fn) noexcept {
        for (size_t c = 0; c < count; ++c) {
            Chunk* ck = chunks[c];
            if (ck == nullptr) {
                continue;
            }
            for (size_t i = 0; i < kChunkSize; ++i) {
                fn(ck->entries[i]);
            }
        }
    }
};

/// 三后端共用的 2 的幂容量环形队列（供延迟注册错误事件与暂存 CQE 复用，稳态零堆分配）
template <typename T>
struct Pow2RingQueue {
    T*     data  = nullptr;
    size_t cap   = 0;
    size_t head  = 0;
    size_t count = 0;

    Pow2RingQueue() noexcept = default;
    ~Pow2RingQueue() noexcept { clear(); }
    Pow2RingQueue(const Pow2RingQueue&) = delete;
    Pow2RingQueue& operator=(const Pow2RingQueue&) = delete;
    Pow2RingQueue(Pow2RingQueue&&) = delete;
    Pow2RingQueue& operator=(Pow2RingQueue&&) = delete;

    bool empty() const noexcept { return count == 0; }

    bool reserve(size_t min_cap) noexcept {
        if (cap >= min_cap) {
            return true;
        }
        size_t new_cap = cap == 0 ? 64 : cap;
        while (new_cap < min_cap) {
            if (new_cap > (SIZE_MAX >> 1)) {
                return false;
            }
            new_cap <<= 1;
        }
        auto* next = new (std::nothrow) T[new_cap];
        if (next == nullptr) {
            return false;
        }
        for (size_t i = 0; i < count; ++i) {
            next[i] = data[(head + i) & (cap - 1)];
        }
        delete[] data;
        data = next;
        cap = new_cap;
        head = 0;
        return true;
    }

    bool push(const T& item) noexcept {
        if (count == cap && !reserve(cap == 0 ? 64 : cap * 2)) [[unlikely]] {
            return false;
        }
        const size_t tail = (head + count) & (cap - 1);
        data[tail] = item;
        ++count;
        return true;
    }

    T pop_front() noexcept {
        const T item = data[head];
        head = (head + 1) & (cap - 1);
        --count;
        return item;
    }

    void clear() noexcept {
        delete[] data;
        data = nullptr;
        cap = 0;
        head = 0;
        count = 0;
    }
};

}  // namespace detail

/// 请求句柄令牌（高 32 位 generation 防 ABA，低 32 位 slot_id 直接 O(1) 寻址）
struct PollReqToken {
    uint64_t id = 0;

    constexpr bool valid() const noexcept { return id != 0; }
    constexpr uint32_t slot_id() const noexcept { return static_cast<uint32_t>(id & 0xFFFFFFFFu); }
    constexpr uint32_t generation() const noexcept { return static_cast<uint32_t>(id >> 32); }

    static constexpr PollReqToken make(uint32_t slot, uint32_t gen) noexcept {
        return PollReqToken{(static_cast<uint64_t>(gen) << 32) | static_cast<uint64_t>(slot)};
    }

    constexpr bool operator==(const PollReqToken& other) const noexcept { return id == other.id; }
    constexpr bool operator!=(const PollReqToken& other) const noexcept { return id != other.id; }
};

/// 缓冲池跨生命周期安全引用（供上层队列在 Poller 关闭/析构后仍可安全归还残余块，零 shared_ptr）
struct PollBufPoolLease {
    void* control = nullptr;
    void (*retain_fn)(void*) noexcept = nullptr;
    void (*release_pool_fn)(void*) noexcept = nullptr;
    void (*recycle_buf_fn)(void*, uint32_t) noexcept = nullptr;

    constexpr bool valid() const noexcept {
        return control != nullptr && recycle_buf_fn != nullptr;
    }

    void retain() const noexcept {
        if (control != nullptr && retain_fn != nullptr) {
            retain_fn(control);
        }
    }

    void release_pool() noexcept {
        if (control != nullptr && release_pool_fn != nullptr) {
            release_pool_fn(control);
        }
        control = nullptr;
        retain_fn = nullptr;
        release_pool_fn = nullptr;
        recycle_buf_fn = nullptr;
    }

    void recycle_buffer(uint32_t buf_token) const noexcept {
        if (control != nullptr && recycle_buf_fn != nullptr) {
            recycle_buf_fn(control, buf_token);
        }
    }
};

/// UDP Multishot 数据报解析视图（从 PollEvent::buffer 解出来源地址与载荷，零拷贝）
struct PollDatagramView {
    const sockaddr* addr      = nullptr;
    socklen_t       addr_len  = 0;
    const uint8_t*  payload   = nullptr;
    size_t          length    = 0;
    bool            truncated = false;
};

/// 统一产出的事件（严格 32 字节，1 条 64B Cache Line 容纳 2 个事件）
struct alignas(32) PollEvent {
    void*          user_data  = nullptr;             ///< 调用方绑定的上下文指针 (8B)
    const uint8_t* buffer     = nullptr;             ///< kEventHasBuffer 时指向接收数据块 (8B)
    int32_t        value      = 0;                   ///< 成功时为字节数 / 新 fd / PollVnodeMask；失败时为 -sys_code (4B)
    int32_t        fd         = -1;                  ///< 关联文件描述符 (4B)
    uint32_t       buf_token  = 0;                   ///< 归还内部缓冲区的令牌 (4B)
    PollErrorCode  error_code = PollErrorCode::kOk;  ///< 语义错误码 (1B)
    PollOp         op         = PollOp::kWatch;      ///< 操作类型 (1B)
    uint8_t        mask       = kPollNone;           ///< 就绪位掩码 PollMask (1B)
    uint8_t        flags      = kEventFlagNone;      ///< PollEventFlags (1B)

    constexpr bool ok() const noexcept { return error_code == PollErrorCode::kOk; }

    constexpr PollError error() const noexcept {
        if (ok()) {
            return PollErrorFactory::ok();
        }
        return PollError{
            .code     = error_code,
            .op       = op,
            .flags    = flags,
            .sys_code = value < 0 ? -value : 0,
        };
    }
};
static_assert(sizeof(PollEvent) == 32, "PollEvent must stay 32 bytes");

/// 跨线程唤醒合并状态（独占缓存行，防止与 owner 热字段伪共享）
struct alignas(kPollerCacheLineSize) WakeSignalState {
    std::atomic<bool> wakeup_pending{false};

    bool try_acquire_wake() noexcept {
        return !wakeup_pending.exchange(true, std::memory_order_acq_rel);
    }

    void mark_pending() noexcept {
        wakeup_pending.store(true, std::memory_order_release);
    }

    void clear_pending() noexcept {
        wakeup_pending.store(false, std::memory_order_seq_cst);
    }
};

using PollEventVisitorArchetype = void (*)(const PollEvent&) noexcept;

/// 三后端统一就绪与生命周期基础契约（零虚函数、零模拟膨胀）
template <typename P>
concept PollerConcept = requires(
    P& p,
    const P& cp,
    const PollerConfig& cfg,
    int fd,
    uint8_t mask,
    uint32_t flags,
    void* user_data,
    uint64_t timeout_ns,
    PollEventVisitorArchetype visitor)
{
    { P::kStaticCaps } -> std::convertible_to<uint32_t>;
    { p.open(cfg) } noexcept -> std::same_as<PollError>;
    { p.close() } noexcept -> std::same_as<void>;
    { cp.is_open() } noexcept -> std::same_as<bool>;
    { cp.native_handle() } noexcept -> std::same_as<int>;
    { cp.wake_handle() } noexcept -> std::same_as<int>;
    { cp.capabilities() } noexcept -> std::same_as<uint32_t>;
    { cp.last_error() } noexcept -> std::same_as<PollError>;

    { p.notify() } noexcept -> std::same_as<PollError>;
    { p.force_notify() } noexcept -> std::same_as<PollError>;

    { p.watch(fd, mask, flags, user_data) } noexcept -> std::same_as<PollError>;
    { p.unwatch(fd, mask) } noexcept -> std::same_as<PollError>;
    { p.user_data_slot(fd) } noexcept -> std::same_as<void**>;

    { p.cancel(fd, mask) } noexcept -> std::same_as<PollError>;
    { p.close_fd(fd) } noexcept -> std::same_as<PollError>;
    { p.flush() } noexcept -> std::same_as<PollError>;
    { p.poll_each(timeout_ns, visitor) } noexcept -> std::same_as<PollWaitResult>;
};

/// 原生异步完成扩展契约（仅由支持内核原生 SQE/CQE 与缓冲环的后端如 IoUringPoller 满足）
template <typename P>
concept CompletionPollerConcept = PollerConcept<P> && requires(
    P& p,
    const P& cp,
    int fd,
    uint32_t flags,
    void* user_data,
    void* buf,
    const void* cbuf,
    size_t len,
    int64_t offset,
    int msg_flags,
    sockaddr* addr,
    const sockaddr* caddr,
    socklen_t addr_len,
    socklen_t* addr_len_ptr,
    PollReqToken token,
    PollReqToken* out_token,
    uint32_t buf_token,
    const PollEvent& ev,
    PollDatagramView* out_dgram)
{
    { p.submit_accept(fd, addr, addr_len_ptr, flags, user_data, out_token) } noexcept -> std::same_as<PollError>;
    { p.submit_connect(fd, caddr, addr_len, user_data, out_token) } noexcept -> std::same_as<PollError>;
    { p.submit_recv_multishot(fd, len, flags, user_data, out_token) } noexcept -> std::same_as<PollError>;
    { p.submit_send(fd, cbuf, len, msg_flags, flags, user_data, out_token) } noexcept -> std::same_as<PollError>;
    { p.submit_recvfrom_multishot(fd, user_data, out_token) } noexcept -> std::same_as<PollError>;
    { p.submit_file_read(fd, buf, len, offset, user_data, out_token) } noexcept -> std::same_as<PollError>;
    { p.submit_file_write(fd, cbuf, len, offset, user_data, out_token) } noexcept -> std::same_as<PollError>;

    { p.release_buffer(buf_token) } noexcept -> std::same_as<void>;
    { p.buffer_pool_lease(buf_token) } noexcept -> std::same_as<PollBufPoolLease>;
    { cp.decode_datagram(ev, out_dgram) } noexcept -> std::same_as<PollError>;
    { p.cancel_request(token) } noexcept -> std::same_as<PollError>;
};

}  // namespace galay::poller

#endif  // GALAY_POLLER_DEFS_H
