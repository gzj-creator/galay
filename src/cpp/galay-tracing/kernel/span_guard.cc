/**
 * @file span_guard.cc
 * @brief Span RAII 守卫与自动 Span 创建函数实现
 * @author galay-tracing
 * @version 1.0.0
 *
 * @details 实现 SpanGuard 的移动语义、上下文保存/恢复逻辑，
 * 以及 start_span 和 start_server_span 便捷函数中的采样决策和上下文传播。
 */

#include "span_guard.h"

#include "../context/context_storage.h"
#include "sampler.h"
#include "tracer_provider.h"

#include <cstdint>
#include <string>
#include <utility>

namespace galay::tracing {

namespace {

constexpr std::uint8_t kSampledFlag = 0x01;

[[nodiscard]] SpanContext make_root_context() {
    return SpanContext(TraceId::random(), SpanId::random());
}

[[nodiscard]] SpanContext make_child_context(const SpanContext& parent) {
    SpanContext context(parent.trace_id(), SpanId::random(), parent.trace_flags());
    context.set_parent_span_id(parent.span_id());
    return context;
}

[[nodiscard]] SpanContext make_child_context(const TraceContext& parent) {
    SpanContext context(parent.trace_id(), SpanId::random(), parent.trace_flags());
    context.set_parent_span_id(parent.span_id());
    return context;
}

[[nodiscard]] SpanContext make_next_context(const SpanContext* parent) {
    if (parent != nullptr && parent->is_valid()) {
        return make_child_context(*parent);
    }
    return make_root_context();
}

void apply_sampling(SpanContext& context, const SpanContext* parent) noexcept {
    auto flags = context.trace_flags();
    if (current_sampler().should_sample(parent, context.trace_id())) {
        flags |= kSampledFlag;
    } else {
        flags &= static_cast<std::uint8_t>(~kSampledFlag);
    }
    context.set_trace_flags(flags);
}

} // namespace

SpanGuard::SpanGuard(Span span, std::optional<SpanContext> previousContext, std::string previousTracestate)
    : m_span(std::move(span)),
      m_previousTracestate(std::move(previousTracestate)),
      m_previousContext(std::move(previousContext)),
      m_active(true) {
}

SpanGuard::SpanGuard(Span span, detail::SavedContextToken savedToken) noexcept
    : m_span(std::move(span)),
      m_savedToken(std::move(savedToken)),
      m_active(true) {
}

SpanGuard::~SpanGuard() noexcept {
    restore();
}

SpanGuard::SpanGuard(SpanGuard&& other) noexcept
    : m_span(std::move(other.m_span)),
      m_savedToken(std::move(other.m_savedToken)),
      m_previousTracestate(std::move(other.m_previousTracestate)),
      m_previousContext(std::move(other.m_previousContext)),
      m_active(other.m_active) {
    other.m_savedToken.engaged = false;
    other.m_savedToken.saved_node = nullptr;
    other.m_savedToken.owner_task = nullptr;
    other.m_active = false;
}

SpanGuard& SpanGuard::operator=(SpanGuard&& other) noexcept {
    if (this != &other) {
        if (m_active && other.m_active &&
            m_savedToken.owner_task == other.m_savedToken.owner_task &&
            m_savedToken.owner_epoch == other.m_savedToken.owner_epoch &&
            other.m_savedToken.saved_span_is(m_span.span_context())) {
            // g = start_span(...) 时新上下文已入栈，保留 g 原先的恢复点。
            finish_span();
            other.m_savedToken.engaged = false;
            other.m_savedToken = {};
        } else {
            restore();
            m_savedToken = std::move(other.m_savedToken);
            m_previousContext = std::move(other.m_previousContext);
            m_previousTracestate = std::move(other.m_previousTracestate);
        }
        m_span = std::move(other.m_span);
        m_active = other.m_active;
        other.m_active = false;
    }
    return *this;
}

void SpanGuard::end() noexcept {
    if (m_active) {
        m_span.end();
    }
}

void SpanGuard::finish_span() noexcept {
    end();
    if (m_span.span_context().sampled()) {
        if (auto* processor = current_span_processor(); processor != nullptr) {
#if defined(__cpp_exceptions)
            // 用户自定义 SpanProcessor 可能抛出异常；noexcept 析构边界必须兜底避免 std::terminate
            try {
                processor->on_end(std::move(m_span));
            } catch (...) {
            }
#else
            processor->on_end(std::move(m_span));
#endif
        }
    }
}

void SpanGuard::restore() noexcept {
    if (!m_active) {
        return;
    }

    finish_span();
    if (m_savedToken.engaged) {
        detail::pop_context_state(m_savedToken);
    } else {
        try {
            detail::set_current_context_state(detail::CurrentContextState{
                .tracestate = std::move(m_previousTracestate),
                .spanContext = std::move(m_previousContext),
            });
        } catch (...) {
        }
    }
    m_active = false;
}

SpanGuard start_span(std::string_view name) {
    const auto* previous = detail::peek_current_context_state();
    const auto* parent = (previous != nullptr && previous->spanContext.has_value() && previous->spanContext->is_valid())
        ? &*previous->spanContext
        : nullptr;
    auto context = make_next_context(parent);
    apply_sampling(context, parent);
    if (!context.sampled()) {
        std::string tracestate = (parent != nullptr && !previous->tracestate.empty())
            ? previous->tracestate
            : std::string{};
        Span span(std::string{}, context, std::string{}, SpanTimingPolicy::kDisabled);
        auto token = detail::push_context_state(detail::CurrentContextState{
            .tracestate = std::move(tracestate),
            .spanContext = context,
        });
        return SpanGuard(std::move(span), std::move(token));
    }
    std::string tracestate = (parent != nullptr) ? previous->tracestate : std::string();
    Span span(std::string(name), context, tracestate, span_timing_policy());
    auto token = detail::push_context_state(detail::CurrentContextState{
        .tracestate = std::move(tracestate),
        .spanContext = context,
    });
    return SpanGuard(std::move(span), std::move(token));
}

SpanGuard start_server_span(std::string_view name, const TraceContext& parent) {
    auto context = parent.is_valid() ? make_child_context(parent) : make_root_context();
    auto samplingParent = parent.is_valid() ? std::optional<SpanContext>(SpanContext(parent)) : std::nullopt;
    apply_sampling(context, samplingParent.has_value() ? &*samplingParent : nullptr);
    if (!context.sampled()) {
        std::string tracestate = (parent.is_valid() && !parent.tracestate().empty())
            ? parent.tracestate()
            : std::string{};
        Span span(std::string{}, context, std::string{}, SpanTimingPolicy::kDisabled);
        span.set_kind(SpanKind::kServer);
        auto token = detail::push_context_state(detail::CurrentContextState{
            .tracestate = std::move(tracestate),
            .spanContext = context,
        });
        return SpanGuard(std::move(span), std::move(token));
    }
    std::string tracestate = parent.is_valid() ? parent.tracestate() : std::string();
    Span span(std::string(name), context, tracestate, span_timing_policy());
    span.set_kind(SpanKind::kServer);
    auto token = detail::push_context_state(detail::CurrentContextState{
        .tracestate = std::move(tracestate),
        .spanContext = context,
    });
    return SpanGuard(std::move(span), std::move(token));
}

} // namespace galay::tracing
