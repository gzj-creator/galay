/**
 * @file cancellation_token.h
 * @brief 无锁协作式取消令牌（CancellationSource / CancellationToken）
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 提供零阻塞锁、协程友好的协作式取消原语：
 * - 单原子字编码取消哨兵与等待者/回调 Treiber 栈，无丢唤醒竞争；
 * - 支持 `co_await token.cancelled()` 挂起等待取消、同步回调 `on_cancel()` 以及父子级联取消 `create_linked()`；
 * - 遵守无异常与无阻塞锁工程准则。
 */

#ifndef GALAY_KERNEL_CANCELLATION_TOKEN_H
#define GALAY_KERNEL_CANCELLATION_TOKEN_H

#include "../core/waker.h"

#include <atomic>
#include <coroutine>
#include <cstdint>
#include <functional>
#include <memory>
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
};

class CancellationState
{
public:
    static constexpr uintptr_t kCancelledSentinel = 1u;

    CancellationState() noexcept = default;

    ~CancellationState()
    {
        uintptr_t head = m_head.exchange(kCancelledSentinel, std::memory_order_acq_rel);
        if (head == kCancelledSentinel) {
            return;
        }
        auto* node = reinterpret_cast<CancellationNode*>(head);
        while (node != nullptr) {
            auto* next = node->next;
            delete node;
            node = next;
        }
    }

    bool is_cancelled() const noexcept
    {
        return m_head.load(std::memory_order_acquire) == kCancelledSentinel;
    }

    bool cancel() noexcept
    {
        uintptr_t head = m_head.exchange(kCancelledSentinel, std::memory_order_acq_rel);
        if (head == kCancelledSentinel) {
            return false;
        }

        // Reverse stack to wake/invoke in registration order (FIFO).
        CancellationNode* prev = nullptr;
        auto* curr = reinterpret_cast<CancellationNode*>(head);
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
                if (curr->callback) {
                    curr->callback();
                }
                curr->waker.wake_up();
            }
            delete curr;
            curr = next;
        }
        return true;
    }

    /// @brief 尝试入栈等待节点；若已取消返回 false（调用方应立即继续执行，不释放 node）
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

private:
    std::atomic<uintptr_t> m_head{0};
};

} // namespace detail

class CancellationAwaitable
{
public:
    explicit CancellationAwaitable(std::shared_ptr<detail::CancellationState> state) noexcept
        : m_state(std::move(state))
    {
    }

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
        if (!m_state->push_node(node)) {
            delete node;
            return false;
        }
        return true;
    }

    void await_resume() const noexcept {}

private:
    std::shared_ptr<detail::CancellationState> m_state;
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

    /// @brief 注册取消回调；若令牌已取消则立即同步执行；返回是否成功注册或已执行
    bool on_cancel(std::function<void()> callback) const noexcept
    {
        if (!callback || !m_state) {
            return false;
        }
        if (m_state->is_cancelled()) {
            callback();
            return true;
        }
        auto* node = new (std::nothrow) detail::CancellationNode{};
        if (node == nullptr) {
            return false;
        }
        node->callback = std::move(callback);
        if (!m_state->push_node(node)) {
            auto cb = std::move(node->callback);
            delete node;
            if (cb) {
                cb();
            }
        }
        return true;
    }

private:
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

    /// @brief 创建与父令牌级联的取消源：父令牌取消时自动取消本源
    [[nodiscard]] static CancellationSource create_linked(const CancellationToken& parent)
    {
        CancellationSource child;
        if (parent.can_be_cancelled()) {
            std::weak_ptr<detail::CancellationState> weak_child = child.m_state;
            (void)parent.on_cancel([weak_child = std::move(weak_child)]() noexcept {
                if (auto locked = weak_child.lock()) {
                    (void)locked->cancel();
                }
            });
        }
        return child;
    }

private:
    std::shared_ptr<detail::CancellationState> m_state;
};

} // namespace galay::kernel

#endif // GALAY_KERNEL_CANCELLATION_TOKEN_H
