/**
 * @file io_ready_queue.hpp
 * @brief IO 就绪队列：本地 LIFO 槽与 FIFO 就绪环形队列、跨线程注入和恢复接纳。
 * @note 本地消费仅限 owner 线程；跨线程生产通过注入和 resume 队列完成。
 */
#ifndef GALAY_KERNEL_IO_READY_QUEUE_HPP
#define GALAY_KERNEL_IO_READY_QUEUE_HPP

#include "scheduler.hpp"
#include "../../galay-utils/common/cache_line.hpp"
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <utility>
#include <vector>
#include <galay/thirdparty/concurrentqueue/moodycamel/concurrentqueue.h>

namespace galay::kernel {

/**
 * @brief owner 线程独占的 FIFO 本地就绪环形队列
 * @details 只由所属 IO 调度器线程读写，不使用原子操作；支持远端批量搬运的有界
 *          `push_back` 和 owner 本地路径的按需倍增 `push_back_grow`，确保本地
 *          任务与 `co_yield` 绝不退化回跨线程注入队列。
 */
class LocalReadyRing {
public:
    static constexpr size_t kCapacity = 4096;

    explicit LocalReadyRing(size_t initial_capacity = kCapacity)
        : m_capacity(normalize_capacity(initial_capacity))
        , m_mask(m_capacity - 1)
        , m_slots(std::make_unique<uintptr_t[]>(m_capacity))
    {
    }

    ~LocalReadyRing() {
        clear();
    }

    LocalReadyRing(const LocalReadyRing&) = delete;
    LocalReadyRing& operator=(const LocalReadyRing&) = delete;

    bool push_back(detail::ReadyEntry& entry) noexcept {
        if (!entry.is_valid() || m_size == m_capacity) {
            return false;
        }
        m_slots[m_tail & m_mask] = entry.encoded();
        ++m_tail;
        ++m_size;
        entry.clear();
        return true;
    }

    bool push_back(TaskRef&& task) {
        if (!task.is_valid()) {
            return false;
        }
        detail::ReadyEntry entry(std::move(task));
        if (push_back(entry)) {
            return true;
        }
        task = detail::ready_entry_to_task_ref(entry);
        return false;
    }

    bool push_back_grow(detail::ReadyEntry& entry) noexcept {
        if (!entry.is_valid()) {
            return false;
        }
        if (m_size == m_capacity && !grow()) {
            return false;
        }
        m_slots[m_tail & m_mask] = entry.encoded();
        ++m_tail;
        ++m_size;
        entry.clear();
        return true;
    }

    bool pop_front(detail::ReadyEntry& out) noexcept {
        if (m_size == 0) {
            return false;
        }
        out = detail::ReadyEntry::from_encoded(m_slots[m_head & m_mask]);
        ++m_head;
        --m_size;
        return true;
    }

    bool pop_front(TaskRef& out) {
        detail::ReadyEntry entry;
        if (!pop_front(entry)) {
            return false;
        }
        if (!entry.is_cpp_task()) {
            if (!push_back_grow(entry)) {
                detail::release_ready_entry(entry);
            }
            return false;
        }
        out = detail::ready_entry_to_task_ref(entry);
        return true;
    }

    size_t size() const noexcept {
        return m_size;
    }

    size_t capacity() const noexcept {
        return m_capacity;
    }

    size_t remaining_capacity() const noexcept {
        return m_capacity - m_size;
    }

    bool empty() const noexcept {
        return m_size == 0;
    }

    void clear() noexcept {
        while (m_size > 0) {
            detail::ReadyEntry entry =
                detail::ReadyEntry::from_encoded(m_slots[m_head & m_mask]);
            ++m_head;
            --m_size;
            detail::release_ready_entry(entry);
        }
        m_head = 0;
        m_tail = 0;
    }

private:
    static size_t normalize_capacity(size_t requested) noexcept {
        size_t cap = 1;
        while (cap < requested) {
            cap <<= 1;
        }
        return cap;
    }

