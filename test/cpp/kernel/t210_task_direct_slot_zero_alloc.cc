/**
 * @file t210_task_direct_slot_zero_alloc.cc
 * @brief 验证嵌套 co_await Task<T> 直接结果槽（DirectTaskResultSlot）与 64B 内联槽在热路径零堆分配。
 */

#include <galay/cpp/galay-kernel/core/runtime.h>
#include <array>
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <new>

using namespace galay::kernel;

namespace
{

thread_local bool g_count_allocations = false;
std::atomic<size_t> g_heap_alloc_count{0};

struct SmallPayload
{
    std::array<uint64_t, 4> words{};  // 32B: fits in 32B inline TaskState slot (sizeof(TaskState) == 128B)
};

struct MediumPayload
{
    std::array<uint64_t, 6> words{};  // 48B: exceeds 32B inline slot, zero-alloc via DirectTaskResultSlot
};

struct LargePayload
{
    std::array<uint64_t, 32> words{};  // 256B: zero-alloc via DirectTaskResultSlot
};

static_assert(sizeof(TaskState) <= 128, "TaskState must fit in a single 128B cache line");

Task<SmallPayload> make_small_spawned(uint64_t seed)
{
    SmallPayload out;
    for (size_t i = 0; i < out.words.size(); ++i) {
        out.words[i] = seed + i;
    }
    co_return out;
}

Task<LargePayload> make_leaf_large(uint64_t seed)
{
    LargePayload out;
    for (size_t i = 0; i < out.words.size(); ++i) {
        out.words[i] = seed + i;
    }
    co_return out;
}

Task<LargePayload> make_mid_large(uint64_t seed)
{
    auto payload = co_await make_leaf_large(seed);
    LargePayload val = std::move(*payload);
    val.words[0] ^= 0x55AA55AAULL;
    co_return val;
}

Task<MediumPayload> make_medium_spawned(uint64_t seed)
{
    MediumPayload out;
    for (size_t i = 0; i < out.words.size(); ++i) {
        out.words[i] = seed * (i + 1);
    }
    co_return out;
}

Task<bool> run_alloc_audit()
{
    // Warm up coroutine frame buckets and TaskState free list.
    for (uint64_t i = 0; i < 16; ++i) {
        auto warm = co_await make_mid_large(i);
        if (!warm || warm->words[1] != i + 1) {
            co_return false;
        }
        auto med_task = make_medium_spawned(i);
        auto med = co_await std::move(med_task);
        if (!med || med->words[0] != i) {
            co_return false;
        }
    }

    g_heap_alloc_count.store(0, std::memory_order_relaxed);
    g_count_allocations = true;

    uint64_t checksum = 0;
    for (uint64_t i = 0; i < 512; ++i) {
        auto res = co_await make_mid_large(i);
        auto med = co_await make_medium_spawned(i);
        if (!res || !med) {
            g_count_allocations = false;
            co_return false;
        }
        checksum += res->words[0] + res->words[31] + med->words[5];
    }

    g_count_allocations = false;

    const size_t allocs = g_heap_alloc_count.load(std::memory_order_relaxed);
    if (allocs != 0) {
        std::cerr << "[T210] expected 0 heap allocations on 48B+256B nested co_await Task<T>, got "
                  << allocs << "\n";
        co_return false;
    }

    // Verify un-awaited spawned 32B SmallPayload uses inline storage while keeping sizeof(TaskState) <= 128B.
    Task<SmallPayload> standalone = make_small_spawned(7);
    detail::TaskAccess::task_ref(standalone).state()->m_handle.resume();
    if (detail::TaskAccess::task_ref(standalone).state()->result_storage_kind() !=
        TaskState::ResultStorageKind::Inline) {
        std::cerr << "[T210] expected 32B SmallPayload to fit inline in TaskState slot\n";
        co_return false;
    }

    co_return checksum != 0;
}

}  // namespace

void* operator new(std::size_t size)
{
    if (g_count_allocations) {
        g_heap_alloc_count.fetch_add(1, std::memory_order_relaxed);
    }
    if (void* ptr = std::malloc(size == 0 ? 1 : size)) {
        return ptr;
    }
    std::abort();
}

void* operator new(std::size_t size, std::align_val_t alignment)
{
    if (g_count_allocations) {
        g_heap_alloc_count.fetch_add(1, std::memory_order_relaxed);
    }
    const size_t align_val = static_cast<size_t>(alignment);
    const size_t effective_align = align_val < sizeof(void*) ? sizeof(void*) : align_val;
    const size_t rounded = ((size == 0 ? 1 : size) + effective_align - 1) & ~(effective_align - 1);
    if (void* ptr = aligned_alloc(effective_align, rounded)) {
        return ptr;
    }
    std::abort();
}

void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::align_val_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t, std::align_val_t) noexcept { std::free(ptr); }
// nothrow 版本也必须替换：协程帧分配器使用 nothrow 对齐 new，未替换时 sanitizer
// 运行时会接管它，而释放走上面的 free()，形成分配/释放不匹配。替换版失败即 abort，
// 不会抛出，可直接转发。
void* operator new(std::size_t size, const std::nothrow_t&) noexcept
{
    return ::operator new(size);
}
void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
    return ::operator new(size, alignment);
}
void operator delete(void* ptr, const std::nothrow_t&) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::align_val_t, const std::nothrow_t&) noexcept { std::free(ptr); }

int main()
{
    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!runtime.start()) {
        return 1;
    }
    auto ok = runtime.block_on_io(run_alloc_audit());
    runtime.stop();
    if (!ok || !*ok) {
        return 1;
    }
    std::cout << "t210_task_direct_slot_zero_alloc PASSED\n";
    return 0;
}
