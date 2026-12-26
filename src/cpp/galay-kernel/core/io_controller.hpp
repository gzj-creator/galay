/**
 * @file io_controller.hpp
 * @brief IO 事件控制器与 io_uring SQE 状态管理
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 定义 IOController，追踪每个 fd 的 IO 状态（事件类型、awaitable 槽位、
 * sequence 所有权）。在 io_uring 模式下还管理 SQE 代追踪、multishot accept/recv 队列、
 * 以及 provided-buffer recv 数据块缓存。
 *
 * @note IOController 非线程安全；只能在所属调度器线程上访问。
 */

#ifndef GALAY_KERNEL_IOCONTROLLER_HPP
#define GALAY_KERNEL_IOCONTROLLER_HPP

#include "../common/defn.hpp"
#include "../common/error.h"
#include "../common/host.hpp"

#include <atomic>

#ifdef USE_IOURING
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <expected>
#include <memory>
#include <new>
#include <optional>
#include <sys/uio.h>
#include <utility>
#include <vector>
#endif

namespace galay::kernel
{

class Scheduler;
struct AcceptAwaitable;
struct RecvAwaitable;
struct SendAwaitable;
struct ConnectAwaitable;
struct RecvFromAwaitable;
struct SendToAwaitable;
struct FileReadAwaitable;
struct FileWriteAwaitable;
struct FileWatchAwaitable;
#ifdef USE_KQUEUE
struct KqueueVnodeWatchState;
#endif
struct ReadvAwaitable;
struct WritevAwaitable;
struct SendFileAwaitable;
struct SequenceAwaitableBase;

/**
 * @brief IO事件控制器
 *
 * @details 管理单个IO操作的状态和回调。
 * 每个异步IO操作都关联一个IOController。
 *
 * @note
 * - 存储当前IO操作类型和对应的Awaitable对象
 * - 支持超时机制，通过 generation 和 state 防止重复唤醒
 * - 支持同时 RECV 和 SEND
 * - !!! 不允许跨调度器执行(非线程安全)
 */
struct IOController;

#ifdef USE_IOURING
namespace detail {

inline uint64_t current_sqe_arena_tag() noexcept
{
    static std::atomic<uint64_t> g_next_sqe_arena_tag{1};
    thread_local const uint64_t t_tag =
        g_next_sqe_arena_tag.fetch_add(1, std::memory_order_relaxed);
    return t_tag;
}

class SqeHandleArenaBlockPool
{
public:
    static constexpr size_t kMaxCached = 2048;

    SqeHandleArenaBlockPool() noexcept = default;

    ~SqeHandleArenaBlockPool()
    {
        m_alive = false;
        while (m_count > 0) {
            ::operator delete(m_free[--m_count], std::align_val_t{m_align});
        }
    }

    void* acquire(size_t bytes, size_t alignment)
    {
        if (m_alive && m_bytes == bytes && m_align == alignment && m_count > 0) {
            return m_free[--m_count];
        }
        return ::operator new(bytes, std::align_val_t{alignment});
    }

    void release(void* block, size_t bytes, size_t alignment) noexcept
    {
        if (block == nullptr) {
            return;
        }
        if (m_bytes == 0) {
            m_bytes = bytes;
            m_align = alignment;
        }
        if (m_alive &&
            m_bytes == bytes &&
            m_align == alignment &&
            m_count < kMaxCached) {
            m_free[m_count++] = block;
        } else {
            ::operator delete(block, std::align_val_t{alignment});
        }
    }

private:
    void* m_free[kMaxCached]{};
    size_t m_count = 0;
    size_t m_bytes = 0;
    size_t m_align = 0;
    bool m_alive = true;
};

template <size_t Bytes, size_t Align>
inline SqeHandleArenaBlockPool& sqe_arena_pool_local() noexcept
{
    thread_local SqeHandleArenaBlockPool pool;
    return pool;
}

template <typename T>
struct SqeHandleArenaAllocator
{
    using value_type = T;
    uint64_t owner_tag = 0;

    explicit constexpr SqeHandleArenaAllocator(uint64_t tag) noexcept
        : owner_tag(tag) {}

    template <typename U>
    constexpr SqeHandleArenaAllocator(const SqeHandleArenaAllocator<U>& other) noexcept
        : owner_tag(other.owner_tag) {}

    T* allocate(size_t count)
    {
        if (count == 1) {
            return static_cast<T*>(
                sqe_arena_pool_local<sizeof(T), alignof(T)>().acquire(sizeof(T), alignof(T)));
        }
        return static_cast<T*>(::operator new(count * sizeof(T), std::align_val_t{alignof(T)}));
    }

    void deallocate(T* ptr, size_t count) noexcept
    {
        if (ptr == nullptr) {
            return;
        }
        if (count == 1 && current_sqe_arena_tag() == owner_tag) {
            sqe_arena_pool_local<sizeof(T), alignof(T)>().release(ptr, sizeof(T), alignof(T));
        } else {
            ::operator delete(ptr, std::align_val_t{alignof(T)});
        }
    }

    template <typename U>
    bool operator==(const SqeHandleArenaAllocator<U>& other) const noexcept
    {
        return owner_tag == other.owner_tag;
    }
};

/**
 * @brief 零初始分配的紧凑环形队列，替代 std::deque 消除空连接上的 512B 桶块预分配。
 */
template <typename T>
class CompactIoQueue
{
public:
    CompactIoQueue() noexcept = default;
    CompactIoQueue(const CompactIoQueue&) = delete;
    CompactIoQueue& operator=(const CompactIoQueue&) = delete;

    CompactIoQueue(CompactIoQueue&& other) noexcept
        : m_data(std::exchange(other.m_data, nullptr))
        , m_capacity(std::exchange(other.m_capacity, 0))
        , m_head(std::exchange(other.m_head, 0))
        , m_size(std::exchange(other.m_size, 0))
    {
    }

    CompactIoQueue& operator=(CompactIoQueue&& other) noexcept
    {
        if (this != &other) {
            destroy_storage();
            m_data = std::exchange(other.m_data, nullptr);
            m_capacity = std::exchange(other.m_capacity, 0);
            m_head = std::exchange(other.m_head, 0);
            m_size = std::exchange(other.m_size, 0);
        }
        return *this;
    }

    ~CompactIoQueue()
    {
        destroy_storage();
    }

    bool empty() const noexcept { return m_size == 0; }
    size_t size() const noexcept { return m_size; }

