/**
 * @file logger.cc
 * @brief 日志系统核心：Logger、Writer、全局 API 实现
 * @author galay-tracing
 * @version 1.0.0
 *
 * @details 实现 Logger 的 Sink 快照管理（无锁读取 + 写时复制）、
 * 类型擦除写入器的全局配置、结构化事件到普通日志的降级转换，
 * 以及进程级默认 Logger 和默认写入器的管理。
 */

#include "logger.h"

#include "console_sink.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <format>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace galay::tracing {

namespace {

std::atomic<Logger*> g_defaultLogger{nullptr};

struct DefaultLogWriterSnapshot {
    detail::ErasedLogWriter writer;
};

std::mutex g_defaultWriterConfigMutex;
std::vector<std::unique_ptr<DefaultLogWriterSnapshot>> g_defaultWriterSnapshots;

[[nodiscard]] detail::ErasedLogWriter logger_writer_ref(Logger& logger) noexcept {
    return detail::ErasedLogWriter{
        .object = &logger,
        .is_enabled_fn = [](const void* object, LogLevel level) noexcept {
            return static_cast<const Logger*>(object)->is_enabled(level);
        },
        .write_fn = [](void* object, LogRecord record) {
            static_cast<Logger*>(object)->write(std::move(record));
        },
        .write_structured_fn = [](void* object, StructuredLogRecord record) {
            static_cast<Logger*>(object)->write(record);
        },
    };
}

[[nodiscard]] Logger& built_in_default_logger() {
    static Logger& logger = *[] {
        static Logger instance;
        instance.add_sink(std::make_shared<AsyncLogSink>(std::make_shared<ConsoleSink>()));
        return &instance;
    }();
    return logger;
}

[[nodiscard]] const DefaultLogWriterSnapshot& built_in_default_writer_snapshot() {
    static const DefaultLogWriterSnapshot snapshot{logger_writer_ref(built_in_default_logger())};
    return snapshot;
}

void append_field_value(std::string& message, const LogFieldValue& value) {
    std::array<char, 32> buffer{};
    switch (value.type()) {
    case LogFieldType::kInt64: {
        auto [end, error] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value.as_int64());
        if (error == std::errc{}) {
            message.append(buffer.data(), static_cast<std::size_t>(end - buffer.data()));
        }
        break;
    }
    case LogFieldType::kUInt64: {
        auto [end, error] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value.as_uint64());
        if (error == std::errc{}) {
            message.append(buffer.data(), static_cast<std::size_t>(end - buffer.data()));
        }
        break;
    }
    case LogFieldType::kDouble:
        message.append(std::to_string(value.as_double()));
        break;
    case LogFieldType::kBool:
        message.append(value.as_bool() ? "true" : "false");
        break;
    case LogFieldType::kString:
        message.append(value.as_string());
        break;
    }
}

[[nodiscard]] LogRecord make_log_record(StructuredLogRecord record) {
    std::size_t estimatedSize = record.name.size();
    for (const auto& field : record.fields) {
        estimatedSize += field.name.size() + 2;
        if (field.value.type() == LogFieldType::kString) {
            estimatedSize += field.value.as_string().size();
        } else {
            estimatedSize += 24;
        }
    }
    std::string message;
    message.reserve(estimatedSize);
    message.append(record.name);
    for (const auto& field : record.fields) {
        message.push_back(' ');
        message.append(field.name);
        message.push_back('=');
        append_field_value(message, field.value);
    }

    return LogRecord(
        record.level,
        std::move(message),
        record.source,
        std::move(record.context));
}

} // namespace

namespace detail {

std::atomic<const ErasedLogWriter*> g_defaultLogWriterPtr{nullptr};

void ErasedLogWriter::write_structured_fallback(StructuredLogRecord record) const {
    if (write_fn != nullptr) {
        try {
            write_fn(object, make_log_record(std::move(record)));
        } catch (...) {
        }
    }
}

const ErasedLogWriter* built_in_default_log_writer_ptr() {
    return &built_in_default_writer_snapshot().writer;
}

void set_default_log_writer_ref(ErasedLogWriter writer) {
    if (writer.object == nullptr) {
        g_defaultLogWriterPtr.store(nullptr, std::memory_order_release);
        return;
    }

    const ErasedLogWriter* target = nullptr;
    {
        std::lock_guard lock(g_defaultWriterConfigMutex);
        for (const auto& existing : g_defaultWriterSnapshots) {
            if (existing->writer.object == writer.object &&
                existing->writer.is_enabled_fn == writer.is_enabled_fn &&
                existing->writer.write_fn == writer.write_fn &&
                existing->writer.write_structured_fn == writer.write_structured_fn) {
                target = &existing->writer;
                break;
            }
        }
        if (target == nullptr) {
            auto next = std::make_unique<DefaultLogWriterSnapshot>(writer);
            target = &next->writer;
            // Keep old snapshots alive for lock-free readers that already loaded
            // the previous pointer. Default writer configuration is rare.
            g_defaultWriterSnapshots.push_back(std::move(next));
        }
    }
    g_defaultLogWriterPtr.store(target, std::memory_order_release);
}

ErasedLogWriter default_log_writer_ref() {
    return *default_log_writer_ptr();
}

DefaultLogWriter default_log_writer() {
    return DefaultLogWriter(default_log_writer_ptr());
}

} // namespace detail

