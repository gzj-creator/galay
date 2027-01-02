/**
 * @file timer.hpp
 * @brief 定时器基类和回调驱动定时器
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 定义 galay-kernel 中所有定时器管理器使用的核心 Timer 抽象。
 * 每个 Timer 存储一个相对延迟（纳秒），并在首次查询时延迟计算绝对过期时间。
 * 支持通过原子标志取消。CBTimer 通过 std::function 回调扩展 Timer。
 */

#ifndef GALAY_TIMER_HPP
#define GALAY_TIMER_HPP

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <new>
#include <type_traits>
#include <vector>

#include "concepts.h"
#include "kernel_config.h"

namespace galay::kernel
{

class Timer;
class TimingWheelTimerManager;
class ThreadSafeTimerManager;

namespace detail
{

inline uint64_t current_thread_timer_tag() noexcept {
    static std::atomic<uint64_t> next_tag{1};
    thread_local const uint64_t tag = next_tag.fetch_add(1, std::memory_order_relaxed);
    return tag;
}

/**
 * @brief 定时器 shared_ptr 控制块与对象合并内存块的调度线程本地回收池。
 *
 * 配合 std::allocate_shared 实现零堆分配复用：属主线程释放时直接归还线程本地
 * free-list，跨线程最后释放则交回全局分配器，避免跨线程污染。
 */
class TimerSharedBlockPool
{
public:
    TimerSharedBlockPool() noexcept
    {
        // release_block() 是不抛异常路径，一次性预留有界空闲列表，避免释放时扩容。
        // 若首次初始化遇到 OOM，保持 capacity() == 0，release_block() 自动回退到 ::operator delete。
        try {
            m_free.reserve(GALAY_KERNEL_TIMEOUT_TIMER_POOL_MAX_CACHED);
        } catch (const std::bad_alloc&) {
        } catch (...) {
        }
    }

    TimerSharedBlockPool(const TimerSharedBlockPool&) = delete;
    TimerSharedBlockPool& operator=(const TimerSharedBlockPool&) = delete;

    void* acquire_block(size_t bytes, size_t alignment)
    {
        if (m_block_size == bytes && m_block_align == alignment && !m_free.empty()) {
            void* block = m_free.back();
            m_free.pop_back();
            return block;
        }
        return ::operator new(bytes, std::align_val_t{alignment});
    }

    void release_block(void* block, size_t bytes, size_t alignment) noexcept
    {
        if (block == nullptr) {
            return;
        }
        if (m_block_size == 0) {
            m_block_size = bytes;
            m_block_align = alignment;
        }
        if (m_alive &&
            m_block_size == bytes &&
            m_block_align == alignment &&
            m_free.size() < GALAY_KERNEL_TIMEOUT_TIMER_POOL_MAX_CACHED &&
            m_free.size() < m_free.capacity()) {
            m_free.push_back(block);
        } else {
            ::operator delete(block, std::align_val_t{alignment});
        }
    }

    ~TimerSharedBlockPool()
    {
        m_alive = false;
        for (void* block : m_free) {
            ::operator delete(block, std::align_val_t{m_block_align});
        }
    }

private:
    std::vector<void*> m_free;
    size_t m_block_size = 0;
    size_t m_block_align = 0;
    bool m_alive = true;
};

template <typename T, typename PoolAccessor>
struct TimerSharedBlockAllocator
{
    using value_type = T;

    template <typename U>
    struct rebind {
        using other = TimerSharedBlockAllocator<U, PoolAccessor>;
    };

    uint64_t owner_tag = 0;

    explicit constexpr TimerSharedBlockAllocator(uint64_t tag) noexcept
        : owner_tag(tag)
    {
    }

    template <typename U>
    constexpr TimerSharedBlockAllocator(
        const TimerSharedBlockAllocator<U, PoolAccessor>& other) noexcept
        : owner_tag(other.owner_tag)
    {
    }

    T* allocate(size_t count)
    {
        if (count == 1) {
            return static_cast<T*>(
                PoolAccessor::template pool<sizeof(T), alignof(T)>().acquire_block(
                    sizeof(T), alignof(T)));
        }
        return static_cast<T*>(
            ::operator new(count * sizeof(T), std::align_val_t{alignof(T)}));
    }

