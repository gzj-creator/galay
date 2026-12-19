/**
 * @file parallel.h
 * @brief 面向同步 CPU 工作的结构化并行执行。
 *
 * 首个版本保持节点接口精简：图节点是返回 `void` 或
 * `std::expected<void, ParallelError>` 的不挂起可调用对象。节点以
 * ParallelWorkItem 提交，而不是以 Task<void> 提交，因此图不会为每个节点
 * 分配协程帧。
 */

#ifndef GALAY_KERNEL_PARALLEL_H
#define GALAY_KERNEL_PARALLEL_H

#include "parallel_scheduler.h"
#include "../core/runtime.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <coroutine>
#include <expected>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

namespace galay::kernel
{

enum class ParallelErrorCode : std::uint8_t {
    kNone,
    kInvalidGraph,
    kCycleDetected,
    kInvalidNode,
    kDuplicateDependency,
    kAllocationFailed,
    kSchedulerUnavailable,
    kScheduleFailed,
    kWorkFailed,
    kTaskFailed,
    kSkipped,
};

/**
 * @brief 并行图返回的错误。
 * @details 如果存在非跳过错误，`node()` 返回最先报告该错误的节点。
 *          `kSkipped` 仅作为内部传播标记，不会被选为图的首个错误。
 */
class ParallelError
{
public:
    static constexpr std::size_t kNoNode = std::numeric_limits<std::size_t>::max();

    constexpr ParallelError() noexcept = default;

    constexpr explicit ParallelError(ParallelErrorCode code,
                                     std::size_t node = kNoNode) noexcept
        : m_code(code),
          m_node(node)
    {
    }

    constexpr ParallelErrorCode code() const noexcept { return m_code; }
    constexpr std::size_t node() const noexcept { return m_node; }
    constexpr bool has_error() const noexcept { return m_code != ParallelErrorCode::kNone; }

    std::string_view message() const noexcept
    {
        switch (m_code) {
        case ParallelErrorCode::kNone:
            return "parallel execution completed";
        case ParallelErrorCode::kInvalidGraph:
            return "parallel graph is invalid";
        case ParallelErrorCode::kCycleDetected:
            return "parallel graph contains a cycle";
        case ParallelErrorCode::kInvalidNode:
            return "parallel graph node is invalid";
        case ParallelErrorCode::kDuplicateDependency:
            return "parallel graph dependency already exists";
        case ParallelErrorCode::kAllocationFailed:
            return "parallel execution allocation failed";
        case ParallelErrorCode::kSchedulerUnavailable:
            return "parallel execution has no parallel scheduler";
        case ParallelErrorCode::kScheduleFailed:
            return "parallel work could not be scheduled";
        case ParallelErrorCode::kWorkFailed:
            return "parallel work returned an error";
        case ParallelErrorCode::kTaskFailed:
            return "parallel task returned an error";
        case ParallelErrorCode::kSkipped:
            return "parallel work was skipped after a predecessor failed";
        }
        return "unknown parallel error";
    }

private:
    ParallelErrorCode m_code = ParallelErrorCode::kNone;
    std::size_t m_node = kNoNode;
};

namespace detail
{

/**
 * @brief 元素类型固定、可增长且增长过程不会抛异常的存储。
 * @details 图中只存储指针和节点 ID，因此使用可平凡复制的缓冲区即可。
 *          容量不足时由 `push_back` 报告失败，不让错误逃逸出返回
 *          `expected` 的图 API。
 */
template <typename T>
class NoThrowVector
{
    static_assert(std::is_trivially_copyable_v<T>);

public:
    NoThrowVector() noexcept = default;
    NoThrowVector(const NoThrowVector&) = delete;
    NoThrowVector& operator=(const NoThrowVector&) = delete;

    NoThrowVector(NoThrowVector&& other) noexcept
        : m_data(std::move(other.m_data)),
          m_size(other.m_size),
          m_capacity(other.m_capacity)
    {
        other.m_size = 0;
        other.m_capacity = 0;
    }

    NoThrowVector& operator=(NoThrowVector&& other) noexcept
    {
        if (this != &other) {
            m_data = std::move(other.m_data);
            m_size = other.m_size;
            m_capacity = other.m_capacity;
            other.m_size = 0;
            other.m_capacity = 0;
        }
        return *this;
    }

