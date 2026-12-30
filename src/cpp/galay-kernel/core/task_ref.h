/**
 * @file task_ref.h
 * @brief 任务共享状态与轻量引用
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 定义 TaskState、TaskRef 及其运行时、调度器绑定辅助函数。该头只依赖
 *          协程句柄和原子状态，不引入协程 Task 与调度器 ready queue 的内部类型。
 */

#ifndef GALAY_KERNEL_TASK_REF_H
#define GALAY_KERNEL_TASK_REF_H

#include "../../galay-utils/common/cache_line.hpp"

#include <array>
#include <atomic>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <new>
#include <optional>
#include <string_view>

namespace galay::kernel
{

class Scheduler;
class Runtime;
template <typename T>
class TaskPromise;
template <typename T>
class Task;
struct TaskState;
class TaskRef;

namespace detail
{

struct TaskRefStorageAccess;

/** @brief 完成与阻塞/协程等待注册共享同一个原子状态，避免跨原子握手丢唤醒。 */
enum class TaskCompletionStatus : uint32_t {
    kPending,
    kWaiting,
    kAttachingAwaiter,
    kAwaiterAttached,
    kDone,
};
static_assert(std::atomic<TaskCompletionStatus>::is_always_lock_free);

inline bool begin_attach_task_waiter(std::atomic<TaskCompletionStatus>& completion) noexcept
{
    auto status = completion.load(std::memory_order_acquire);
    while (status == TaskCompletionStatus::kPending || status == TaskCompletionStatus::kWaiting) {
        if (completion.compare_exchange_weak(status,
                                             TaskCompletionStatus::kAttachingAwaiter,
                                             std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
            return true;
        }
    }
    return false;
}

struct TaskCompletionWaiter
{
    std::coroutine_handle<> (*on_complete)(TaskCompletionWaiter* self) noexcept = nullptr;
    uintptr_t root_id = 0;  ///< 结构化等待启动前保存，仅作身份比较，when_any 的父任务可能提前完成。
};

/**
 * @brief 协程局部上下文的侵入式引用计数基类
 * @details 允许上层模块（如 galay-tracing）在 TaskState 上挂载不可变写时复制上下文，
 *          在协程恢复、挂起和对称转移时随当前 TaskState 自动切换，并在创建子 Task 时自动继承。
 *          未挂载时指针为空，热路径零堆分配。
 */
struct CoroutineContextBase
{
    std::atomic<uint32_t> refs{1};
    void (*destroy)(CoroutineContextBase*) noexcept = nullptr;

    void retain() noexcept
    {
        refs.fetch_add(1, std::memory_order_relaxed);
    }

    void release() noexcept
    {
        if (refs.load(std::memory_order_acquire) == 1 ||
            refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            if (destroy != nullptr) {
                destroy(this);
            }
        }
    }
};

/**
 * @brief 内部任务结果消费错误类别。
 */
enum class TaskResultErrorCode : uint8_t {
    kInvalidState,       ///< TaskRef 没有关联有效 TaskState
    kTaskException,      ///< 协程执行过程中记录了异常
    kAlreadyConsumed,    ///< 任务结果已被 join/await/blockOn 消费
    kResultUnavailable,  ///< 任务完成但结果存储不可用
    kScheduleFailed,     ///< 子任务无法提交到 scheduler
    kResumeFailed        ///< 等待中的父任务无法重新提交到 owner scheduler
};

/**
 * @brief 内部任务结果消费错误。
 * @details 只在 kernel 实现层传播；public Runtime API 会映射为 RuntimeError。
 */
class TaskResultError
{
public:
    explicit TaskResultError(TaskResultErrorCode error_code) noexcept
        : m_code(error_code)
    {
    }

    /**
     * @brief 返回任务结果消费错误类别
     * @return 当前对象的类型、状态或错误码
     */
    TaskResultErrorCode code() const noexcept { return m_code; }
    std::string_view message() const noexcept
    {
        static constexpr std::array<std::string_view, static_cast<size_t>(TaskResultErrorCode::kResumeFailed) + 1> kMessages = {{
            "task state is invalid",
            "task completed with an unhandled exception",
            "task result has already been consumed",
            "task completed without an available result",
            "task could not be scheduled for execution",
            "task could not be resumed on its owner scheduler"
        }};

        const auto index = static_cast<size_t>(m_code);
        if (index < kMessages.size()) {
            return kMessages[index];
        }
        return "unknown task result error";
    }

private:
    TaskResultErrorCode m_code;
};

/**
 * @brief 读取当前线程绑定的 Runtime，上下文不存在时返回 nullptr
 * @return Runtime* 指针
 */
Runtime* current_runtime() noexcept;
/**
 * @brief 替换当前线程 Runtime 并返回旧值
 * @param runtime 运行时
 * @return Runtime* 指针
 */
Runtime* swap_current_runtime(Runtime* runtime) noexcept;
/**
 * @brief 返回当前线程正在执行的调度器；非调度器线程返回 nullptr
 * @return Scheduler* 指针
 */
Scheduler* current_scheduler() noexcept;
/**
 * @brief 对称转移恢复期间固定父任务生命周期的线程局部槽位交换
 * @param slot 当前栈上 TaskRef 槽位
 * @return 之前的槽位指针
 */
TaskRef* swap_resume_keepalive(TaskRef* slot) noexcept;
TaskRef* current_resume_keepalive_slot() noexcept;
/**
 * @brief 返回当前线程正在执行的协程 TaskState；不在协程中执行时返回 nullptr
 * @return TaskState* 指针
 */
TaskState* current_task_state() noexcept;
/**
 * @brief 替换当前线程活跃协程 TaskState 并返回旧值
 * @param state 新的活跃 TaskState
 * @return 之前的活跃 TaskState 指针
 */
TaskState* swap_current_task_state(TaskState* state) noexcept;
/**
 * @brief 分配 C++ coroutine frame 的存储。
 * @param size 编译器请求的 frame 字节数
 * @param alignment 编译器请求的对齐；超出 max_align_t 时不进入 TLS 桶
 * @return 成功返回可用于该 frame 的存储；失败返回 nullptr，不抛异常
 * @note 小 frame 只归还当前释放线程的无锁 TLS 缓存；大 frame 或超对齐请求
 *       使用匹配的全局对齐分配。
 */
void* allocate_frame_storage(std::size_t size, std::size_t alignment) noexcept;
void release_frame_storage(void* ptr,
                         std::size_t size,
                         std::size_t alignment) noexcept;
void* allocate_task_frame_storage(std::size_t size, std::size_t alignment) noexcept;
void release_task_frame_storage(void* ptr,
                                std::size_t size,
                                std::size_t alignment) noexcept;
TaskState* allocate_task_state_for_frame(void* frame_ptr,
                                         std::coroutine_handle<> handle) noexcept;
void destroy_and_release_task_state(TaskState* state) noexcept;
/**
 * @brief 设置当前线程的 frame recycler 开关。
 * @param enabled true 使用 TLS recycler；false 直接走匹配的全局分配
 * @return 无返回值
 * @note 仅供边界测试和 benchmark 做 A/B 对照；默认开启。
 */
void set_frame_recycler_enabled_for_testing(bool enabled) noexcept;
/**
 * @brief 让当前线程的 frame 分配暂时失败。
 * @param enabled 是否启用
 * @return 无返回值
 * @note 仅用于验证标准 allocation-failure hook；默认关闭。
 */
void set_frame_allocation_failure_for_testing(bool enabled) noexcept;
/**
 * @brief 让当前线程的 nothrow TaskState 分配暂时失败。
 * @param enabled 是否启用
 * @return 无返回值
 * @note 仅用于验证 get_return_object() 的空状态分支；默认关闭。
 */
void set_task_state_allocation_failure_for_testing(bool enabled) noexcept;
/**
 * @brief 查询当前线程指定 frame 桶的缓存节点数。
 * @param size 大小
 * @param alignment 内存对齐字节数
 * @return 当前线程指定协程帧桶的空闲节点数量
 * @note 仅供边界测试和 benchmark 观测，不参与分配热路径。
 */
std::size_t frame_free_list_size_for_testing(std::size_t size,
                                        std::size_t alignment) noexcept;
/**
 * @brief 将任务按普通语义提交给其所属调度器
 * @param task 协程任务
 * @return 操作成功时返回 true，否则返回 false
 */
bool schedule_task(const TaskRef& task) noexcept;
/**
 * @brief 将任务按延后语义提交给其所属调度器
 * @param task 协程任务
 * @return 操作成功时返回 true，否则返回 false
 */
bool schedule_task_deferred(const TaskRef& task) noexcept;
/**
 * @brief 通过裸状态提交延后任务，供 promise 热路径使用
 * @param state 状态对象
 * @return 操作成功时返回 true，否则返回 false
 */
bool schedule_task_deferred_state(TaskState* state) noexcept;
/**
 * @brief 在所属调度器线程上立即恢复任务
 * @param task 协程任务
 * @return 操作成功时返回 true，否则返回 false
 */
bool schedule_task_immediately(const TaskRef& task) noexcept;
enum class TaskResumeResult : uint8_t {
    kAccepted,
    kAlreadyQueued,
    kRejected,
};
TaskResumeResult request_task_resume_state_detailed(TaskState* state) noexcept;
/**
 * @brief 请求恢复已暂停任务；失败时返回 false
 * @param task 协程任务
 * @return 操作成功时返回 true，否则返回 false
 */
bool request_task_resume(const TaskRef& task) noexcept;
/**
 * @brief 通过 owner scheduler 的无分配入口请求恢复；调用方必须持有有效引用
 * @param state 状态对象
 * @return 操作成功时返回 true，否则返回 false
 */
bool request_task_resume_state(TaskState* state) noexcept;
/**
 * @brief 标记任务完成并触发 continuation 清理
 * @param task 协程任务
 * @return 无返回值
 */
void complete_task_state(const TaskRef& task) noexcept;
/**
 * @brief 通过裸状态标记任务完成，供 promise 热路径使用
 * @param state 状态对象
 * @return 无返回值
 */
void complete_task_state(TaskState* state) noexcept;
/**
 * @brief 在 final_suspend 帧销毁后发布完成态，并返回可直接对称转移的父协程句柄
 * @param state 状态对象
 * @return 同调度器父协程句柄，或 std::noop_coroutine()
 */
std::coroutine_handle<> complete_task_state_and_resume_continuation(TaskState* state) noexcept;
/**
 * @brief 阻塞等待任务完成；无有效任务状态时返回 false
 * @param task 协程任务
 * @return 操作成功时返回 true，否则返回 false
 */
bool wait_task_completion(const TaskRef& task);
/**
 * @brief 写入任务错误
 * @param task 协程任务
 * @param error 错误信息
 * @return 无返回值
 */
void store_task_error(const TaskRef& task, TaskResultError error) noexcept;
/**
 * @brief 销毁已挂起的 frame。已绑定调度器时仅限 owner 线程调用，完成后不重复销毁
 * @param state 状态对象
 * @return 操作成功时返回 true，否则返回 false
 */
bool destroy_task_frame(TaskState* state) noexcept;
struct TaskAccess;  ///< 供内核实现访问 Task 私有状态的辅助入口
template <typename T>
class TaskAwaiter;  ///< `co_await Task<T>` 使用的 awaiter
/**
 * @brief 以返回值消费任务结果
 * @param task 协程任务
 * @return 成功时返回 T，失败时返回 TaskResultError 错误
 */
template <typename T>
std::expected<T, TaskResultError> try_take_task_result(const TaskRef& task);

} // namespace detail

/**
 * @brief 任务状态的轻量引用句柄
 * @details 采用引用计数管理底层 `TaskState` 生命周期，可跨调度器和 continuation 链传递。
 */
class TaskRef
{
public:
    TaskRef() noexcept = default;
    /**
     * @brief 从裸状态创建引用；`retainRef=true` 时增加引用计数
     * @param state 状态对象
     * @param retainRef 是否保留任务引用
     */
    explicit TaskRef(TaskState* state, bool retainRef) noexcept;
    /**
     * @brief 拷贝并共享同一底层状态
     * @param other 源对象
     */
    TaskRef(const TaskRef& other) noexcept;
    /**
     * @brief 移动任务引用，源对象被清空
     * @param other 源对象
     */
    TaskRef(TaskRef&& other) noexcept;
    ~TaskRef();  ///< 释放引用；最后一个引用会回收底层状态