    void deallocate(T* ptr, size_t count) noexcept
    {
        if (ptr == nullptr) {
            return;
        }
        if (count == 1 && current_thread_timer_tag() == owner_tag) {
            PoolAccessor::template pool<sizeof(T), alignof(T)>().release_block(
                ptr, sizeof(T), alignof(T));
        } else {
            ::operator delete(ptr, std::align_val_t{alignof(T)});
        }
    }

    template <typename U>
    bool operator==(const TimerSharedBlockAllocator<U, PoolAccessor>& other) const noexcept
    {
        return owner_tag == other.owner_tag;
    }
};

struct IntrusiveTimerList;
class TimerWheelCore;
using TimerUnlinkFn = void (*)(void* owner, ::galay::kernel::Timer* timer) noexcept;

template <concepts::ChronoDuration Duration>
constexpr uint64_t clamp_timer_delay_ns(Duration duration) noexcept {
    if (!(duration > Duration::zero())) {
        return 0;
    }
    constexpr uint64_t kMaxSafeNs = std::chrono::nanoseconds::max().count() / 2;
    // 先加宽再换算，避免在与上限比较之前乘法已经溢出。
    using Wide = std::conditional_t<std::is_floating_point_v<typename Duration::rep>,
                                    long double, __uint128_t>;
    using WideNs = std::chrono::duration<Wide, std::nano>;
    const auto ns = std::chrono::duration_cast<WideNs>(duration).count();
    return ns >= kMaxSafeNs ? kMaxSafeNs : static_cast<uint64_t>(ns);
}

}  // namespace detail

/**
 * @brief 跟踪定时器生命周期状态的位掩码标志
 */
enum class TimerFlag : int {
    kDone = 1 << 0,    ///< 定时器已触发并完成
    kCancel = 1 << 1,  ///< 定时器被显式取消
};

/**
 * @brief galay-kernel 中所有定时器的基类
 *
 * @details 存储相对延迟，并在首次调用 get_expire_time() 时延迟计算
 * 绝对过期时间（steady-clock 纳秒）。支持通过原子标志取消，并在 owner
 * 线程取消时从单线程时间轮中 O(1) 立即摘链，避免已取消定时器滞留。
 */
class Timer
{
public:
    using ptr = std::shared_ptr<Timer>;

    /**
     * @brief 以指定延迟构造定时器
     * @tparam Duration 满足 ChronoDuration 的类型（如 std::chrono::milliseconds）
     * @param duration 到过期的时间
     *
     * @note 绝对过期时间在首次 get_expire_time() 调用时延迟计算，
     *       因此有效延迟从定时器首次被查询时开始，而非构造时。
     */
    template<concepts::ChronoDuration Duration>
    Timer(Duration duration) {
        // 存储相对时间间隔（纳秒，钳位负值与溢出上界）
        m_delay = detail::clamp_timer_delay_ns(duration);
        // 过期时间延迟到 get_expire_time() 时计算
        m_expireTime.store(0, std::memory_order_relaxed);
    }

    virtual ~Timer() = default;

    /**
     * @brief 定时器到期时调用
     *
     * @return 无返回值
     * @details 通过 kDone 标志标记定时器为已完成。派生类
     * 应在执行自身工作后调用此基类实现。
     */
    virtual void handle_timeout() {
        m_flag.fetch_or(static_cast<int>(TimerFlag::kDone), std::memory_order_release);
    }

    /**
     * @brief 时间轮清空销毁时调用，供帧内联裸定时器释放自引用 Waker
     * @return 无返回值
     */
    virtual void on_wheel_clear() noexcept {}

    /**
     * @brief 检查定时器是否已完成
     * @return 若定时器已触发并完成则返回 true
     */
    bool done() const {
        return (m_flag.load(std::memory_order_acquire) &
                static_cast<int>(TimerFlag::kDone)) != 0;
    }

    /**
     * @brief 取消定时器
     *
     * @return 无返回值
     * @details 原子地设置 kCancel 标志；若当前线程是所属单线程时间轮的 owner
     * 线程，立即 O(1) 摘链并释放时间轮持有的共享引用。
     */
    void cancel() noexcept {
        m_flag.fetch_or(static_cast<int>(TimerFlag::kCancel), std::memory_order_acq_rel);
        unlink_from_wheel_if_owner();
    }

