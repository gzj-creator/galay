#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-kernel/core/task.h>
#include <galay/cpp/galay-kernel/core/when_all.hpp>
#include <galay/cpp/galay-tracing/context/context_storage.h>
#include <galay/cpp/galay-tracing/kernel/span_guard.h>

#include <atomic>
#include <cassert>
#include <cstdlib>
#include <iostream>
#include <string>

namespace {

using galay::kernel::RuntimeBuilder;
using galay::kernel::RuntimeHandle;
using galay::kernel::Task;
using galay::kernel::when_all;
using galay::tracing::SpanId;
using galay::tracing::TraceContext;
using galay::tracing::TraceId;

TraceContext make_ctx(const char* trace_hex, const char* span_hex) {
    return TraceContext(TraceId::from_hex(trace_hex), SpanId::from_hex(span_hex), 0x01);
}

Task<std::string> child_inherits_and_overrides(std::string expected_parent_trace,
                                               TraceContext override_ctx) {
    auto inherited = galay::tracing::current_context();
    assert(inherited.has_value());
    assert(inherited->trace_id().to_hex() == expected_parent_trace);

    co_yield true;
    auto after_yield = galay::tracing::current_context();
    assert(after_yield.has_value());
    assert(after_yield->trace_id().to_hex() == expected_parent_trace);

    // 子协程修改自身上下文不得影响父协程
    galay::tracing::set_current_context(override_ctx);
    co_yield true;
    auto overridden = galay::tracing::current_context();
    assert(overridden.has_value());
    assert(overridden->trace_id() == override_ctx.trace_id());
    co_return overridden->trace_id().to_hex();
}

Task<std::string> interleaved_worker(TraceContext my_ctx, int rounds) {
    // 进入新协程时不应被同线程之前运行的协程上下文污染
    assert(!galay::tracing::current_context().has_value());
    galay::tracing::set_current_context(my_ctx);

    for (int i = 0; i < rounds; ++i) {
        co_yield true;
        auto cur = galay::tracing::current_context();
        assert(cur.has_value());
        assert(cur->trace_id() == my_ctx.trace_id());
        assert(cur->span_id() == my_ctx.span_id());
    }

    // 嵌套 co_await 子任务自动继承父上下文，且子任务修改不影响父任务
    const TraceContext child_override = make_ctx(
        "cccccccccccccccccccccccccccccccc", "3333333333333333");
    auto child_res = co_await child_inherits_and_overrides(my_ctx.trace_id().to_hex(), child_override);
    assert(child_res.has_value());
    assert(*child_res == "cccccccccccccccccccccccccccccccc");

    // 恢复到父协程后，上下文必须仍是 my_ctx
    auto restored = galay::tracing::current_context();
    assert(restored.has_value());
    assert(restored->trace_id() == my_ctx.trace_id());
    assert(restored->span_id() == my_ctx.span_id());

    co_return restored->trace_id().to_hex();
}

Task<void> verify_when_all_and_spawn_inheritance() {
    const TraceContext root = make_ctx(
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "1111111111111111");
    const TraceContext child_ov = make_ctx(
        "dddddddddddddddddddddddddddddddd", "4444444444444444");
    galay::tracing::set_current_context(root);

    // 1. when_all 并发扇出：所有分支自动继承 root 上下文
    auto [r1, r2] = co_await when_all(
        child_inherits_and_overrides(root.trace_id().to_hex(), child_ov),
        child_inherits_and_overrides(root.trace_id().to_hex(), child_ov));
    assert(r1.has_value() && *r1 == "dddddddddddddddddddddddddddddddd");
    assert(r2.has_value() && *r2 == "dddddddddddddddddddddddddddddddd");

    auto after_when_all = galay::tracing::current_context();
    assert(after_when_all.has_value());
    assert(after_when_all->trace_id() == root.trace_id());

    // 2. spawn_io / spawn_cpu 子任务自动继承 root 上下文
    auto rt = RuntimeHandle::current();
    assert(rt.has_value());
    auto h_io = rt->spawn_io(child_inherits_and_overrides(root.trace_id().to_hex(), child_ov));
    auto h_cpu = rt->spawn_cpu(child_inherits_and_overrides(root.trace_id().to_hex(), child_ov));
    assert(h_io.has_value() && h_cpu.has_value());
    auto io_res = co_await std::move(*h_io);
    auto cpu_res = co_await std::move(*h_cpu);
    assert(io_res.has_value() && *io_res == "dddddddddddddddddddddddddddddddd");
    assert(cpu_res.has_value() && *cpu_res == "dddddddddddddddddddddddddddddddd");

    auto after_spawn = galay::tracing::current_context();
    assert(after_spawn.has_value());
    assert(after_spawn->trace_id() == root.trace_id());

    galay::tracing::clear_current_context();
    assert(!galay::tracing::current_context().has_value());
    co_return;
}

inline void require_true(bool cond) {
    if (!cond) {
        std::abort();
    }
}

Task<void> nested_child_span_task(TraceId expected_trace, SpanId expected_parent) {
    auto inherited = galay::tracing::current_context();
    require_true(inherited.has_value());
    require_true(inherited->trace_id() == expected_trace);
    require_true(inherited->span_id() == expected_parent);

    {
        [[maybe_unused]] auto child_guard = galay::tracing::start_span("coro-subtask-span");
        const auto child_ctx = galay::tracing::current_context();
        require_true(child_ctx.has_value());
        require_true(child_ctx->trace_id() == expected_trace);
        require_true(child_ctx->parent_span_id().has_value());
        require_true(*child_ctx->parent_span_id() == expected_parent);
        co_yield true;
        require_true(galay::tracing::current_context() == child_ctx);
    }

    auto restored = galay::tracing::current_context();
    require_true(restored.has_value());
    require_true(restored->trace_id() == expected_trace);
    require_true(restored->span_id() == expected_parent);
    co_return;
}

Task<void> verify_nested_span_guard_in_coroutine() {
    require_true(!galay::tracing::current_context().has_value());

    // 循环超过 t_contextPool 缓存上限（64），回归验证 pop_context_state 不会双重释放或形成自环
    for (int iter = 0; iter < 96; ++iter) {
        [[maybe_unused]] auto root_guard = galay::tracing::start_span("coro-root");
        const auto root_ctx = galay::tracing::current_context();
        require_true(root_ctx.has_value());

        {
            [[maybe_unused]] auto child_guard = galay::tracing::start_span("coro-child");
            const auto child_ctx = galay::tracing::current_context();
            require_true(child_ctx.has_value());
            require_true(child_ctx->trace_id() == root_ctx->trace_id());
            require_true(child_ctx->parent_span_id().has_value());
            require_true(*child_ctx->parent_span_id() == root_ctx->span_id());

            co_yield true;
            require_true(galay::tracing::current_context() == child_ctx);

            {
                [[maybe_unused]] auto grandchild_guard = galay::tracing::start_span("coro-grandchild");
                const auto grandchild_ctx = galay::tracing::current_context();
                require_true(grandchild_ctx.has_value());
                require_true(grandchild_ctx->trace_id() == root_ctx->trace_id());
                require_true(*grandchild_ctx->parent_span_id() == child_ctx->span_id());
                auto sub = co_await nested_child_span_task(
                    grandchild_ctx->trace_id(), grandchild_ctx->span_id());
                require_true(sub.has_value());
                require_true(galay::tracing::current_context() == grandchild_ctx);
            }

            require_true(galay::tracing::current_context() == child_ctx);
            child_guard = galay::tracing::start_span("coro-replacement");
            co_yield true;
            require_true(galay::tracing::current_context() == child_guard.span().context());
        }

        require_true(galay::tracing::current_context() == root_ctx);
    }

    require_true(!galay::tracing::current_context().has_value());
    co_return;
}

// Regression for P0-48: SpanGuard created in a coroutine and moved out to outlive the coroutine
// (or destroyed inside another coroutine) must not UAF owner_task or corrupt the other coroutine's context.
Task<galay::tracing::SpanGuard> return_escaped_span_guard() {
    auto guard = galay::tracing::start_span("escaped-span");
    require_true(galay::tracing::current_context().has_value());
    co_return std::move(guard);
}

Task<void> destroy_foreign_guard_in_other_coro(galay::tracing::SpanGuard foreign_guard) {
    auto own_guard = galay::tracing::start_span("own-span");
    const auto own_ctx = galay::tracing::current_context();
    require_true(own_ctx.has_value());
    {
        auto to_drop = std::move(foreign_guard);
    }
    // Destroying a guard from another coroutine must NOT overwrite own_coro's context.
    require_true(galay::tracing::current_context() == own_ctx);
    co_return;
}

} // namespace