    bool push_back(const T& value) noexcept
    {
        if (m_size == m_capacity && !grow()) {
            return false;
        }
        m_data[m_size++] = value;
        return true;
    }

    std::size_t size() const noexcept { return m_size; }
    bool empty() const noexcept { return m_size == 0; }

    T& operator[](std::size_t index) noexcept { return m_data[index]; }
    const T& operator[](std::size_t index) const noexcept { return m_data[index]; }

    T* begin() noexcept { return m_data ? m_data.get() : nullptr; }
    T* end() noexcept { return m_data ? m_data.get() + m_size : nullptr; }
    const T* begin() const noexcept { return m_data ? m_data.get() : nullptr; }
    const T* end() const noexcept { return m_data ? m_data.get() + m_size : nullptr; }

private:
    bool grow() noexcept
    {
        const auto max = std::numeric_limits<std::size_t>::max();
        const auto next_capacity = m_capacity == 0
            ? std::size_t{4}
            : (m_capacity > max / 2 ? max : m_capacity * 2);
        if (next_capacity <= m_capacity || next_capacity > max / sizeof(T)) {
            return false;
        }

        std::unique_ptr<T[]> next(new (std::nothrow) T[next_capacity]);
        if (!next) {
            return false;
        }
        if (m_size != 0) {
            std::copy_n(m_data.get(), m_size, next.get());
        }
        m_data = std::move(next);
        m_capacity = next_capacity;
        return true;
    }

    std::unique_ptr<T[]> m_data;
    std::size_t m_size = 0;
    std::size_t m_capacity = 0;
};

class ParallelState;
class ParallelAwaitable;

} // namespace detail

/**
 * @brief 并行图使用的类型擦除同步工作项。
 * @details 可调用对象由该对象持有，最多只会被调用一次。它必须支持
 *          `noexcept` 调用，并返回 `void` 或
 *          `std::expected<void, ParallelError>`。
 */
class ParallelWork
{
public:
    static constexpr std::size_t kInlineBytes = 32;
    using Invoke = ParallelError (*)(void* object) noexcept;
    using Destroy = void (*)(void* object) noexcept;
    using Relocate = void (*)(void* dst, void* src) noexcept;

    constexpr ParallelWork() noexcept = default;

    ParallelWork(const ParallelWork&) = delete;
    ParallelWork& operator=(const ParallelWork&) = delete;

    ParallelWork(ParallelWork&& other) noexcept
    {
        move_from(std::move(other));
    }

    ParallelWork& operator=(ParallelWork&& other) noexcept
    {
        if (this != &other) {
            reset();
            move_from(std::move(other));
        }
        return *this;
    }

    ~ParallelWork() { reset(); }

    bool valid() const noexcept
    {
        return m_invoke != nullptr && m_destroy != nullptr;
    }

    ParallelError invoke() noexcept
    {
        if (!valid()) {
            return ParallelError(ParallelErrorCode::kAllocationFailed);
        }
        return m_invoke(storage_ptr());
    }

    void reset() noexcept
    {
        if (m_invoke != nullptr && m_destroy != nullptr) {
            m_destroy(storage_ptr());
        }
        clear();
    }

