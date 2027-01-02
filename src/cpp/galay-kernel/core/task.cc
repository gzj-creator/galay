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
#include "../concurrency/detail/asymmetric_memory_barrier.h"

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
thread_local bool g_taskStateFreeListDestroyed = false;
// 让 TaskState 驻留量与 frame 缓存上限保持同量级。
constexpr size_t kTaskStateFreeListLimit = 256;

struct TaskStateFreeListCleanup
{
    ~TaskStateFreeListCleanup() noexcept
    {
        g_taskStateFreeListDestroyed = true;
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

static_assert(sizeof(TaskState) <= 128,
              "TaskState must fit within a single 128B cache-line budget");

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

constexpr std::size_t kFusedFrameSizeClasses[] = {
    64,
    128,
    256,
    512,
    1024,
    2048,
    4096,
};
constexpr std::size_t kFusedFrameSizeClassCount =
    sizeof(kFusedFrameSizeClasses) / sizeof(kFusedFrameSizeClasses[0]);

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
    TaskState* state_slot = nullptr;
    std::uint32_t magic = 0;
    std::uint16_t bucket = static_cast<std::uint16_t>(kFrameSizeClassCount);
    std::uint8_t alignment_shift = 0;
    std::atomic<std::uint8_t> slab_refs{1};
};

static_assert(sizeof(FrameAllocationHeader) == alignof(std::max_align_t) ||
              sizeof(FrameAllocationHeader) % alignof(std::max_align_t) == 0);
constexpr std::uint32_t kFrameAllocationMagic = 0x4746524dU;
constexpr std::uint32_t kFusedFrameAllocationMagic = 0x47465344U;

FrameAllocationHeader* frame_allocation_header(void* ptr) noexcept;
FrameAllocationHeader* fused_frame_allocation_header(void* ptr) noexcept;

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
            } else if (auto* fused_header = fused_frame_allocation_header(node);
                       fused_header != nullptr) {
                ::operator delete(fused_header->base,
                                  std::align_val_t(header_alignment_bytes(fused_header)));
            } else {
                ::operator delete(node);
            }
        }
        count = 0;
    }
};

thread_local FrameFreeList g_frameFreeListBuckets[kFrameSizeClassCount];
thread_local FrameFreeList g_fusedFrameFreeListBuckets[kFusedFrameSizeClassCount];
thread_local bool g_frameFreeListsDestroyed = false;

struct PendingFusedFrames
{
    static constexpr std::size_t kCap = 16;
    void push(void* ptr) noexcept
    {
        if (ptr == nullptr) {
            return;
        }
        if (fast_slot == nullptr) {
            fast_slot = ptr;
            return;
        }
        if (count < kCap) {
            slots[count++] = ptr;
            return;
        }
        for (std::size_t i = 1; i < kCap; ++i) {
            slots[i - 1] = slots[i];
        }
        slots[kCap - 1] = ptr;
    }

    bool claim(void* ptr) noexcept
    {
        if (ptr == nullptr) {
            return false;
        }
        if (fast_slot == ptr) {
            fast_slot = nullptr;
            return true;
        }
        if (count == 0) {
            return false;
        }
        for (std::size_t i = count; i > 0; --i) {
            if (slots[i - 1] == ptr) {
                for (std::size_t j = i - 1; j + 1 < count; ++j) {
                    slots[j] = slots[j + 1];
                }
                slots[--count] = nullptr;
                return true;
            }
        }
        return false;
    }

    bool empty() const noexcept
    {
        return fast_slot == nullptr && count == 0;
    }

    void* fast_slot = nullptr;
    void* slots[kCap]{};
    std::size_t count = 0;
};

thread_local PendingFusedFrames g_pendingFusedFrames;