    bool grow() noexcept {
        if (m_capacity == 0 || m_capacity > (std::numeric_limits<size_t>::max() >> 1)) {
            return false;
        }
        const size_t new_capacity = m_capacity << 1;
        auto* raw_slots = new (std::nothrow) uintptr_t[new_capacity];
        if (raw_slots == nullptr) {
            return false;
        }
        std::unique_ptr<uintptr_t[]> new_slots(raw_slots);
        for (size_t i = 0; i < m_size; ++i) {
            new_slots[i] = m_slots[(m_head + i) & m_mask];
        }
        m_slots = std::move(new_slots);
        m_capacity = new_capacity;
        m_mask = new_capacity - 1;
        m_head = 0;
        m_tail = m_size;
        return true;
    }

    size_t m_capacity = kCapacity;
    size_t m_mask = kCapacity - 1;
    std::unique_ptr<uintptr_t[]> m_slots;
    size_t m_head = 0;
    size_t m_tail = 0;
    size_t m_size = 0;
};

/**
 * @brief IO 调度器执行线程的本地状态
 * @details 保存本地 LIFO 槽、FIFO 环形队列、跨线程注入缓冲以及 LIFO 调度策略状态。
 * 该结构仅应在所属调度器线程内访问；`ready_inject_queue` 允许其他线程安全地注入 ready entry。
 */
struct IOReadyQueue {
    /**
     * @brief 构造工作线程局部队列状态
     * @param inject_batch_size 单次从跨线程注入队列中批量拉取的最大数量
     * @param lifo_limit 连续走 LIFO 槽位的最大次数，超过后回退到 FIFO
     * @param inject_interval 轮询多少次本地任务后检查一次注入队列
     * @param local_ring_capacity 本地 FIFO 环形队列初始容量
     */
    explicit IOReadyQueue(size_t inject_batch_size = GALAY_SCHEDULER_BATCH_SIZE,
                          uint32_t lifo_limit = 8,
                          uint32_t inject_interval = 8,
                          size_t local_ring_capacity = LocalReadyRing::kCapacity)
        : local_ring(local_ring_capacity)
        , ready_inject_buffer(std::max<size_t>(1, inject_batch_size))
        , lifo_poll_limit(lifo_limit)
        , inject_check_interval(inject_interval)
    {
    }

    ~IOReadyQueue()
    {
        clear_pending_ready_entries();
    }

    void resize_inject_buffer(size_t inject_batch_size) {
        ready_inject_buffer.resize(std::max<size_t>(1, inject_batch_size));
    }

    bool schedule_local(TaskRef task) noexcept {
        if (!task.is_valid()) {
            return false;
        }
        return schedule_local(detail::ReadyEntry(std::move(task)));
    }

    bool schedule_local(detail::ReadyEntry entry) noexcept {
        if (!entry.is_valid()) {
            return false;
        }
        if (lifo_enabled) {
            if (ready_lifo_slot.has_value()) {
                detail::ReadyEntry deferred = std::move(*ready_lifo_slot);
                if (!local_ring.push_back_grow(deferred)) {
                    ready_lifo_slot = std::move(deferred);
                    detail::release_ready_entry(entry);
                    return false;
                }
                ready_lifo_slot.reset();
            }
            ready_lifo_slot = std::move(entry);
            return true;
        }
        if (!local_ring.push_back_grow(entry)) {
            detail::release_ready_entry(entry);
            return false;
        }
        return true;
    }

    bool schedule_local_deferred(TaskRef task) noexcept {
        if (!task.is_valid()) {
            return false;
        }
        return schedule_local_deferred(detail::ReadyEntry(std::move(task)));
    }

    bool schedule_local_deferred(detail::ReadyEntry entry) noexcept {
        if (!entry.is_valid()) {
            return false;
        }
        // 直接追加到 owner 本地 FIFO 环形队列尾部，避免跨线程队列原子操作与尾延迟。
        if (!local_ring.push_back_grow(entry)) {
            detail::release_ready_entry(entry);
            return false;
        }
        return true;
    }

    std::optional<bool> schedule_injected(TaskRef task) {
        if (!task.is_valid()) {
            return std::nullopt;
        }
        return schedule_injected(detail::ReadyEntry(std::move(task)));
    }

    std::optional<bool> schedule_injected(detail::ReadyEntry entry) {
        if (!entry.is_valid()) {
            return std::nullopt;
        }
        normal_inject_outstanding.fetch_add(1, std::memory_order_acq_rel);
        const bool was_empty =
            injected_outstanding.fetch_add(1, std::memory_order_seq_cst) == 0;
        if (!ready_inject_queue.enqueue(std::move(entry))) {
            normal_inject_outstanding.fetch_sub(1, std::memory_order_acq_rel);
            injected_outstanding.fetch_sub(1, std::memory_order_acq_rel);
            detail::release_ready_entry(entry);
            return std::nullopt;
        }
        return was_empty;
    }