    T& front() noexcept { return m_data[m_head]; }
    const T& front() const noexcept { return m_data[m_head]; }

    void pop_front() noexcept
    {
        if (m_size == 0) {
            return;
        }
        m_data[m_head].~T();
        m_head = (m_head + 1) & (m_capacity - 1);
        --m_size;
    }

    void push_back(const T& value)
    {
        ensure_extra_capacity();
        const uint32_t tail = (m_head + m_size) & (m_capacity - 1);
        new (&m_data[tail]) T(value);
        ++m_size;
    }

    void push_back(T&& value)
    {
        ensure_extra_capacity();
        const uint32_t tail = (m_head + m_size) & (m_capacity - 1);
        new (&m_data[tail]) T(std::move(value));
        ++m_size;
    }

    void clear() noexcept
    {
        while (m_size > 0) {
            pop_front();
        }
        m_head = 0;
    }

private:
    void ensure_extra_capacity()
    {
        if (m_size < m_capacity) {
            return;
        }
        const uint32_t new_cap = m_capacity == 0 ? 4U : (m_capacity * 2U);
        T* next = static_cast<T*>(::operator new(sizeof(T) * new_cap, std::align_val_t{alignof(T)}));
        for (uint32_t i = 0; i < m_size; ++i) {
            const uint32_t idx = (m_head + i) & (m_capacity - 1);
            new (&next[i]) T(std::move_if_noexcept(m_data[idx]));
            m_data[idx].~T();
        }
        if (m_data != nullptr) {
            ::operator delete(m_data, std::align_val_t{alignof(T)});
        }
        m_data = next;
        m_capacity = new_cap;
        m_head = 0;
    }

    void destroy_storage() noexcept
    {
        clear();
        if (m_data != nullptr) {
            ::operator delete(m_data, std::align_val_t{alignof(T)});
            m_data = nullptr;
            m_capacity = 0;
        }
    }

    T* m_data = nullptr;
    uint32_t m_capacity = 0;
    uint32_t m_head = 0;
    uint32_t m_size = 0;
};

} // namespace detail

struct SqeRequestHandle;

/**
 * @brief SQE 标签，生命周期与 IOController 绑定
 * @details 用作 io_uring sqe 的 user_data，避免超时销毁 awaitable 后 CQE 解引用野指针
 */
struct SqeState {
    /**
     * @brief 构造 SQE 状态对象
     * @param controller 所属的 IOController
     * @param index 对应的 READ/WRITE 槽位
     */
    explicit SqeState(IOController* controller, uint8_t index)
        : owner(controller)
        , slot(index) {}

    std::atomic<IOController*> owner;  ///< 当前拥有该 SQE 槽位的 IOController
    const uint8_t slot;  ///< READ/WRITE 槽位编号
    std::atomic<uint64_t> generation{1};  ///< 每次重绑或失效时递增，用于过滤过期 CQE
    SqeRequestHandle* in_flight_request = nullptr;  ///< 槽位当前在内核中的一次性请求（仅 owner 线程访问）
};

/**
 * @brief io_uring 请求句柄
 * @details 作为提交到 reactor 的 user_data 包装，携带共享状态和对应 generation。
 */
struct SqeHandleArena;

struct SqeRequestHandle {
    std::shared_ptr<SqeHandleArena> arena;  ///< 持有句柄池生命周期，保证晚到 CQE 仍可安全回收
    SqeState* state = nullptr;  ///< 借用的 SQE 状态；真实生命周期由 handle arena 保活
    SqeRequestHandle* next_free = nullptr;  ///< 空闲链表指针
    struct io_uring_sqe* sqe_ptr = nullptr;  ///< 当前提交周期尚未入核的 SQE 槽位（仅提交前有效）
    uint64_t submit_epoch = 0;  ///< 挂载 SQE 时的 reactor 提交纪元
    uint64_t generation = 0;  ///< 本次提交时观测到的 generation
    IOEventType multishot_type = IOEventType::INVALID;  ///< 持久请求或托管 accept 的结果类型；owner 失效后仍可识别 accepted fd。
    bool persistent = false;  ///< 资源侧请求可跨越多个用户等待，直到最终 CQE 才解绑
    bool cancelled = false;  ///< 是否已被 remove() 取消，晚到 CQE 仅回收资源不再唤醒 awaitable
    bool poll_mode = false;  ///< 是否通过 POLL_ADD 就绪驱动并在 CQE 到达后非阻塞执行系统调用
    bool borrowed_dma = false;  ///< 是否向内核传递了借用的文件 DMA 缓冲区（仅 FILEREAD/FILEWRITE 需要同步排空）
    bool notify_expected = false;  ///< 当前请求是否还在等待 zero-copy notification CQE
    bool notify_received = false;  ///< 是否已经收到 zero-copy notification CQE
    bool result_completed = false;  ///< 是否已收到业务结果 CQE
    int result_value = 0;  ///< 延迟到 notification 后交付的业务结果
    unsigned result_flags = 0;  ///< 延迟结果的 CQE flags（不含 notification 标记）
    std::unique_ptr<char[]> send_buffer;  ///< 短写暂存区随物理请求复用，晚到 CQE 仍持有它
    uint16_t send_capacity = 0;
    socklen_t addr_len = 0;  ///< 托管 connect/accept 地址长度（生命周期与 handle 绑定）
    sockaddr_storage addr_storage{};  ///< 托管 connect/accept 地址存储，避免借用协程帧内存

    /**
     * @brief 将请求句柄归还到所属池
     * @return 无返回值
     */
    void recycle() noexcept;
};

/**
 * @brief io_uring 请求句柄池
 * @details 内联首个句柄块并由线程本地池回收 arena 控制块，避免每连接热路径 `new/delete`，
 *          并允许晚到 CQE 在控制器迁移或关闭后安全回收。
 */
struct SqeHandleArena {
    static constexpr size_t kInlineHandleCount = 4;

    static std::shared_ptr<SqeHandleArena> create(IOController* owner, uint8_t slot)
    {
        return std::allocate_shared<SqeHandleArena>(
            detail::SqeHandleArenaAllocator<SqeHandleArena>(detail::current_sqe_arena_tag()),
            owner,
            slot);
    }