/** @brief 单独注册 TLS 清理，使热路径访问 frame 桶时无需经过非平凡析构对象的包装。 */
struct FrameFreeListCleanup
{
    ~FrameFreeListCleanup() noexcept
    {
        g_frameFreeListsDestroyed = true;
        for (auto& bucket : g_frameFreeListBuckets) {
            bucket.clear();
        }
        for (auto& bucket : g_fusedFrameFreeListBuckets) {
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

std::size_t fused_frame_size_class_index(std::size_t size) noexcept
{
    if (size <= kFusedFrameSizeClasses[0]) {
        return 0;
    }
    for (std::size_t index = 1; index < kFusedFrameSizeClassCount; ++index) {
        if (size <= kFusedFrameSizeClasses[index]) {
            return index;
        }
    }
    return kFusedFrameSizeClassCount;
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

    const std::size_t physical_alignment =
        std::max<std::size_t>(alignment, kFrameDefaultAlignment);
    const std::size_t prefix = align_address(sizeof(FrameAllocationHeader), physical_alignment);
    if (size > max - prefix) {
        return nullptr;
    }

    // ::operator new(total, globalAlignment, std::nothrow) 已保证 base 满足 physical_alignment，
    // 因而 aligned == base + prefix，无需额外追加 (physical_alignment - 1) 尾部填充。
    const auto total = prefix + size;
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
    header->state_slot = nullptr;
    header->magic = kFrameAllocationMagic;
    header->bucket = static_cast<std::uint16_t>(bucket);
    header->alignment_shift = static_cast<std::uint8_t>(
        std::countr_zero(static_cast<std::size_t>(globalAlignment)));
    header->slab_refs.store(1, std::memory_order_relaxed);
    return reinterpret_cast<void*>(aligned);
}

void* allocate_fused_frame_storage_block(std::size_t frame_capacity,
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
    // 因此融合块按缓存行边界对齐，同时把 TaskState 紧凑拼在同一分配块尾部，实现单次分配。
    const std::size_t physical_alignment =
        std::max<std::size_t>(alignment, ::galay::utils::kCacheLineSize);
    const std::size_t prefix = align_address(sizeof(FrameAllocationHeader), physical_alignment);
    if (frame_capacity > max - prefix) {
        return nullptr;
    }
    const std::size_t state_offset =
        align_address(prefix + frame_capacity, alignof(TaskState));
    if (state_offset < prefix + frame_capacity ||
        sizeof(TaskState) > max - state_offset) {
        return nullptr;
    }

    const std::size_t total = state_offset + sizeof(TaskState);
    const auto globalAlignment = frame_global_alignment(physical_alignment);
    auto* base = ::operator new(total,
                                globalAlignment,
                                std::nothrow);
    if (base == nullptr) {
        return nullptr;
    }

    const auto base_addr = reinterpret_cast<std::uintptr_t>(base);
    const auto aligned = align_address(
        base_addr + sizeof(FrameAllocationHeader), physical_alignment);
    const auto state_addr = align_address(
        aligned + frame_capacity, alignof(TaskState));

    auto* header = reinterpret_cast<FrameAllocationHeader*>(
        aligned - sizeof(FrameAllocationHeader));
    header->base = base;
    header->state_slot = reinterpret_cast<TaskState*>(state_addr);
    header->magic = kFusedFrameAllocationMagic;
    header->bucket = static_cast<std::uint16_t>(bucket);
    header->alignment_shift = static_cast<std::uint8_t>(
        std::countr_zero(static_cast<std::size_t>(globalAlignment)));
    header->slab_refs.store(1, std::memory_order_relaxed);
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

FrameAllocationHeader* fused_frame_allocation_header(void* ptr) noexcept
{
    if (ptr == nullptr) {
        return nullptr;
    }

    auto* header = reinterpret_cast<FrameAllocationHeader*>(
        static_cast<std::byte*>(ptr) - sizeof(FrameAllocationHeader));
    return header->magic == kFusedFrameAllocationMagic ? header : nullptr;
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
    if (auto* fused = fused_frame_allocation_header(ptr); fused != nullptr) {
        ::operator delete(fused->base, std::align_val_t(header_alignment_bytes(fused)));
        return;
    }
    if (alignment == 0 || alignment <= kFrameDefaultAlignment) {
        ::operator delete(ptr);
        return;
    }
    ::operator delete(ptr, frame_global_alignment(alignment));
}

void recycle_fused_slab(void* ptr,
                        FrameAllocationHeader* header,
                        std::size_t alignment) noexcept
{
    if (header == nullptr ||
        header->bucket >= kFusedFrameSizeClassCount ||
        alignment > kFrameDefaultAlignment ||
        !g_frameRecyclerEnabled ||
        g_frameFreeListsDestroyed) {
        release_frame_raw(ptr, alignment);
        return;
    }

    ensure_frame_free_list_cleanup();
    auto& bucket = g_fusedFrameFreeListBuckets[header->bucket];
    if (bucket.count >= kFrameFreeListLimit) {
        release_frame_raw(ptr, alignment);
        return;
    }

    auto* node = static_cast<FrameFreeNode*>(ptr);
    node->next = bucket.head;
    bucket.head = node;
    ++bucket.count;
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

void* try_pop_task_state_free_list(std::size_t size, std::align_val_t alignment) noexcept
{
    if (g_taskStateFreeListDestroyed) {
        return nullptr;
    }
    ensure_task_state_free_list_cleanup();
    if (size == sizeof(TaskState) &&
        alignment == std::align_val_t(alignof(TaskState)) &&
        g_taskStateFreeList != nullptr) {
        auto* node = g_taskStateFreeList;
        g_taskStateFreeList = node->next;
        --g_taskStateFreeCount;
        return node;
    }
    return nullptr;
}

void* allocate_task_state_storage(std::size_t size, std::align_val_t alignment)
{
    if (void* recycled = try_pop_task_state_free_list(size, alignment); recycled != nullptr) {
        return recycled;
    }
    return ::operator new(size, alignment);
}

void release_task_state_storage(void* ptr, std::size_t size, std::align_val_t alignment) noexcept
{
    if (ptr == nullptr) {
        return;
    }

    if (g_taskStateFreeListDestroyed ||
        size != sizeof(TaskState) ||
        alignment != std::align_val_t(alignof(TaskState)) ||
        g_taskStateFreeCount >= kTaskStateFreeListLimit) {
        ::operator delete(ptr, alignment);
        return;
    }

    ensure_task_state_free_list_cleanup();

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
    if (g_frameRecyclerEnabled &&
        !g_frameFreeListsDestroyed &&
        alignment <= kFrameDefaultAlignment) {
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
        alignment > kFrameDefaultAlignment ||
        !g_frameRecyclerEnabled ||
        g_frameFreeListsDestroyed) {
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

void* allocate_task_frame_storage(std::size_t size, std::size_t alignment) noexcept
{
    if (alignment == 0) {
        alignment = kFrameDefaultAlignment;
    }
    if (g_failFrameAllocationForTesting) {
        return nullptr;
    }
    void* ptr = nullptr;
    if (g_frameRecyclerEnabled &&
        !g_frameFreeListsDestroyed &&
        alignment <= kFrameDefaultAlignment) {
        const auto index = fused_frame_size_class_index(size);
        if (index < kFusedFrameSizeClassCount) {
            ensure_frame_free_list_cleanup();
            auto& bucket = g_fusedFrameFreeListBuckets[index];
            if (bucket.head != nullptr) {
                auto* node = bucket.head;
                bucket.head = node->next;
                --bucket.count;
                ptr = node;
                if (auto* header = fused_frame_allocation_header(ptr); header != nullptr) {
                    header->slab_refs.store(1, std::memory_order_relaxed);
                }
            } else {
                ptr = allocate_fused_frame_storage_block(
                    kFusedFrameSizeClasses[index], alignment, index);
            }
            if (ptr != nullptr) {
                g_pendingFusedFrames.push(ptr);
            }
            return ptr;
        }
    }

    ptr = allocate_fused_frame_storage_block(
        size, alignment, kFusedFrameSizeClassCount);
    if (ptr != nullptr) {
        g_pendingFusedFrames.push(ptr);
    }
    return ptr;
}

void release_task_frame_storage(void* ptr,
                                [[maybe_unused]] std::size_t size,
                                std::size_t alignment) noexcept
{
    if (ptr == nullptr) {
        return;
    }
    if (alignment == 0) {
        alignment = kFrameDefaultAlignment;
    }
    // 若未经过 get_return_object()（如直接 operator delete 或状态分配失败），顺手清理待认领槽位。
    if (!g_pendingFusedFrames.empty()) [[unlikely]] {
        [[maybe_unused]] const bool claimed_unconstructed = g_pendingFusedFrames.claim(ptr);
    }

    auto* header = fused_frame_allocation_header(ptr);
    if (header == nullptr) {
        release_frame_storage(ptr, size, alignment);
        return;
    }

    if (header->slab_refs.load(std::memory_order_acquire) == 1 ||
        header->slab_refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        recycle_fused_slab(ptr, header, alignment);
    }
}

TaskState* allocate_task_state_for_frame(void* frame_ptr,
                                         std::coroutine_handle<> handle) noexcept
{
    if (g_failTaskStateAllocationForTesting) {
        return nullptr;
    }
    if (frame_ptr != nullptr && g_pendingFusedFrames.claim(frame_ptr)) {
        if (auto* header = fused_frame_allocation_header(frame_ptr);
            header != nullptr && header->state_slot != nullptr) {
            // 此时 Task 尚未构造完成并对外可见，单线程写 2 免去一次原子 RMW 指令开销。
            header->slab_refs.store(2, std::memory_order_relaxed);
            return std::construct_at(header->state_slot, handle, frame_ptr);
        }
    }
    return new (std::nothrow) TaskState(handle, nullptr);
}

void destroy_and_release_task_state(TaskState* state) noexcept
{
    if (state == nullptr) {
        return;
    }
    void* const fused_frame = state->m_fused_frame;
    if (fused_frame == nullptr) {
        delete state;
        return;
    }
    std::destroy_at(state);
    auto* header = fused_frame_allocation_header(fused_frame);
    if (header == nullptr) {
        return;
    }
    if (header->slab_refs.load(std::memory_order_acquire) == 1 ||
        header->slab_refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        const std::size_t recycle_align =
            header->bucket < kFusedFrameSizeClassCount
                ? kFrameDefaultAlignment
                : header_alignment_bytes(header);
        recycle_fused_slab(fused_frame, header, recycle_align);
    }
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

bool channel_asymmetric_barrier_supported() noexcept
{
    return asymmetric_memory_barrier_support().has_value();
}

bool channel_asymmetric_heavy_barrier() noexcept
{
    return asymmetric_heavy_barrier().has_value();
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
    if (g_failTaskStateAllocationForTesting) {
        return nullptr;
    }
    if (void* recycled = try_pop_task_state_free_list(
            size, std::align_val_t(alignof(TaskState)));
        recycled != nullptr) {
        return recycled;
    }
    return ::operator new(size,
                          std::align_val_t(alignof(TaskState)),
                          std::nothrow);
}

void* TaskState::operator new(std::size_t size,
                              std::align_val_t alignment,
                              const std::nothrow_t&) noexcept
{
    if (g_failTaskStateAllocationForTesting) {
        return nullptr;
    }
    if (void* recycled = try_pop_task_state_free_list(size, alignment);
        recycled != nullptr) {
        return recycled;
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
    // A scheduler-bound frame can contain reactor slots and intrusive timer
    // nodes. Only its owner may inspect the handle and tear it down explicitly.
    if (state == nullptr ||
        (state->m_scheduler != nullptr && state->m_scheduler != current_scheduler()) ||
        state->is_done() || state->m_handle == nullptr) {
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
    auto* owner = state->m_scheduler;
    if (current_scheduler() == owner) {
        return owner->schedule_deferred(TaskRef(state, true));
    }
    // Cross-thread yields resume an already running task. The resume queue
    // checks whether the owner still accepts work during shutdown.
    return owner->schedule_resume(TaskRef(state, true));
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

struct PublishedContinuation {
    TaskRef next;
    bool allow_symmetric = false;
};

// 发布 kDone 并取走 continuation。
// JoinHandleAwaiter can claim kPending or kWaiting. The completion
// publisher must claim either state before reading the continuation.
PublishedContinuation publish_done_and_take_next(TaskState* state) noexcept
{
    auto status = state->m_completion_status.load(std::memory_order_acquire);
    for (;;) {
        if (status == TaskCompletionStatus::kAttachingAwaiter) {
            status = state->m_completion_status.load(std::memory_order_acquire);
            continue;
        }
        if (status == TaskCompletionStatus::kDone) {
            return {};
        }
        if (status == TaskCompletionStatus::kAwaiterAttached) {
            break;
        }
        if (state->m_completion_status.compare_exchange_weak(status,
                                                             TaskCompletionStatus::kDone,
                                                             std::memory_order_acq_rel,
                                                             std::memory_order_acquire)) {
            if (status == TaskCompletionStatus::kWaiting) {
                state->m_completion_status.notify_all();
            }
            const bool allow_symmetric = std::exchange(state->m_continuation_kind,
                TaskState::ContinuationKind::kIndependent) == TaskState::ContinuationKind::kSymmetric;
            return {std::move(state->m_next), allow_symmetric};
        }
    }

    const bool allow_symmetric = std::exchange(state->m_continuation_kind,
        TaskState::ContinuationKind::kIndependent) == TaskState::ContinuationKind::kSymmetric;
    TaskRef next = std::move(state->m_next);
    // A blocking observer may be parked on kAwaiterAttached or kWaiting.
    state->m_completion_status.store(TaskCompletionStatus::kDone, std::memory_order_release);
    state->m_completion_status.notify_all();
    return {std::move(next), allow_symmetric};
}

} // namespace

void complete_task_state(TaskState* state) noexcept
{
    if (!state) {
        return;
    }

    state->set_caller_result_slot(nullptr);
    auto* waiter = std::exchange(state->m_completion_waiter, nullptr);
    auto [next, unused_allow_symmetric] = publish_done_and_take_next(state);
    (void)unused_allow_symmetric;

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
    auto [next, allow_symmetric] = publish_done_and_take_next(state);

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
        next_state->m_resume_queue_claimed.store(false, std::memory_order_relaxed);
        next_state->m_queued.store(false, std::memory_order_release);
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
