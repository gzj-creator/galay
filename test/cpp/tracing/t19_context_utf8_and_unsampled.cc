/**
 * @file t19_context_utf8_and_unsampled.cc
 * @brief 覆盖 galay-tracing 跨协程挂起析构上下文隔离(TRC-B1)、非法 UTF-8 与 NaN/Inf JSON 导出(TRC-B3)、
 *        BatchSpanProcessor 饱和超时与析构关闭导出器(TRC-B4)、空源文件日志转义(TRC-B5)及未采样零拷贝(TRC-P1)。
 */

#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-kernel/core/task.h>
#include <galay/cpp/galay-tracing/adapters/kernel_context.h>
#include <galay/cpp/galay-tracing/context/context_storage.h>
#include <galay/cpp/galay-tracing/kernel/batch_span_processor.h>
#include <galay/cpp/galay-tracing/kernel/file_span_exporter.h>
#include <galay/cpp/galay-tracing/kernel/sampler.h>
#include <galay/cpp/galay-tracing/kernel/span_guard.h>
#include <galay/cpp/galay-tracing/log/console_sink.h>

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <coroutine>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <optional>
#include <sstream>
#include <string>

namespace {

using namespace galay::tracing;
using galay::kernel::JoinHandle;
using galay::kernel::RuntimeBuilder;
using galay::kernel::RuntimeHandle;
using galay::kernel::Task;

bool require_cond(bool cond, const char* msg)
{
    if (!cond) {
        std::cerr << "[FAIL] " << msg << '\n';
        return false;
    }
    return true;
}

struct SuspendForeverAwaiter {
    std::atomic<bool>* suspended_flag = nullptr;

    bool await_ready() const noexcept { return false; }

    void await_suspend(std::coroutine_handle<>) noexcept
    {
        if (suspended_flag != nullptr) {
            suspended_flag->store(true, std::memory_order_release);
        }
    }