    template <typename F>
    static ParallelWork make(F&& function) noexcept
    {
        using Fn = std::decay_t<F>;
        using Result = std::invoke_result_t<Fn&>;
        static_assert(std::is_same_v<Result, void> ||
                          std::is_same_v<Result, std::expected<void, ParallelError>>,
                      "parallel::work requires void or expected<void, ParallelError>");

        struct Model {
            explicit Model(Fn&& value) noexcept(std::is_nothrow_move_constructible_v<Fn>)
                : function(std::move(value))
            {
            }

            Fn function;
        };

        static_assert(std::is_nothrow_move_constructible_v<Fn>,
                      "parallel::work callable must be nothrow movable");
        static_assert(std::is_nothrow_constructible_v<Fn, F&&>,
                      "parallel::work callable construction must be noexcept");
        static_assert(std::is_nothrow_invocable_v<Fn&>,
                      "parallel::work callable must be noexcept");

        constexpr Invoke kInvokeFn = [](void* object) noexcept {
            auto& callable = static_cast<Model*>(object)->function;
            if constexpr (std::is_same_v<Result, void>) {
                std::invoke(callable);
                return ParallelError{};
            } else {
                auto outcome = std::invoke(callable);
                if (outcome.has_value()) {
                    return ParallelError{};
                }
                return outcome.error();
            }
        };

        ParallelWork result;
        if constexpr (sizeof(Model) <= kInlineBytes &&
                      alignof(Model) <= alignof(std::max_align_t)) {
            new (result.m_inline) Model(Fn(std::forward<F>(function)));
            result.m_heap = nullptr;
            result.m_invoke = kInvokeFn;
            result.m_destroy = [](void* object) noexcept {
                static_cast<Model*>(object)->~Model();
            };
            result.m_relocate = [](void* dst, void* src) noexcept {
                new (dst) Model(std::move(*static_cast<Model*>(src)));
                static_cast<Model*>(src)->~Model();
            };
            return result;
        } else {
            auto* model = ::galay::utils::make_raw_nothrow<Model>(Fn(std::forward<F>(function)));
            if (model == nullptr) {
                return {};
            }
            result.m_heap = model;
            result.m_invoke = kInvokeFn;
            result.m_destroy = [](void* object) noexcept {
                delete static_cast<Model*>(object);
            };
            result.m_relocate = nullptr;
            return result;
        }
    }

private:
    friend class detail::ParallelState;

    void* storage_ptr() noexcept
    {
        return m_heap != nullptr ? m_heap : static_cast<void*>(m_inline);
    }

    void move_from(ParallelWork&& other) noexcept
    {
        if (!other.valid()) {
            return;
        }
        m_invoke = other.m_invoke;
        m_destroy = other.m_destroy;
        m_relocate = other.m_relocate;
        if (other.m_heap != nullptr) {
            m_heap = std::exchange(other.m_heap, nullptr);
        } else {
            m_heap = nullptr;
            other.m_relocate(m_inline, other.m_inline);
        }
        other.clear();
    }

    void clear() noexcept
    {
        m_heap = nullptr;
        m_invoke = nullptr;
        m_destroy = nullptr;
        m_relocate = nullptr;
    }

    alignas(std::max_align_t) std::byte m_inline[kInlineBytes]{};
    void* m_heap = nullptr;
    Invoke m_invoke = nullptr;
    Destroy m_destroy = nullptr;
    Relocate m_relocate = nullptr;
};

/**
 * @brief 封装不挂起的 CPU 可调用对象，且不创建协程。
 * @param function 要执行的函数
 * @return 封装指定可调用对象的并行工作项
 * @note 可调用对象必须是 `noexcept`，并返回 `void` 或
 *       `std::expected<void, ParallelError>`。
 */
template <typename F>
ParallelWork make_parallel_work(F&& function) noexcept
{
    return ParallelWork::make(std::forward<F>(function));
}

using ParallelNodeId = std::size_t;

/**
 * @brief 生命周期受限的同步 CPU 工作 DAG。
 *
 * 必须在等待 `parallel(std::move(graph))` 之前添加节点。`then(a, b)`
 * 为 `a` 到 `b` 添加一条边；只有所有前驱节点成功完成后才会提交 `b`。
 * 前驱节点失败时，其仍处于 pending 状态的后代节点会被跳过。只有所有
 * 节点都进入终态（包括 rejected 和 skipped）后，图结果才会发布。
 */
class ParallelGraph
{
public:
    static constexpr ParallelNodeId kInvalidNode = ParallelError::kNoNode;

    ParallelGraph() = default;
    ~ParallelGraph() { clear(); }
    ParallelGraph(const ParallelGraph&) = delete;
    ParallelGraph& operator=(const ParallelGraph&) = delete;
    ParallelGraph(ParallelGraph&& other) noexcept
        : m_nodes(std::move(other.m_nodes)),
          m_sealed(other.m_sealed)
    {
        other.m_sealed = false;
    }

    ParallelGraph& operator=(ParallelGraph&& other) noexcept
    {
        if (this != &other) {
            clear();
            m_nodes = std::move(other.m_nodes);
            m_sealed = other.m_sealed;
            other.m_sealed = false;
        }
        return *this;
    }