    std::optional<bool> schedule_resume(TaskRef task) noexcept {
        if (!task.is_valid()) {
            return std::nullopt;
        }
        const bool was_empty =
            injected_outstanding.fetch_add(1, std::memory_order_seq_cst) == 0;
        if (!ready_resume_queue.push(std::move(task))) {
            injected_outstanding.fetch_sub(1, std::memory_order_acq_rel);
            return std::nullopt;
        }
        return was_empty;
    }

    void close_resume_admission() noexcept {
        ready_resume_queue.close();
    }

    [[nodiscard]] bool reopen_resume_admission() noexcept {
        return ready_resume_local == nullptr && ready_resume_queue.reopen();
    }

    /**
     * @brief 将跨线程注入队列与 resume 队列中的任务按 FIFO 顺序搬运到本地环形队列
     * @return 实际拉取并转移到本地队列的任务数量
     */
    size_t drain_injected() {
        const bool remote_pending = injected_outstanding.load(std::memory_order_acquire) != 0;
        const bool normal_pending = normal_inject_outstanding.load(std::memory_order_acquire) != 0;
        const bool resume_pending = has_pending_resume();
        if (!remote_pending && !normal_pending && !resume_pending) {
            return 0;
        }
        if (ready_inject_buffer.empty()) {
            return 0;
        }
        const size_t remaining = local_ring.remaining_capacity();
        if (remaining == 0) {
            return 0;
        }
        size_t normal_capacity = remaining;
        if (resume_pending) {
            if (remaining > 1) {
                normal_capacity = remaining - 1;
            } else if (prefer_resume_on_single_slot) {
                normal_capacity = 0;
            }
        }
        size_t count = 0;
        if (normal_pending && normal_capacity > 0) {
            const size_t target =
                std::min(normal_capacity, ready_inject_buffer.size());
            count = ready_inject_queue.try_dequeue_bulk(ready_inject_buffer.data(), target);
            if (count > 0) {
                normal_inject_outstanding.fetch_sub(count, std::memory_order_acq_rel);
                injected_outstanding.fetch_sub(count, std::memory_order_acq_rel);
            }
        }
        // local_ring 为原生 FIFO，按出队顺序直接入队，无需逆序搬运。
        for (size_t i = 0; i < count; ++i) {
            detail::ReadyEntry entry = std::move(ready_inject_buffer[i]);
            if (!local_ring.push_back(entry) && !local_ring.push_back_grow(entry)) {
                detail::release_ready_entry(entry);
            }
        }

        size_t resume_count = 0;
        if (count < remaining) {
            if (ready_resume_local == nullptr) {
                ready_resume_local = detail::TaskResumeQueue::reverse(
                    ready_resume_queue.take_all());
            }
            const size_t resume_limit = remaining - count;
            while (ready_resume_local != nullptr && resume_count < resume_limit) {
                TaskRef task = detail::TaskResumeQueue::pop_front(ready_resume_local);
                detail::ReadyEntry entry(std::move(task));
                if (!local_ring.push_back(entry)) {
                    TaskRef restored = detail::ready_entry_to_task_ref(entry);
                    TaskState* state =
                        detail::TaskRefStorageAccess::release_state(restored);
                    state->m_resume_queue_next = ready_resume_local;
                    ready_resume_local = state;
                    break;
                }
                ++resume_count;
            }
        }
        if (resume_count > 0) {
            injected_outstanding.fetch_sub(resume_count, std::memory_order_acq_rel);
        }
        if (remaining == 1 && resume_pending) {
            if (resume_count > 0) {
                prefer_resume_on_single_slot = false;
            } else if (count > 0) {
                prefer_resume_on_single_slot = true;
            }
        }
        polls_since_inject = 0;
        return count + resume_count;
    }

    bool has_pending_injected() const {
        return injected_outstanding.load(std::memory_order_seq_cst) > 0;
    }

    bool has_pending_normal_injected() const noexcept {
        return normal_inject_outstanding.load(std::memory_order_acquire) > 0;
    }

