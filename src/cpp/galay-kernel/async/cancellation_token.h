/**
 * @file cancellation_token.h
 * @brief 无锁协作式取消令牌（CancellationSource / CancellationToken / CancellationRegistration）
 * @author galay-kernel
 * @version 1.2.0
 *
 * @details 提供零阻塞锁、协程友好的协作式取消原语：
 * - 单原子字编码取消哨兵与等待者/回调 Treiber 栈，无丢唤醒竞争；
 * - 支持 RAII 反注册句柄 `CancellationRegistration`（并发回调执行中安全等待完成）与惰性无锁压缩回收，
 *   避免长生命周期父令牌下 `create_linked()` / `register_callback()` / 提前销毁 `cancelled()` 造成节点无限累积或悬挂唤醒；
 * - 遵守无异常与无阻塞锁工程准则。
 */

#ifndef GALAY_KERNEL_CANCELLATION_TOKEN_H
#define GALAY_KERNEL_CANCELLATION_TOKEN_H

#include "../core/waker.h"

#include <atomic>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <new>
#include <thread>
#include <utility>

namespace galay::kernel
{

namespace detail
{

inline uint64_t current_cancellation_thread_tag() noexcept
{
    static std::atomic<uint64_t> g_next_tag{1};
    thread_local const uint64_t t_tag =
        g_next_tag.fetch_add(1, std::memory_order_relaxed);
    return t_tag;
}

inline void cancellation_spin_pause(uint32_t& spins) noexcept
{
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
    asm volatile("yield" ::: "memory");
#endif
    if (++spins >= 64u) {
        spins = 0;
        std::this_thread::yield();
    }
}

struct CancellationNode
{
    static constexpr uint8_t kActive = 0;
    static constexpr uint8_t kExecuting = 1;
    static constexpr uint8_t kInactive = 2;

    CancellationNode* next = nullptr;
    Waker waker{};
    std::function<void()> callback{};
    bool has_callback = false;
    std::atomic<uint8_t> state{kActive};
    std::atomic<uint64_t> executing_owner{0};
    std::atomic<uint32_t> refs{1};

    void retain() noexcept
    {
        refs.fetch_add(1, std::memory_order_relaxed);
    }

    static void release(CancellationNode* node) noexcept
    {
        if (node != nullptr && node->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            delete node;
        }
    }
};

class CancellationState
{
public:
    static constexpr uintptr_t kCancelledSentinel = 1u;
    static constexpr size_t kCompactThreshold = 32u;

    CancellationState() noexcept = default;