    std::expected<ParallelNodeId, ParallelError> add(ParallelWork work) noexcept
    {
        if (m_sealed) {
            return std::unexpected(ParallelError(ParallelErrorCode::kInvalidGraph));
        }
        if (!work.valid()) {
            return std::unexpected(ParallelError(ParallelErrorCode::kAllocationFailed));
        }

        const auto id = m_nodes.size();
        auto* node = new (std::nothrow) Node(std::move(work));
        if (node == nullptr || !m_nodes.push_back(node)) {
            delete node;
            return std::unexpected(ParallelError(ParallelErrorCode::kAllocationFailed));
        }
        return id;
    }

    template <typename F>
    std::expected<ParallelNodeId, ParallelError> add(F&& function) noexcept
    {
        return add(make_parallel_work(std::forward<F>(function)));
    }

    std::expected<void, ParallelError> then(ParallelNodeId predecessor,
                                            ParallelNodeId successor) noexcept
    {
        if (m_sealed) {
            return std::unexpected(ParallelError(ParallelErrorCode::kInvalidGraph));
        }
        if (!valid_node(predecessor) || !valid_node(successor) || predecessor == successor) {
            return std::unexpected(ParallelError(ParallelErrorCode::kInvalidNode));
        }

        auto& successors = m_nodes[predecessor]->successors;
        if (std::find(successors.begin(), successors.end(), successor) != successors.end()) {
            return std::unexpected(ParallelError(ParallelErrorCode::kDuplicateDependency));
        }

        if (!successors.push_back(successor)) {
            return std::unexpected(ParallelError(ParallelErrorCode::kAllocationFailed));
        }
        ++m_nodes[successor]->predecessor_count;
        return {};
    }

    std::size_t size() const noexcept { return m_nodes.size(); }
    bool empty() const noexcept { return m_nodes.empty(); }

private:
    enum class NodeState : std::uint8_t {
        kPending,
        kRunning,
        kSucceeded,
        kFailed,
        kSkipped,
        kRejected,
    };

    struct Node {
        explicit Node(ParallelWork value) noexcept
            : work(std::move(value))
        {
        }

        ParallelWork work;
        detail::NoThrowVector<ParallelNodeId> successors;
        std::size_t predecessor_count = 0;
        std::atomic<std::size_t> pending_predecessors{0};
        std::atomic<NodeState> state{NodeState::kPending};
        Node* validation_next = nullptr;
        ParallelNodeId skip_next = ParallelError::kNoNode;
        ParallelError error{};
    };

    friend class detail::ParallelState;
    friend class detail::ParallelAwaitable;

    bool valid_node(ParallelNodeId id) const noexcept
    {
        return id < m_nodes.size();
    }

    std::expected<void, ParallelError> validate() noexcept
    {
        if (m_nodes.empty()) {
            return {};
        }

        // 复用每个节点的临时状态，不再分配临时入度数组和就绪队列。
        // await_suspend() 是 noexcept 的，因此验证不能存在分配失败路径。
        // 队列使用每个节点中的临时链接实现侵入式管理，使验证复杂度保持
        // 在线性 O(节点数 + 边数) 范围内。
        Node* ready_head = nullptr;
        Node* ready_tail = nullptr;
        const auto enqueue_ready = [&ready_head, &ready_tail](Node* node) noexcept {
            node->validation_next = nullptr;
            if (ready_tail != nullptr) {
                ready_tail->validation_next = node;
            } else {
                ready_head = node;
            }
            ready_tail = node;
        };

        for (auto* node : m_nodes) {
            node->pending_predecessors.store(node->predecessor_count,
                                             std::memory_order_relaxed);
            node->state.store(NodeState::kPending, std::memory_order_relaxed);
            node->validation_next = nullptr;
            if (node->predecessor_count == 0) {
                enqueue_ready(node);
            }
        }

        std::size_t visited = 0;
        while (ready_head != nullptr) {
            auto* node = ready_head;
            ready_head = node->validation_next;
            if (ready_head == nullptr) {
                ready_tail = nullptr;
            }
            node->validation_next = nullptr;

            node->state.store(NodeState::kSucceeded, std::memory_order_relaxed);
            ++visited;
            for (const auto successor : node->successors) {
                auto* next = m_nodes[successor];
                if (next->pending_predecessors.fetch_sub(
                        1, std::memory_order_relaxed) == 1) {
                    enqueue_ready(next);
                }
            }
        }

        // 临时字段不属于图的公开状态。在返回环错误或封存图之前先将其重置。
        for (auto* node : m_nodes) {
            node->state.store(NodeState::kPending, std::memory_order_relaxed);
            node->pending_predecessors.store(0, std::memory_order_relaxed);
            node->validation_next = nullptr;
        }

        if (visited != m_nodes.size()) {
            return std::unexpected(ParallelError(ParallelErrorCode::kCycleDetected));
        }
        return {};
    }

