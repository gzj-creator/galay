/**
 * @file task.cc
 * @brief 任务状态分配器、TaskRef 生命周期及任务调度辅助函数
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 实现：
 * - TaskState 对象的线程局部空闲链分配器
 * - TaskRef 引用计数（retain/release）
 * - TaskState 析构函数和完成状态通知
 * - 任务生命周期辅助函数：调度、完成、等待、continuation 附加
 * - 线程局部 Runtime 作用域管理（g_currentRuntime）
 */

#include "task.h"
#include "scheduler.hpp"
#include "scheduler_dispatch.hpp"

#include <bit>
#include <limits>
#include <thread>

namespace galay::kernel
{

namespace
{

/** @brief 查询调度器线程 ID；scheduler 为空时返回默认值。 */
std::thread::id scheduler_thread_id(Scheduler* scheduler) noexcept
{
    return scheduler ? scheduler->thread_id() : std::thread::id{};
}

thread_local Runtime* g_currentRuntime = nullptr;
thread_local TaskRef* g_resumeKeepalive = nullptr;
thread_local TaskState* g_currentTaskState = nullptr;
struct TaskStateFreeNode
{
    TaskStateFreeNode* next = nullptr;
};

thread_local TaskStateFreeNode* g_taskStateFreeList = nullptr;
thread_local size_t g_taskStateFreeCount = 0;
// 让 TaskState 驻留量与 frame 缓存上限保持同量级。
constexpr size_t kTaskStateFreeListLimit = 256;

struct TaskStateFreeListCleanup
{
    ~TaskStateFreeListCleanup() noexcept
    {
        while (g_taskStateFreeList != nullptr) {
            auto* node = g_taskStateFreeList;
            g_taskStateFreeList = node->next;
            ::operator delete(node, std::align_val_t(alignof(TaskState)));
        }
        g_taskStateFreeCount = 0;
    }
};

thread_local TaskStateFreeListCleanup g_taskStateFreeListCleanup;

// 带有非平凡析构函数的 thread_local 对象由运行时延迟初始化。让分配辅助函数
// 持有该对象的引用，确保每个使用缓存的线程都注册清理回调。
inline void ensure_task_state_free_list_cleanup() noexcept
{
    (void)g_taskStateFreeListCleanup;
}

constexpr std::size_t kFrameSizeClasses[] = {
    // 小 Task frame 使用独立桶，避免不超过 64 字节的帧占用 128 字节存储。
    64,
    128,
    256,
    512,
    1024,
    2048,
};
constexpr std::size_t kFrameSizeClassCount =
    sizeof(kFrameSizeClasses) / sizeof(kFrameSizeClasses[0]);
// 限制每个线程保留的 frame 缓存，避免突发清理后形成数 MiB 的常驻 RSS 底线。
constexpr std::size_t kFrameFreeListLimit = 256;
constexpr std::size_t kFrameDefaultAlignment = alignof(std::max_align_t);

struct FrameFreeNode
{
    FrameFreeNode* next = nullptr;
};

struct alignas(std::max_align_t) FrameAllocationHeader
{
    void* base = nullptr;
    std::uint32_t magic = 0;
    std::uint16_t bucket = static_cast<std::uint16_t>(kFrameSizeClassCount);
    std::uint8_t alignment_shift = 0;
    std::uint8_t reserved = 0;
};

static_assert(sizeof(FrameAllocationHeader) == alignof(std::max_align_t) ||
              sizeof(FrameAllocationHeader) % alignof(std::max_align_t) == 0);
constexpr std::uint32_t kFrameAllocationMagic = 0x4746524dU;

FrameAllocationHeader* frame_allocation_header(void* ptr) noexcept;

inline std::size_t header_alignment_bytes(const FrameAllocationHeader* header) noexcept
{
    return std::size_t{1} << header->alignment_shift;
}

struct FrameFreeList
{
    FrameFreeNode* head = nullptr;
    std::size_t count = 0;

