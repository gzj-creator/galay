#include <galay/cpp/galay-tracing/log/console_sink.h>
#include <galay/cpp/galay-tracing/log/logger.h>

#include <atomic>
#include <cassert>
#include <chrono>
#include <future>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

using namespace galay::tracing;
using namespace std::chrono_literals;

namespace {

struct GateSink final : LogSink {
    void write(const LogRecord&) override {
        entered.store(true);
        entered.notify_one();
        release.wait(false);
        written.fetch_add(1);
    }

    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};
    std::atomic<unsigned> written{0};
};

class BlockingConsoleBuffer final : public std::streambuf {
public:
    std::promise<void> entered;
    std::atomic<bool> release{false};

protected:
    std::streamsize xsputn(const char*, std::streamsize size) override {
        entered.set_value();
        release.wait(false);
        return size;
    }
};

void check_default_console_write_is_asynchronous()
{
    BlockingConsoleBuffer output;
    auto entered = output.entered.get_future();
    auto* previous = std::cout.rdbuf(&output);
    auto writer = std::async(std::launch::async, [] {
        default_logger().write(LogRecord(LogLevel::kInfo, "slow default console"));
    });
    const bool reached_console = entered.wait_for(5s) == std::future_status::ready;
    const bool writer_returned = writer.wait_for(500ms) == std::future_status::ready;
    output.release.store(true);
    output.release.notify_one();
    writer.get();
    default_logger().clear_sinks();
    [[maybe_unused]] auto* restored = std::cout.rdbuf(previous);
    assert(reached_console && writer_returned);
}

void check_in_flight_flush()
{
    auto gate = std::make_shared<GateSink>();
    AsyncLogSink sink(gate);
    sink.write(LogRecord(LogLevel::kInfo, "pending"));
    gate->entered.wait(false);
    std::promise<void> started;
    auto flushed = std::async(std::launch::async, [&] {
        started.set_value();
        sink.flush();
        return gate->written.load();
    });
    started.get_future().wait();
    const auto blocked = flushed.wait_for(30ms) == std::future_status::timeout;
    gate->release.store(true);
    gate->release.notify_one();
    assert(blocked && flushed.get() == 1);
    sink.shutdown();
    sink.flush();
}

void check_shutdown()
{
    auto gate = std::make_shared<GateSink>();
    gate->release.store(true);
    AsyncLogSink sink(gate, 4096);
    std::atomic<unsigned> started{};
    std::vector<std::thread> writers;
    for (int i = 0; i < 4; ++i) {
        writers.emplace_back([&] {
            const LogRecord record(LogLevel::kInfo, std::string(4096, 'x'));
            sink.write(record);
            started.fetch_add(1);
            for (int n = 0; n < 256; ++n) sink.write(record);
        });
    }
    while (started.load() < 4) std::this_thread::yield();
    sink.shutdown();
    const auto count = gate->written.load();
    for (auto& writer : writers) writer.join();
    sink.flush();
    assert(count >= 4 && count == gate->written.load() && sink.dropped_count() == 0);
}

void check_snapshot_retirement()
{
    Logger logger;
    auto gate = std::make_shared<GateSink>();
    logger.add_sink(gate);
    std::thread writer([&] { logger.write(LogRecord(LogLevel::kInfo, "snapshot")); });
    gate->entered.wait(false);
    logger.clear_sinks();
    gate->release.store(true);
    gate->release.notify_one();
    writer.join();
    assert(gate->written.load() == 1);
}

void check_lock_free_retired_snapshot_reclamation_under_load()
{
    Logger logger;
    std::atomic<bool> stop{false};
    std::vector<std::thread> publishers;
    for (int i = 0; i < 4; ++i) {
        publishers.emplace_back([&] {
            while (!stop.load(std::memory_order_acquire)) {
                logger.write(LogRecord(LogLevel::kInfo, "concurrent-publish"));
            }
        });
    }

    std::vector<std::weak_ptr<LogSink>> retired_sinks;
    retired_sinks.reserve(64);
    for (int i = 0; i < 64; ++i) {
        auto sink = std::make_shared<GateSink>();
        sink->release.store(true, std::memory_order_relaxed);
        retired_sinks.push_back(sink);
        logger.add_sink(std::move(sink));
        logger.clear_sinks();
    }

    stop.store(true, std::memory_order_release);
    for (auto& publisher : publishers) {
        publisher.join();
    }
    logger.clear_sinks();

    for (const auto& weak_sink : retired_sinks) {
        assert(weak_sink.expired());
    }
}

struct CapturedLocation {
    bool file_non_null{false};
    std::string file;
    bool func_non_null{false};
    std::string func;
};

struct LocationCaptureSink final : LogSink {
    void write(const LogRecord& record) override {
        CapturedLocation loc;
        loc.file_non_null = (record.source.file != nullptr);
        if (loc.file_non_null) {
            loc.file.assign(record.source.file);
        }
        loc.func_non_null = (record.source.function != nullptr);
        if (loc.func_non_null) {
            loc.func.assign(record.source.function);
        }
        captured.push_back(std::move(loc));
    }

    std::vector<CapturedLocation> captured;
};

void check_source_location_distinguishes_empty_string_from_null()
{
    auto capture = std::make_shared<LocationCaptureSink>();
    AsyncLogSink sink(capture);
    sink.write(LogRecord(LogLevel::kInfo, "default-loc", SourceLocation{}));
    sink.write(LogRecord(LogLevel::kInfo, "null-loc", SourceLocation{nullptr, 0, nullptr}));
    sink.flush();
    sink.shutdown();

    assert(capture->captured.size() == 2);
    assert(capture->captured[0].file_non_null);
    assert(capture->captured[0].file.empty());
    assert(capture->captured[0].func_non_null);
    assert(capture->captured[0].func.empty());
    assert(!capture->captured[1].file_non_null);
    assert(!capture->captured[1].func_non_null);
}

} // namespace

int main()
{
    check_default_console_write_is_asynchronous();
    check_in_flight_flush();
    check_snapshot_retirement();
    check_lock_free_retired_snapshot_reclamation_under_load();
    check_source_location_distinguishes_empty_string_from_null();
    for (int i = 0; i < 32; ++i) check_shutdown();
}