    void clear() noexcept
    {
        for (auto* node : m_nodes) {
            delete node;
        }
    }

    detail::NoThrowVector<Node*> m_nodes;
    bool m_sealed = false;
};

namespace detail
{

class ParallelState
{
public:
    ParallelState(ParallelGraph&& graph,
                  TaskRef parent,
                  Runtime* runtime,
                  Scheduler* parent_scheduler) noexcept
        : m_graph(std::move(graph)),
          m_parent(std::move(parent)),
          m_runtime(runtime),
          m_parent_scheduler(parent_scheduler),
          m_remaining(m_graph.size() + 1)
    {
        m_graph.m_sealed = true;
        for (auto* node : m_graph.m_nodes) {
            node->pending_predecessors.store(node->predecessor_count,
                                             std::memory_order_relaxed);
        }
    }

    ParallelState(const ParallelState&) = delete;
    ParallelState& operator=(const ParallelState&) = delete;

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

    [[nodiscard]] bool start_and_arm() noexcept
    {
        for (ParallelNodeId id = 0; id < m_graph.m_nodes.size(); ++id) {
            if (m_graph.m_nodes[id]->predecessor_count == 0) {
                submit_node(id);
            }
        }
        // Release the arming guard token (+1). If all nodes already completed before
        // await_suspend finishes, complete inline without waking parent prematurely.
        if (m_remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            m_completed.store(true, std::memory_order_release);
            m_parent = TaskRef{};
            return false;
        }
        return true;
    }

    bool completed() const noexcept
    {
        return m_completed.load(std::memory_order_acquire);
    }

    std::expected<void, ParallelError> result() const noexcept
    {
        const auto error_node = m_first_error_node.load(std::memory_order_acquire);
        if (error_node == ParallelError::kNoNode) {
            return {};
        }

        const auto& error = m_graph.m_nodes[error_node]->error;
        if (error.node() != ParallelError::kNoNode) {
            return std::unexpected(error);
        }
        return std::unexpected(ParallelError(error.code(), error_node));
    }

private:
    static void run_work(void* context, std::size_t index) noexcept
    {
        static_cast<ParallelState*>(context)->run_node(index);
    }

    static void release_work(void* context) noexcept
    {
        static_cast<ParallelState*>(context)->release();
    }

    ParallelWorkItem make_work(ParallelNodeId id) noexcept
    {
        retain();
        return ParallelWorkItem(this, id, &run_work, &release_work);
    }

    ParallelScheduler* choose_scheduler() noexcept
    {
        if (m_runtime != nullptr) {
            if (auto* scheduler = m_runtime->get_next_parallel_scheduler(); scheduler != nullptr) {
                return scheduler;
            }
        }

        if (m_parent_scheduler != nullptr && m_parent_scheduler->type() == kParallelScheduler) {
            return static_cast<ParallelScheduler*>(m_parent_scheduler);
        }
        return nullptr;
    }

    void submit_node(ParallelNodeId id) noexcept
    {
        auto& node = *m_graph.m_nodes[id];
        auto expected = ParallelGraph::NodeState::kPending;
        if (!node.state.compare_exchange_strong(expected,
                                                ParallelGraph::NodeState::kRunning,
                                                std::memory_order_acq_rel,
                                                std::memory_order_acquire)) {
            return;
        }

        auto* scheduler = choose_scheduler();
        if (scheduler == nullptr) {
            terminalize_running(id,
                               ParallelGraph::NodeState::kRejected,
                               ParallelError(ParallelErrorCode::kSchedulerUnavailable, id));
            return;
        }

        auto work = make_work(id);
        if (!scheduler->schedule_work(std::move(work))) {
            terminalize_running(id,
                               ParallelGraph::NodeState::kRejected,
                               ParallelError(ParallelErrorCode::kScheduleFailed, id));
        }
    }