    /**
     * @brief 拷贝赋值并共享同一底层状态
     * @param other 源对象
     * @return 当前对象引用
     */
    TaskRef& operator=(const TaskRef& other) noexcept;
    /**
     * @brief 移动赋值，源对象被清空
     * @param other 源对象
     * @return 当前对象引用
     */
    TaskRef& operator=(TaskRef&& other) noexcept;

    /**
     * @brief 是否引用到有效任务状态
     * @return 满足所检查条件时返回 true，否则返回 false
     */
    bool is_valid() const noexcept { return m_state != nullptr; }
    /**
     * @brief 返回非拥有状态指针；promise view 使用低位标记
     * @return 当前对象的类型、状态或错误码
     */
    TaskState* state() const noexcept
    {
        const auto raw = reinterpret_cast<uintptr_t>(m_state);
        return reinterpret_cast<TaskState*>(raw & ~kBorrowedBit);
    }
    /**
     * @brief 返回任务所属调度器；未绑定时返回 nullptr
     * @return Scheduler* 指针
     */
    Scheduler* belong_scheduler() const noexcept;

private:
    template <typename T>
    friend class Task;
    template <typename T>
    friend class TaskPromise;
    friend struct detail::TaskRefStorageAccess;

    static TaskRef borrowed(TaskState* state) noexcept;
    bool is_borrowed() const noexcept
    {
        return (reinterpret_cast<uintptr_t>(m_state) & kBorrowedBit) != 0;
    }

