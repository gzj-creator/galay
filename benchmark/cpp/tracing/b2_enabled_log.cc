#include "../common/benchmark_environment.h"

#include <galay/cpp/galay-tracing/log/logger.h>
#include <galay/cpp/galay-tracing/log/log_sink.h>

#include <chrono>
#include <iostream>
#include <memory>

namespace {

class NullSink final : public galay::tracing::LogSink {
public:
    void write(const galay::tracing::LogRecord&) override {
        ++count;
    }

    std::size_t count{0};
};

[[nodiscard]] const char* build_type() {
#ifdef NDEBUG
    return "Release";
#else
    return "Debug";
#endif
}

} // namespace

int main() {
    if (!galay::benchmark::initialize_benchmark_environment()) {
        return 1;
    }

    constexpr int kIterations = 100000;
    auto sink = std::make_shared<NullSink>();
    galay::tracing::Logger logger;
    logger.clear_sinks();
    logger.add_sink(sink);
    logger.set_level(galay::tracing::LogLevel::kInfo);

    const auto measure = [&logger] {
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < kIterations; ++i) {
            logger.log(galay::tracing::LogLevel::kInfo, {"benchmark/b2_enabled_log.cc", 0, "main"}, "value {}", i);
        }
        const auto elapsed = std::chrono::steady_clock::now() - start;
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
        return static_cast<double>(ns) / kIterations;
    };

    const auto ns_per_log = measure();
    const auto writes = sink->count;
    galay::tracing::set_current_context(galay::tracing::TraceContext(
        galay::tracing::TraceId::from_hex("4bf92f3577b34da6a3ce929d0e0e4736"),
        galay::tracing::SpanId::from_hex("00f067aa0ba902b7"),
        0x01,
        "vendor=opaque-tracestate-that-exceeds-small-string-storage"));
    const auto traced_ns_per_log = measure();
    galay::tracing::clear_current_context();

    std::cout << "B2-EnabledLog workload=" << kIterations << " build=" << build_type()
              << " backend=core ns_per_log=" << ns_per_log
              << " sink_writes=" << writes << " traced_ns_per_log=" << traced_ns_per_log
              << " total_sink_writes=" << sink->count << '\n';
}