    void run_node(ParallelNodeId id) noexcept
    {
        auto& node = *m_graph.m_nodes[id];
        const auto error = node.work.invoke();
        if (error.has_error()) {
            terminalize_running(id,
                               ParallelGraph::NodeState::kFailed,
                               error.code() == ParallelErrorCode::kNone
                                   ? ParallelError(ParallelErrorCode::kWorkFailed, id)
                                   : ParallelError(error.code(), id));
            return;
        }
        terminalize_running(id, ParallelGraph::NodeState::kSucceeded, {});
    }

    void terminalize_running(ParallelNodeId id,
                            ParallelGraph::NodeState terminal_state,
                            ParallelError error) noexcept
    {
        auto& node = *m_graph.m_nodes[id];
        auto expected = ParallelGraph::NodeState::kRunning;
        if (!node.state.compare_exchange_strong(expected,
                                                terminal_state,
                                                std::memory_order_acq_rel,
                                                std::memory_order_acquire)) {
            return;
        }

        node.error = error;
        node.state.store(terminal_state, std::memory_order_release);
        if (error.has_error() && error.code() != ParallelErrorCode::kSkipped) {
            record_error(id);
        }
        finish_node(id, terminal_state == ParallelGraph::NodeState::kSucceeded);
    }

    void skip_node(ParallelNodeId id, ParallelError cause) noexcept
    {
        const auto try_claim_skip = [this](ParallelNodeId target, ParallelError reason) noexcept -> bool {
            auto& candidate = *m_graph.m_nodes[target];
            auto expected = ParallelGraph::NodeState::kPending;
            if (!candidate.state.compare_exchange_strong(expected,
                                                         ParallelGraph::NodeState::kSkipped,
                                                         std::memory_order_acq_rel,
                                                         std::memory_order_acquire)) {
                return false;
            }
            candidate.error = ParallelError(ParallelErrorCode::kSkipped, reason.node());
            candidate.state.store(ParallelGraph::NodeState::kSkipped, std::memory_order_release);
            candidate.skip_next = ParallelError::kNoNode;
            return true;
        };

        if (!try_claim_skip(id, cause)) {
            return;
        }

        ParallelNodeId head = id;
        ParallelNodeId tail = id;
        std::size_t skipped_count = 0;

        while (head != ParallelError::kNoNode) {
            const ParallelNodeId current_id = head;
            auto& current = *m_graph.m_nodes[current_id];
            head = current.skip_next;
            current.skip_next = ParallelError::kNoNode;
            if (head == ParallelError::kNoNode) {
                tail = ParallelError::kNoNode;
            }

            ++skipped_count;
            const auto current_cause = current.error;
            for (const auto successor : current.successors) {
                if (try_claim_skip(successor, current_cause)) {
                    if (tail != ParallelError::kNoNode) {
                        m_graph.m_nodes[tail]->skip_next = successor;
                    } else {
                        head = successor;
                    }
                    tail = successor;
                }
            }
        }

        complete_remaining_batch(skipped_count);
    }

    void finish_node(ParallelNodeId id, bool succeeded) noexcept
    {
        auto& node = *m_graph.m_nodes[id];
        if (succeeded) {
            for (const auto successor : node.successors) {
                auto& next = *m_graph.m_nodes[successor];
                const auto previous = next.pending_predecessors.fetch_sub(
                    1, std::memory_order_acq_rel);
                if (previous == 1) {
                    submit_node(successor);
                }
            }
        } else {
            const auto cause = node.error;
            for (const auto successor : node.successors) {
                skip_node(successor, cause);
            }
        }

        complete_remaining_batch(1);
    }

    void complete_remaining_batch(std::size_t count) noexcept
    {
        if (count == 0) {
            return;
        }
        if (m_remaining.fetch_sub(count, std::memory_order_acq_rel) == count) {
            m_completed.store(true, std::memory_order_release);
            // ParallelState 同时持有 parent state。恢复 parent 之前先移出该引用，
            // 避免 owner scheduler 停止时恢复被拒绝，留下
            // parent frame -> ParallelState -> parent state 的引用环。
            TaskRef parent = std::move(m_parent);
            const auto resume_result =
                detail::request_task_resume_state_detailed(parent.state());
            if (resume_result == detail::TaskResumeResult::kRejected) {
                // 最后一个节点完成前 owner scheduler 可能已经停止，导致无法进行
                // owner-only resume。直接向挂起的 parent 发布失败，让 join/wait
                // 观察到终态结果，而不是永久等待。
                auto* parent_state = parent.state();
                if (parent_state != nullptr &&
                    !parent_state->is_done()) {
                    store_task_error(parent_state,
                                   TaskResultError(
                                       TaskResultErrorCode::kResumeFailed));
                    complete_task_state(parent_state);
                }
            }
        }
    }

