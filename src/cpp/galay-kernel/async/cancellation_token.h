/**
 * @file cancellation_token.h
 * @brief 无锁协作式取消令牌（CancellationSource / CancellationToken / CancellationRegistration）
 * @author galay-kernel
 * @version 1.1.0
 *
 * @details 提供零阻塞锁、协程友好的协作式取消原语：
 * - 单原子字编码取消哨兵与等待者/回调 Treiber 栈，无丢唤醒竞争；
 * - 支持 RAII 反注册句柄 `CancellationRegistration` 与惰性无锁压缩回收，避免长生命周期父令牌下
 *   `create_linked()` / `register_callback()` / 提前销毁 `cancelled()` 造成节点无限累积或悬挂唤醒；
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
#include <utility>

namespace galay::kernel
{

namespace detail
{

struct CancellationNode
{
    CancellationNode* next = nullptr;
    Waker waker{};
    std::function<void()> callback{};
    std::atomic<bool> active{true};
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
        uintptr_t head = m_head.exchange(kCancelledSentinel, std::memory_order_acq_rel);
        if (head == kCancelledSentinel) {
            return;
        }
        auto* node = reinterpret_cast<CancellationNode*>(head);
        while (node != nullptr) {
            auto* next = node->next;
            if (node->active.exchange(false, std::memory_order_acq_rel)) {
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
        uintptr_t head = m_head.exchange(kCancelledSentinel, std::memory_order_acq_rel);
        if (head == kCancelledSentinel) {
            return false;
        }
        m_dead_count.store(0, std::memory_order_relaxed);
        drain_and_fire(reinterpret_cast<CancellationNode*>(head));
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

    /// @brief 反注册指定节点；立即释放其捕获的回调/Waker，并在死节点达到阈值时无锁压缩回收
    void unregister(CancellationNode* node) noexcept
    {
        if (node == nullptr) {
            return;
        }
        if (!node->active.exchange(false, std::memory_order_acq_rel)) {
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

        curr = prev;
        while (curr != nullptr) {
            auto* next = curr->next;
            if (curr->active.exchange(false, std::memory_order_acq_rel)) {
                auto cb = std::move(curr->callback);
                auto waker = std::move(curr->waker);
                if (cb) {
                    cb();
                }
                waker.wake_up();
            }
            CancellationNode::release(curr);
            curr = next;
        }
    }

    void try_compact() noexcept
    {
        if (m_compacting.exchange(true, std::memory_order_acq_rel)) {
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
            m_compacting.store(false, std::memory_order_release);
            return;
        }

        // Reverse detached stack so re-pushing preserves original FIFO order.
        CancellationNode* reversed = nullptr;
        size_t reclaimed = 0;
        auto* curr = reinterpret_cast<CancellationNode*>(head);
        while (curr != nullptr) {
            auto* next = curr->next;
            if (!curr->active.load(std::memory_order_acquire)) {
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

        // Re-push surviving active nodes; if cancel() raced concurrently, fire them immediately.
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

        m_compacting.store(false, std::memory_order_release);

        if (cancelled_survivors != nullptr) {
            drain_and_fire(cancelled_survivors);
        }
    }

    std::atomic<uintptr_t> m_head{0};
    std::atomic<size_t> m_dead_count{0};
    std::atomic<bool> m_compacting{false};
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
        node->retain(); // 1 ref for m_state stack, 1 ref for m_registration
        if (!m_state->push_node(node)) {
            detail::CancellationNode::release(node);
            detail::CancellationNode::release(node);
            return false;
        }
        m_registration = CancellationRegistration(m_state, node);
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
            callback();
            return {};
        }
        auto* node = new (std::nothrow) detail::CancellationNode{};
        if (node == nullptr) {
            return {};
        }
        node->callback = std::move(callback);
        node->retain(); // 1 ref for stack, 1 ref for CancellationRegistration
        if (!m_state->push_node(node)) {
            auto cb = std::move(node->callback);
            detail::CancellationNode::release(node);
            detail::CancellationNode::release(node);
            if (cb) {
                cb();
            }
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
            callback();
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
    friend class CancellationSource;
    std::shared_ptr<detail::CancellationState> m_state;
};

class CancellationSource
{
public:
    CancellationSource()
        : m_state(std::make_shared<detail::CancellationState>())
    {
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
            (void)child.m_state->cancel();
            return child;
        }
        std::weak_ptr<detail::CancellationState> weak_child = child.m_state;
        auto* node = new (std::nothrow) detail::CancellationNode{};
        if (node == nullptr) {
            return child;
        }
        node->callback = [weak_child = std::move(weak_child)]() noexcept {
            if (auto locked = weak_child.lock()) {
                (void)locked->cancel();
            }
        };
        node->retain(); // 1 ref for parent stack, 1 ref for child->m_parent_node
        if (!parent.m_state->push_node(node)) {
            detail::CancellationNode::release(node);
            detail::CancellationNode::release(node);
            (void)child.m_state->cancel();
            return child;
        }
        child.m_state->bind_parent(parent.m_state, node);
        return child;
    }

private:
    std::shared_ptr<detail::CancellationState> m_state;
};

} // namespace galay::kernel

#endif // GALAY_KERNEL_CANCELLATION_TOKEN_H