int main() {
    // 故意仅使用 1 个 IO 调度器线程，最大化同线程协程交错调度概率
    auto runtime = RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(1)
        .build();

    const TraceContext ctx_a = make_ctx(
        "11111111111111111111111111111111", "0101010101010101");
    const TraceContext ctx_b = make_ctx(
        "22222222222222222222222222222222", "0202020202020202");

    auto ha = runtime.spawn_io(interleaved_worker(ctx_a, 20));
    auto hb = runtime.spawn_io(interleaved_worker(ctx_b, 20));
    assert(ha.has_value() && hb.has_value());
    auto ra = ha->join();
    auto rb = hb->join();
    assert(ra.has_value() && *ra == "11111111111111111111111111111111");
    assert(rb.has_value() && *rb == "22222222222222222222222222222222");

    auto rv = runtime.block_on_io(verify_when_all_and_spawn_inheritance());
    assert(rv.has_value());

    auto rn = runtime.block_on_io(verify_nested_span_guard_in_coroutine());
    require_true(rn.has_value());

    // Escaped SpanGuard destroyed on main thread after owner coroutine finishes
    {
        auto escaped = runtime.block_on_io(return_escaped_span_guard());
        require_true(escaped.has_value());
    }
    // Escaped SpanGuard destroyed inside a different coroutine
    {
        auto escaped = runtime.block_on_io(return_escaped_span_guard());
        require_true(escaped.has_value());
        auto r_other = runtime.block_on_io(destroy_foreign_guard_in_other_coro(std::move(*escaped)));
        require_true(r_other.has_value());
    }

    // 主线程未受协程上下文影响
    assert(!galay::tracing::current_context().has_value());

    std::cout << "t18_coroutine_context_isolation PASSED" << std::endl;
    return 0;
}
