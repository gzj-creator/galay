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
    TracingCoroutineContext* next_free{nullptr};

    static void destroy_self(CoroutineContextBase* base) noexcept;

    explicit TracingCoroutineContext(detail::CurrentContextState s) noexcept
        : state(std::move(s)) {
        destroy = &destroy_self;
    }
};

struct TracingContextFreeList {
    static constexpr std::size_t kMaxCachedNodes = 64;
    TracingCoroutineContext* head{nullptr};
    std::size_t count{0};
    bool destroyed{false};

    ~TracingContextFreeList() noexcept {
        destroyed = true;
        while (head != nullptr) {
            auto* cur = head;
            head = head->next_free;
            delete cur;
        }
        count = 0;
    }

    [[nodiscard]] TracingCoroutineContext* acquire(detail::CurrentContextState state) noexcept {
        if (!destroyed && head != nullptr) {
            auto* node = head;
            head = node->next_free;
            --count;
            node->next_free = nullptr;
            node->refs.store(1, std::memory_order_relaxed);
            node->destroy = &TracingCoroutineContext::destroy_self;
            node->state = std::move(state);
            return node;
        }
        return new (std::nothrow) TracingCoroutineContext(std::move(state));
    }

    void release(TracingCoroutineContext* node) noexcept {
        if (destroyed || count >= kMaxCachedNodes) {
            delete node;
            return;
        }
        node->state.spanContext.reset();
        node->state.tracestate.clear();
        node->next_free = head;
        head = node;
        ++count;
    }
};

thread_local TracingContextFreeList t_contextPool;

void TracingCoroutineContext::destroy_self(CoroutineContextBase* base) noexcept {
    t_contextPool.release(static_cast<TracingCoroutineContext*>(base));
}

uint32_t next_context_owner_epoch() noexcept {
    static std::atomic<uint32_t> s_next_thread_tag{1};
    struct ThreadEpochCursor {
        uint32_t tag_prefix;
        uint32_t seq{0};

        ThreadEpochCursor() noexcept
            : tag_prefix((s_next_thread_tag.fetch_add(1, std::memory_order_relaxed) & 0xFFFu) << 20) {
        }

        uint32_t next() noexcept {
            seq = (seq + 1u) & 0xFFFFFu;
            if ((tag_prefix | seq) == 0u) [[unlikely]] {
                seq = 1u;
            }
            return tag_prefix | seq;
        }
    };
    thread_local ThreadEpochCursor t_cursor;
    return t_cursor.next();
}

const detail::CurrentContextState* active_coroutine_state() noexcept {
    auto* task_state = galay::kernel::detail::current_task_state();
    if (task_state == nullptr || task_state->m_context == nullptr) {
        return nullptr;
    }
    return &static_cast<const TracingCoroutineContext*>(task_state->m_context)->state;
}

} // namespace

