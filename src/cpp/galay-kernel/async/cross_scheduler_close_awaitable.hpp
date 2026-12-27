#ifndef GALAY_KERNEL_CROSS_SCHEDULER_CLOSE_AWAITABLE_HPP
#define GALAY_KERNEL_CROSS_SCHEDULER_CLOSE_AWAITABLE_HPP

#include "async_waiter.h"
#include "../common/error.h"
#include "../core/io_scheduler.hpp"
#include "../core/task.h"
#include "../core/timeout.hpp"
#include <cerrno>
#include <coroutine>
#include <expected>
#include <memory>
#include <new>
#include <optional>
#include <utility>

namespace galay::kernel::detail
{

template<typename ClientT>
class CrossSchedulerCloseAwaitable
    : public galay::kernel::TimeoutMethods<CrossSchedulerCloseAwaitable<ClientT>>
{
public:
    using CloseResult = std::expected<void, galay::kernel::IOError>;

    explicit CrossSchedulerCloseAwaitable(ClientT* client) noexcept
        : m_client(client)
    {
    }

    CrossSchedulerCloseAwaitable(const CrossSchedulerCloseAwaitable&) = delete;
    CrossSchedulerCloseAwaitable& operator=(const CrossSchedulerCloseAwaitable&) = delete;

    CrossSchedulerCloseAwaitable(CrossSchedulerCloseAwaitable&& other) noexcept
        : m_client(std::exchange(other.m_client, nullptr))
        , m_waiter(std::move(other.m_waiter))
        , m_waitable(std::move(other.m_waitable))
        , m_timeout_timer(std::move(other.m_timeout_timer))
        , m_result(std::move(other.m_result))
        , m_timed_out(std::exchange(other.m_timed_out, false))
    {
    }

    CrossSchedulerCloseAwaitable& operator=(CrossSchedulerCloseAwaitable&& other) noexcept
    {
        if (this != &other) {
            m_client = std::exchange(other.m_client, nullptr);
            m_waiter = std::move(other.m_waiter);
            m_waitable = std::move(other.m_waitable);
            m_timeout_timer = std::move(other.m_timeout_timer);
            m_result = std::move(other.m_result);
            m_timed_out = std::exchange(other.m_timed_out, false);
        }
        return *this;
    }

    ~CrossSchedulerCloseAwaitable() noexcept = default;

    bool await_ready() const noexcept { return m_timed_out; }

    template<typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) noexcept
    {
        if (m_timed_out) {
            m_timeout_timer.reset();
            m_result = std::unexpected(galay::kernel::IOError(galay::kernel::kTimeout, 0));
            return false;
        }
        if (m_client == nullptr) {
            complete_timeout_timer();
            m_result = std::unexpected(galay::kernel::IOError(galay::kernel::kClosed, 0));
            return false;
        }

        galay::kernel::IOScheduler* owner = m_client->resolve_owner_scheduler();
        auto* cur = galay::kernel::detail::current_scheduler();
        if (owner != nullptr &&
            cur == static_cast<const galay::kernel::Scheduler*>(owner)) {
            m_result = m_client->close_on_owner(owner);
            complete_timeout_timer();
            return false;
        }
        if (owner == nullptr) {
            if (cur != nullptr && cur->type() == galay::kernel::kIOScheduler) {
                m_result = m_client->close_on_owner(
                    static_cast<galay::kernel::IOScheduler*>(cur));
            } else {
                m_result = m_client->close_on_owner(nullptr);
            }
            complete_timeout_timer();
            return false;
        }

        m_waiter = create_waiter();
        if (m_waiter == nullptr) {
            m_result = std::unexpected(
                galay::kernel::IOError(galay::kernel::kOutOfMemory, ENOMEM));
            complete_timeout_timer();
            return false;
        }

        using Payload = typename ClientT::DetachedClosePayload;
        auto payload = std::shared_ptr<Payload>(
            new (std::nothrow) Payload(m_client->detach_close_payload()));
        if (payload == nullptr) {
            m_waiter.reset();
            m_result = std::unexpected(
                galay::kernel::IOError(galay::kernel::kOutOfMemory, ENOMEM));
            complete_timeout_timer();
            return false;
        }

        auto close_on_owner_task =
            [](std::shared_ptr<Payload> detached_payload,
               galay::kernel::IOScheduler* target,
               std::shared_ptr<Waiter> waiter) -> galay::kernel::Task<void> {
            auto res = ClientT::close_detached_on_owner(*detached_payload, target);
            (void)waiter->notify(std::move(res));
            co_return;
        };

        auto task = close_on_owner_task(payload, owner, m_waiter);
        if (!task.is_valid()) {
            m_client->restore_close_payload(std::move(*payload));
            m_waiter.reset();
            m_result = std::unexpected(
                galay::kernel::IOError(galay::kernel::kOutOfMemory, ENOMEM));
            complete_timeout_timer();
            return false;
        }

        auto ref = galay::kernel::detail::TaskAccess::detach_task(std::move(task));
        ref.state()->m_scheduler = owner;
        if (!owner->schedule_resume(std::move(ref))) {
            m_client->restore_close_payload(std::move(*payload));
            m_waiter.reset();
            m_result = std::unexpected(
                galay::kernel::IOError(galay::kernel::kClosed, ESHUTDOWN));
            complete_timeout_timer();
            return false;
        }

        m_client = nullptr;
        m_waitable.emplace(m_waiter->wait());
        if (m_timeout_timer != nullptr) {
            m_waitable->bind_timeout_timer(m_timeout_timer);
            m_timeout_timer.reset();
        }
        return m_waitable->await_suspend(handle);
    }

    CloseResult await_resume() noexcept
    {
        m_timeout_timer.reset();
        if (m_timed_out) {
            return std::unexpected(galay::kernel::IOError(galay::kernel::kTimeout, 0));
        }
        if (m_waitable.has_value()) {
            auto outer = m_waitable->await_resume();
            if (!outer.has_value()) {
                return std::unexpected(outer.error());
            }
            return std::move(*outer);
        }
        return std::move(m_result);
    }

    void bind_timeout_timer(const galay::kernel::TimeoutTimer::ptr& timer) noexcept
    {
        m_timeout_timer = timer;
    }

    void mark_timeout() noexcept
    {
        m_timed_out = true;
        m_timeout_timer.reset();
        if (m_waitable.has_value()) {
            m_waitable->mark_timeout();
        }
    }

private:
    using Waiter = galay::kernel::AsyncWaiter<CloseResult>;
    using Waitable = galay::kernel::AsyncWaiterAwaitable<CloseResult>;

    static std::shared_ptr<Waiter> create_waiter() noexcept
    {
        return std::shared_ptr<Waiter>(new (std::nothrow) Waiter());
    }

    void complete_timeout_timer() noexcept
    {
        if (m_timeout_timer != nullptr) {
            (void)m_timeout_timer->try_complete_operation();
            m_timeout_timer.reset();
        }
    }

    ClientT* m_client = nullptr;
    std::shared_ptr<Waiter> m_waiter;
    std::optional<Waitable> m_waitable;
    galay::kernel::TimeoutTimer::ptr m_timeout_timer{};
    CloseResult m_result{};
    bool m_timed_out = false;
};

} // namespace galay::kernel::detail

#endif // GALAY_KERNEL_CROSS_SCHEDULER_CLOSE_AWAITABLE_HPP
