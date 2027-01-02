/**
 * @file when_all.hpp
 * @brief 零分配结构化并发组合子（when_all / when_any）
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 提供面向真实生产异步扇出的 `when_all`（变参元组与动态容器）与 `when_any`：
 * - `when_all(Task<Ts>...)`：零堆分配、零包装协程，控制块与子任务直写结果槽全部内联在父协程帧上，
 *   支持对称转移进入首个子任务并在最后一个子任务完成时直接对称转移返回父协程。
 * - `when_all(std::vector<Task<T>>)` / `when_all(std::span<Task<T>>)`：零包装协程批量并发扇出。
 * - `when_any(...)`：引用计数共享完成态，首个完成任务立即恢复父协程，剩余后台任务安全排空无悬垂引用。
 */

#ifndef GALAY_KERNEL_WHEN_ALL_HPP
#define GALAY_KERNEL_WHEN_ALL_HPP

#include "task.h"
#include "scheduler.hpp"

#include <array>
#include <atomic>
#include <coroutine>
#include <cstddef>
#include <expected>
#include <limits>
#include <memory>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace galay::kernel
{

template <typename T>
struct WhenAnyResult
{
    std::size_t index = 0;
    std::expected<T, detail::TaskResultError> value;
};

namespace detail
{

inline std::coroutine_handle<> resume_parent_from_combinator(TaskRef&& parent,
                                                             Scheduler* parent_scheduler,
                                                             bool allow_symmetric) noexcept
{
    if (!parent.is_valid()) {
        return std::noop_coroutine();
    }
    TaskState* parent_state = parent.state();
    TaskRef* keepalive_slot = current_resume_keepalive_slot();
    if (allow_symmetric &&
        keepalive_slot != nullptr &&
        parent_state != nullptr &&
        parent_scheduler != nullptr &&
        current_scheduler() == parent_scheduler &&
        !parent_state->is_done(std::memory_order_relaxed) &&
        parent_state->m_handle != nullptr &&
        (parent_state->m_runtime == nullptr || parent_state->m_runtime == current_runtime())) {
        const std::coroutine_handle<> handle = parent_state->m_handle;
        parent_state->m_resume_queue_claimed.store(false, std::memory_order_relaxed);
        parent_state->m_queued.store(false, std::memory_order_release);
        *keepalive_slot = std::move(parent);
        swap_current_task_state(parent_state);
        return handle;
    }

    if (!request_task_resume(parent)) {
        if (parent_state != nullptr &&
            parent_scheduler != nullptr &&
            !parent_state->is_done() &&
            current_scheduler() == parent_scheduler) {
            bool expected = false;
            if (parent_state->m_queued.compare_exchange_strong(
                    expected,
                    true,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                if (!parent_scheduler->schedule_deferred(parent)) {
                    parent_state->m_queued.store(false, std::memory_order_release);
                }
            }
        }
    }
    return std::noop_coroutine();
}

template <typename T>
std::expected<T, TaskResultError> extract_branch_result(Task<T>& task,
                                                        DirectTaskResultSlot<T>& slot)
{
    if constexpr (!std::is_void_v<T>) {
        if (slot.constructed) {
            auto* state = TaskAccess::task_ref(task).state();
            if (state != nullptr) {
                if (state->has_result_error()) {
                    slot.reset();
                    return std::unexpected(state->result_error());
                }
                if (!state->try_mark_result_consumed()) {
                    slot.reset();
                    return std::unexpected(TaskResultError(TaskResultErrorCode::kAlreadyConsumed));
                }
                state->set_result_storage_kind(TaskState::ResultStorageKind::Empty);
            }
            T out = std::move(slot.value);
            slot.reset();
            return out;
        }
    }
    return TaskAccess::take_result(task);
}

class EmptyWhenAllAwaitable
{
public:
    bool await_ready() const noexcept { return true; }
    void await_suspend(std::coroutine_handle<>) const noexcept {}
    std::tuple<> await_resume() const noexcept { return {}; }
};

template <typename... Ts>
class WhenAllTupleAwaitable : private TaskCompletionWaiter
{
public:
    using ResultTuple = std::tuple<std::expected<Ts, TaskResultError>...>;

    explicit WhenAllTupleAwaitable(Task<Ts>&&... tasks) noexcept
        : TaskCompletionWaiter{&WhenAllTupleAwaitable::on_branch_complete}
        , m_tasks(std::move(tasks)...)
    {
    }

    WhenAllTupleAwaitable(WhenAllTupleAwaitable&& other) noexcept
        : TaskCompletionWaiter{&WhenAllTupleAwaitable::on_branch_complete}
        , m_tasks(std::move(other.m_tasks))
    {
    }

    WhenAllTupleAwaitable(const WhenAllTupleAwaitable&) = delete;
    WhenAllTupleAwaitable& operator=(const WhenAllTupleAwaitable&) = delete;
    WhenAllTupleAwaitable& operator=(WhenAllTupleAwaitable&&) = delete;

    bool await_ready() const noexcept
    {
        return all_already_done(std::index_sequence_for<Ts...>{});
    }

    template <typename Promise>
    std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> handle) noexcept
    {
        const TaskRef& waiting_ref = handle.promise().task_ref_view();
        TaskState* parent_state = waiting_ref.state();
        Scheduler* scheduler = parent_state != nullptr ? parent_state->m_scheduler : nullptr;
        if (parent_state == nullptr || scheduler == nullptr) {
            fail_unscheduled_children(std::index_sequence_for<Ts...>{});
            return handle;
        }

        m_parent = TaskRef(parent_state, true);
        root_id = parent_state->await_root_id();
        m_parent_scheduler = scheduler;
        m_allow_symmetric = (current_scheduler() == scheduler);
        // 初始额外加 1 作为启动门控，防止早完成的子任务在全部提交完毕前提前恢复父协程。
        m_remaining.store(1, std::memory_order_relaxed);

        std::coroutine_handle<> direct_first = std::noop_coroutine();
        TaskState* direct_first_state = nullptr;
        launch_branches(parent_state, scheduler, direct_first, direct_first_state,
                        std::index_sequence_for<Ts...>{});

        if (m_remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            m_parent = TaskRef{};
            return handle;
        }
        if (direct_first_state != nullptr) {
            swap_current_task_state(direct_first_state);
        }
        return direct_first;
    }

    ResultTuple await_resume()
    {
        return collect_results(std::index_sequence_for<Ts...>{});
    }

private:
    static std::coroutine_handle<> on_branch_complete(TaskCompletionWaiter* base) noexcept
    {
        auto* self = static_cast<WhenAllTupleAwaitable*>(base);
        if (self->m_remaining.fetch_sub(1, std::memory_order_acq_rel) != 1) {
            return std::noop_coroutine();
        }
        return resume_parent_from_combinator(
            std::move(self->m_parent), self->m_parent_scheduler, self->m_allow_symmetric);
    }

    template <std::size_t... Is>
    bool all_already_done(std::index_sequence<Is...>) const noexcept
    {
        return ((!std::get<Is>(m_tasks).is_valid() || std::get<Is>(m_tasks).done()) && ...);
    }

    template <std::size_t... Is>
    void fail_unscheduled_children(std::index_sequence<Is...>) noexcept
    {
        (fail_one_unscheduled(std::get<Is>(m_tasks)), ...);
    }

    template <typename U>
    static void fail_one_unscheduled(Task<U>& task) noexcept
    {
        const TaskRef& ref = TaskAccess::task_ref(task);
        if (ref.is_valid() && !task.done()) {
            store_task_error(ref.state(), TaskResultError(TaskResultErrorCode::kScheduleFailed));
            complete_task_state(ref.state());
        }
    }

    template <std::size_t... Is>
    void launch_branches(TaskState* parent_state,
                         Scheduler* scheduler,
                         std::coroutine_handle<>& direct_first,
                         TaskState*& direct_first_state,
                         std::index_sequence<Is...>) noexcept
    {
        (launch_single_branch<Is>(parent_state, scheduler, direct_first, direct_first_state), ...);
    }

    template <std::size_t Index>
    void launch_single_branch(TaskState* parent_state,
                              Scheduler* scheduler,
                              std::coroutine_handle<>& direct_first,
                              TaskState*& direct_first_state) noexcept
    {
        auto& task = std::get<Index>(m_tasks);
        using ElemT = std::tuple_element_t<Index, std::tuple<Ts...>>;
        const TaskRef& child_ref = TaskAccess::task_ref(task);
        if (!child_ref.is_valid() || task.done()) {
            return;
        }

        TaskState* child_state = child_ref.state();
        inherit_task_runtime(child_state, parent_state->m_runtime);
        inherit_task_context(child_state, parent_state);
        if (child_state->m_scheduler == nullptr) {
            child_state->m_scheduler = scheduler;
        }

        const bool same_scheduler_thread =
            (child_state->m_scheduler == scheduler &&
             current_scheduler() == scheduler &&
             child_state->m_handle != nullptr &&
             (child_state->m_runtime == nullptr || child_state->m_runtime == current_runtime()));

        if constexpr (!std::is_void_v<ElemT>) {
            if (same_scheduler_thread) {
                child_state->set_caller_result_slot(static_cast<void*>(&std::get<Index>(m_slots)));
            }
        }
        child_state->m_completion_waiter = static_cast<TaskCompletionWaiter*>(this);
        m_remaining.fetch_add(1, std::memory_order_relaxed);

        if (same_scheduler_thread && direct_first == std::noop_coroutine()) {
            child_state->m_resume_queue_claimed.store(false, std::memory_order_relaxed);
            child_state->m_queued.store(false, std::memory_order_release);
            direct_first = child_state->m_handle;
            direct_first_state = child_state;
            return;
        }

        if (!child_state->m_scheduler->schedule(child_ref)) {
            child_state->set_caller_result_slot(nullptr);
            child_state->m_completion_waiter = nullptr;
            store_task_error(child_state, TaskResultError(TaskResultErrorCode::kScheduleFailed));
            complete_task_state(child_state);
            m_remaining.fetch_sub(1, std::memory_order_acq_rel);
        }
    }

    template <std::size_t... Is>
    ResultTuple collect_results(std::index_sequence<Is...>)
    {
        return ResultTuple{extract_branch_result(std::get<Is>(m_tasks), std::get<Is>(m_slots))...};
    }

    std::tuple<Task<Ts>...> m_tasks;
    std::tuple<DirectTaskResultSlot<Ts>...> m_slots;
    TaskRef m_parent;
    Scheduler* m_parent_scheduler = nullptr;
    std::atomic<std::size_t> m_remaining{0};
    bool m_allow_symmetric = false;
};

template <typename T>
class WhenAllRangeAwaitable : private TaskCompletionWaiter
{
public:
    using ElementResult = std::expected<T, TaskResultError>;

    explicit WhenAllRangeAwaitable(std::vector<Task<T>>&& tasks)
        : TaskCompletionWaiter{&WhenAllRangeAwaitable::on_branch_complete}
        , m_owned_tasks(std::move(tasks))
        , m_tasks(m_owned_tasks)
    {
        try {
            m_slots.resize(m_tasks.size());
        } catch (...) {
            m_slots.clear();
        }
    }

    explicit WhenAllRangeAwaitable(std::span<Task<T>> tasks)
        : TaskCompletionWaiter{&WhenAllRangeAwaitable::on_branch_complete}
        , m_tasks(tasks)
    {
        try {
            m_slots.resize(m_tasks.size());
        } catch (...) {
            m_slots.clear();
        }
    }

    WhenAllRangeAwaitable(WhenAllRangeAwaitable&& other) noexcept
        : TaskCompletionWaiter{&WhenAllRangeAwaitable::on_branch_complete}
        , m_owned_tasks(std::move(other.m_owned_tasks))
        , m_tasks(m_owned_tasks.empty() ? other.m_tasks : std::span<Task<T>>(m_owned_tasks))
        , m_slots(std::move(other.m_slots))
    {
    }

    WhenAllRangeAwaitable(const WhenAllRangeAwaitable&) = delete;
    WhenAllRangeAwaitable& operator=(const WhenAllRangeAwaitable&) = delete;
    WhenAllRangeAwaitable& operator=(WhenAllRangeAwaitable&&) = delete;

    bool await_ready() const noexcept
    {
        for (const auto& task : m_tasks) {
            if (task.is_valid() && !task.done()) {
                return false;
            }
        }
        return true;
    }

    template <typename Promise>
    std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> handle) noexcept
    {
        const TaskRef& waiting_ref = handle.promise().task_ref_view();
        TaskState* parent_state = waiting_ref.state();
        Scheduler* scheduler = parent_state != nullptr ? parent_state->m_scheduler : nullptr;
        if (parent_state == nullptr || scheduler == nullptr) {
            for (auto& task : m_tasks) {
                const TaskRef& ref = TaskAccess::task_ref(task);
                if (ref.is_valid() && !task.done()) {
                    store_task_error(ref.state(), TaskResultError(TaskResultErrorCode::kScheduleFailed));
                    complete_task_state(ref.state());
                }
            }
            return handle;
        }

        m_parent = TaskRef(parent_state, true);
        root_id = parent_state->await_root_id();
        m_parent_scheduler = scheduler;
        m_allow_symmetric = (current_scheduler() == scheduler);
        m_remaining.store(1, std::memory_order_relaxed);

        std::coroutine_handle<> direct_first = std::noop_coroutine();
        TaskState* direct_first_state = nullptr;
        for (std::size_t i = 0; i < m_tasks.size(); ++i) {
            auto& task = m_tasks[i];
            const TaskRef& child_ref = TaskAccess::task_ref(task);
            if (!child_ref.is_valid() || task.done()) {
                continue;
            }
            TaskState* child_state = child_ref.state();
            inherit_task_runtime(child_state, parent_state->m_runtime);
            inherit_task_context(child_state, parent_state);
            if (child_state->m_scheduler == nullptr) {
                child_state->m_scheduler = scheduler;
            }

            const bool same_scheduler_thread =
                (child_state->m_scheduler == scheduler &&
                 current_scheduler() == scheduler &&
                 child_state->m_handle != nullptr &&
                 (child_state->m_runtime == nullptr || child_state->m_runtime == current_runtime()));

            if constexpr (!std::is_void_v<T>) {
                if (same_scheduler_thread && i < m_slots.size()) {
                    child_state->set_caller_result_slot(static_cast<void*>(&m_slots[i]));
                }
            }
            child_state->m_completion_waiter = static_cast<TaskCompletionWaiter*>(this);
            m_remaining.fetch_add(1, std::memory_order_relaxed);

            if (same_scheduler_thread && direct_first == std::noop_coroutine()) {
                child_state->m_resume_queue_claimed.store(false, std::memory_order_relaxed);
                child_state->m_queued.store(false, std::memory_order_release);
                direct_first = child_state->m_handle;
                direct_first_state = child_state;
                continue;
            }

            if (!child_state->m_scheduler->schedule(child_ref)) {
                child_state->set_caller_result_slot(nullptr);
                child_state->m_completion_waiter = nullptr;
                store_task_error(child_state, TaskResultError(TaskResultErrorCode::kScheduleFailed));
                complete_task_state(child_state);
                m_remaining.fetch_sub(1, std::memory_order_acq_rel);
            }
        }

        if (m_remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            m_parent = TaskRef{};
            return handle;
        }
        if (direct_first_state != nullptr) {
            swap_current_task_state(direct_first_state);
        }
        return direct_first;
    }

    std::vector<ElementResult> await_resume()
    {
        std::vector<ElementResult> results;
        try {
            results.reserve(m_tasks.size());
            for (std::size_t i = 0; i < m_tasks.size(); ++i) {
                if (i < m_slots.size()) {
                    results.push_back(extract_branch_result(m_tasks[i], m_slots[i]));
                } else {
                    results.push_back(TaskAccess::take_result(m_tasks[i]));
                }
            }
        } catch (...) {
            results.clear();
        }
        return results;
    }

private:
    struct MovableSlot : DirectTaskResultSlot<T>
    {
        MovableSlot() noexcept = default;
        MovableSlot(MovableSlot&& other) noexcept
        {
            if constexpr (!std::is_void_v<T>) {
                if (other.constructed) {
                    this->emplace(std::move(other.value));
                    other.reset();
                }
            }
        }
        MovableSlot& operator=(MovableSlot&&) = delete;
    };

    static std::coroutine_handle<> on_branch_complete(TaskCompletionWaiter* base) noexcept
    {
        auto* self = static_cast<WhenAllRangeAwaitable*>(base);
        if (self->m_remaining.fetch_sub(1, std::memory_order_acq_rel) != 1) {
            return std::noop_coroutine();
        }
        return resume_parent_from_combinator(
            std::move(self->m_parent), self->m_parent_scheduler, self->m_allow_symmetric);
    }

    std::vector<Task<T>> m_owned_tasks;
    std::span<Task<T>> m_tasks;
    std::vector<MovableSlot> m_slots;
    TaskRef m_parent;
    Scheduler* m_parent_scheduler = nullptr;
    std::atomic<std::size_t> m_remaining{0};
    bool m_allow_symmetric = false;
};

template <typename T>
class WhenAnySharedState
{
public:
    static constexpr std::size_t kNoWinner = std::numeric_limits<std::size_t>::max();

    struct BranchEntry : TaskCompletionWaiter
    {
        WhenAnySharedState* owner = nullptr;
        std::size_t index = 0;
        Task<T> task;

        BranchEntry()
            : TaskCompletionWaiter{&WhenAnySharedState::on_branch_complete}
        {
        }
        BranchEntry(WhenAnySharedState* s, std::size_t idx, Task<T>&& t) noexcept
            : TaskCompletionWaiter{&WhenAnySharedState::on_branch_complete}
            , owner(s)
            , index(idx)
            , task(std::move(t))
        {
        }
        BranchEntry(BranchEntry&& other) noexcept = default;
        BranchEntry& operator=(BranchEntry&& other) noexcept = default;
    };

    explicit WhenAnySharedState(std::vector<Task<T>>&& tasks)
    {
        m_branches.reserve(tasks.size());
        for (std::size_t i = 0; i < tasks.size(); ++i) {
            m_branches.emplace_back(this, i, std::move(tasks[i]));
        }
    }

    void retain() noexcept
    {
        m_refs.fetch_add(1, std::memory_order_relaxed);
    }

    void release() noexcept
    {
        if (m_refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            delete this;
        }
    }

    std::size_t find_ready_winner() noexcept
    {
        for (std::size_t i = 0; i < m_branches.size(); ++i) {
            if (!m_branches[i].task.is_valid() || m_branches[i].task.done()) {
                m_winner.store(i, std::memory_order_release);
                return i;
            }
        }
        return kNoWinner;
    }

    static std::coroutine_handle<> on_branch_complete(TaskCompletionWaiter* base) noexcept
    {
        auto* branch = static_cast<BranchEntry*>(base);
        auto* self = branch->owner;
        std::coroutine_handle<> next = std::noop_coroutine();

        std::size_t expected = kNoWinner;
        if (self->m_winner.compare_exchange_strong(
                expected,
                branch->index,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            uint8_t gate_expected = kGatePublishing;
            if (!self->m_gate.compare_exchange_strong(
                    gate_expected,
                    kGateWonBeforeSuspend,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                if (gate_expected == kGateSuspended) {
                    next = resume_parent_from_combinator(
                        std::move(self->m_parent), self->m_parent_scheduler, self->m_allow_symmetric);
                }
            }
        }

        self->release();
        return next;
    }

    static constexpr uint8_t kGatePublishing = 0;
    static constexpr uint8_t kGateSuspended = 1;
    static constexpr uint8_t kGateWonBeforeSuspend = 2;

    std::vector<BranchEntry> m_branches;
    TaskRef m_parent;
    Scheduler* m_parent_scheduler = nullptr;
    std::atomic<std::size_t> m_refs{1};
    std::atomic<std::size_t> m_winner{kNoWinner};
    std::atomic<uint8_t> m_gate{kGatePublishing};
    bool m_allow_symmetric = false;
};

template <typename T>
class WhenAnyAwaitable
{
public:
    explicit WhenAnyAwaitable(std::vector<Task<T>>&& tasks) noexcept
    {
        try {
            m_state = new WhenAnySharedState<T>(std::move(tasks));
        } catch (...) {
            m_state = nullptr;
        }
    }

    ~WhenAnyAwaitable()
    {
        if (m_state != nullptr) {
            m_state->release();
        }
    }

    WhenAnyAwaitable(WhenAnyAwaitable&& other) noexcept
        : m_state(std::exchange(other.m_state, nullptr))
    {
    }

    WhenAnyAwaitable(const WhenAnyAwaitable&) = delete;
    WhenAnyAwaitable& operator=(const WhenAnyAwaitable&) = delete;
    WhenAnyAwaitable& operator=(WhenAnyAwaitable&&) = delete;

    bool await_ready() noexcept
    {
        if (m_state == nullptr || m_state->m_branches.empty()) {
            return true;
        }
        return m_state->find_ready_winner() != WhenAnySharedState<T>::kNoWinner;
    }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) noexcept
    {
        if (m_state == nullptr || m_state->m_branches.empty()) {
            return false;
        }
        if (m_state->find_ready_winner() != WhenAnySharedState<T>::kNoWinner) {
            return false;
        }

        const TaskRef& waiting_ref = handle.promise().task_ref_view();
        TaskState* parent_state = waiting_ref.state();
        Scheduler* scheduler = parent_state != nullptr ? parent_state->m_scheduler : nullptr;
        if (parent_state == nullptr || scheduler == nullptr) {
            return false;
        }

        auto* state = m_state;
        state->m_parent = TaskRef(parent_state, true);
        state->m_parent_scheduler = scheduler;
        state->m_allow_symmetric = false;

        const auto root_id = parent_state->await_root_id();
        for (auto& branch : state->m_branches) {
            branch.root_id = root_id;
            const TaskRef& child_ref = TaskAccess::task_ref(branch.task);
            TaskState* child_state = child_ref.state();
            inherit_task_runtime(child_state, parent_state->m_runtime);
            inherit_task_context(child_state, parent_state);
            if (child_state->m_scheduler == nullptr) {
                child_state->m_scheduler = scheduler;
            }
            state->retain();
            child_state->m_completion_waiter = static_cast<TaskCompletionWaiter*>(&branch);
            if (!child_state->m_scheduler->schedule(child_ref)) {
                child_state->m_completion_waiter = nullptr;
                store_task_error(child_state, TaskResultError(TaskResultErrorCode::kScheduleFailed));
                complete_task_state(child_state);
                std::size_t expected = WhenAnySharedState<T>::kNoWinner;
                if (state->m_winner.compare_exchange_strong(
                        expected,
                        branch.index,
                        std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    state->m_gate.store(WhenAnySharedState<T>::kGateWonBeforeSuspend,
                                        std::memory_order_release);
                }
                state->release();
            }
        }

        uint8_t gate_expected = WhenAnySharedState<T>::kGatePublishing;
        if (state->m_gate.compare_exchange_strong(
                gate_expected,
                WhenAnySharedState<T>::kGateSuspended,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            return true;
        }
        state->m_parent = TaskRef{};
        return false;
    }

    WhenAnyResult<T> await_resume()
    {
        if (m_state == nullptr || m_state->m_branches.empty()) {
            return WhenAnyResult<T>{
                0,
                std::unexpected(TaskResultError(TaskResultErrorCode::kInvalidState)),
            };
        }
        const std::size_t winner = m_state->m_winner.load(std::memory_order_acquire);
        if (winner >= m_state->m_branches.size()) {
            return WhenAnyResult<T>{
                0,
                std::unexpected(TaskResultError(TaskResultErrorCode::kScheduleFailed)),
            };
        }
        return WhenAnyResult<T>{
            winner,
            TaskAccess::take_result(m_state->m_branches[winner].task),
        };
    }

private:
    WhenAnySharedState<T>* m_state = nullptr;
};

} // namespace detail

inline detail::EmptyWhenAllAwaitable when_all() noexcept
{
    return {};
}

template <typename... Ts>
requires (sizeof...(Ts) > 0)
inline detail::WhenAllTupleAwaitable<Ts...> when_all(Task<Ts>... tasks) noexcept
{
    return detail::WhenAllTupleAwaitable<Ts...>(std::move(tasks)...);
}

template <typename T>
inline detail::WhenAllRangeAwaitable<T> when_all(std::vector<Task<T>> tasks)
{
    return detail::WhenAllRangeAwaitable<T>(std::move(tasks));
}

template <typename T>
inline detail::WhenAllRangeAwaitable<T> when_all(std::span<Task<T>> tasks)
{
    return detail::WhenAllRangeAwaitable<T>(tasks);
}

template <typename T>
inline detail::WhenAnyAwaitable<T> when_any(std::vector<Task<T>> tasks)
{
    return detail::WhenAnyAwaitable<T>(std::move(tasks));
}

template <typename T, typename... Rest>
requires (std::same_as<T, Rest> && ...)
inline detail::WhenAnyAwaitable<T> when_any(Task<T> first, Task<Rest>... rest)
{
    std::vector<Task<T>> tasks;
    try {
        tasks.reserve(1 + sizeof...(Rest));
        tasks.push_back(std::move(first));
        (tasks.push_back(std::move(rest)), ...);
    } catch (...) {
        tasks.clear();
    }
    return detail::WhenAnyAwaitable<T>(std::move(tasks));
}

} // namespace galay::kernel

#endif // GALAY_KERNEL_WHEN_ALL_HPP