    /**
     * @brief 构造请求句柄池
     * @param owner 所属对象
     * @param slot 队列槽位
     * @details 初始化内联句柄链表，保证常规热路径零额外堆分配获取 handle。
     */
    SqeHandleArena(IOController* owner, uint8_t slot) noexcept
        : m_state(owner, slot) {
        for (size_t i = kInlineHandleCount; i > 0; --i) {
            auto& handle = m_inline_handles[i - 1];
            handle.next_free = m_free;
            m_free = &handle;
        }
    }

    SqeHandleArena(const SqeHandleArena&) = delete;
    SqeHandleArena& operator=(const SqeHandleArena&) = delete;

    /**
     * @brief 从池中借出一个请求句柄
     * @param state 当前请求对应的共享 SQE 状态
     * @param self 当前池的共享所有权，用于让 in-flight handle 保活池对象
     * @return 成功返回稳定地址 handle；扩容失败或状态缺失时返回 nullptr
     */
    SqeRequestHandle* acquire(SqeState* state,
                             const std::shared_ptr<SqeHandleArena>& self) {
        if (state == nullptr) {
            return nullptr;
        }
        if (m_free == nullptr) {
            if (!grow()) {
                return nullptr;
            }
        }

        auto* handle = m_free;
        m_free = handle->next_free;
        handle->next_free = nullptr;
        handle->state = state;
        handle->arena = self;
        handle->generation = state->generation.load(std::memory_order_acquire);
        return handle;
    }

    /**
     * @brief 回收请求句柄
     * @param handle 待归还的 handle；允许为空
     * @return 无返回值
     */
    void recycle(SqeRequestHandle* handle) noexcept {
        if (handle == nullptr) {
            return;
        }
        if (m_state.in_flight_request == handle) {
            m_state.in_flight_request = nullptr;
        }
        handle->state = nullptr;
        handle->arena.reset();
        handle->sqe_ptr = nullptr;
        handle->submit_epoch = 0;
        handle->generation = 0;
        handle->multishot_type = IOEventType::INVALID;
        handle->persistent = false;
        handle->cancelled = false;
        handle->poll_mode = false;
        handle->borrowed_dma = false;
        handle->notify_expected = false;
        handle->notify_received = false;
        handle->result_completed = false;
        handle->result_value = 0;
        handle->result_flags = 0;
        handle->addr_len = 0;
        handle->next_free = m_free;
        m_free = handle;
    }

    SqeState* state() noexcept { return &m_state; }
    const SqeState* state() const noexcept { return &m_state; }

    bool reactor_tracked() const noexcept { return m_reactor_tracked; }
    void mark_reactor_tracked(bool tracked = true) noexcept { m_reactor_tracked = tracked; }

    void recycle_all_handles_on_teardown() noexcept {
        m_reactor_tracked = false;
        for (auto& handle : m_inline_handles) {
            if (handle.arena) {
                recycle(&handle);
            }
        }
        for (Block* block = m_blocks.get(); block != nullptr; block = block->next.get()) {
            for (auto& handle : block->handles) {
                if (handle.arena) {
                    recycle(&handle);
                }
            }
        }
    }

    /**
     * @brief 返回持久 UDP recvmsg 使用的稳定 msghdr
     * @return arena 生命周期内地址稳定的 msghdr；只允许所属 READ handle 在 in-flight 期间使用
     */
    msghdr* recv_from_message() noexcept { return &m_recvfrom_message; }

private:
    struct Block {
        static constexpr size_t kHandleCount = 8;

        std::unique_ptr<Block> next;  ///< 下一块句柄存储
        SqeRequestHandle handles[kHandleCount];  ///< 稳定地址 handle 数组
    };

    bool grow() {
        auto block = std::make_unique<Block>();
        if (!block) {
            return false;
        }
        for (auto& handle : block->handles) {
            handle.next_free = m_free;
            m_free = &handle;
        }
        block->next = std::move(m_blocks);
        m_blocks = std::move(block);
        return true;
    }

    msghdr m_recvfrom_message{};  ///< UDP multishot recvmsg 的稳定参数存储
    SqeState m_state;  ///< 由 arena 保活的稳定 SQE 状态对象
    SqeRequestHandle m_inline_handles[kInlineHandleCount]{};  ///< 内联稳定地址句柄块（零堆分配）
    std::unique_ptr<Block> m_blocks;  ///< 溢出已分配 handle 块
    SqeRequestHandle* m_free = nullptr;  ///< 空闲 handle 单链表头
    bool m_reactor_tracked = false;  ///< 是否已登记到所属 reactor 的连接级追踪表
};

inline void SqeRequestHandle::recycle() noexcept {
    auto keep_alive = arena;
    if (keep_alive) {
        keep_alive->recycle(this);
    }
}

/**
 * @brief recv ready queue 的单个内部 buffer 片段
 * @details 保存由 io_uring provided buffer ring 填充完成但尚未交付给用户 buffer 的数据片段。
 */
struct ReadyRecvChunk {
    enum class Kind : uint8_t {
        Buffer,  ///< 正常数据片段
        Eof,     ///< 对端关闭，下一次 recv 应返回 0
        Error    ///< 错误结果，下一次 recv 应返回对应错误
    };

    ReadyRecvChunk() = default;

    ReadyRecvChunk(ReadyRecvChunk&& other) noexcept
    {
        move_from(std::move(other));
    }

    ReadyRecvChunk& operator=(ReadyRecvChunk&& other) noexcept
    {
        if (this != &other) {
            release();
            move_from(std::move(other));
        }
        return *this;
    }

    ~ReadyRecvChunk() noexcept
    {
        release();
    }

    std::shared_ptr<void> owner;  ///< 持有底层 buffer pool 生命周期
    char* data = nullptr;  ///< buffer 起始地址
    uint16_t bid = 0;  ///< provided buffer id 标识
    size_t offset = 0;  ///< 当前尚未消费数据的起始偏移
    size_t length = 0;  ///< 当前尚未消费数据长度
    Kind kind = Kind::Buffer;  ///< 片段类型
    std::expected<size_t, IOError> result = 0;  ///< EOF / Error 情况下交付给 awaitable 的结果
    /**
     * @brief 归还 buffer 到 ring 的回调
     * @return 无返回值
     */
    void (*recycle)(const std::shared_ptr<void>&, uint16_t) noexcept = nullptr;