    void await_resume() noexcept {}
};

struct FrameDestroyProbe {
    std::atomic<bool>* destroyed = nullptr;
    ~FrameDestroyProbe() noexcept
    {
        if (destroyed != nullptr) {
            destroyed->store(true, std::memory_order_release);
        }
    }
};

Task<void> suspended_span_owner(std::atomic<bool>* suspended, std::atomic<bool>* destroyed)
{
    FrameDestroyProbe probe{destroyed};
    TraceContext root_a(
        TraceId::from_hex("11111111111111111111111111111111"),
        SpanId::from_hex("aaaaaaaaaaaaaaaa"),
        0x01);
    set_current_context(root_a);
    SpanGuard guard = start_span("suspended_coroutine_span");
    co_await SuspendForeverAwaiter{suspended};
    (void)guard;
}

Task<bool> destroy_foreign_suspended_task_inside_active_coroutine()
{
    auto rt = RuntimeHandle::current();
    if (!rt.has_value()) {
        co_return false;
    }

    std::atomic<bool> a_suspended{false};
    std::atomic<bool> a_destroyed{false};
    auto spawned_a = rt->spawn_io(suspended_span_owner(&a_suspended, &a_destroyed));
    if (!spawned_a.has_value()) {
        co_return false;
    }
    std::optional<JoinHandle<void>> handle_a(std::move(*spawned_a));

    while (!a_suspended.load(std::memory_order_acquire)) {
        co_yield true;
    }

    // 在当前协程 B 中激活独立上下文，然后直接销毁处于挂起态且持有活跃 SpanGuard 的协程 A。
    TraceContext ctx_b(
        TraceId::from_hex("22222222222222222222222222222222"),
        SpanId::from_hex("bbbbbbbbbbbbbbbb"),
        0x01);
    set_current_context(ctx_b);

    handle_a.reset();

    if (!a_destroyed.load(std::memory_order_acquire)) {
        co_return false;
    }

    const auto after = current_context();
    co_return after.has_value() &&
              after->trace_id() == ctx_b.trace_id() &&
              after->span_id() == ctx_b.span_id();
}

bool test_suspended_span_guard_cross_coroutine_teardown()
{
    auto runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    auto res = runtime.block_on_io(destroy_foreign_suspended_task_inside_active_coroutine());
    runtime.stop();
    return require_cond(res.has_value() && *res,
                        "destroying suspended coroutine with SpanGuard corrupted active coroutine context");
}

bool test_file_exporter_utf8_nan_and_full_fields()
{
    const auto temp_path = std::filesystem::temp_directory_path() /
                           ("galay_t19_spans_" + std::to_string(::getpid()) + ".jsonl");
    std::error_code ec;
    (void)std::filesystem::remove(temp_path, ec);

    {
        FileSpanExporter exporter(temp_path);
        SpanContext ctx(
            TraceId::from_hex("33333333333333333333333333333333"),
            SpanId::from_hex("cccccccccccccccc"),
            0x01);
        ctx.set_parent_span_id(SpanId::from_hex("dddddddddddddddd"));

        std::string invalid_utf8 = "prefix_\xFF\x80_suffix";
        Span span(invalid_utf8, ctx, "vendor=val");
        span.set_kind(SpanKind::kServer);
        span.set_status(SpanStatusCode::kError, "err_\xFE_msg");
        if (!require_cond(span.set_attribute("f64_bad_a", std::numeric_limits<double>::quiet_NaN()) &&
                              span.set_attribute("f64_bad_b", std::numeric_limits<double>::infinity()) &&
                              span.set_attribute("bad_str", invalid_utf8),
                          "set_attribute failed")) {
            return false;
        }
        span.end();

        const Span batch[1] = {span.clone()};
        auto exported = exporter.export_spans(batch);
        if (!require_cond(exported == ExportResult::kSuccess, "FileSpanExporter export failed")) {
            return false;
        }
        if (!require_cond(exporter.shutdown(std::chrono::milliseconds(100)),
                          "FileSpanExporter shutdown failed")) {
            return false;
        }
    }

    std::ifstream in(temp_path);
    const std::string json((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    in.close();
    (void)std::filesystem::remove(temp_path, ec);

    return require_cond(json.find("\\uFFFD") != std::string::npos,
                        "invalid UTF-8 was not sanitized with \\uFFFD") &&
           require_cond(json.find("nan") == std::string::npos &&
                            json.find("inf") == std::string::npos &&
                            json.find("NaN") == std::string::npos,
                        "NaN/Inf leaked into exported JSON") &&
           require_cond(json.find("\"parent_span_id\":\"dddddddddddddddd\"") != std::string::npos,
                        "FileSpanExporter missing parent_span_id") &&
           require_cond(json.find("\"kind\":") != std::string::npos &&
                            json.find("\"status\":") != std::string::npos &&
                            json.find("\"attributes\":") != std::string::npos,
                        "FileSpanExporter missing kind/status/attributes fields");
}

class ShutdownTrackingExporter final : public SpanExporter {
public:
    explicit ShutdownTrackingExporter(std::atomic<int>* shutdown_calls)
        : m_shutdown_calls(shutdown_calls)
    {
    }

    ExportResult export_spans(std::span<const Span>) override
    {
        return ExportResult::kSuccess;
    }

    bool force_flush(std::chrono::milliseconds) override { return true; }

    bool shutdown(std::chrono::milliseconds) override
    {
        m_shutdown_calls->fetch_add(1, std::memory_order_acq_rel);
        return true;
    }

private:
    std::atomic<int>* m_shutdown_calls;
};

bool test_batch_processor_saturating_timeout_and_dtor_shutdown()
{
    std::atomic<int> shutdown_calls{0};
    {
        BatchSpanProcessorConfig cfg;
        cfg.flush_interval = std::chrono::milliseconds::max();
        BatchSpanProcessor processor(
            std::make_unique<ShutdownTrackingExporter>(&shutdown_calls),
            cfg);

        // 传入 milliseconds::max() 不得发生时间点有符号加法溢出。
        if (!require_cond(processor.force_flush(std::chrono::milliseconds::max()),
                          "force_flush(max) failed")) {
            return false;
        }
        // 故意不显式调用 processor.shutdown(...)，验证析构函数必定调用 exporter->shutdown()。
    }
    return require_cond(shutdown_calls.load(std::memory_order_acquire) >= 1,
                        "~BatchSpanProcessor did not invoke exporter->shutdown()");
}

bool test_console_sink_null_source_and_unsampled_zero_copy()
{
    std::ostringstream oss;
    ConsoleSink sink(oss);
    SourceLocation null_loc{nullptr, 42, nullptr};
    LogRecord rec(LogLevel::kWarn, "hello\n\"world\"\t\\end", null_loc);
    sink.write(rec);
    const std::string formatted = oss.str();
    if (!require_cond(!formatted.empty() && formatted.find("\\n") != std::string::npos &&
                          formatted.find("\\\"") != std::string::npos,
                      "ConsoleSink did not safely escape log message with null source.file")) {
        return false;
    }

    AlwaysOffSampler off_sampler;
    set_sampler(&off_sampler);
    clear_current_context();
    {
        SpanGuard unsampled = start_span("unsampled_operation_name_must_not_allocate");
        const bool ok = !unsampled.span().context().sampled() &&
                        unsampled.span().name().empty();
        set_sampler(nullptr);
        if (!require_cond(ok, "unsampled start_span unexpectedly copied span name")) {
            return false;
        }
    }
    clear_current_context();
    return true;
}

bool test_p2_async_log_sink_and_context_noexcept_contract()
{
    // P2-57: current_context / capture_trace_context / KernelTraceContextScope copy std::string tracestate,
    // so they must NOT advertise false noexcept.
    static_assert(!noexcept(current_context()));
    static_assert(!noexcept(capture_trace_context()));
    static_assert(!std::is_nothrow_constructible_v<KernelTraceContextScope, std::optional<TraceContext>>);

    // P2-56: AsyncLogSink lock-free coroutine-safe delivery + flush
    std::ostringstream oss;
    auto inner = std::make_shared<ConsoleSink>(oss);
    AsyncLogSink async_sink(inner, 64);
    for (int i = 0; i < 16; ++i) {
        async_sink.write(LogRecord(LogLevel::kInfo, "async-msg-" + std::to_string(i), SourceLocation{"test.cc", static_cast<std::uint_least32_t>(i), "fn"}));
    }
    async_sink.flush();
    async_sink.shutdown();
    const std::string out = oss.str();
    return require_cond(async_sink.dropped_count() == 0 &&
                            out.find("async-msg-0") != std::string::npos &&
                            out.find("async-msg-15") != std::string::npos,
                        "AsyncLogSink failed to flush queued records");
}

} // namespace

int main()
{
    if (!test_suspended_span_guard_cross_coroutine_teardown()) {
        return 1;
    }
    if (!test_file_exporter_utf8_nan_and_full_fields()) {
        return 1;
    }
    if (!test_batch_processor_saturating_timeout_and_dtor_shutdown()) {
        return 1;
    }
    if (!test_console_sink_null_source_and_unsampled_zero_copy()) {
        return 1;
    }
    if (!test_p2_async_log_sink_and_context_noexcept_contract()) {
        return 1;
    }
    std::cout << "t19_context_utf8_and_unsampled PASS\n";
    return 0;
}
