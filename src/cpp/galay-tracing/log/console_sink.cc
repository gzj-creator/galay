/**
 * @file console_sink.cc
 * @brief 控制台日志输出 Sink 实现
 * @author galay-tracing
 * @version 1.0.0
 *
 * @details 将 LogRecord 格式化为 key=value 形式并输出到指定的标准流，
 * 支持追踪上下文（trace_id/span_id）和源码位置信息。
 */

#include "console_sink.h"

#include "log_level.h"

#include <galay/thirdparty/concurrentqueue/moodycamel/concurrentqueue.h>

#include <array>
#include <atomic>
#include <charconv>
#include <iostream>
#include <string>
#include <thread>
#include <utility>

namespace galay::tracing {

namespace {

std::atomic_flag g_console_stream_lock = ATOMIC_FLAG_INIT;

class ConsoleStreamSpinGuard {
public:
    ConsoleStreamSpinGuard() noexcept {
        std::uint32_t spins = 0;
        while (g_console_stream_lock.test_and_set(std::memory_order_acquire)) {
            if ((++spins & 0x3fU) == 0U) {
                std::this_thread::yield();
            }
        }
    }

    ~ConsoleStreamSpinGuard() noexcept {
        g_console_stream_lock.clear(std::memory_order_release);
    }

    ConsoleStreamSpinGuard(const ConsoleStreamSpinGuard&) = delete;
    ConsoleStreamSpinGuard& operator=(const ConsoleStreamSpinGuard&) = delete;
};

void append_escaped_log_text(std::string& out, std::string_view text) {
    static constexpr char kHex[] = "0123456789abcdef";
    for (const unsigned char ch : text) {
        switch (ch) {
        case '"':
            out.append("\\\"");
            break;
        case '\\':
            out.append("\\\\");
            break;
        case '\n':
            out.append("\\n");
            break;
        case '\r':
            out.append("\\r");
            break;
        case '\t':
            out.append("\\t");
            break;
        default:
            if (ch < 0x20) {
                out.append("\\x");
                out.push_back(kHex[ch >> 4U]);
                out.push_back(kHex[ch & 0x0FU]);
            } else {
                out.push_back(static_cast<char>(ch));
            }
            break;
        }
    }
}

} // namespace

ConsoleSink::ConsoleSink(std::ostream& out)
    : m_out(&out) {
}

ConsoleSink::ConsoleSink()
    : ConsoleSink(std::cout) {
}

void ConsoleSink::write(const LogRecord& record) {
    if (m_out == nullptr) {
        return;
    }
    const std::string_view file_sv = record.source.file != nullptr
        ? std::string_view(record.source.file)
        : std::string_view{};
    std::string line;
    line.reserve(96 + file_sv.size() + record.message.size());
    line.append("level=");
    line.append(log_level_name(record.level));
    if (record.context.has_value()) {
        const auto trace_hex = record.context->trace_id().to_hex_array();
        const auto span_hex = record.context->span_id().to_hex_array();
        line.append(" trace_id=");
        line.append(trace_hex.data(), trace_hex.size());
        line.append(" span_id=");
        line.append(span_hex.data(), span_hex.size());
    }
    line.append(" file=");
    append_escaped_log_text(line, file_sv);
    line.push_back(':');
    std::array<char, 16> line_buf{};
    auto [end, err] = std::to_chars(line_buf.data(), line_buf.data() + line_buf.size(), record.source.line);
    if (err == std::errc{}) {
        line.append(line_buf.data(), static_cast<std::size_t>(end - line_buf.data()));
    }
    line.append(" msg=\"");
    append_escaped_log_text(line, record.message);
    line.append("\"\n");
    ConsoleStreamSpinGuard guard;
    m_out->write(line.data(), static_cast<std::streamsize>(line.size()));
}

struct AsyncLogSink::State {
    struct QueuedRecord {
        std::optional<LogRecord> record;
        std::string file_copy;
        std::string func_copy;
    };

    std::shared_ptr<LogSink> target;
    std::size_t max_queue_size{8192};
    moodycamel::ConcurrentQueue<QueuedRecord> queue;
    std::atomic<std::size_t> queued{0};
    std::atomic<std::size_t> dropped{0};
    std::atomic<std::uint32_t> wake_seq{0};
    std::atomic<std::uint64_t> submitted_gen{0};
    std::atomic<std::uint64_t> drained_gen{0};
    std::atomic<bool> stopping{false};
    std::thread worker;