    /**
     * @brief 增加底层状态引用计数
     * @return 无返回值
     */
    void retain() noexcept;
    /**
     * @brief 减少底层状态引用计数，必要时释放状态
     * @return 无返回值
     */
    void release() noexcept;

    static constexpr uintptr_t kBorrowedBit = 1U;
    TaskState* m_state = nullptr;
};

/**
 * @brief 协程任务的共享状态块
 * @details 保存 coroutine handle、所属调度器、Runtime 上下文和 continuation 链。
 */
struct alignas(::galay::utils::kCacheLineSize) TaskState
{
    static constexpr size_t kInlineResultBytes = 32;
    enum class ResultStorageKind : uint8_t { Empty, Inline, Heap, DirectCaller };
    enum class ContinuationKind : uint8_t { kIndependent, kScheduled, kSymmetric };

    template <typename Promise>
    explicit TaskState(std::coroutine_handle<Promise> handle) noexcept
        : m_handle(handle) {}

    explicit TaskState(std::coroutine_handle<> handle, void* fused_frame) noexcept
        : m_handle(handle), m_fused_frame(fused_frame) {}

    ~TaskState();

    static void* operator new(std::size_t size);
    static void* operator new(std::size_t size, std::align_val_t alignment);
    static void* operator new(std::size_t size, const std::nothrow_t&) noexcept;
    static void* operator new(std::size_t size,
                              std::align_val_t alignment,
                              const std::nothrow_t&) noexcept;
    static void operator delete(void* ptr) noexcept;
    static void operator delete(void* ptr, std::size_t size) noexcept;
    static void operator delete(void* ptr, std::align_val_t alignment) noexcept;
    static void operator delete(void* ptr, std::size_t size, std::align_val_t alignment) noexcept;

