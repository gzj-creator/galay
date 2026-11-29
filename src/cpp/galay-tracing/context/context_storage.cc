/**
 * @file context_storage.cc
 * @brief 协程与线程本地追踪上下文的存储与访问实现
 * @author galay-tracing
 * @version 1.0.0
 *
 * @details 在协程调度器内执行时将活跃 TraceContext 存储在当前协程的 TaskState
 *          写时复制上下文槽中，避免同线程并发交错协程互相污染，并随子 Task 自动继承；
 *          在普通线程上执行时回退至 thread_local 存储。
 */

#include "context_storage.h"

#include "../../galay-kernel/core/task_ref.h"

#include <new>
#include <utility>

namespace galay::tracing {

namespace {

thread_local detail::CurrentContextState t_currentContext;

struct TracingCoroutineContext final : galay::kernel::detail::CoroutineContextBase {
    detail::CurrentContextState state;

    static void destroy_self(CoroutineContextBase* base) noexcept {
        delete static_cast<TracingCoroutineContext*>(base);
    }

    explicit TracingCoroutineContext(detail::CurrentContextState s)
        : state(std::move(s)) {
        destroy = &destroy_self;
    }
};

const detail::CurrentContextState* active_coroutine_state() noexcept {
    auto* task_state = galay::kernel::detail::current_task_state();
    if (task_state == nullptr || task_state->m_context == nullptr) {
        return nullptr;
    }
    return &static_cast<const TracingCoroutineContext*>(task_state->m_context)->state;
}

} // namespace

namespace detail {

CurrentContextState current_context_state() {
    if (galay::kernel::detail::current_task_state() != nullptr) {
        const auto* state = active_coroutine_state();
        return state != nullptr ? *state : CurrentContextState{};
    }
    return t_currentContext;
}

std::optional<LogContext> current_log_context() noexcept {
    if (galay::kernel::detail::current_task_state() != nullptr) {
        const auto* state = active_coroutine_state();
        if (state == nullptr || !state->spanContext.has_value()) {
            return std::nullopt;
        }
        return LogContext(
            state->spanContext->trace_id(),
            state->spanContext->span_id(),
            state->spanContext->trace_flags());
    }
    if (!t_currentContext.spanContext.has_value()) {
        return std::nullopt;
    }
    return LogContext(
        t_currentContext.spanContext->trace_id(),
        t_currentContext.spanContext->span_id(),
        t_currentContext.spanContext->trace_flags());
}

void set_current_context_state(CurrentContextState state) {
    if (!state.spanContext.has_value()) {
        state.tracestate.clear();
    }
    if (auto* task_state = galay::kernel::detail::current_task_state()) {
        if (!state.spanContext.has_value()) {
            galay::kernel::detail::adopt_task_context(task_state, nullptr);
            return;
        }
        auto* node = new (std::nothrow) TracingCoroutineContext(std::move(state));
        galay::kernel::detail::adopt_task_context(task_state, node);
        return;
    }
    t_currentContext = std::move(state);
}

} // namespace detail

std::optional<TraceContext> current_context() noexcept {
    if (galay::kernel::detail::current_task_state() != nullptr) {
        const auto* state = active_coroutine_state();
        if (state == nullptr || !state->spanContext.has_value()) {
            return std::nullopt;
        }
        return state->spanContext->to_trace_context(state->tracestate);
    }
    if (!t_currentContext.spanContext.has_value()) {
        return std::nullopt;
    }
    return t_currentContext.spanContext->to_trace_context(t_currentContext.tracestate);
}

void set_current_context(std::optional<TraceContext> context) {
    if (!context.has_value()) {
        clear_current_context();
        return;
    }
    detail::CurrentContextState next{
        .tracestate = context->tracestate(),
        .spanContext = SpanContext(*context),
    };
    if (auto* task_state = galay::kernel::detail::current_task_state()) {
        auto* node = new (std::nothrow) TracingCoroutineContext(std::move(next));
        galay::kernel::detail::adopt_task_context(task_state, node);
        return;
    }
    t_currentContext = std::move(next);
}

void clear_current_context() noexcept {
    if (auto* task_state = galay::kernel::detail::current_task_state()) {
        galay::kernel::detail::adopt_task_context(task_state, nullptr);
        return;
    }
    t_currentContext.spanContext.reset();
    t_currentContext.tracestate.clear();
}

} // namespace galay::tracing