    void release() noexcept {
        if (recycle != nullptr && owner) {
            recycle(owner, bid);
        }
        owner.reset();
        data = nullptr;
        bid = 0;
        offset = 0;
        length = 0;
        recycle = nullptr;
    }

private:
    ReadyRecvChunk(const ReadyRecvChunk&) = delete;
    ReadyRecvChunk& operator=(const ReadyRecvChunk&) = delete;

    void move_from(ReadyRecvChunk&& other) noexcept
    {
        owner = std::move(other.owner);
        data = other.data;
        bid = other.bid;
        offset = other.offset;
        length = other.length;
        kind = other.kind;
        result = std::move(other.result);
        recycle = other.recycle;

        other.data = nullptr;
        other.bid = 0;
        other.offset = 0;
        other.length = 0;
        other.kind = Kind::Buffer;
        other.result = size_t{0};
        other.recycle = nullptr;
    }
};

/**
 * @brief recvfrom ready queue 的单个完整数据报
 * @details UDP 数据报只允许整包消费一次；用户缓冲不足时复制可容纳的前缀并丢弃余量，
 *          不得像 TCP 流一样把余量交给下一次 recvfrom。
 */
struct ReadyRecvDatagram {
    enum class Kind : uint8_t {
        Buffer,  ///< 正常数据报，允许长度为 0
        Error    ///< 错误结果
    };

    ReadyRecvDatagram() = default;

    ReadyRecvDatagram(ReadyRecvDatagram&& other) noexcept
    {
        move_from(std::move(other));
    }

    ReadyRecvDatagram& operator=(ReadyRecvDatagram&& other) noexcept
    {
        if (this != &other) {
            release();
            move_from(std::move(other));
        }
        return *this;
    }

    ~ReadyRecvDatagram() noexcept
    {
        release();
    }

    sockaddr_storage source{};  ///< 数据报源地址；仅 Buffer 类型有效
    std::shared_ptr<void> owner;  ///< 持有底层 UDP buffer pool 生命周期
    std::expected<size_t, IOError> result = 0;  ///< Error 类型交付给 awaitable 的错误
    /**
     * @brief 归还 buffer 到 ring 的回调
     * @return 无返回值
     */
    void (*recycle)(const std::shared_ptr<void>&, uint16_t) noexcept = nullptr;
    char* data = nullptr;  ///< 数据报 payload 起始地址
    size_t length = 0;  ///< 当前数据报 payload 长度
    uint16_t bid = 0;  ///< provided buffer id 标识
    Kind kind = Kind::Buffer;  ///< 数据报类型

    void release() noexcept
    {
        if (recycle != nullptr && owner) {
            recycle(owner, bid);
        }
        owner.reset();
        data = nullptr;
        length = 0;
        bid = 0;
        recycle = nullptr;
    }

private:
    ReadyRecvDatagram(const ReadyRecvDatagram&) = delete;
    ReadyRecvDatagram& operator=(const ReadyRecvDatagram&) = delete;

    void move_from(ReadyRecvDatagram&& other) noexcept
    {
        source = other.source;
        owner = std::move(other.owner);
        result = std::move(other.result);
        recycle = other.recycle;
        data = other.data;
        length = other.length;
        bid = other.bid;
        kind = other.kind;

        other.owner.reset();
        other.data = nullptr;
        other.length = 0;
        other.bid = 0;
        other.kind = Kind::Buffer;
        other.result = size_t{0};
        other.recycle = nullptr;
    }
};
#endif

struct IOController {
    /**
     * @brief IO操作索引（用于数组访问）
     */
    enum Index : uint8_t {
        READ = 0,             ///< Read 操作
        WRITE = 1,            ///< Write 操作
        SIZE                  ///< 槽位数量
    };

    /**
     * @brief 构造 IO 控制器
     * @param handle 关联的底层句柄
     */
    IOController(GHandle handle, bool track_owner_scheduler = false)
        : m_handle(handle), m_track_owner_scheduler(track_owner_scheduler)
    {
    }

    /**
     * @brief 析构 IO 控制器
     * @note 在 io_uring 模式下会主动使历史 SQE 请求失效
     */
    ~IOController() {
#if defined(USE_EPOLL) || defined(USE_KQUEUE)
        release_registration_owner_slot();
#endif
#ifdef USE_IOURING
        clear_sqe_state();
#endif
    }

    IOController(const IOController&) = delete;
    IOController& operator=(const IOController&) = delete;

    // FIX: 删除移动构造和移动赋值
    // IOController 被 reactor 持有裸指针后，移动会导致指针失效
    IOController(IOController&&) = delete;
    IOController& operator=(IOController&&) = delete;

#if defined(USE_EPOLL) || defined(USE_KQUEUE)
    /**
     * @brief 绑定 reactor 稳定注册入口中的 controller 槽位
     * @param owner_slot 所属调度器槽位
     * @return 无返回值
     * @note 仅在所属 IO 调度器线程调用；无需原子或锁。
     */
    void bind_registration_owner_slot(IOController** owner_slot) noexcept {
        if (m_registration_owner_slot == owner_slot) {
            if (owner_slot != nullptr) {
                *owner_slot = this;
            }
            return;
        }

        release_registration_owner_slot();
        if (owner_slot != nullptr) {
            auto* previous_owner = *owner_slot;
            if (previous_owner != nullptr && previous_owner != this) {
                previous_owner->m_registration_owner_slot = nullptr;
            }
            *owner_slot = this;
        }
        m_registration_owner_slot = owner_slot;
    }

    /**
     * @brief 解除 reactor 稳定注册入口对当前 controller 的引用
     * @return 无返回值
     */
    void release_registration_owner_slot() noexcept {
        if (m_registration_owner_slot != nullptr) {
            if (*m_registration_owner_slot == this) {
                *m_registration_owner_slot = nullptr;
            }
            m_registration_owner_slot = nullptr;
        }
    }
#endif