    void* result_storage() noexcept { return static_cast<void*>(m_result_storage); }
    const void* result_storage() const noexcept { return static_cast<const void*>(m_result_storage); }
    /**
     * @brief 只有终态 kDone 表示完成，阻塞等待注册不影响调度资格。
     * @param order 原子操作内存顺序
     * @return 满足所检查条件时返回 true，否则返回 false
     */
    bool is_done(std::memory_order order = std::memory_order_acquire) const noexcept
    {
        return m_completion_status.load(order) == detail::TaskCompletionStatus::kDone;
    }

    /** 仅在当前运行任务上调用。直接 co_await 的父任务在子任务运行期间保持挂起；
     *  独立任务的 m_next 可能由 JoinHandle 并发写入，必须在该边界停止。 */
    uintptr_t await_root_id() const noexcept
    {
        auto* task = this;
        while (task->m_continuation_kind != ContinuationKind::kIndependent) {
            task = task->m_next.state();
        }
        if (task->m_completion_waiter != nullptr) {
            return task->m_completion_waiter->root_id;
        }
        return reinterpret_cast<uintptr_t>(task);
    }

    /** @brief 返回当前任务结果的存储形态。 */
    ResultStorageKind result_storage_kind() const noexcept
    {
        return m_result_kind;
    }