    /** @brief 在线程退出时释放本桶全部缓存块。 */
    void clear() noexcept
    {
        while (head != nullptr) {
            auto* node = head;
            head = node->next;
            if (auto* header = frame_allocation_header(node); header != nullptr) {
                ::operator delete(header->base,
                                  std::align_val_t(header_alignment_bytes(header)));
            } else {
                ::operator delete(node);
            }
        }
        count = 0;
    }
};

thread_local FrameFreeList g_frameFreeListBuckets[kFrameSizeClassCount];

/** @brief 单独注册 TLS 清理，使热路径访问 frame 桶时无需经过非平凡析构对象的包装。 */
struct FrameFreeListCleanup
{
    ~FrameFreeListCleanup() noexcept
    {
        for (auto& bucket : g_frameFreeListBuckets) {
            bucket.clear();
        }
    }
};
thread_local FrameFreeListCleanup g_frameFreeListCleanup;

/** @brief 首次使用缓存前注册线程退出清理，与 TaskState 缓存采用相同模式。 */
inline void ensure_frame_free_list_cleanup() noexcept
{
    (void)g_frameFreeListCleanup;
}

thread_local bool g_frameRecyclerEnabled = true;
thread_local bool g_failFrameAllocationForTesting = false;
thread_local bool g_failTaskStateAllocationForTesting = false;

std::size_t frame_size_class_index(std::size_t size) noexcept
{
    // 空 void Task 使用最小桶，直接返回常量以缩短常见小帧的选择路径。
    if (size <= kFrameSizeClasses[0]) {
        return 0;
    }
    for (std::size_t index = 1; index < kFrameSizeClassCount; ++index) {
        if (size <= kFrameSizeClasses[index]) {
            return index;
        }
    }
    return kFrameSizeClassCount;
}

std::align_val_t frame_global_alignment(std::size_t alignment) noexcept
{
    if (alignment == 0 || alignment <= kFrameDefaultAlignment) {
        return std::align_val_t(kFrameDefaultAlignment);
    }
    return std::align_val_t(alignment);
}

std::uintptr_t align_address(std::uintptr_t address,
                            std::size_t alignment) noexcept
{
    const auto remainder = address % alignment;
    return remainder == 0 ? address : address + alignment - remainder;
}

void* allocate_frame_storage_block(std::size_t size,
                                std::size_t alignment,
                                std::size_t bucket) noexcept
{
    if (alignment == 0) {
        alignment = kFrameDefaultAlignment;
    }

    const auto max = std::numeric_limits<std::size_t>::max();
    if (!std::has_single_bit(alignment)) {
        if (alignment > (max >> 1)) {
            return nullptr;
        }
        alignment = std::bit_ceil(alignment);
    }

    // C++20 协程在配置 get_return_object_on_allocation_failure() 时不会向
    // promise_type::operator new 传递 std::align_val_t（GCC Bug 101118 / CWG 2556），
    // 因此底层协程帧物理存储至少按缓存行边界（64B）对齐，确保内嵌缓存行对齐成员不触发未对齐访问。
    const std::size_t physical_alignment =
        std::max<std::size_t>(alignment, ::galay::utils::kCacheLineSize);

    // 在进入 sanitizer/libc 分配入口前拦截不可能的请求；部分分配器会在
    // nothrow 返回 nullptr 前直接诊断 SIZE_MAX 请求。
    const auto extra = physical_alignment > kFrameDefaultAlignment
        ? physical_alignment - 1
        : 0;
    if (extra > max - sizeof(FrameAllocationHeader) ||
        size > max - sizeof(FrameAllocationHeader) - extra) {
        return nullptr;
    }

    const auto total = size + sizeof(FrameAllocationHeader) + extra;
    const auto globalAlignment = frame_global_alignment(physical_alignment);
    auto* base = ::operator new(total,
                                globalAlignment,
                                std::nothrow);
    if (base == nullptr) {
        return nullptr;
    }

    const auto first = reinterpret_cast<std::uintptr_t>(base) +
        sizeof(FrameAllocationHeader);
    const auto aligned = align_address(first, physical_alignment);
    auto* header = reinterpret_cast<FrameAllocationHeader*>(
        aligned - sizeof(FrameAllocationHeader));
    header->base = base;
    header->magic = kFrameAllocationMagic;
    header->bucket = static_cast<std::uint16_t>(bucket);
    header->alignment_shift = static_cast<std::uint8_t>(
        std::countr_zero(static_cast<std::size_t>(globalAlignment)));
    header->reserved = 0;
    return reinterpret_cast<void*>(aligned);
}

FrameAllocationHeader* frame_allocation_header(void* ptr) noexcept
{
    if (ptr == nullptr) {
        return nullptr;
    }

    auto* header = reinterpret_cast<FrameAllocationHeader*>(
        static_cast<std::byte*>(ptr) - sizeof(FrameAllocationHeader));
    return header->magic == kFrameAllocationMagic ? header : nullptr;
}

void release_frame_raw(void* ptr, std::size_t alignment) noexcept
{
    if (ptr == nullptr) {
        return;
    }

    if (auto* header = frame_allocation_header(ptr); header != nullptr) {
        ::operator delete(header->base, std::align_val_t(header_alignment_bytes(header)));
        return;
    }
    if (alignment == 0 || alignment <= kFrameDefaultAlignment) {
        ::operator delete(ptr);
        return;
    }
    ::operator delete(ptr, frame_global_alignment(alignment));
}

void destroy_task_frame_for_state_teardown(TaskState* state) noexcept
{
    if (state == nullptr || state->m_handle == nullptr) {
        return;
    }

    // TaskState 只会在最后一个 owning TaskRef 释放后析构，此时不可能仍有协程执行。
    // 公共 helper 继续为显式调用保留更强的 done 状态保护；teardown 路径避免对已在
    // final_suspend() 自行销毁 frame 的完成任务执行多余的原子读取和外部调用。
    auto handle = state->m_handle;
    state->m_handle = nullptr;
    handle.destroy();
}

void* allocate_task_state_storage(std::size_t size, std::align_val_t alignment)
{
    ensure_task_state_free_list_cleanup();
    if (size == sizeof(TaskState) &&
        alignment == std::align_val_t(alignof(TaskState)) &&
        g_taskStateFreeList != nullptr) {
        auto* node = g_taskStateFreeList;
        g_taskStateFreeList = node->next;
        --g_taskStateFreeCount;
        return node;
    }
    return ::operator new(size, alignment);
}

void release_task_state_storage(void* ptr, std::size_t size, std::align_val_t alignment) noexcept
{
    if (ptr == nullptr) {
        return;
    }

    ensure_task_state_free_list_cleanup();

    if (size != sizeof(TaskState) ||
        alignment != std::align_val_t(alignof(TaskState)) ||
        g_taskStateFreeCount >= kTaskStateFreeListLimit) {
        ::operator delete(ptr, alignment);
        return;
    }

    auto* node = static_cast<TaskStateFreeNode*>(ptr);
    node->next = g_taskStateFreeList;
    g_taskStateFreeList = node;
    ++g_taskStateFreeCount;
}

} // namespace

namespace detail
{

void* allocate_frame_storage(std::size_t size, std::size_t alignment) noexcept
{
    if (alignment == 0) {
        alignment = kFrameDefaultAlignment;
    }
    if (g_failFrameAllocationForTesting) {
        return nullptr;
    }
    if (g_frameRecyclerEnabled && alignment <= kFrameDefaultAlignment) {
        const auto index = frame_size_class_index(size);
        if (index < kFrameSizeClassCount) {
            ensure_frame_free_list_cleanup();
            auto& bucket = g_frameFreeListBuckets[index];
            if (bucket.head != nullptr) {
                auto* node = bucket.head;
                bucket.head = node->next;
                --bucket.count;
                return node;
            }
            return allocate_frame_storage_block(kFrameSizeClasses[index], alignment, index);
        }
    }

    return allocate_frame_storage_block(size, alignment, kFrameSizeClassCount);
}

void release_frame_storage(void* ptr,
                         [[maybe_unused]] std::size_t size,
                         std::size_t alignment) noexcept
{
    if (ptr == nullptr) {
        return;
    }

    if (alignment == 0) {
        alignment = kFrameDefaultAlignment;
    }

    // 分配头记录实际的尺寸类别。不要根据编译器提供的 delete 尺寸推导缓存桶：
    // 调用方传入过期或不匹配的尺寸时，也不能将内存块放入更大的缓存桶。
    // size 参数仍属于编译器 delete ABI，但在此处有意忽略。
    auto* header = frame_allocation_header(ptr);
    if (header == nullptr ||
        header->bucket >= kFrameSizeClassCount ||
        alignment > kFrameDefaultAlignment || !g_frameRecyclerEnabled) {
        release_frame_raw(ptr, alignment);
        return;
    }

    ensure_frame_free_list_cleanup();
    auto& bucket = g_frameFreeListBuckets[header->bucket];
    if (bucket.count >= kFrameFreeListLimit) {
        release_frame_raw(ptr, alignment);
        return;
    }

    auto* node = static_cast<FrameFreeNode*>(ptr);
    node->next = bucket.head;
    bucket.head = node;
    ++bucket.count;
}

std::size_t frame_free_list_size_for_testing(std::size_t size,
                                        std::size_t alignment) noexcept
{
    if (alignment > kFrameDefaultAlignment) {
        return 0;
    }
    const auto index = frame_size_class_index(size);
    return index < kFrameSizeClassCount
        ? g_frameFreeListBuckets[index].count
        : 0;
}

void set_frame_recycler_enabled_for_testing(bool enabled) noexcept
{
    g_frameRecyclerEnabled = enabled;
}

void set_frame_allocation_failure_for_testing(bool enabled) noexcept
{
    g_failFrameAllocationForTesting = enabled;
}

void set_task_state_allocation_failure_for_testing(bool enabled) noexcept
{
    g_failTaskStateAllocationForTesting = enabled;
}

} // namespace detail

TaskState::~TaskState()
{
    // 已完成的 frame 会由 final_suspend() == suspend_never 销毁；只有未完成且
    // 尚未提交的 frame 才需要执行这条显式清理路径。
    destroy_task_frame_for_state_teardown(this);
    if (m_destroy_result != nullptr &&
        result_storage_kind() != ResultStorageKind::Empty) {
        m_destroy_result(*this);
    }
    if (m_context != nullptr) {
        m_context->release();
        m_context = nullptr;
    }
}

void* TaskState::operator new(std::size_t size)
{
    return allocate_task_state_storage(size, std::align_val_t(alignof(TaskState)));
}

void* TaskState::operator new(std::size_t size, std::align_val_t alignment)
{
    return allocate_task_state_storage(size, alignment);
}

void* TaskState::operator new(std::size_t size, const std::nothrow_t&) noexcept
{
    ensure_task_state_free_list_cleanup();
    if (g_failTaskStateAllocationForTesting) {
        return nullptr;
    }
    if (size == sizeof(TaskState) && g_taskStateFreeList != nullptr) {
        auto* node = g_taskStateFreeList;
        g_taskStateFreeList = node->next;
        --g_taskStateFreeCount;
        return node;
    }
    return ::operator new(size,
                          std::align_val_t(alignof(TaskState)),
                          std::nothrow);
}

void* TaskState::operator new(std::size_t size,
                              std::align_val_t alignment,
                              const std::nothrow_t&) noexcept
{
    ensure_task_state_free_list_cleanup();
    if (g_failTaskStateAllocationForTesting) {
        return nullptr;
    }
    if (size == sizeof(TaskState) &&
        alignment == std::align_val_t(alignof(TaskState)) &&
        g_taskStateFreeList != nullptr) {
        auto* node = g_taskStateFreeList;
        g_taskStateFreeList = node->next;
        --g_taskStateFreeCount;
        return node;
    }
    return ::operator new(size, alignment, std::nothrow);
}

void TaskState::operator delete(void* ptr) noexcept
{
    release_task_state_storage(ptr, sizeof(TaskState), std::align_val_t(alignof(TaskState)));
}

void TaskState::operator delete(void* ptr, std::size_t size) noexcept
{
    release_task_state_storage(ptr, size, std::align_val_t(alignof(TaskState)));
}

void TaskState::operator delete(void* ptr, std::align_val_t alignment) noexcept
{
    release_task_state_storage(ptr, sizeof(TaskState), alignment);
}

void TaskState::operator delete(void* ptr, std::size_t size, std::align_val_t alignment) noexcept
{
    release_task_state_storage(ptr, size, alignment);
}

namespace detail
{

bool destroy_task_frame(TaskState* state) noexcept
{
    if (state == nullptr || state->is_done() ||
        state->m_handle == nullptr) {
        return false;
    }

    auto handle = state->m_handle;
    state->m_handle = nullptr;
    handle.destroy();
    return true;
}

} // namespace detail

namespace detail
{

Runtime* current_runtime() noexcept
{
    return g_currentRuntime;
}

Runtime* swap_current_runtime(Runtime* runtime) noexcept
{
    Runtime* previous = g_currentRuntime;
    g_currentRuntime = runtime;
    return previous;
}

TaskRef* swap_resume_keepalive(TaskRef* slot) noexcept
{
    TaskRef* previous = g_resumeKeepalive;
    g_resumeKeepalive = slot;
    return previous;
}

TaskState* current_task_state() noexcept
{
    return g_currentTaskState;
}

TaskState* swap_current_task_state(TaskState* state) noexcept
{
    TaskState* previous = g_currentTaskState;
    g_currentTaskState = state;
    return previous;
}

bool schedule_task(const TaskRef& task) noexcept
{
    auto* scheduler = task.belong_scheduler();
    return scheduler != nullptr && scheduler->schedule(task);
}

bool schedule_task_deferred(const TaskRef& task) noexcept
{
    auto* scheduler = task.belong_scheduler();
    return scheduler != nullptr && scheduler->schedule_deferred(task);
}

bool schedule_task_deferred_state(TaskState* state) noexcept
{
    if (state == nullptr || state->m_scheduler == nullptr) {
        return false;
    }
    return state->m_scheduler->schedule_deferred(TaskRef(state, true));
}

bool schedule_task_immediately(const TaskRef& task) noexcept
{
    auto* scheduler = task.belong_scheduler();
    return scheduler != nullptr && scheduler->schedule_immediately(task);
}

bool request_task_resume(const TaskRef& task) noexcept
{
    return request_task_resume_state_detailed(task.state()) ==
        TaskResumeResult::kAccepted;
}

TaskResumeResult request_task_resume_state_detailed(TaskState* state) noexcept
{
    // 外部唤醒只读取原子完成状态；handle 的检查交给 owner 执行入口。
    // promise 完成时会清空 handle，跨线程读取该普通字段会与帧销毁发生竞态。
    if (!state || !state->m_scheduler ||
        state->is_done(std::memory_order_relaxed)) {
        return TaskResumeResult::kRejected;
    }

    if (state->m_queued.load(std::memory_order_relaxed) ||
        state->m_queued.exchange(true, std::memory_order_acq_rel)) {
        return TaskResumeResult::kAlreadyQueued;
    }
    if (state->m_scheduler->schedule_resume(TaskRef(state, true))) {
        return TaskResumeResult::kAccepted;
    }

    state->m_queued.store(false, std::memory_order_release);
    return TaskResumeResult::kRejected;
}

bool request_task_resume_state(TaskState* state) noexcept
{
    return request_task_resume_state_detailed(state) == TaskResumeResult::kAccepted;
}

void complete_task_state(const TaskRef& task) noexcept
{
    complete_task_state(task.state());
}

namespace
{

void schedule_continuation_queued(TaskRef& continuation) noexcept
{
    if (!continuation.is_valid()) {
        return;
    }

    TaskRef next = std::move(continuation);
    continuation = TaskRef{};
    if (request_task_resume(next)) {
        return;
    }

    auto* nextState = next.state();
    auto* scheduler = next.belong_scheduler();
    bool expected = false;
    // stop() 会先关闭 resume admission 再排空普通任务。只有 owner 线程
    // 可以把 completion continuation 降级到普通延后队列，避免跨线程恢复。
    if (nextState != nullptr && scheduler != nullptr &&
        !nextState->is_done() &&
        (current_scheduler() == scheduler ||
         std::this_thread::get_id() == scheduler_thread_id(scheduler)) &&
        nextState->m_queued.compare_exchange_strong(
            expected,
            true,
            std::memory_order_acq_rel,
            std::memory_order_acquire)) {
        if (scheduler->schedule_deferred(next)) {
            return;
        }
        nextState->m_queued.store(false, std::memory_order_release);
    }

    if (nextState != nullptr &&
        !nextState->is_done() &&
        !nextState->m_queued.load(std::memory_order_acquire)) {
        continuation = std::move(next);
    }
}

// 发布 kDone 并取走 continuation。
// JoinHandleAwaiter 只能从 kPending 抢占到 kAttachingAwaiter；因此 kPending 时必须用 CAS 抢占终态，
// 否则“读到 kPending → 取空 m_next → exchange(kDone)”之间晚到的 awaiter 会挂接 continuation 后永久挂起。
// kWaiting / kAwaiterAttached 状态不会再被其他线程改写，可安全地先摘取 m_next 再发布 kDone。
TaskRef publish_done_and_take_next(TaskState* state) noexcept
{
    auto status = state->m_completion_status.load(std::memory_order_acquire);
    for (;;) {
        if (status == TaskCompletionStatus::kAttachingAwaiter) {
            status = state->m_completion_status.load(std::memory_order_acquire);
            continue;
        }
        if (status != TaskCompletionStatus::kPending) {
            break;
        }
        if (state->m_completion_status.compare_exchange_weak(status,
                                                             TaskCompletionStatus::kDone,
                                                             std::memory_order_acq_rel,
                                                             std::memory_order_acquire)) {
            // 抢到终态后不会再有 awaiter 写 m_next；此处只可能是 owner 先前挂接的 continuation。
            return std::move(state->m_next);
        }
    }

    TaskRef next = std::move(state->m_next);
    if (state->m_completion_status.exchange(TaskCompletionStatus::kDone,
                                            std::memory_order_acq_rel) ==
        TaskCompletionStatus::kWaiting) {
        state->m_completion_status.notify_all();
    }
    return next;
}

} // namespace

void complete_task_state(TaskState* state) noexcept
{
    if (!state) {
        return;
    }

    state->set_caller_result_slot(nullptr);
    state->m_symmetric_continuation = false;
    auto* waiter = std::exchange(state->m_completion_waiter, nullptr);
    TaskRef next = publish_done_and_take_next(state);

    if (waiter != nullptr && waiter->on_complete != nullptr) {
        const auto resumed = waiter->on_complete(waiter);
        if (resumed && resumed != std::noop_coroutine()) {
            resumed.resume();
        }
        return;
    }

    schedule_continuation_queued(next);
}

std::coroutine_handle<> complete_task_state_and_resume_continuation(TaskState* state) noexcept
{
    if (!state) {
        return std::noop_coroutine();
    }

    // 在发布 kDone 前摘出 owner 侧 continuation 状态，避免并发 waiter 醒来后访问已完成的 TaskState。
    state->set_caller_result_slot(nullptr);
    auto* waiter = std::exchange(state->m_completion_waiter, nullptr);
    const bool allow_symmetric = state->m_symmetric_continuation;
    state->m_symmetric_continuation = false;
    TaskRef next = publish_done_and_take_next(state);

    if (waiter != nullptr && waiter->on_complete != nullptr) {
        return waiter->on_complete(waiter);
    }

    if (!next.is_valid()) {
        return std::noop_coroutine();
    }

    TaskState* next_state = next.state();
    Scheduler* next_scheduler = next_state != nullptr ? next_state->m_scheduler : nullptr;

    if (allow_symmetric &&
        g_resumeKeepalive != nullptr &&
        next_state != nullptr &&
        next_scheduler != nullptr &&
        current_scheduler() == next_scheduler &&
        !next_state->is_done(std::memory_order_relaxed) &&
        next_state->m_handle != nullptr &&
        (next_state->m_runtime == nullptr || next_state->m_runtime == g_currentRuntime)) {
        const std::coroutine_handle<> next_handle = next_state->m_handle;
        next_state->m_queued.store(false, std::memory_order_relaxed);
        next_state->m_resume_queue_claimed.store(false, std::memory_order_release);
        *g_resumeKeepalive = std::move(next);
        swap_current_task_state(next_state);
        return next_handle;
    }

    schedule_continuation_queued(next);
    return std::noop_coroutine();
}

TaskRef* current_resume_keepalive_slot() noexcept
{
    return g_resumeKeepalive;
}

bool wait_task_completion(const TaskRef& task)
{
    auto* state = task.state();
    if (state == nullptr) {
        return false;
    }

    auto status = state->m_completion_status.load(std::memory_order_acquire);
    while (status != TaskCompletionStatus::kDone) {
        if (status == TaskCompletionStatus::kPending) {
            if (state->m_completion_status.compare_exchange_strong(
                    status,
                    TaskCompletionStatus::kWaiting,
                    std::memory_order_acquire,
                    std::memory_order_acquire)) {
                status = TaskCompletionStatus::kWaiting;
            }
        }
        if (status == TaskCompletionStatus::kDone) {
            break;
        }
        state->m_completion_status.wait(status, std::memory_order_acquire);
        status = state->m_completion_status.load(std::memory_order_acquire);
    }
    return true;
}

} // namespace detail

} // namespace galay::kernel
