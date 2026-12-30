#ifndef GALAY_KERNEL_CROSS_SCHEDULER_CLOSE_AWAITABLE_HPP
#define GALAY_KERNEL_CROSS_SCHEDULER_CLOSE_AWAITABLE_HPP

#include "../common/error.h"
#include "../core/io_scheduler.hpp"
#include "../core/task.h"
#include "../core/timeout.hpp"
#include <atomic>
#include <cerrno>
#include <coroutine>
#include <expected>
#include <optional>
#include <utility>

namespace galay::kernel::detail
{

template<typename ClientT>
class CrossSchedulerCloseAwaitable
    : public TimeoutMethods<CrossSchedulerCloseAwaitable<ClientT>>
{
public:
    using CloseResult = std::expected<void, IOError>;

    explicit CrossSchedulerCloseAwaitable(ClientT* client) noexcept : m_client(client) {}

    CrossSchedulerCloseAwaitable(const CrossSchedulerCloseAwaitable&) = delete;
    CrossSchedulerCloseAwaitable& operator=(const CrossSchedulerCloseAwaitable&) = delete;

    // Only an unsubmitted close can move. The wake gate is armed at suspension.
    CrossSchedulerCloseAwaitable(CrossSchedulerCloseAwaitable&& other) noexcept
        : m_client(std::exchange(other.m_client, nullptr))
        , m_timer(std::move(other.m_timer))
        , m_result(std::move(other.m_result))
    {
    }

    CrossSchedulerCloseAwaitable& operator=(CrossSchedulerCloseAwaitable&& other) noexcept
    {
        if (this != &other) {
            m_client = std::exchange(other.m_client, nullptr);
            m_timer = std::move(other.m_timer);
            m_result = std::move(other.m_result);
        }
        return *this;
    }

    bool await_ready() const noexcept { return !m_result; }

    template<typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) noexcept
    {
        if (!m_result) {
            return false;
        }
        if (m_client == nullptr) {
            m_result = std::unexpected(IOError(kClosed, 0));
            return false;
        }
        // Resolving the owner reads the same socket that close_on_owner releases.
        if (m_client->m_close_pending.test_and_set(std::memory_order_acquire)) {
            m_result = std::unexpected(IOError(kNotReady, EALREADY));
            return false;
        }
        m_owns_close = true;
        auto* owner = m_client->resolve_owner_scheduler();
        auto* current = current_scheduler();
        if (owner == nullptr && current != nullptr && current->type() == kIOScheduler) {
            owner = static_cast<IOScheduler*>(current);
        }
        if (owner == nullptr || current == static_cast<Scheduler*>(owner)) {
            m_result = m_client->close_on_owner(owner);
            return false;
        }

        // The calling scheduler only publishes work. It must never move a
        // socket or clear a buffer borrowed by an owner-side callback.
        const bool timed = static_cast<bool>(m_timer);
        if (!timed) {
            m_gate.emplace(Waker(handle));
        }
        auto task = run_close_on_owner(Submission(this, Waker(handle)), owner);
        if (!task.is_valid()) {
            m_gate.reset();
            m_result = std::unexpected(IOError(kOutOfMemory, ENOMEM));
            return false;
        }
        auto ref = TaskAccess::detach_task(std::move(task));
        ref.state()->m_scheduler = owner;
        if (!owner->schedule_resume(std::move(ref))) {
            m_gate.reset();
            m_result = std::unexpected(IOError(kClosed, ESHUTDOWN));
            return false;
        }
        // WithTimeout arms its own wake gate after adding the timer.
        return timed || m_gate->arm();
    }

    CloseResult await_resume() noexcept
    {
        release_close();
        return std::move(m_result);
    }

    void bind_timeout_timer(const TimeoutTimer::ptr& timer) noexcept { m_timer = timer; }

    void mark_timeout() noexcept { m_result = std::unexpected(IOError(kTimeout, 0)); }

private:
    void release_close() noexcept
    {
        if (std::exchange(m_owns_close, false)) {
            m_client->m_close_pending.clear(std::memory_order_release);
        }
    }

    struct Submission
    {
        Submission(CrossSchedulerCloseAwaitable* target, Waker pin) noexcept
            : awaiting(target), caller(std::move(pin)), timer(target->m_timer) {}

        Submission(Submission&& other) noexcept
            : awaiting(std::exchange(other.awaiting, nullptr))
            , caller(std::move(other.caller))
            , timer(std::move(other.timer)) {}

        // An accepted task dropped during shutdown must also release its caller.
        ~Submission() { complete(nullptr); }

        void complete(IOScheduler* owner) noexcept
        {
            auto* target = std::exchange(awaiting, nullptr);
            // A timed-out caller can already have destroyed or reused its client.
            // Claim completion before dereferencing either borrowed pointer.
            if (target == nullptr || (timer && !timer->try_complete_operation())) {
                return;
            }
            if (owner == nullptr) {
                target->m_result = std::unexpected(IOError(kClosed, ESHUTDOWN));
            } else {
                target->m_result = target->m_client->close_on_owner(owner);
            }
            // A stopped caller may never resume to release the claim.
            target->release_close();
            auto& wake = timer ? timer->completion_waker() : *target->m_gate;
            if (!wake.request_wake()) {
                // The caller's scheduler has already cleared its registration.
            }
        }

        CrossSchedulerCloseAwaitable* awaiting;
        Waker caller; // Pins the suspended frame while the owner accesses it.
        TimeoutTimer::ptr timer;
    };

    static Task<void> run_close_on_owner(Submission submission, IOScheduler* owner)
    {
        submission.complete(owner);
        co_return;
    }

    ClientT* m_client;
    bool m_owns_close = false;
    TimeoutTimer::ptr m_timer;
    std::optional<DeferredWaker> m_gate;
    CloseResult m_result{};
};

} // namespace galay::kernel::detail

#endif // GALAY_KERNEL_CROSS_SCHEDULER_CLOSE_AWAITABLE_HPP