namespace detail {

const CurrentContextState* peek_current_context_state() noexcept {
    if (galay::kernel::detail::current_task_state() != nullptr) {
        return active_coroutine_state();
    }
    return t_currentContext.spanContext.has_value() ? &t_currentContext : nullptr;
}

SavedContextToken::~SavedContextToken() noexcept {
    if (engaged) {
        pop_context_state(*this);
    } else if (saved_node != nullptr) {
        static_cast<galay::kernel::detail::CoroutineContextBase*>(saved_node)->release();
        saved_node = nullptr;
    }
    owner_task = nullptr;
    owner_epoch = 0;
}

SavedContextToken::SavedContextToken(SavedContextToken&& other) noexcept
    : saved_node(std::exchange(other.saved_node, nullptr)),
      owner_task(std::exchange(other.owner_task, nullptr)),
      previous_tracestate(std::move(other.previous_tracestate)),
      previous_context(std::move(other.previous_context)),
      owner_epoch(std::exchange(other.owner_epoch, 0u)),
      from_coroutine(std::exchange(other.from_coroutine, false)),
      engaged(std::exchange(other.engaged, false)) {
}

SavedContextToken& SavedContextToken::operator=(SavedContextToken&& other) noexcept {
    if (this != &other) {
        if (engaged) {
            pop_context_state(*this);
        } else if (saved_node != nullptr) {
            static_cast<galay::kernel::detail::CoroutineContextBase*>(saved_node)->release();
        }
        saved_node = std::exchange(other.saved_node, nullptr);
        owner_task = std::exchange(other.owner_task, nullptr);
        previous_tracestate = std::move(other.previous_tracestate);
        previous_context = std::move(other.previous_context);
        owner_epoch = std::exchange(other.owner_epoch, 0u);
        from_coroutine = std::exchange(other.from_coroutine, false);
        engaged = std::exchange(other.engaged, false);
    }
    return *this;
}

bool SavedContextToken::saved_span_is(const SpanContext& context) const noexcept {
    if (!engaged) {
        return false;
    }
    if (!from_coroutine) {
        return previous_context == context;
    }
    const auto* node = static_cast<const TracingCoroutineContext*>(saved_node);
    return node != nullptr && node->state.spanContext == context;
}

SavedContextToken push_context_state(CurrentContextState next) noexcept {
    if (!next.spanContext.has_value()) {
        next.tracestate.clear();
    }
    if (auto* task_state = galay::kernel::detail::current_task_state()) {
        auto* prev = task_state->m_context;
        if (prev != nullptr) {
            prev->retain();
        }
        if (!next.spanContext.has_value()) {
            galay::kernel::detail::adopt_task_context(task_state, nullptr);
        } else if (auto* node = t_contextPool.acquire(std::move(next)); node != nullptr) {
            galay::kernel::detail::adopt_task_context(task_state, node);
        }
        uint32_t epoch = task_state->m_context_owner_epoch;
        if (epoch == 0u) {
            epoch = next_context_owner_epoch();
            task_state->m_context_owner_epoch = epoch;
        }
        SavedContextToken token;
        token.saved_node = prev;
        token.owner_task = task_state;
        token.owner_epoch = epoch;
        token.from_coroutine = true;
        token.engaged = true;
        return token;
    }

    SavedContextToken token;
    token.previous_context = t_currentContext.spanContext;
    token.previous_tracestate = std::move(t_currentContext.tracestate);
    token.from_coroutine = false;
    token.engaged = true;
    t_currentContext = std::move(next);
    return token;
}

void pop_context_state(SavedContextToken& token) noexcept {
    if (!token.engaged) {
        return;
    }
    token.engaged = false;
    if (token.from_coroutine) {
        auto* prev = static_cast<galay::kernel::detail::CoroutineContextBase*>(
            std::exchange(token.saved_node, nullptr));
        auto* owner = std::exchange(token.owner_task, nullptr);
        const uint32_t owner_epoch = std::exchange(token.owner_epoch, 0u);
        token.from_coroutine = false;
        auto* current = galay::kernel::detail::current_task_state();
        if (owner != nullptr && current == owner &&
            owner_epoch != 0u && current->m_context_owner_epoch == owner_epoch) {
            galay::kernel::detail::adopt_task_context(current, prev);
        } else if (prev != nullptr) {
            prev->release();
        }
        return;
    }

    t_currentContext.spanContext = std::move(token.previous_context);
    t_currentContext.tracestate = std::move(token.previous_tracestate);
    if (!t_currentContext.spanContext.has_value()) {
        t_currentContext.tracestate.clear();
    }
}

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
        auto* node = t_contextPool.acquire(std::move(state));
        galay::kernel::detail::adopt_task_context(task_state, node);
        return;
    }
    t_currentContext = std::move(state);
}

} // namespace detail

std::optional<TraceContext> current_context() {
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
        auto* node = t_contextPool.acquire(std::move(next));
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