    /**
     * @brief 更新任务结果存储形态。
     * @param kind 当前存储形态。
     */
    void set_result_storage_kind(ResultStorageKind kind) noexcept
    {
        m_result_kind = kind;
    }

    /** @brief 判断任务是否通过错误通道完成。 */
    bool has_result_error() const noexcept
    {
        return m_result_error.has_value();
    }

    /** @brief 返回已记录的任务错误；仅应在 has_result_error() 为真时调用。 */
    detail::TaskResultError result_error() const noexcept
    {
        return *m_result_error;
    }

    /**
     * @brief 记录任务错误。
     * @param error 待交付的任务错误。
     */
    void set_result_error(detail::TaskResultError error) noexcept
    {
        m_result_error = error;
    }

    /**
     * @brief 原子地占有唯一一次结果消费资格。
     * @return 首次调用返回 true；已消费过返回 false。
     */
    bool try_mark_result_consumed() noexcept
    {
        return !m_result_consumed.exchange(true, std::memory_order_acq_rel);
    }

    void set_caller_result_slot(void* slot) noexcept
    {
        if (slot == nullptr) {
            m_has_caller_slot = false;
            return;
        }
        *reinterpret_cast<void**>(m_result_storage) = slot;
        m_has_caller_slot = true;
    }

    void* take_caller_result_slot() noexcept
    {
        if (!m_has_caller_slot) {
            return nullptr;
        }
        m_has_caller_slot = false;
        return *reinterpret_cast<void**>(m_result_storage);
    }

