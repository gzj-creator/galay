#include <galay/cpp/galay-tracing/log/console_sink.h>
#include <galay/cpp/galay-tracing/log/logger.h>

#include <atomic>
#include <cassert>
#include <chrono>
#include <future>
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

} // namespace

int main()
{
    check_in_flight_flush();
    check_snapshot_retirement();
    for (int i = 0; i < 32; ++i) check_shutdown();
}