    /**
     * @brief 将 moved-from 对象重置到安全空状态
     * @return 无返回值
     * @note 供移动构造/赋值后清理源对象使用
     */
    void reset_moved_from() noexcept {
#if defined(USE_EPOLL) || defined(USE_KQUEUE)
        release_registration_owner_slot();
#endif
        m_handle = GHandle::invalid();
        m_type = IOEventType::INVALID;
        m_awaitable[READ] = nullptr;
        m_awaitable[WRITE] = nullptr;
        m_sequence_owner[READ] = nullptr;
        m_sequence_owner[WRITE] = nullptr;
        m_sequence_interest_mask = 0;
        m_sequence_armed_mask = 0;
        m_inline_udp_receives = 0;
#ifdef USE_KQUEUE
        m_simple_armed_mask = 0;
        m_vnode_watch = nullptr;
#endif
        m_owner_scheduler.store(nullptr, std::memory_order_release);
#ifdef USE_EPOLL
        m_persistent_events = 0;
        m_registered_events = 0;
#endif
#ifdef USE_IOURING
        clear_sqe_state();
        m_sqe_handle_pool[READ].reset();
        m_sqe_handle_pool[WRITE].reset();
        m_sqe_state[READ] = nullptr;
        m_sqe_state[WRITE] = nullptr;
        m_ready_accepts.clear();
        m_ready_recvs.clear();
        m_ready_recvfrom.clear();
        m_accept_multishot_handle = nullptr;
        m_buffer_recv_handle = nullptr;
        m_recvfrom_multishot_handle = nullptr;
        m_uring_multishot_scheduler = nullptr;
        m_accept_multishot_armed = false;
        m_recvfrom_multishot_armed = false;
        m_recv_result_assigned = false;
        m_recvfrom_result_assigned = false;
        m_recv_buffer_exhausted = false;
#endif
    }

#ifdef USE_IOURING
    /**
     * @brief 在所属 IO 调度线程上惰性初始化指定槽位的 SQE 句柄池与状态
     * @param slot READ 或 WRITE 槽位
     * @return SqeState* 指针；分配失败时返回 nullptr
     */
    SqeState* ensure_sqe_state(Index slot) {
        if (m_sqe_state[slot] != nullptr && m_sqe_handle_pool[slot]) {
            return m_sqe_state[slot];
        }
        m_sqe_handle_pool[slot] = SqeHandleArena::create(this, slot);
        m_sqe_state[slot] = m_sqe_handle_pool[slot] ? m_sqe_handle_pool[slot]->state() : nullptr;
        return m_sqe_state[slot];
    }

    /**
     * @brief 为指定槽位生成 io_uring 提交句柄（owner 线程惰性分配池）
     * @param slot READ 或 WRITE 槽位
     * @return 成功时返回池内稳定地址请求句柄；池缺失、状态缺失或扩容失败时返回 nullptr
     */
    SqeRequestHandle* make_sqe_request(Index slot) {
        auto* state = ensure_sqe_state(slot);
        const auto& arena = m_sqe_handle_pool[slot];
        if (state == nullptr || !arena) {
            return nullptr;
        }
        return arena->acquire(state, arena);
    }

    /**
     * @brief 推进指定槽位的 generation
     * @param slot READ 或 WRITE 槽位
     * @return 无返回值
     * @note 在替换 awaitable 或重绑 owner 时调用，用于让旧 CQE 自动失效
     */
    void advance_sqe_generation(Index slot) noexcept {
        if (auto* state = m_sqe_state[slot]; state != nullptr) {
            state->generation.fetch_add(1, std::memory_order_acq_rel);
            state->owner.store(this, std::memory_order_release);
        }
    }

    /**
     * @brief 使当前控制器上所有历史 SQE 请求失效
     * @return 无返回值
     */
    void invalidate_sqe_requests() noexcept {
        clear_sqe_state();
    }

    /**
     * @brief 将 accepted fd 缓存到 controller 侧队列
     * @param handle 新接受到的连接句柄
     * @return 无返回值
     */
    void enqueue_accepted_handle(GHandle handle) {
        m_ready_accepts.push_back(handle);
    }

    /** @brief 移交一个资源侧缓存的 accepted fd；调用者立即接管所有权。
     *  @return nullopt 表示队列为空；不涉及单次用户 accept 的完成裁决。 */
    std::optional<GHandle> take_accepted_handle() {
        if (m_ready_accepts.empty()) { return std::nullopt; }
        const GHandle handle = m_ready_accepts.front();
        m_ready_accepts.pop_front();
        return handle;
    }

    /**
     * @brief 清理 controller 内缓存但尚未交付的 accepted fd
     * @return 无返回值
     */
    void clear_accepted_handles() noexcept {
        while (!m_ready_accepts.empty()) {
            const GHandle handle = m_ready_accepts.front();
            m_ready_accepts.pop_front();
            if (handle != GHandle::invalid()) {
                galay_close(handle.fd);
            }
        }
    }

    /**
     * @brief 将 recv CQE 对应的内部 buffer 片段缓存到 controller 侧队列
     * @param chunk 已完成但尚未交付给用户的内部 recv 片段
     * @return 无返回值
     */
    void enqueue_ready_recv(ReadyRecvChunk&& chunk) {
        m_ready_recvs.push_back(std::move(chunk));
    }

    /**
     * @brief 尝试把 ready recv queue 中的一个结果交付到用户 buffer
     * @param buffer 用户传入的 recv buffer
     * @param capacity 用户 buffer 最大容量
     * @param result 输出 recv 结果
     * @return true 表示已消费一个 ready recv 结果；false 表示队列为空
     */
    bool try_consume_ready_recv(char* buffer,
                             size_t capacity,
                             std::expected<size_t, IOError>& result) {
        if (m_ready_recvs.empty()) {
            return false;
        }

        size_t total_bytes = 0;
        while (!m_ready_recvs.empty()) {
            auto& chunk = m_ready_recvs.front();
            if (chunk.kind == ReadyRecvChunk::Kind::Error ||
                chunk.kind == ReadyRecvChunk::Kind::Eof) {
                if (total_bytes == 0) {
                    result = chunk.result;
                    chunk.release();
                    m_ready_recvs.pop_front();
                } else {
                    result = total_bytes;
                }
                return true;
            }

            const size_t remaining = capacity > total_bytes ? capacity - total_bytes : 0;
            const size_t bytes = std::min(chunk.length, remaining);
            if (bytes > 0) {
                std::memcpy(buffer + total_bytes, chunk.data + chunk.offset, bytes);
            }
            chunk.offset += bytes;
            chunk.length -= bytes;
            total_bytes += bytes;

            if (chunk.length == 0) {
                chunk.release();
                m_ready_recvs.pop_front();
                if (total_bytes >= capacity) {
                    break;
                }
                continue;
            }

            if (total_bytes >= capacity) {
                break;
            }
        }

        result = total_bytes;
        return true;
    }