    // Empty 状态下不读取结果字节；同调度器 awaiter 在启动子任务前可将直写槽指针暂存于前 8 字节，
    // store() 取出直写槽或构造结果后再发布存储类型。
    alignas(std::max_align_t) std::byte m_result_storage[kInlineResultBytes];  ///< 小对象内联结果存储
    std::coroutine_handle<> m_handle = nullptr;  ///< 底层协程句柄
    Scheduler* m_scheduler = nullptr;  ///< 任务所属调度器
    Runtime* m_runtime = nullptr;  ///< 任务继承到的 Runtime 上下文
    TaskState* m_resume_queue_next = nullptr;  ///< owner scheduler 专用侵入式 resume 链接
    // 将所有权/接纳标记放在冷结果和 continuation 字段之前；保持单缓存行（<= 128 字节）状态大小。
    std::atomic<uint64_t> m_refs{1};  ///< TaskRef 引用计数
    // 使用 32 位状态，使支持 futex 的标准库可直接等待此地址，避免 bool 等待的
    // 共享版本计数；kWaiting 仍表示任务未完成，只有 kDone 发布结果。
    std::atomic<detail::TaskCompletionStatus> m_completion_status{detail::TaskCompletionStatus::kPending};
    std::atomic<bool> m_queued{false};  ///< 任务是否已在调度队列中
    std::atomic<bool> m_resume_queue_claimed{false};  ///< 是否已被 resume admission 接管
    std::atomic<bool> m_result_consumed{false};  ///< 任务结果是否已被 join/await 消费
    ResultStorageKind m_result_kind = ResultStorageKind::Empty;  ///< 当前结果存储形态
    std::optional<detail::TaskResultError> m_result_error;  ///< 任务错误
    ContinuationKind m_continuation_kind = ContinuationKind::kIndependent;
    bool m_has_caller_slot = false;  ///< m_result_storage 前 8 字节是否暂存了父 awaiter 直写槽
    uint32_t m_context_owner_epoch = 0;  ///< 协程局部上下文宿主代次标签（供守卫免引用计数校验 ABA）
    /**
     * @brief 销毁尚未消费的结果对象
     * @return 无返回值
     */
    void (*m_destroy_result)(TaskState&) noexcept = nullptr;
    TaskRef m_next;  ///< 当前 `co_await` 后要恢复的父任务
    detail::TaskCompletionWaiter* m_completion_waiter = nullptr;  ///< 结构化并发（when_all/when_any）完成等待器
    detail::CoroutineContextBase* m_context = nullptr;  ///< 协程局部上下文（如 TraceContext），写时复制共享
    void* m_fused_frame = nullptr;  ///< 若内嵌于融合协程帧块中，记录所属协程帧地址
};

// Keep ownership transfers visible to CRTP callers so moved-from cleanup and
// forwarding disappear without LTO. Reference counts and borrowed views retain
// the same lifetime contract; actual frame/state destruction stays out of line.
inline TaskRef::TaskRef(TaskState* state, bool retainRef) noexcept
    : m_state(state)
{
    if (retainRef) {
        retain();
    }
}

inline TaskRef TaskRef::borrowed(TaskState* state) noexcept
{
    TaskRef result;
    if (state == nullptr) {
        return result;
    }
    const auto raw = reinterpret_cast<uintptr_t>(state);
    result.m_state = reinterpret_cast<TaskState*>(raw | kBorrowedBit);
    return result;
}

inline TaskRef::TaskRef(const TaskRef& other) noexcept
    : m_state(other.state())
{
    retain();
}

inline TaskRef::TaskRef(TaskRef&& other) noexcept
    : m_state(other.m_state)
{
    other.m_state = nullptr;
}

inline TaskRef::~TaskRef()
{
    release();
}

inline TaskRef& TaskRef::operator=(const TaskRef& other) noexcept
{
    if (this != &other) {
        auto* state = other.state();
        if (state != nullptr) {
            // Retain before release: other may be this state's borrowed view.
            state->m_refs.fetch_add(1, std::memory_order_relaxed);
        }
        release();
        m_state = state;
    }
    return *this;
}

inline TaskRef& TaskRef::operator=(TaskRef&& other) noexcept
{
    if (this != &other) {
        if (other.is_borrowed() && state() == other.state()) {
            // A borrowed promise view cannot replace its own owning reference.
            other.m_state = nullptr;
            return *this;
        }
        release();
        m_state = other.m_state;
        other.m_state = nullptr;
    }
    return *this;
}

inline Scheduler* TaskRef::belong_scheduler() const noexcept
{
    auto* state = this->state();
    return state ? state->m_scheduler : nullptr;
}

inline void TaskRef::retain() noexcept
{
    if (auto* state = this->state()) {
        state->m_refs.fetch_add(1, std::memory_order_relaxed);
    }
}

inline void TaskRef::release() noexcept
{
    if (!m_state) {
        return;
    }
    if (is_borrowed()) {
        m_state = nullptr;
        return;
    }
    auto* state = this->state();
    m_state = nullptr;
    // 只有一个拥有引用时，不存在合法的并发 retain；acquire 接收其他引用
    // release 之前的写入，独占销毁无需再执行一次原子读改写。
    if (state->m_refs.load(std::memory_order_acquire) == 1 ||
        state->m_refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        detail::destroy_and_release_task_state(state);
    }
}

namespace detail
{

inline Runtime* task_runtime(const TaskRef& task) noexcept
{
    auto* state = task.state();
    return state ? state->m_runtime : nullptr;
}

inline void set_task_runtime(const TaskRef& task, Runtime* runtime) noexcept
{
    if (auto* state = task.state()) {
        state->m_runtime = runtime;
    }
}

inline void inherit_task_runtime(TaskState* state, Runtime* runtime) noexcept
{
    if (state != nullptr && state->m_runtime == nullptr) {
        state->m_runtime = runtime;
    }
}

inline void inherit_task_runtime(const TaskRef& task, Runtime* runtime) noexcept
{
    inherit_task_runtime(task.state(), runtime);
}

inline void set_task_scheduler(const TaskRef& task, Scheduler* scheduler) noexcept
{
    if (auto* state = task.state()) {
        state->m_scheduler = scheduler;
    }
}

inline void adopt_task_context(TaskState* state, CoroutineContextBase* context) noexcept
{
    if (state == nullptr) {
        if (context != nullptr) {
            context->release();
        }
        return;
    }
    CoroutineContextBase* previous = state->m_context;
    state->m_context = context;
    if (previous != nullptr) {
        previous->release();
    }
}

inline void set_task_context(TaskState* state, CoroutineContextBase* context) noexcept
{
    if (state == nullptr) {
        return;
    }
    if (state->m_context == context) {
        return;
    }
    if (context != nullptr) {
        context->retain();
    }
    adopt_task_context(state, context);
}

inline void inherit_task_context(TaskState* child, const TaskState* parent) noexcept
{
    if (child != nullptr && child->m_context == nullptr &&
        parent != nullptr && parent->m_context != nullptr) {
        parent->m_context->retain();
        child->m_context = parent->m_context;
    }
}

/**
 * @brief 作用域化切换当前线程活跃协程 TaskState
 */
class CurrentTaskStateScope
{
public:
    explicit CurrentTaskStateScope(TaskState* state) noexcept
        : m_previous(swap_current_task_state(state)) {}