    /**
     * @brief 若当前线程是所属单线程时间轮的 owner 线程，立即从时间轮摘链
     * @return 无返回值
     */
    void unlink_from_wheel_if_owner() noexcept {
        const uint64_t owner_tag = m_wheel_owner_tag.load(std::memory_order_acquire);
        if (owner_tag != 0 && owner_tag == detail::current_thread_timer_tag()) {
            m_wheel_unlink(m_wheel_owner, this);
        }
    }

    /**
     * @brief 在单线程 owner 时间轮上无原子重置内联定时器状态
     * @param delay_ns 相对延迟（纳秒）
     * @return 无返回值
     */
    void reset_inline_owner(uint64_t delay_ns) noexcept {
        m_delay = delay_ns;
        m_expireTime.store(0, std::memory_order_relaxed);
        m_flag.store(0, std::memory_order_relaxed);
    }

    /**
     * @brief 当前定时器是否仍挂接在时间轮槽位中（仅限 owner 线程读取）
     * @return 挂接在槽位中时返回 true
     */
    bool is_linked_in_wheel_owner() const noexcept {
        return m_wheel_slot != nullptr;
    }

    /**
     * @brief 在所属单线程时间轮的 owner 线程上零原子直接取消并摘链
     * @return 无返回值
     */
    void cancel_on_owner_thread() noexcept {
        const int prev = m_flag.load(std::memory_order_relaxed);
        m_flag.store(prev | static_cast<int>(TimerFlag::kCancel), std::memory_order_relaxed);
        if (m_wheel_slot != nullptr && m_wheel_unlink != nullptr) {
            m_wheel_unlink(m_wheel_owner, this);
        }
    }

    /**
     * @brief 检查定时器是否已被取消
     * @return 若在过期前调用了 cancel() 则返回 true
     */
    bool cancelled() const {
        return (m_flag.load(std::memory_order_acquire) &
                static_cast<int>(TimerFlag::kCancel)) != 0;
    }

    /**
     * @brief 获取相对延迟（纳秒）
     * @return 构造时提供的延迟值
     */
    uint64_t get_delay() const { return m_delay; }

    /**
     * @brief 获取绝对过期时间（纳秒，steady-clock 纪元）
     *
     * @details 首次调用时计算 now + delay 并缓存结果。
     * 后续调用返回缓存值。
     *
     * @return 绝对过期时间（纳秒）
     */
    uint64_t get_expire_time() const {
        uint64_t cached = m_expireTime.load(std::memory_order_acquire);
        if (cached == 0) {
            // 第一次调用时计算过期时间（原子 CAS 防止跨线程并发计算竞争）
            const auto now = std::chrono::steady_clock::now();
            const uint64_t now_ns = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    now.time_since_epoch()).count());
            return get_expire_time(now_ns);
        }
        return cached;
    }

    /**
     * @brief 使用调用方已采集的当前时间戳（纳秒）计算并缓存绝对过期时间
     * @param now_ns steady_clock 纳秒时间戳
     * @return 绝对过期时间（纳秒）
     */
    uint64_t get_expire_time(uint64_t now_ns) const noexcept {
        const uint64_t cached = m_expireTime.load(std::memory_order_relaxed);
        if (cached != 0) {
            return cached;
        }
        uint64_t computed = (m_delay > UINT64_MAX - now_ns) ? UINT64_MAX : (now_ns + m_delay);
        if (computed == 0) {
            computed = 1;
        }
        m_expireTime.store(computed, std::memory_order_release);
        return computed;
    }

protected:
    uint64_t m_delay = 0;                            ///< 相对延迟（纳秒）
    mutable std::atomic<uint64_t> m_expireTime{0};   ///< 绝对过期时间（纳秒，延迟原子计算）
    std::atomic<int> m_flag{0};