Logger::Logger(LogLevel level) noexcept
    : m_level(level) {
    static_assert(std::atomic<const SinkSnapshot*>::is_always_lock_free,
                  "Logger requires lock-free pointer atomics");
}

Logger::~Logger() {
    replace_sink_snapshot(nullptr);
}

void Logger::replace_sink_snapshot(const SinkSnapshot* next) noexcept {
    const SinkSnapshot* old = m_sink_snapshot.exchange(next, std::memory_order_seq_cst);
    if (old != nullptr) {
        const SinkSnapshot* head = m_retired_snapshots.load(std::memory_order_acquire);
        do {
            old->retired_next = head;
        } while (!m_retired_snapshots.compare_exchange_weak(
            head, old, std::memory_order_seq_cst, std::memory_order_acquire));
    }
    collect_retired_snapshots();
}

void Logger::collect_retired_snapshots() noexcept {
    for (;;) {
        const SinkSnapshot* list = m_retired_snapshots.exchange(nullptr, std::memory_order_seq_cst);
        if (list == nullptr) {
            return;
        }
        if (m_snapshot_pin_count.load(std::memory_order_seq_cst) == 0) {
            while (list != nullptr) {
                const SinkSnapshot* next = list->retired_next;
                if (list->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    delete list;
                }
                list = next;
            }
            return;
        }
        const SinkSnapshot* tail = list;
        while (tail->retired_next != nullptr) {
            tail = tail->retired_next;
        }
        const SinkSnapshot* head = m_retired_snapshots.load(std::memory_order_acquire);
        do {
            tail->retired_next = head;
        } while (!m_retired_snapshots.compare_exchange_weak(
            head, list, std::memory_order_seq_cst, std::memory_order_acquire));
        if (m_snapshot_pin_count.load(std::memory_order_seq_cst) != 0) {
            return;
        }
    }
}

void Logger::set_level(LogLevel level) noexcept {
    m_level.store(level, std::memory_order_relaxed);
}

LogLevel Logger::level() const noexcept {
    return m_level.load(std::memory_order_relaxed);
}

bool Logger::is_enabled(LogLevel recordLevel) const noexcept {
    const auto threshold = level();
    return threshold != LogLevel::kOff && static_cast<int>(recordLevel) >= static_cast<int>(threshold);
}

void Logger::add_sink(std::shared_ptr<LogSink> sink) {
    if (!sink) {
        return;
    }

    std::lock_guard lock(m_mutex);
    const SinkSnapshot* current = m_sink_snapshot.load(std::memory_order_acquire);
    auto next = std::make_unique<SinkSnapshot>(current != nullptr ? current->clone() : SinkSnapshot{});
    next->sinks.push_back(std::move(sink));
    replace_sink_snapshot(next.release());
}

void Logger::clear_sinks() {
    std::lock_guard lock(m_mutex);
    replace_sink_snapshot(nullptr);
}

void Logger::write(LogRecord record) {
    publish(std::move(record));
}

void Logger::write(StructuredLogRecord record) {
    try {
        publish(make_log_record(std::move(record)));
    } catch (...) {
    }
}

void Logger::publish(LogRecord record) {
    m_snapshot_pin_count.fetch_add(1, std::memory_order_seq_cst);
    const SinkSnapshot* snapshot = m_sink_snapshot.load(std::memory_order_seq_cst);
    if (snapshot != nullptr) {
        snapshot->refs.fetch_add(1, std::memory_order_relaxed);
    }
    const bool last_unpin =
        m_snapshot_pin_count.fetch_sub(1, std::memory_order_seq_cst) == 1;
    if (last_unpin &&
        m_retired_snapshots.load(std::memory_order_seq_cst) != nullptr) {
        collect_retired_snapshots();
    }
    if (snapshot == nullptr) {
        return;
    }

    struct SnapshotReleaseGuard {
        const SinkSnapshot* snap;
        ~SnapshotReleaseGuard() {
            if (snap->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                delete snap;
            }
        }
    } guard{snapshot};

    for (const auto& sink : snapshot->sinks) {
        try {
            sink->write(record);
        } catch (...) {
        }
    }
}

Logger& default_logger() {
    if (auto* logger = g_defaultLogger.load(std::memory_order_acquire); logger != nullptr) {
        return *logger;
    }
    return built_in_default_logger();
}

void set_default_logger(Logger* logger) {
    g_defaultLogger.store(logger, std::memory_order_release);
    set_default_log_writer(logger);
}

void set_default_log_writer(std::nullptr_t) {
    detail::set_default_log_writer_ref({});
}

} // namespace galay::tracing