    /**
     * @brief 尝试把 ready recv queue 中的字节按 iovec 顺序交付给 readv / 状态机读
     * @param iovecs 目标 iovec 数组
     * @param iov_count iovec 数量
     * @param result 输出读取字节数、kDisconnectError（EOF）或 IOError
     * @return true 表示已消费数据/EOF/错误；false 表示队列为空
     */
    bool try_consume_ready_readv(const struct iovec* iovecs,
                                 size_t iov_count,
                                 std::expected<size_t, IOError>& result) {
        if (m_ready_recvs.empty()) {
            return false;
        }

        size_t total_capacity = 0;
        for (size_t i = 0; i < iov_count; ++i) {
            total_capacity += iovecs[i].iov_len;
        }

        size_t total_bytes = 0;
        size_t iov_index = 0;
        size_t iov_offset = 0;
        while (!m_ready_recvs.empty()) {
            auto& chunk = m_ready_recvs.front();
            if (chunk.kind == ReadyRecvChunk::Kind::Error ||
                chunk.kind == ReadyRecvChunk::Kind::Eof) {
                if (total_bytes == 0) {
                    result = chunk.kind == ReadyRecvChunk::Kind::Eof
                        ? std::unexpected(IOError(kDisconnectError, 0))
                        : chunk.result;
                    chunk.release();
                    m_ready_recvs.pop_front();
                } else {
                    result = total_bytes;
                }
                return true;
            }

            if (total_bytes >= total_capacity) {
                break;
            }

            while (chunk.length > 0 && iov_index < iov_count) {
                const size_t iov_rem = iovecs[iov_index].iov_len - iov_offset;
                if (iov_rem == 0) {
                    ++iov_index;
                    iov_offset = 0;
                    continue;
                }
                const size_t bytes = std::min(chunk.length, iov_rem);
                std::memcpy(static_cast<char*>(iovecs[iov_index].iov_base) + iov_offset,
                            chunk.data + chunk.offset,
                            bytes);
                chunk.offset += bytes;
                chunk.length -= bytes;
                iov_offset += bytes;
                total_bytes += bytes;
                if (iov_offset == iovecs[iov_index].iov_len) {
                    ++iov_index;
                    iov_offset = 0;
                }
            }

            if (chunk.length == 0) {
                chunk.release();
                m_ready_recvs.pop_front();
                if (total_bytes >= total_capacity) {
                    break;
                }
                continue;
            }

            if (total_bytes >= total_capacity) {
                break;
            }
        }

        result = total_bytes;
        return true;
    }

    /**
     * @brief 清理 controller 内缓存但尚未交付的 recv 片段
     * @return 无返回值
     */
    void clear_ready_recvs() noexcept {
        while (!m_ready_recvs.empty()) {
            m_ready_recvs.front().release();
            m_ready_recvs.pop_front();
        }
    }

    /**
     * @brief 将完整 UDP 数据报缓存到 controller 侧队列
     * @param datagram 已完成但尚未交付给用户的内部数据报
     * @return 无返回值
     */
    void enqueue_ready_recv_from(ReadyRecvDatagram&& datagram)
    {
        m_ready_recvfrom.push_back(std::move(datagram));
    }

    /**
     * @brief 尝试消费一个缓存 UDP 数据报
     * @param buffer 用户接收缓冲
     * @param capacity 用户缓冲容量
     * @param from 可选源地址输出
     * @param result 输出复制字节数或错误
     * @return true 表示消费了一个完整数据报或错误；false 表示队列为空
     */
    bool try_consume_ready_recv_from(char* buffer,
                                 size_t capacity,
                                 Host* from,
                                 std::expected<size_t, IOError>& result)
    {
        if (m_ready_recvfrom.empty()) {
            return false;
        }

        auto& datagram = m_ready_recvfrom.front();
        if (datagram.kind == ReadyRecvDatagram::Kind::Error) {
            result = datagram.result;
        } else {
            const size_t bytes = std::min(datagram.length, capacity);
            if (bytes > 0) {
                std::memcpy(buffer, datagram.data, bytes);
            }
            if (from != nullptr) {
                *from = Host::from_sock_addr(datagram.source);
            }
            result = bytes;
        }
        datagram.release();
        m_ready_recvfrom.pop_front();
        return true;
    }

    /**
     * @brief 检查队列队首是否已有可无阻塞消费的正常 UDP 数据报
     */
    bool has_ready_recv_from_data() const noexcept
    {
        return !m_ready_recvfrom.empty() &&
               m_ready_recvfrom.front().kind != ReadyRecvDatagram::Kind::Error;
    }

    /**
     * @brief 归还所有尚未交付的 UDP provided buffers
     * @return 无返回值
     */
    void clear_ready_recv_from() noexcept
    {
        while (!m_ready_recvfrom.empty()) {
            m_ready_recvfrom.front().release();
            m_ready_recvfrom.pop_front();
        }
    }
#endif

    /**
     * @brief 填充Awaitable信息（支持 RECVWITHSEND 状态机）
     * @param type IO事件类型
     * @param awaitable 对应的Awaitable对象指针
     * @return true 填充成功；false 事件类型不受支持
     */
    bool fill_awaitable(IOEventType type, void* awaitable);

    /**
     * @brief 清除Awaitable信息（支持 RECVWITHSEND 状态机）
     * @param type IO事件类型
     * @return 无返回值
     */
    void remove_awaitable(IOEventType type);