    ~CurrentTaskStateScope() noexcept
    {
        swap_current_task_state(m_previous);
    }

    CurrentTaskStateScope(const CurrentTaskStateScope&) = delete;
    CurrentTaskStateScope& operator=(const CurrentTaskStateScope&) = delete;

private:
    TaskState* m_previous;
};

/**
 * @brief 作用域化切换当前线程 Runtime
 * @details 构造时替换线程局部 Runtime，析构时自动恢复旧值。
 */
class CurrentRuntimeScope
{
public:
    explicit CurrentRuntimeScope(Runtime* runtime) noexcept
        : m_previous(swap_current_runtime(runtime)) {}

    ~CurrentRuntimeScope()
    {
        swap_current_runtime(m_previous);
    }

    CurrentRuntimeScope(const CurrentRuntimeScope&) = delete;
    CurrentRuntimeScope& operator=(const CurrentRuntimeScope&) = delete;

private:
    Runtime* m_previous;
};

} // namespace detail

namespace detail
{

struct TaskRefStorageAccess
{
    static TaskRef borrow(TaskState* state) noexcept
    {
        return TaskRef::borrowed(state);
    }

    /** @brief 清空非拥有 view，不减少底层状态引用计数。 */
    static void clear_borrow(TaskRef& task) noexcept
    {
        task.m_state = nullptr;
    }

    static TaskState* release_state(TaskRef& task) noexcept
    {
        if (task.is_borrowed()) {
            task.m_state = nullptr;
            return nullptr;
        }
        TaskState* state = task.state();
        task.m_state = nullptr;
        return state;
    }

    static TaskRef adopt_state(TaskState* state) noexcept
    {
        return TaskRef(state, false);
    }
};

} // namespace detail

} // namespace galay::kernel

#endif // GALAY_KERNEL_TASK_REF_H