private:
    friend class TimingWheelTimerManager;
    friend class ThreadSafeTimerManager;
    friend struct detail::IntrusiveTimerList;
    friend class detail::TimerWheelCore;

    Timer* m_wheel_prev = nullptr;
    Timer* m_wheel_next = nullptr;
    detail::IntrusiveTimerList* m_wheel_slot = nullptr;
    uint64_t m_wheel_expiry_tick = 0;  ///< 时间轮纪元下的绝对到期 tick，级联时直接复用
    void* m_wheel_owner = nullptr;
    detail::TimerUnlinkFn m_wheel_unlink = nullptr;
    std::atomic<uint64_t> m_wheel_owner_tag{0};
    ptr m_wheel_self;
};

namespace detail
{

struct IntrusiveTimerList
{
    Timer* head = nullptr;
    Timer* tail = nullptr;

    IntrusiveTimerList() noexcept = default;
    ~IntrusiveTimerList() = default;

    IntrusiveTimerList(const IntrusiveTimerList&) = delete;
    IntrusiveTimerList& operator=(const IntrusiveTimerList&) = delete;

    // 节点记录所属链表以便 O(1) 摘链，移动后必须把节点改指向新链表；
    // 否则逐个触发期间回调摘除尚未弹出的节点时，会修改已经被搬空的旧链表。
    IntrusiveTimerList(IntrusiveTimerList&& other) noexcept
        : head(other.head)
        , tail(other.tail)
    {
        other.head = nullptr;
        other.tail = nullptr;
        rebind_nodes();
    }

    IntrusiveTimerList& operator=(IntrusiveTimerList&& other) noexcept
    {
        if (this != &other) {
            head = other.head;
            tail = other.tail;
            other.head = nullptr;
            other.tail = nullptr;
            rebind_nodes();
        }
        return *this;
    }

    bool empty() const noexcept { return head == nullptr; }

    void push_back(Timer* node) noexcept
    {
        node->m_wheel_prev = tail;
        node->m_wheel_next = nullptr;
        node->m_wheel_slot = this;
        if (tail != nullptr) {
            tail->m_wheel_next = node;
        } else {
            head = node;
        }
        tail = node;
    }

    void unlink(Timer* node) noexcept
    {
        if (node->m_wheel_prev != nullptr) {
            node->m_wheel_prev->m_wheel_next = node->m_wheel_next;
        } else {
            head = node->m_wheel_next;
        }
        if (node->m_wheel_next != nullptr) {
            node->m_wheel_next->m_wheel_prev = node->m_wheel_prev;
        } else {
            tail = node->m_wheel_prev;
        }
        node->m_wheel_prev = nullptr;
        node->m_wheel_next = nullptr;
        node->m_wheel_slot = nullptr;
    }

    Timer* pop_front() noexcept
    {
        Timer* node = head;
        if (node == nullptr) {
            return nullptr;
        }
        head = node->m_wheel_next;
        if (head != nullptr) {
            head->m_wheel_prev = nullptr;
        } else {
            tail = nullptr;
        }
        node->m_wheel_prev = nullptr;
        node->m_wheel_next = nullptr;
        node->m_wheel_slot = nullptr;
        return node;
    }

private:
    void rebind_nodes() noexcept
    {
        for (Timer* node = head; node != nullptr; node = node->m_wheel_next) {
            node->m_wheel_slot = this;
        }
    }
};

}  // namespace detail

/**
 * @brief 回调驱动定时器
 *
 * @details 具体的 Timer，在过期时调用 std::function<void()>。
 * 若定时器已被取消或已完成则跳过调用。
 */
class CBTimer final: public Timer
{
public:
    /**
     * @brief 构造回调定时器
     * @tparam Duration ChronoDuration 类型
     * @param duration 到过期的时间
     * @param callback 超时时调用的函数
     */
    template<concepts::ChronoDuration Duration>
    CBTimer(Duration duration, std::function<void()>&& callback)
        : Timer(duration), m_callback(std::move(callback)) {}

    /**
     * @brief 若未被取消/已完成则调用存储的回调，然后标记完成
     * @return 无返回值
     */
    void handle_timeout() override {
        if (!cancelled() && !done() && m_callback) {
            try {
                m_callback();
            } catch (...) {
            }
        }
        Timer::handle_timeout();
    }

    void on_wheel_clear() noexcept override {
        m_callback = nullptr;
    }
private:
    std::function<void()> m_callback;
};

}

#endif