    GHandle m_handle = GHandle::invalid();  ///< 关联的底层句柄
    IOEventType m_type = IOEventType::INVALID;  ///< 当前IO事件类型
    void* m_awaitable[IOController::SIZE] = {nullptr, nullptr};  ///< READ/WRITE 槽位上的 awaitable 指针
    SequenceAwaitableBase* m_sequence_owner[IOController::SIZE] = {nullptr, nullptr};  ///< READ/WRITE 槽位所属的 sequence awaitable
    std::atomic<Scheduler*> m_owner_scheduler{nullptr};  ///< 启用跟踪时记录负责 I/O 注册的调度器
    const bool m_track_owner_scheduler;
#if defined(USE_EPOLL) || defined(USE_KQUEUE)
    IOController** m_registration_owner_slot = nullptr;  ///< reactor 稳定入口的 owner 槽；移动时原位重绑
#endif
    uint8_t m_sequence_interest_mask = 0;  ///< sequence 关心的 READ/WRITE 位掩码
    uint8_t m_sequence_armed_mask = 0;  ///< 已经向 reactor 注册的 READ/WRITE 位掩码
    // 每个 socket 独立计数。连续同步收包时也要定期把执行权交还给 reactor。
    static constexpr uint8_t kInlineUdpReceiveLimit = 32;
    uint8_t m_inline_udp_receives = 0;
#ifdef USE_KQUEUE
    uint8_t m_simple_armed_mask = 0;  ///< kqueue 普通 awaitable 需要保留的 READ/WRITE 注册位
    KqueueVnodeWatchState* m_vnode_watch = nullptr;  ///< kqueue EVFILT_VNODE 持久监控与缓冲状态
#endif
#ifdef USE_EPOLL
    uint32_t m_persistent_events = 0;  ///< epoll 跨 awaitable 保留的事件掩码；当前仅持久保留 EPOLLIN
    uint32_t m_registered_events = 0;  ///< epoll 已注册的事件掩码缓存
#endif
#ifdef USE_IOURING
    std::shared_ptr<SqeHandleArena> m_sqe_handle_pool[SIZE];  ///< io_uring READ/WRITE 槽位句柄池
    SqeState* m_sqe_state[SIZE] = {nullptr, nullptr};  ///< 借用 handle arena 内部的稳定 SQE 状态
    detail::CompactIoQueue<GHandle> m_ready_accepts;  ///< listener 缓存的 accepted fd，供下一次 accept() 直接消费
    detail::CompactIoQueue<ReadyRecvChunk> m_ready_recvs;  ///< socket 缓存的 ready recv 片段，供下一次 recv() 直接消费
    detail::CompactIoQueue<ReadyRecvDatagram> m_ready_recvfrom;  ///< UDP socket 缓存的完整数据报
    SqeRequestHandle* m_accept_multishot_handle = nullptr;  ///< 当前 listener 持有的 multishot accept handle
    SqeRequestHandle* m_buffer_recv_handle = nullptr;  ///< 使用 provided buffer 的在途流读取，直到最终 CQE 才解除
    SqeRequestHandle* m_recvfrom_multishot_handle = nullptr;  ///< 当前 UDP socket 持有的 multishot recvmsg handle
    Scheduler* m_uring_multishot_scheduler = nullptr;  ///< 挂载 multishot 请求的所属 IO 调度器
    bool m_accept_multishot_armed = false;  ///< listener 当前是否已挂上 multishot accept SQE
    bool m_recvfrom_multishot_armed = false;  ///< UDP socket 当前是否已挂上 multishot recvmsg SQE
    bool m_recv_result_assigned = false;  ///< 当前 suspended recv awaitable 是否已写入一个结果
    bool m_recvfrom_result_assigned = false;  ///< 当前 suspended recvfrom awaitable 是否已写入一个结果
    bool m_recv_buffer_exhausted = false;  ///< 最近一次 multishot recv 因 -ENOBUFS 终止时置位，回退到单次读
#endif

    /**
     * @brief 按具体 Awaitable 类型访问当前控制器中缓存的等待体
     * @tparam T 目标 awaitable 类型
     * @return 若当前槽位存在对应 awaitable，则返回其类型化指针；默认模板返回 nullptr
     * @note 具体事件类型的显式特化定义位于本头文件末尾
     */
    template<typename T>
    T* get_awaitable() { return nullptr; }

#ifdef USE_IOURING
private:
    void clear_sqe_state() noexcept {
        clear_accepted_handles();
        clear_ready_recvs();
        clear_ready_recv_from();
        m_accept_multishot_handle = nullptr;
        m_buffer_recv_handle = nullptr;
        m_recvfrom_multishot_handle = nullptr;
        m_uring_multishot_scheduler = nullptr;
        m_accept_multishot_armed = false;
        m_recvfrom_multishot_armed = false;
        m_recv_result_assigned = false;
        m_recvfrom_result_assigned = false;
        m_recv_buffer_exhausted = false;
        for (auto* state : m_sqe_state) {
            if (state == nullptr) {
                continue;
            }
            state->owner.store(nullptr, std::memory_order_release);
            state->generation.fetch_add(1, std::memory_order_acq_rel);
        }
    }