    ~CancellationState()
    {
        unregister_parent();
        wait_compaction();
        uintptr_t head = m_head.exchange(kCancelledSentinel, std::memory_order_acq_rel);
        if (head == kCancelledSentinel) {
            return;
        }
        auto* node = reinterpret_cast<CancellationNode*>(head);
        while (node != nullptr) {
            auto* next = node->next;
            uint8_t expected = CancellationNode::kActive;
            if (node->state.compare_exchange_strong(
                    expected,
                    CancellationNode::kInactive,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                node->callback = {};
                node->waker = {};
            }
            CancellationNode::release(node);
            node = next;
        }
    }

    bool is_cancelled() const noexcept
    {
        return m_head.load(std::memory_order_acquire) == kCancelledSentinel;
    }

    bool cancel() noexcept
    {
        unregister_parent();
        wait_compaction();
        uintptr_t head = m_head.exchange(kCancelledSentinel, std::memory_order_acq_rel);
        if (head == kCancelledSentinel) {
            return false;
        }
        m_dead_count.store(0, std::memory_order_relaxed);
        drain_and_fire(reinterpret_cast<CancellationNode*>(head));
        // 若压缩线程在交换 m_head 前已摘取局部链表，等待其触发完存活回调后再返回。
        wait_compaction();
        return true;
    }

    /// @brief 尝试入栈等待节点（栈持有 1 份引用）；若已取消返回 false（不接管栈引用）
    bool push_node(CancellationNode* node) noexcept
    {
        uintptr_t head = m_head.load(std::memory_order_acquire);
        for (;;) {
            if (head == kCancelledSentinel) {
                return false;
            }
            node->next = reinterpret_cast<CancellationNode*>(head);
            if (m_head.compare_exchange_weak(
                    head,
                    reinterpret_cast<uintptr_t>(node),
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                return true;
            }
        }
    }

    /// @brief 反注册指定节点；若回调正由其他线程执行则等待其结束，避免回调捕获悬垂
    void unregister(CancellationNode* node) noexcept
    {
        if (node == nullptr) {
            return;
        }
        uint8_t expected = CancellationNode::kActive;
        if (!node->state.compare_exchange_strong(
                expected,
                CancellationNode::kInactive,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            if (node->has_callback &&
                expected == CancellationNode::kExecuting &&
                node->executing_owner.load(std::memory_order_acquire) !=
                    current_cancellation_thread_tag()) {
                uint32_t spins = 0;
                while (node->state.load(std::memory_order_acquire) ==
                       CancellationNode::kExecuting) {
                    cancellation_spin_pause(spins);
                }
            }
            return;
        }
        node->callback = {};
        node->waker = {};
        const size_t dead = m_dead_count.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (dead >= kCompactThreshold && !is_cancelled()) {
            try_compact();
        }
    }

    void bind_parent(std::shared_ptr<CancellationState> parent, CancellationNode* parent_node) noexcept
    {
        m_parent_state = std::move(parent);
        m_parent_node.store(parent_node, std::memory_order_release);
    }

    void clear_parent_unpushed() noexcept
    {
        auto* parent_node = m_parent_node.exchange(nullptr, std::memory_order_acq_rel);
        m_parent_state.reset();
        if (parent_node != nullptr) {
            CancellationNode::release(parent_node);
        }
    }

private:
    void unregister_parent() noexcept
    {
        auto* parent_node = m_parent_node.exchange(nullptr, std::memory_order_acq_rel);
        if (parent_node != nullptr) {
            if (m_parent_state) {
                m_parent_state->unregister(parent_node);
                m_parent_state.reset();
            }
            CancellationNode::release(parent_node);
        }
    }

    void wait_compaction() noexcept
    {
        const uint64_t my_tag = current_cancellation_thread_tag();
        uint64_t owner = m_compacting_owner.load(std::memory_order_acquire);
        if (owner == 0 || owner == my_tag) {
            return;
        }
        uint32_t spins = 0;
        while ((owner = m_compacting_owner.load(std::memory_order_acquire)) != 0 &&
               owner != my_tag) {
            cancellation_spin_pause(spins);
        }
    }

    void finish_compaction() noexcept
    {
        m_compacting_owner.store(0, std::memory_order_release);
    }

    static void drain_and_fire(CancellationNode* head) noexcept
    {
        CancellationNode* prev = nullptr;
        auto* curr = head;
        while (curr != nullptr) {
            auto* next = curr->next;
            curr->next = prev;
            prev = curr;
            curr = next;
        }

        const uint64_t my_tag = current_cancellation_thread_tag();
        curr = prev;
        while (curr != nullptr) {
            auto* next = curr->next;
            curr->executing_owner.store(my_tag, std::memory_order_release);
            uint8_t expected = CancellationNode::kActive;
            if (curr->state.compare_exchange_strong(
                    expected,
                    CancellationNode::kExecuting,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                auto cb = std::move(curr->callback);
                auto waker = std::move(curr->waker);
                if (cb) {
                    try {
                        cb();
                    } catch (...) {
                    }
                    cb = {};
                }
                curr->state.store(CancellationNode::kInactive, std::memory_order_release);
                waker.wake_up();
                waker = {};
            }
            CancellationNode::release(curr);
            curr = next;
        }
    }

    void try_compact() noexcept
    {
        const uint64_t my_tag = current_cancellation_thread_tag();
        uint64_t expected_owner = 0;
        if (!m_compacting_owner.compare_exchange_strong(
                expected_owner,
                my_tag,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            return;
        }

        if (is_cancelled()) {
            finish_compaction();
            return;
        }

        uintptr_t head = m_head.load(std::memory_order_acquire);
        while (head != 0 && head != kCancelledSentinel) {
            if (m_head.compare_exchange_weak(
                    head,
                    0,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                break;
            }
        }

        if (head == 0 || head == kCancelledSentinel) {
            finish_compaction();
            return;
        }

        // 逆序恢复原始入栈顺序，重新压回时保持 FIFO 公平性。
        CancellationNode* reversed = nullptr;
        size_t reclaimed = 0;
        auto* curr = reinterpret_cast<CancellationNode*>(head);
        while (curr != nullptr) {
            auto* next = curr->next;
            if (curr->state.load(std::memory_order_acquire) != CancellationNode::kActive) {
                CancellationNode::release(curr);
                ++reclaimed;
            } else {
                curr->next = reversed;
                reversed = curr;
            }
            curr = next;
        }

        if (reclaimed > 0) {
            size_t cur_dead = m_dead_count.load(std::memory_order_acquire);
            while (cur_dead > 0) {
                const size_t next_dead = (cur_dead > reclaimed) ? (cur_dead - reclaimed) : 0;
                if (m_dead_count.compare_exchange_weak(
                        cur_dead, next_dead, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    break;
                }
            }
        }

        // 将存活节点压回栈；若期间发生并发 cancel()，在释放压缩标记前直接触发这些回调。
        CancellationNode* cancelled_survivors = nullptr;
        curr = reversed;
        while (curr != nullptr) {
            auto* next = curr->next;
            if (!push_node(curr)) {
                curr->next = cancelled_survivors;
                cancelled_survivors = curr;
            }
            curr = next;
        }

        if (cancelled_survivors != nullptr) {
            drain_and_fire(cancelled_survivors);
        }

        finish_compaction();
    }

    std::atomic<uintptr_t> m_head{0};
    std::atomic<size_t> m_dead_count{0};
    std::atomic<uint64_t> m_compacting_owner{0};
    std::shared_ptr<CancellationState> m_parent_state{};
    std::atomic<CancellationNode*> m_parent_node{nullptr};
};

} // namespace detail

/// @brief 协作式取消回调的 RAII 注册句柄；析构或调用 `unregister()` 时自动从令牌摘除
class CancellationRegistration
{
public:
    CancellationRegistration() noexcept = default;

    CancellationRegistration(std::shared_ptr<detail::CancellationState> state,
                             detail::CancellationNode* node) noexcept
        : m_state(std::move(state))
        , m_node(node)
    {
    }

    CancellationRegistration(const CancellationRegistration&) = delete;
    CancellationRegistration& operator=(const CancellationRegistration&) = delete;

    CancellationRegistration(CancellationRegistration&& other) noexcept
        : m_state(std::move(other.m_state))
        , m_node(std::exchange(other.m_node, nullptr))
    {
    }

    CancellationRegistration& operator=(CancellationRegistration&& other) noexcept
    {
        if (this != &other) {
            unregister();
            m_state = std::move(other.m_state);
            m_node = std::exchange(other.m_node, nullptr);
        }
        return *this;
    }

    ~CancellationRegistration()
    {
        unregister();
    }

    void unregister() noexcept
    {
        if (m_node != nullptr) {
            if (m_state) {
                m_state->unregister(m_node);
                m_state.reset();
            }
            detail::CancellationNode::release(m_node);
            m_node = nullptr;
        }
    }

    /// @brief 放弃自动反注册责任（保持回调随取消源生命周期存活）
    void detach() noexcept
    {
        if (m_node != nullptr) {
            detail::CancellationNode::release(m_node);
            m_node = nullptr;
            m_state.reset();
        }
    }

    explicit operator bool() const noexcept { return m_node != nullptr; }

private:
    std::shared_ptr<detail::CancellationState> m_state{};
    detail::CancellationNode* m_node = nullptr;
};

class CancellationAwaitable
{
public:
    explicit CancellationAwaitable(std::shared_ptr<detail::CancellationState> state) noexcept
        : m_state(std::move(state))
    {
    }

    CancellationAwaitable(const CancellationAwaitable&) = delete;
    CancellationAwaitable& operator=(const CancellationAwaitable&) = delete;

    CancellationAwaitable(CancellationAwaitable&& other) noexcept
        : m_state(std::move(other.m_state))
        , m_registration(std::move(other.m_registration))
    {
    }

    CancellationAwaitable& operator=(CancellationAwaitable&& other) noexcept
    {
        if (this != &other) {
            m_registration.unregister();
            m_state = std::move(other.m_state);
            m_registration = std::move(other.m_registration);
        }
        return *this;
    }

    ~CancellationAwaitable() = default;

    bool await_ready() const noexcept
    {
        return !m_state || m_state->is_cancelled();
    }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) noexcept
    {
        if (!m_state || m_state->is_cancelled()) {
            return false;
        }
        auto* node = new (std::nothrow) detail::CancellationNode{};
        if (node == nullptr) {
            return false;
        }
        node->waker = Waker(handle);
        node->retain(); // 1 份引用归栈，1 份引用归 m_registration
        auto state = m_state;
        m_registration = CancellationRegistration(state, node);
        if (!state->push_node(node)) {
            m_registration.detach();
            detail::CancellationNode::release(node);
            return false;
        }
        return true;
    }

    void await_resume() noexcept
    {
        m_registration.unregister();
    }

private:
    std::shared_ptr<detail::CancellationState> m_state;
    CancellationRegistration m_registration{};
};

class CancellationToken
{
public:
    CancellationToken() noexcept = default;

    explicit CancellationToken(std::shared_ptr<detail::CancellationState> state) noexcept
        : m_state(std::move(state))
    {
    }

    [[nodiscard]] bool can_be_cancelled() const noexcept
    {
        return m_state != nullptr;
    }

    [[nodiscard]] bool is_cancelled() const noexcept
    {
        return m_state != nullptr && m_state->is_cancelled();
    }

    [[nodiscard]] CancellationAwaitable cancelled() const noexcept
    {
        return CancellationAwaitable(m_state);
    }

    /// @brief 注册可自动反注册的取消回调，返回 RAII `CancellationRegistration`
    [[nodiscard]] CancellationRegistration register_callback(std::function<void()> callback) const noexcept
    {
        if (!callback || !m_state) {
            return {};
        }
        if (m_state->is_cancelled()) {
            invoke_callback_nothrow(callback);
            return {};
        }
        auto* node = new (std::nothrow) detail::CancellationNode{};
        if (node == nullptr) {
            return {};
        }
        node->callback = std::move(callback);
        node->has_callback = true;
        node->retain(); // 1 份引用归栈，1 份引用归 CancellationRegistration
        if (!m_state->push_node(node)) {
            auto cb = std::move(node->callback);
            detail::CancellationNode::release(node);
            detail::CancellationNode::release(node);
            invoke_callback_nothrow(cb);
            return {};
        }
        return CancellationRegistration(m_state, node);
    }

    /// @brief 注册随取消源存活的回调；若令牌已取消则立即同步执行
    bool on_cancel(std::function<void()> callback) const noexcept
    {
        if (!callback || !m_state) {
            return false;
        }
        if (m_state->is_cancelled()) {
            invoke_callback_nothrow(callback);
            return true;
        }
        auto reg = register_callback(std::move(callback));
        if (reg) {
            reg.detach();
            return true;
        }
        return m_state->is_cancelled();
    }

private:
    static void invoke_callback_nothrow(std::function<void()>& cb) noexcept
    {
        if (!cb) {
            return;
        }
        try {
            cb();
        } catch (...) {
        }
    }

    friend class CancellationSource;
    std::shared_ptr<detail::CancellationState> m_state;
};

class CancellationSource
{
public:
    CancellationSource()
    {
        try {
            m_state = std::make_shared<detail::CancellationState>();
        } catch (...) {
            m_state.reset();
        }
    }

    CancellationSource(const CancellationSource&) = delete;
    CancellationSource& operator=(const CancellationSource&) = delete;
    CancellationSource(CancellationSource&&) noexcept = default;
    CancellationSource& operator=(CancellationSource&&) noexcept = default;

    [[nodiscard]] CancellationToken token() const noexcept
    {
        return CancellationToken(m_state);
    }

    [[nodiscard]] bool is_cancelled() const noexcept
    {
        return m_state != nullptr && m_state->is_cancelled();
    }

    /// @brief 触发取消并唤醒所有等待协程与回调；仅首次调用返回 true
    bool cancel() noexcept
    {
        return m_state != nullptr && m_state->cancel();
    }

    /// @brief 创建与父令牌级联的取消源：父取消时自动取消子源；子源销毁或取消时自动从父令牌反注册
    [[nodiscard]] static CancellationSource create_linked(const CancellationToken& parent)
    {
        CancellationSource child;
        if (!parent.m_state || !child.m_state) {
            return child;
        }
        if (parent.m_state->is_cancelled()) {
            if (!child.m_state->is_cancelled() && !child.m_state->cancel()) {
                child.m_state.reset();
            }
            return child;
        }
        std::weak_ptr<detail::CancellationState> weak_child = child.m_state;
        std::unique_ptr<detail::CancellationNode> owned_node;
        try {
            owned_node = std::make_unique<detail::CancellationNode>();
            owned_node->callback = [weak_child = std::move(weak_child)]() noexcept {
                if (auto locked = weak_child.lock(); locked && !locked->is_cancelled()) {
                    if (!locked->cancel() && !locked->is_cancelled()) {
                        locked.reset();
                    }
                }
            };
        } catch (...) {
            return child;
        }
        auto* node = owned_node.release();
        node->has_callback = true;
        node->retain(); // 1 份引用归父栈，1 份引用归 child->m_parent_node
        child.m_state->bind_parent(parent.m_state, node);
        if (!parent.m_state->push_node(node)) {
            child.m_state->clear_parent_unpushed();
            detail::CancellationNode::release(node);
            if (!child.m_state->is_cancelled() && !child.m_state->cancel()) {
                child.m_state.reset();
            }
            return child;
        }
        return child;
    }

private:
    std::shared_ptr<detail::CancellationState> m_state;
};

} // namespace galay::kernel

#endif // GALAY_KERNEL_CANCELLATION_TOKEN_H