    State(std::shared_ptr<LogSink> sink, std::size_t cap)
        : target(std::move(sink)),
          max_queue_size(cap > 0 ? cap : 1) {
        worker = std::thread([this] { run_loop(); });
    }

    ~State() noexcept {
        stop();
    }

    void drain_batch() noexcept {
        QueuedRecord item;
        while (queue.try_dequeue(item)) {
            queued.fetch_sub(1, std::memory_order_acq_rel);
            if (target != nullptr && item.record.has_value()) {
                item.record->source.file = item.file_copy.empty() ? nullptr : item.file_copy.c_str();
                item.record->source.function = item.func_copy.empty() ? nullptr : item.func_copy.c_str();
                target->write(*item.record);
            }
            drained_gen.fetch_add(1, std::memory_order_release);
            drained_gen.notify_all();
        }
    }

    void run_loop() noexcept {
        for (;;) {
            drain_batch();
            const std::uint32_t observed = wake_seq.load(std::memory_order_acquire);
            if (stopping.load(std::memory_order_acquire)) {
                drain_batch();
                return;
            }
            if (queued.load(std::memory_order_acquire) == 0) {
                wake_seq.wait(observed, std::memory_order_acquire);
            }
        }
    }

    void stop() noexcept {
        bool expected = false;
        if (stopping.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            wake_seq.fetch_add(1, std::memory_order_acq_rel);
            wake_seq.notify_all();
        }
        if (worker.joinable()) {
            worker.join();
        }
    }
};

AsyncLogSink::AsyncLogSink(std::shared_ptr<LogSink> target, std::size_t max_queue_size)
    : m_state(std::make_unique<State>(std::move(target), max_queue_size)) {
}

AsyncLogSink::~AsyncLogSink() noexcept = default;
AsyncLogSink::AsyncLogSink(AsyncLogSink&&) noexcept = default;
AsyncLogSink& AsyncLogSink::operator=(AsyncLogSink&&) noexcept = default;

void AsyncLogSink::write(const LogRecord& record) {
    if (!m_state || m_state->target == nullptr ||
        m_state->stopping.load(std::memory_order_acquire)) {
        return;
    }
    std::size_t cur = m_state->queued.load(std::memory_order_relaxed);
    for (;;) {
        if (cur >= m_state->max_queue_size) {
            m_state->dropped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (m_state->queued.compare_exchange_weak(
                cur, cur + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            break;
        }
    }
    State::QueuedRecord item;
    item.record.emplace(record.clone());
    if (record.source.file != nullptr) {
        item.file_copy.assign(record.source.file);
    }
    if (record.source.function != nullptr) {
        item.func_copy.assign(record.source.function);
    }
    m_state->submitted_gen.fetch_add(1, std::memory_order_release);
    if (!m_state->queue.enqueue(std::move(item))) {
        m_state->queued.fetch_sub(1, std::memory_order_acq_rel);
        m_state->drained_gen.fetch_add(1, std::memory_order_release);
        m_state->drained_gen.notify_all();
        m_state->dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    m_state->wake_seq.fetch_add(1, std::memory_order_release);
    m_state->wake_seq.notify_one();
}

void AsyncLogSink::flush() noexcept {
    if (!m_state) {
        return;
    }
    const std::uint64_t target_gen = m_state->submitted_gen.load(std::memory_order_acquire);
    m_state->wake_seq.fetch_add(1, std::memory_order_release);
    m_state->wake_seq.notify_one();
    for (;;) {
        const std::uint64_t done = m_state->drained_gen.load(std::memory_order_acquire);
        if (done >= target_gen || m_state->queued.load(std::memory_order_acquire) == 0) {
            break;
        }
        m_state->drained_gen.wait(done, std::memory_order_acquire);
    }
}

void AsyncLogSink::shutdown() noexcept {
    if (m_state) {
        m_state->stop();
    }
}

std::size_t AsyncLogSink::dropped_count() const noexcept {
    return m_state ? m_state->dropped.load(std::memory_order_relaxed) : 0;
}

} // namespace galay::tracing
