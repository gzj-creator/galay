#ifndef GALAY_KERNEL_CONFIGURED_IO_TIMEOUT_HPP
#define GALAY_KERNEL_CONFIGURED_IO_TIMEOUT_HPP

#include "timeout.hpp"

namespace galay::kernel::detail {

// Per-operation timeout used only when the caller did not supply .timeout().
struct ConfiguredTimeoutBinder
{
    std::chrono::milliseconds default_timeout{-1};
    InlineIoTimeoutTimer inline_timer{};
    TimeoutTimer::ptr fallback_timer{};
    Scheduler* scheduler = nullptr;
    bool using_inline_timer = false;

    ConfiguredTimeoutBinder() noexcept = default;
    explicit ConfiguredTimeoutBinder(std::chrono::milliseconds d) noexcept
        : default_timeout(d)
    {
    }
    ConfiguredTimeoutBinder(ConfiguredTimeoutBinder&& other) noexcept
        : default_timeout(std::exchange(other.default_timeout, std::chrono::milliseconds(-1)))
        , inline_timer(std::move(other.inline_timer))
        , fallback_timer(std::move(other.fallback_timer))
        , scheduler(std::exchange(other.scheduler, nullptr))
        , using_inline_timer(std::exchange(other.using_inline_timer, false))
    {
    }
    ConfiguredTimeoutBinder& operator=(ConfiguredTimeoutBinder&& other) noexcept
    {
        if (this != &other) {
            default_timeout = std::exchange(other.default_timeout, std::chrono::milliseconds(-1));
            inline_timer = std::move(other.inline_timer);
            fallback_timer = std::move(other.fallback_timer);
            scheduler = std::exchange(other.scheduler, nullptr);
            using_inline_timer = std::exchange(other.using_inline_timer, false);
        }
        return *this;
    }
    ConfiguredTimeoutBinder(const ConfiguredTimeoutBinder&) = delete;
    ConfiguredTimeoutBinder& operator=(const ConfiguredTimeoutBinder&) = delete;

    [[nodiscard]] bool enabled() const noexcept
    {
        return default_timeout >= std::chrono::milliseconds::zero();
    }

    void disable() noexcept
    {
        default_timeout = std::chrono::milliseconds(-1);
    }

    template <typename Inner, typename Promise>
    bool suspend_with_optional_timeout(Inner& inner, std::coroutine_handle<Promise> handle)
    {
        if (!enabled()) {
            return inner.await_suspend(handle);
        }
        TaskState* waiter = handle.promise().task_ref_view().state();
        scheduler = waiter ? waiter->m_scheduler : nullptr;
        if (!scheduler) {
            inner.mark_timeout();
            return false;
        }
        if (scheduler->type() == kIOScheduler && current_scheduler() == scheduler) {
            if (!inner.await_suspend(handle)) {
                return false;
            }
            inline_timer.arm_on_owner(default_timeout, waiter);
            inner.bind_inline_timeout_timer(&inline_timer);
            const bool added = scheduler->add_raw_timer(&inline_timer);
            inline_timer.finish_arming();
            if (!added || inline_timer.timed_out()) [[unlikely]] {
                inner.cancel_bound_timeout_timer();
                return !expire(inner);
            }
            using_inline_timer = true;
            return true;
        }

        // An off-owner completion may arrive as soon as the inner operation
        // is published. Keep the timer alive independently of the frame.
        auto* owner = scheduler;
        auto timer = TimeoutTimer::create(default_timeout);
        fallback_timer = timer;
        timer->set_waker(Waker(handle));
        inner.bind_timeout_timer(timer.get());
        if (!inner.await_suspend(handle)) {
            inner.cancel_bound_timeout_timer();
            timer->clear_waker();
            fallback_timer.reset();
            return false;
        }
        if (!owner->add_timer(timer)) {
            timer->timeout_now();
        }
        return timer->arm_io_waker();
    }

    template <typename Inner>
    void finish_before_resume(Inner& inner)
    {
        bool timed_out = false;
        if (using_inline_timer) {
            using_inline_timer = false;
            timed_out = inline_timer.timed_out();
            inner.cancel_bound_timeout_timer();
        } else if (auto timer = std::move(fallback_timer)) {
            inner.cancel_bound_timeout_timer();
            timed_out = timer->timeouted();
            timer->clear_waker();
        }
        if (timed_out && !expire(inner)) {
            // The reactor has already removed the registration and stored its result.
        }
    }

private:
    template <typename Inner>
    bool expire(Inner& inner)
    {
        if (!awaitable_still_owns_io_registration(inner)) {
            return false;
        }
        auto* controller = io_registration_controller(inner);
        const auto mask = owned_io_slot_mask(inner);
        if (controller && mask != 0) {
            if (!remove_timed_out_io_registration(scheduler, controller, mask)) {
                // Backend errors are recorded by the reactor. Preserve the timeout.
            }
        }
        inner.mark_timeout();
        return true;
    }
};

} // namespace galay::kernel::detail

#endif