    bool has_pending_resume() const noexcept {
        return ready_resume_local != nullptr || !ready_resume_queue.empty();
    }

    bool should_check_injected() const {
        return polls_since_inject >= inject_check_interval;
    }

    bool has_local_work() const {
        return ready_lifo_slot.has_value() || !local_ring.empty();
    }

    void prepare_for_run() {
        if (lifo_enabled && ready_lifo_slot.has_value() && consecutive_lifo_polls >= lifo_poll_limit) {
            detail::ReadyEntry deferred = std::move(*ready_lifo_slot);
            if (!local_ring.push_back_grow(deferred)) {
                ready_lifo_slot = std::move(deferred);
                return;
            }
            ready_lifo_slot.reset();
            lifo_enabled = false;
            consecutive_lifo_polls = 0;
        }
    }

    bool pop_next(detail::ReadyEntry& out) {
        prepare_for_run();

        if (ready_lifo_slot.has_value()) {
            out = std::move(*ready_lifo_slot);
            ready_lifo_slot.reset();
            ++consecutive_lifo_polls;
            ++polls_since_inject;
            return true;
        }

        if (local_ring.pop_front(out)) {
            lifo_enabled = true;
            consecutive_lifo_polls = 0;
            ++polls_since_inject;
            return true;
        }

        return false;
    }

    bool pop_next(TaskRef& out) {
        detail::ReadyEntry entry;
        if (!pop_next(entry)) {
            return false;
        }
        if (!entry.is_cpp_task()) {
            // schedule_local 失败时内部已释放 entry，避免泄漏。
            (void)schedule_local(std::move(entry));
            return false;
        }
        out = detail::ready_entry_to_task_ref(entry);
        return true;
    }

    std::optional<detail::ReadyEntry> ready_lifo_slot;  ///< 语言中立 LIFO ready 槽位
    LocalReadyRing local_ring;                          ///< owner 线程独占 FIFO 本地就绪环形队列
    std::vector<detail::ReadyEntry> ready_inject_buffer;  ///< ready_inject_queue 批量转移缓冲
    TaskState* ready_resume_local = nullptr;  ///< owner 已摘取、尚未搬入本地队列的恢复链
    uint32_t consecutive_lifo_polls = 0;  ///< 连续命中 ready_lifo_slot 的次数
    uint32_t lifo_poll_limit = 8;  ///< 允许连续走 LIFO 的最大次数
    uint32_t polls_since_inject = 0;  ///< 距离上次检查 ready_inject_queue 已轮询的任务数
    uint32_t inject_check_interval = 8;  ///< 检查 ready_inject_queue 的轮询间隔
    bool lifo_enabled = true;  ///< 是否允许优先从 ready_lifo_slot 取任务
    bool prefer_resume_on_single_slot = true;  ///< 普通注入与 resume 同时积压时轮换最后一个本地槽

    alignas(::galay::utils::kCacheLineSize) detail::TaskResumeQueue ready_resume_queue;  ///< Waker 专用无分配跨线程恢复队列
    alignas(::galay::utils::kCacheLineSize) std::atomic<uint64_t> injected_outstanding{0};  ///< 尚未搬运到本地队列的跨线程远端任务总数（含注入与恢复）
    std::atomic<uint64_t> normal_inject_outstanding{0};  ///< 尚未搬运的 ready_inject_queue 普通注入任务数
    alignas(::galay::utils::kCacheLineSize) moodycamel::ConcurrentQueue<detail::ReadyEntry> ready_inject_queue;  ///< 跨线程注入队列

private:
    void clear_pending_ready_entries() noexcept {
        ready_lifo_slot.reset();
        local_ring.clear();

        detail::ReadyEntry entry;
        while (ready_inject_queue.try_dequeue(entry)) {
            detail::release_ready_entry(entry);
        }
        for (auto& buffered : ready_inject_buffer) {
            detail::release_ready_entry(buffered);
        }
        detail::TaskResumeQueue::release_all(ready_resume_local);
        ready_resume_local = nullptr;
        detail::TaskResumeQueue::release_all(ready_resume_queue.take_all());
        normal_inject_outstanding.store(0, std::memory_order_release);
        injected_outstanding.store(0, std::memory_order_release);
    }
};

} // namespace galay::kernel
#endif
