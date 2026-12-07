/**
 * @file waker.cc
 * @brief Waker 实现
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 实现从 TaskRef 构造 Waker、调度器查找以及重新调度目标协程的唤醒请求。
 */

#include "waker.h"
#include "scheduler.hpp"
#include "../common/log_macro.h"

namespace galay::kernel {

namespace detail {

ResumeToken::ResumeToken(TaskRef task) noexcept
{
    if (task.is_valid()) {
        m_encoded = encode(Kind::CppTask, TaskRefStorageAccess::release_state(task));
    }
}

ResumeToken ResumeToken::from_c_coroutine(void* state) noexcept
{
    ResumeToken token;
    if (state == nullptr) {
        return token;
    }
    const uintptr_t encoded = encode(Kind::CCoroutine, state);
    if (encoded == 0) {
        return token;
    }
    auto* header = static_cast<ResumeTokenHeader*>(state);
    if (header->hooks == nullptr ||
        header->hooks->request_resume == nullptr ||
        header->hooks->retain == nullptr ||
        header->hooks->release == nullptr) {
        return token;
    }
    header->hooks->retain(state);
    token.m_encoded = encoded;
    return token;
}

ResumeToken ResumeToken::from_non_owning_c_coroutine(void* state) noexcept
{
    ResumeToken token;
    if (state == nullptr) {
        return token;
    }
    const uintptr_t encoded = encode(Kind::NonOwningCCoroutine, state);
    if (encoded == 0) {
        return token;
    }
    auto* header = static_cast<ResumeTokenHeader*>(state);
    if (header->hooks == nullptr ||
        header->hooks->owner_scheduler == nullptr ||
        header->hooks->request_resume == nullptr) {
        return token;
    }
    token.m_encoded = encoded;
    return token;
}

ResumeToken::ResumeToken(const ResumeToken& other) noexcept
{
    if (other.m_encoded != 0) {
        copy_from(other);
    }
}

ResumeToken& ResumeToken::operator=(const ResumeToken& other) noexcept
{
    if (this != &other) {
        if (m_encoded != 0) {
            release();
        }
        if (other.m_encoded != 0) {
            copy_from(other);
        }
    }
    return *this;
}

Scheduler* ResumeToken::scheduler() const noexcept
{
    if (kind() == Kind::CppTask) {
        auto* task_state = static_cast<TaskState*>(state());
        return task_state != nullptr ? task_state->m_scheduler : nullptr;
    }
    const auto* hooks = coro_hooks();
    return hooks != nullptr && hooks->owner_scheduler != nullptr
        ? hooks->owner_scheduler(state())
        : nullptr;
}

bool ResumeToken::request_resume() noexcept
{
    if (kind() == Kind::CppTask) {
        return detail::request_task_resume_state(static_cast<TaskState*>(state()));
    }
    const auto* hooks = coro_hooks();
    return hooks != nullptr && hooks->request_resume != nullptr &&
        hooks->request_resume(state());
}

void ResumeToken::wake() noexcept
{
    if (kind() == Kind::CppTask) {
        auto* task_state = static_cast<TaskState*>(state());
        if (task_state == nullptr || task_state->is_done(std::memory_order_relaxed)) {
            return;
        }
        const auto result = detail::request_task_resume_state_detailed(task_state);
        if (result == detail::TaskResumeResult::kRejected &&
            !task_state->is_done(std::memory_order_acquire)) {
            GALAY_KERNEL_LOG_DEBUG("[waker] [resume]",
                                   "task resume rejected by owner scheduler");
        }
        return;
    }
    const auto* hooks = coro_hooks();
    if (hooks != nullptr && hooks->request_resume != nullptr &&
        !hooks->request_resume(state())) {
        GALAY_KERNEL_LOG_DEBUG("[waker] [resume]",
                               "coroutine resume not accepted");
    }
}

void ResumeToken::copy_from(const ResumeToken& other) noexcept
{
    if (other.kind() == Kind::CppTask) {
        auto* task_state = static_cast<TaskState*>(other.state());
        if (task_state != nullptr) {
            TaskRef retained(task_state, true);
            m_encoded = encode(Kind::CppTask, TaskRefStorageAccess::release_state(retained));
        }
        return;
    }

    if (other.kind() == Kind::NonOwningCCoroutine && other.state() != nullptr) {
        m_encoded = other.m_encoded;
        return;
    }

    if (other.kind() == Kind::CCoroutine && other.state() != nullptr) {
        auto* header = static_cast<ResumeTokenHeader*>(other.state());
        if (header->hooks != nullptr &&
            header->hooks->retain != nullptr &&
            header->hooks->release != nullptr &&
            header->hooks->request_resume != nullptr) {
            header->hooks->retain(other.state());
            m_encoded = encode(Kind::CCoroutine, other.state());
            return;
        }
    }

    m_encoded = 0;
}

void ResumeToken::release() noexcept
{
    const uintptr_t encoded = std::exchange(m_encoded, 0);
    const auto token_kind = static_cast<Kind>(encoded & kKindMask);
    void* const raw_state = reinterpret_cast<void*>(encoded & ~kKindMask);
    if (token_kind == Kind::CppTask && raw_state != nullptr) {
        [[maybe_unused]] TaskRef released =
            TaskRefStorageAccess::adopt_state(static_cast<TaskState*>(raw_state));
    } else if (token_kind == Kind::CCoroutine && raw_state != nullptr) {
        auto* header = static_cast<ResumeTokenHeader*>(raw_state);
        if (header->hooks != nullptr && header->hooks->release != nullptr) {
            header->hooks->release(raw_state);
        }
    }
}

void* ResumeToken::state() const noexcept
{
    return reinterpret_cast<void*>(m_encoded & ~kKindMask);
}

ResumeToken::Kind ResumeToken::kind() const noexcept
{
    return static_cast<Kind>(m_encoded & kKindMask);
}

const ResumeTokenHooks* ResumeToken::coro_hooks() const noexcept
{
    if ((kind() != Kind::CCoroutine && kind() != Kind::NonOwningCCoroutine) ||
        state() == nullptr) {
        return nullptr;
    }
    return static_cast<ResumeTokenHeader*>(state())->hooks;
}

uintptr_t ResumeToken::encode(Kind kind, void* state) noexcept
{
    if (state == nullptr || kind == Kind::Empty) {
        return 0;
    }
    const auto raw = reinterpret_cast<uintptr_t>(state);
    if ((raw & kKindMask) != 0) {
        return 0;
    }
    return (raw & ~kKindMask) | static_cast<uintptr_t>(kind);
}

}  // namespace detail

} // namespace galay::kernel