    void record_error(ParallelNodeId id) noexcept
    {
        auto expected = ParallelError::kNoNode;
        (void)m_first_error_node.compare_exchange_strong(expected,
                                                          id,
                                                          std::memory_order_acq_rel,
                                                          std::memory_order_acquire);
    }

    ParallelGraph m_graph;
    TaskRef m_parent;
    Runtime* m_runtime = nullptr;
    Scheduler* m_parent_scheduler = nullptr;
    std::atomic<std::size_t> m_refs{1};
    std::atomic<std::size_t> m_remaining{0};
    std::atomic<std::size_t> m_first_error_node{ParallelError::kNoNode};
    std::atomic<bool> m_completed{false};
};

class ParallelAwaitable
{
public:
    explicit ParallelAwaitable(ParallelGraph graph) noexcept
        : m_graph(std::move(graph))
    {
    }

    ParallelAwaitable(const ParallelAwaitable&) = delete;
    ParallelAwaitable& operator=(const ParallelAwaitable&) = delete;

    ParallelAwaitable(ParallelAwaitable&& other) noexcept
        : m_graph(std::move(other.m_graph)),
          m_state(other.m_state),
          m_inline_error(other.m_inline_error)
    {
        other.m_state = nullptr;
        other.m_inline_error = {};
    }

    ParallelAwaitable& operator=(ParallelAwaitable&& other) noexcept
    {
        if (this != &other) {
            release_state();
            m_graph = std::move(other.m_graph);
            m_state = other.m_state;
            m_inline_error = other.m_inline_error;
            other.m_state = nullptr;
            other.m_inline_error = {};
        }
        return *this;
    }

    ~ParallelAwaitable() { release_state(); }

    bool await_ready() const noexcept
    {
        return m_graph.empty();
    }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) noexcept
    {
        const auto valid = m_graph.validate();
        if (!valid.has_value()) {
            m_inline_error = valid.error();
            return false;
        }

        const TaskRef parent = handle.promise().task_ref_view();
        if (!parent.is_valid() || parent.belong_scheduler() == nullptr) {
            m_inline_error = ParallelError(ParallelErrorCode::kSchedulerUnavailable);
            return false;
        }

        if (m_graph.m_nodes.size() == 1 &&
            parent.belong_scheduler()->type() == kParallelScheduler) {
            const auto error = m_graph.m_nodes[0]->work.invoke();
            if (error.has_error()) {
                m_inline_error = ParallelError(error.code(), 0);
            }
            return false;
        }

        auto* state = new (std::nothrow) ParallelState(
            std::move(m_graph),
            parent,
            detail::task_runtime(parent),
            parent.belong_scheduler());
        if (state == nullptr) {
            m_inline_error = ParallelError(ParallelErrorCode::kAllocationFailed);
            return false;
        }
        state->retain();
        m_state = state;
        const bool should_suspend = state->start_and_arm();
        state->release();
        return should_suspend;
    }

    std::expected<void, ParallelError> await_resume() const noexcept
    {
        if (m_state == nullptr) {
            if (m_inline_error.has_error()) {
                return std::unexpected(m_inline_error);
            }
            return {};
        }
        return m_state->result();
    }

private:
    void release_state() noexcept
    {
        if (m_state != nullptr) {
            m_state->release();
            m_state = nullptr;
        }
    }

    ParallelGraph m_graph;
    ParallelState* m_state = nullptr;
    ParallelError m_inline_error{};
};

} // namespace detail

/**
 * @brief 在 Runtime 的 parallel scheduler 上等待依赖图完成。
 * @param graph 任务依赖图
 * @return detail::ParallelAwaitable 等待体，通过 co_await 执行并取得操作结果
 * @details parent 协程只会恢复一次，并且只有在所有图节点都进入终态
 *          （succeeded、failed、skipped 或 rejected）后才会恢复。
 */
inline detail::ParallelAwaitable parallel(ParallelGraph graph) noexcept
{
    return detail::ParallelAwaitable(std::move(graph));
}

} // namespace galay::kernel

#endif // GALAY_KERNEL_PARALLEL_H