    void rebind_sqe_state() noexcept {
        for (auto* state : m_sqe_state) {
            if (state == nullptr) {
                continue;
            }
            state->owner.store(this, std::memory_order_release);
        }
    }
#endif

#if defined(USE_EPOLL) || defined(USE_KQUEUE)
private:
    void adopt_registration_owner_slot(IOController& other) noexcept {
        m_registration_owner_slot = other.m_registration_owner_slot;
        if (m_registration_owner_slot != nullptr) {
            if (*m_registration_owner_slot == &other) {
                *m_registration_owner_slot = this;
            } else {
                m_registration_owner_slot = nullptr;
            }
        }
        other.m_registration_owner_slot = nullptr;
    }
#endif
};

/**
 * @brief IOController::get_awaitable 的显式特化集合
 * @return AcceptAwaitable* 等待体，通过 co_await 执行并取得操作结果
 * @details 这些访问器把 READ/WRITE 槽位上的 `void*` awaitable 安全转换为具体类型。
 */

template<>
inline auto IOController::get_awaitable() -> AcceptAwaitable* {
    return static_cast<AcceptAwaitable*>(m_awaitable[READ]);
}

template<>
inline auto IOController::get_awaitable() -> RecvAwaitable* {
    return static_cast<RecvAwaitable*>(m_awaitable[READ]);
}

template<>
inline auto IOController::get_awaitable() -> SendAwaitable* {
    return static_cast<SendAwaitable*>(m_awaitable[WRITE]);
}

template<>
inline auto IOController::get_awaitable() -> ConnectAwaitable* {
    return static_cast<ConnectAwaitable*>(m_awaitable[WRITE]);
}

template<>
inline auto IOController::get_awaitable() -> RecvFromAwaitable* {
    return static_cast<RecvFromAwaitable*>(m_awaitable[READ]);
}

template<>
inline auto IOController::get_awaitable() -> SendToAwaitable* {
    return static_cast<SendToAwaitable*>(m_awaitable[WRITE]);
}

template<>
inline auto IOController::get_awaitable() -> FileReadAwaitable* {
    return static_cast<FileReadAwaitable*>(m_awaitable[READ]);
}

template<>
inline auto IOController::get_awaitable() -> FileWriteAwaitable* {
    return static_cast<FileWriteAwaitable*>(m_awaitable[WRITE]);
}

template<>
inline auto IOController::get_awaitable() -> FileWatchAwaitable* {
    return static_cast<FileWatchAwaitable*>(m_awaitable[READ]);
}

template<>
inline auto IOController::get_awaitable() -> ReadvAwaitable* {
    return static_cast<ReadvAwaitable*>(m_awaitable[READ]);
}

template<>
inline auto IOController::get_awaitable() -> WritevAwaitable* {
    return static_cast<WritevAwaitable*>(m_awaitable[WRITE]);
}

template<>
inline auto IOController::get_awaitable() -> SendFileAwaitable* {
    return static_cast<SendFileAwaitable*>(m_awaitable[WRITE]);
}


inline bool IOController::fill_awaitable(IOEventType type, void* awaitable) {
    constexpr uint32_t kReadSlotMask =
        static_cast<uint32_t>(IOEventType::ACCEPT) |
        static_cast<uint32_t>(IOEventType::RECV) |
        static_cast<uint32_t>(IOEventType::READV) |
        static_cast<uint32_t>(IOEventType::FILEREAD) |
        static_cast<uint32_t>(IOEventType::FILEWATCH) |
        static_cast<uint32_t>(IOEventType::RECVFROM) |
        static_cast<uint32_t>(IOEventType::AIO);
    constexpr uint32_t kWriteSlotMask =
        static_cast<uint32_t>(IOEventType::CONNECT) |
        static_cast<uint32_t>(IOEventType::SEND) |
        static_cast<uint32_t>(IOEventType::WRITEV) |
        static_cast<uint32_t>(IOEventType::SENDFILE) |
        static_cast<uint32_t>(IOEventType::FILEWRITE) |
        static_cast<uint32_t>(IOEventType::SENDTO);

    switch (type) {
    case IOEventType::RECV:
        m_type = static_cast<IOEventType>(
            (static_cast<uint32_t>(m_type) & ~kReadSlotMask) |
            static_cast<uint32_t>(type));
        m_awaitable[READ] = awaitable;
#ifdef USE_IOURING
        m_recv_result_assigned = false;
#endif
        break;
    case IOEventType::READV:
        m_type = static_cast<IOEventType>(
            (static_cast<uint32_t>(m_type) & ~kReadSlotMask) |
            static_cast<uint32_t>(type));
        m_awaitable[READ] = awaitable;
#ifdef USE_IOURING
        if (m_buffer_recv_handle == nullptr) {
            advance_sqe_generation(READ);
        }
        m_recv_result_assigned = false;
#endif
        break;
    case IOEventType::FILEREAD:
    case IOEventType::FILEWATCH:
    case IOEventType::AIO:
        m_type = static_cast<IOEventType>(
            (static_cast<uint32_t>(m_type) & ~kReadSlotMask) |
            static_cast<uint32_t>(type));
        m_awaitable[READ] = awaitable;
#ifdef USE_IOURING
        advance_sqe_generation(READ);
#endif
        break;
    case IOEventType::RECVFROM:
        m_type = static_cast<IOEventType>(
            (static_cast<uint32_t>(m_type) & ~kReadSlotMask) |
            static_cast<uint32_t>(type));
        m_awaitable[READ] = awaitable;
#ifdef USE_IOURING
        if (!m_recvfrom_multishot_armed) {
            advance_sqe_generation(READ);
        }
        m_recvfrom_result_assigned = false;
#endif
        break;
    case IOEventType::ACCEPT:
        m_type = static_cast<IOEventType>(
            (static_cast<uint32_t>(m_type) & ~kReadSlotMask) |
            static_cast<uint32_t>(type));
        m_awaitable[READ] = awaitable;
        break;
    case IOEventType::SEQUENCE:
        m_type |= type;
#ifdef USE_IOURING
        m_awaitable[READ] = awaitable;
        if (m_buffer_recv_handle == nullptr) {
            advance_sqe_generation(READ);
        }
#endif
        break;
    case IOEventType::SEND:
    case IOEventType::WRITEV:
    case IOEventType::SENDFILE:
    case IOEventType::FILEWRITE:
    case IOEventType::SENDTO:
    case IOEventType::CONNECT:
        m_type = static_cast<IOEventType>(
            (static_cast<uint32_t>(m_type) & ~kWriteSlotMask) |
            static_cast<uint32_t>(type));
        m_awaitable[WRITE] = awaitable;
#ifdef USE_IOURING
        advance_sqe_generation(WRITE);
#endif
        break;
    default:
        return false;
    }
    return true;
}

inline void IOController::remove_awaitable(IOEventType type) {
    m_type &= ~type;
    switch (type) {
    case IOEventType::RECV:
        m_awaitable[READ] = nullptr;
#ifdef USE_IOURING
        m_recv_result_assigned = false;
#endif
        break;
    case IOEventType::READV:
        m_awaitable[READ] = nullptr;
#ifdef USE_IOURING
        if (m_buffer_recv_handle == nullptr) {
            advance_sqe_generation(READ);
        }
        m_recv_result_assigned = false;
#endif
        break;
    case IOEventType::FILEREAD:
    case IOEventType::FILEWATCH:
    case IOEventType::AIO:
        m_awaitable[READ] = nullptr;
#ifdef USE_IOURING
        advance_sqe_generation(READ);
#endif
        break;
    case IOEventType::RECVFROM:
        m_awaitable[READ] = nullptr;
#ifdef USE_IOURING
        if (!m_recvfrom_multishot_armed) {
            advance_sqe_generation(READ);
        }
        m_recvfrom_result_assigned = false;
#endif
        break;
    case IOEventType::ACCEPT:
        m_awaitable[READ] = nullptr;
        break;
    case IOEventType::SEQUENCE:
#ifdef USE_IOURING
        m_awaitable[READ] = nullptr;
        if (m_buffer_recv_handle == nullptr) {
            advance_sqe_generation(READ);
        }
#endif
        break;
    case IOEventType::SEND:
    case IOEventType::WRITEV:
    case IOEventType::SENDFILE:
    case IOEventType::FILEWRITE:
    case IOEventType::SENDTO:
    case IOEventType::CONNECT:
        m_awaitable[WRITE] = nullptr;
#ifdef USE_IOURING
        advance_sqe_generation(WRITE);
#endif
        break;
    default:
        break;
    }
}

} // namespace galay::kernel

#endif // GALAY_KERNEL_IOCONTROLLER_HPP
