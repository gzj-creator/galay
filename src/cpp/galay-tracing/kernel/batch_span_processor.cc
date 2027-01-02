/**
 * @file batch_span_processor.cc
 * @brief 批量 Span 处理器实现
 * @author galay-tracing
 * @version 1.0.0
 *
 * @details 基于 moodycamel ConcurrentQueue 的无锁队列和后台工作线程实现批量 Span 导出，
 * 支持定时刷新、队列溢出丢弃统计、优雅关闭和并发 force_flush。
 */

#include "batch_span_processor.h"

#include "../common/tracing_log.h"

#include <galay/thirdparty/concurrentqueue/moodycamel/concurrentqueue.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <iterator>
#include <memory>
#include <mutex>
#include <semaphore>
#include <thread>
#include <utility>

namespace galay::tracing {

namespace {

struct SpanQueueTraits : moodycamel::ConcurrentQueueDefaultTraits {
    static constexpr size_t BLOCK_SIZE = 512;
    static constexpr size_t IMPLICIT_INITIAL_INDEX_SIZE = 256;
    static constexpr size_t EXPLICIT_INITIAL_INDEX_SIZE = 256;
};

[[nodiscard]] BatchSpanProcessorConfig normalize_config(BatchSpanProcessorConfig config) noexcept {
    config.queue_capacity = std::max<std::size_t>(config.queue_capacity, 1);
    config.max_batch_size = std::clamp<std::size_t>(config.max_batch_size, 1, config.queue_capacity);
    if (config.flush_interval <= std::chrono::milliseconds::zero()) {
        config.flush_interval = std::chrono::milliseconds(1);
    }
    return config;
}

[[nodiscard]] std::chrono::steady_clock::time_point saturating_deadline(
    std::chrono::milliseconds timeout) noexcept {
    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();
    if (timeout <= std::chrono::milliseconds::zero()) {
        return now;
    }
    const auto max_delta = Clock::time_point::max() - now;
    if (timeout >= std::chrono::duration_cast<std::chrono::milliseconds>(max_delta)) {
        return Clock::time_point::max();
    }
    return now + timeout;
}

} // namespace

bool SpanExporter::force_flush(std::chrono::milliseconds) {
    return true;
}

bool SpanExporter::shutdown(std::chrono::milliseconds) {
    return true;
}

struct BatchSpanProcessor::SpanQueue {
    enum class PushResult {
        kAccepted,
        kFull,
        kClosed,
    };

    explicit SpanQueue(std::size_t capacity)
        : spans(capacity),
          capacity(capacity) {
    }

    [[nodiscard]] PushResult try_push(
        Span&& span,
        const std::atomic<bool>& shutdownRequested,
        std::size_t& queuedCount) {
        const auto previous = size.fetch_add(1, std::memory_order_relaxed);
        if (previous >= capacity) {
            size.fetch_sub(1, std::memory_order_relaxed);
            return PushResult::kFull;
        }

        if (shutdownRequested.load(std::memory_order_acquire)) {
            size.fetch_sub(1, std::memory_order_relaxed);
            return PushResult::kClosed;
        }

        if (spans.enqueue(std::move(span))) {
            queuedCount = previous + 1;
            return PushResult::kAccepted;
        }
        size.fetch_sub(1, std::memory_order_relaxed);
        return PushResult::kFull;
    }

    [[nodiscard]] std::size_t try_pop_bulk(std::vector<Span>& batch, std::size_t maxCount) {
        if (maxCount == 0 || size.load(std::memory_order_relaxed) == 0) {
            return 0;
        }

        const auto count = spans.try_dequeue_bulk(consumer, batch.begin(), maxCount);
        if (count != 0) {
            size.fetch_sub(count, std::memory_order_relaxed);
        }
        return count;
    }

    [[nodiscard]] std::size_t queued_count() const noexcept {
        return size.load(std::memory_order_relaxed);
    }

    [[nodiscard]] bool empty() const noexcept {
        return queued_count() == 0;
    }

    moodycamel::ConcurrentQueue<Span, SpanQueueTraits> spans;
    moodycamel::ConsumerToken consumer{spans};
    std::size_t capacity;
    std::atomic<std::size_t> size{0};
};

struct BatchSpanProcessor::WorkerControl {
    using Clock = std::chrono::steady_clock;

    struct FlushRequest {
        explicit FlushRequest(std::chrono::milliseconds timeout)
            : timeout(timeout),
              deadline(saturating_deadline(timeout)) {
        }

        std::chrono::milliseconds timeout;
        std::chrono::steady_clock::time_point deadline;
        std::binary_semaphore done{0};
        std::atomic<bool> ok{false};
    };

    std::atomic<std::size_t> activeFlushCallers{0};
    std::atomic<Clock::rep> shutdownDeadlineTicks{
        Clock::time_point::max().time_since_epoch().count()};
    std::counting_semaphore<> signal{0};
    moodycamel::ConcurrentQueue<std::shared_ptr<FlushRequest>> flushRequests;
    std::mutex stoppedMutex;
    std::condition_variable stoppedCv;
    std::atomic<bool> shutdownRequested{false};
    std::atomic<bool> workerStopped{false};
    std::atomic<bool> joinClaimed{false};
    std::atomic<bool> exporterShutdown{false};
    std::atomic<bool> shutdownDrainOk{true};
    std::atomic<bool> signalPending{false};

    void set_shutdown_deadline(Clock::time_point deadline) noexcept {
        // A later shutdown caller may wait longer, but cannot restart an expired drain.
        const auto ticks = deadline.time_since_epoch().count();
        auto current = shutdownDeadlineTicks.load(std::memory_order_relaxed);
        while (ticks < current &&
               !shutdownDeadlineTicks.compare_exchange_weak(current, ticks, std::memory_order_release)) {
        }
    }

    [[nodiscard]] Clock::time_point shutdown_deadline() const noexcept {
        return Clock::time_point(Clock::duration(
            shutdownDeadlineTicks.load(std::memory_order_acquire)));
    }

    void notify() noexcept {
        if (!signalPending.exchange(true, std::memory_order_acq_rel)) {
            signal.release();
        }
    }

    void force_notify() noexcept {
        signalPending.store(true, std::memory_order_release);
        signal.release();
    }

    [[nodiscard]] bool wait_for(std::chrono::milliseconds timeout) {
        const auto deadline = saturating_deadline(timeout);
        const bool acquired = deadline == Clock::time_point::max()
            ? (signal.acquire(), true)
            : signal.try_acquire_until(deadline);
        if (acquired) {
            signalPending.store(false, std::memory_order_release);
        }
        return acquired;
    }
};

BatchSpanProcessor::BatchSpanProcessor(std::unique_ptr<SpanExporter> exporter, BatchSpanProcessorConfig config)
    : m_exporter(std::move(exporter)),
      m_config(normalize_config(config)),
      m_queue(std::make_unique<SpanQueue>(m_config.queue_capacity)),
      m_control(std::make_unique<WorkerControl>()),
      m_worker(&BatchSpanProcessor::worker_loop, this) {
    TRACING_LOG_INFO("[batch_processor]", "created queue_capacity={} max_batch_size={} flush_interval_ms={}",
                     m_config.queue_capacity,
                     m_config.max_batch_size,
                     m_config.flush_interval.count());
}

BatchSpanProcessor::~BatchSpanProcessor() noexcept {
    try {
        if (!shutdown(std::chrono::milliseconds(500))) {
            TRACING_LOG_DEBUG("[batch_processor]", "destructor shutdown timed out");
        }
    } catch (...) {
    }
    if (m_worker.joinable()) {
        try {
            m_worker.join();
        } catch (...) {
        }
    }
    if (m_exporter && !m_control->exporterShutdown.exchange(true, std::memory_order_acq_rel)) {
        // Destructor is noexcept; still guarantee exporter resources are shut down once worker has joined.
        try {
            (void)m_exporter->shutdown(std::chrono::milliseconds(500));
        } catch (...) {
        }
    }
}

void BatchSpanProcessor::on_end(Span&& span) {
    if (!span.span_context().sampled()) {
        return;
    }

    bool shouldNotify = false;
    std::size_t queuedCount = 0;
    const auto pushResult = m_queue->try_push(std::move(span), m_control->shutdownRequested, queuedCount);
    if (pushResult == SpanQueue::PushResult::kFull) {
        m_droppedSpans.fetch_add(1, std::memory_order_relaxed);
        TRACING_LOG_WARN("[batch_processor]", "drop sampled span because queue cannot accept more items capacity={}",
                         m_config.queue_capacity);
    } else if (pushResult == SpanQueue::PushResult::kClosed) {
        m_control->notify();
        return;
    } else {
        switch (m_config.schedule_mode) {
        case BatchSpanScheduleMode::kOnEnd:
            shouldNotify = true;
            break;
        case BatchSpanScheduleMode::kBatchSize:
            shouldNotify = queuedCount >= m_config.max_batch_size && queuedCount - 1 < m_config.max_batch_size;
            break;
        case BatchSpanScheduleMode::kTimed:
            shouldNotify = false;
            break;
        }
    }

    if (shouldNotify) {
        m_control->notify();
    }
}

bool BatchSpanProcessor::force_flush(std::chrono::milliseconds timeout) {
    if (timeout < std::chrono::milliseconds::zero()) {
        return false;
    }

    try {
        std::shared_ptr<WorkerControl::FlushRequest> request;
        {
            m_control->activeFlushCallers.fetch_add(1, std::memory_order_acq_rel);
            struct ActiveFlushCallerGuard {
                WorkerControl* control;
                ~ActiveFlushCallerGuard() noexcept {
                    if (control->activeFlushCallers.fetch_sub(1, std::memory_order_acq_rel) == 1 &&
                        control->shutdownRequested.load(std::memory_order_acquire)) {
                        try {
                            control->force_notify();
                        } catch (...) {
                        }
                    }
                }
            } activeGuard{m_control.get()};

            if (m_control->shutdownRequested.load(std::memory_order_acquire) ||
                m_control->workerStopped.load(std::memory_order_acquire)) {
                return m_queue->empty();
            }

            request = std::make_shared<WorkerControl::FlushRequest>(timeout);
            if (!m_control->flushRequests.enqueue(request)) {
                TRACING_LOG_WARN("[batch_processor]", "forceFlush request enqueue failed timeout_ms={}", timeout.count());
                return false;
            }
        }

        m_control->force_notify();
        const bool completed = request->deadline == WorkerControl::Clock::time_point::max()
            ? (request->done.acquire(), true)
            : request->done.try_acquire_until(request->deadline);
        const bool ok = completed && request->ok.load(std::memory_order_acquire);
        if (!ok) {
            TRACING_LOG_WARN("[batch_processor]", "forceFlush finished with failure timeout_ms={}", timeout.count());
        }
        return ok;
    } catch (...) {
        return false;
    }
}

bool BatchSpanProcessor::shutdown(std::chrono::milliseconds timeout) {
    const auto deadline = saturating_deadline(timeout);
    m_control->set_shutdown_deadline(deadline);
    m_control->shutdownRequested.store(true, std::memory_order_release);
    m_control->force_notify();

    bool ok = true;

    if (!m_control->workerStopped.load(std::memory_order_acquire)) {
        std::unique_lock lock(m_control->stoppedMutex);
        if (deadline == WorkerControl::Clock::time_point::max()) {
            m_control->stoppedCv.wait(lock, [this] {
                return m_control->workerStopped.load(std::memory_order_acquire);
            });
        } else {
            (void)m_control->stoppedCv.wait_until(lock, deadline, [this] {
                return m_control->workerStopped.load(std::memory_order_acquire);
            });
        }
    }

    const bool workerStopped = m_control->workerStopped.load(std::memory_order_acquire);
    ok = ok && workerStopped;
    if (workerStopped &&
        !m_control->joinClaimed.exchange(true, std::memory_order_acq_rel) &&
        m_worker.joinable()) {
        try {
            m_worker.join();
        } catch (...) {
            ok = false;
        }
    }

    ok = m_control->shutdownDrainOk.load(std::memory_order_acquire) && ok;

    if (workerStopped && m_exporter && !m_control->exporterShutdown.exchange(true, std::memory_order_acq_rel)) {
        const auto now = std::chrono::steady_clock::now();
        const auto remaining = deadline == WorkerControl::Clock::time_point::max()
            ? std::chrono::milliseconds::max()
            : (now >= deadline
                   ? std::chrono::milliseconds::zero()
                   : std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now));
        bool exporterOk = false;
        try {
            exporterOk = m_exporter->shutdown(remaining);
        } catch (...) {
            TRACING_LOG_WARN("[batch_processor]", "exporter shutdown threw an exception");
            exporterOk = false;
        }
        ok = exporterOk && ok;
    }

    if (!ok) {
        TRACING_LOG_WARN("[batch_processor]", "shutdown finished with failure timeout_ms={}", timeout.count());
    } else if (TRACING_LOG_ENABLED(::galay::kernel::LogLevel::kDebug)) {
        TRACING_LOG_DEBUG("[batch_processor]", "shutdown finished dropped_spans={}", dropped_span_count());
    }
    return ok && std::chrono::steady_clock::now() <= deadline;
}

std::size_t BatchSpanProcessor::dropped_span_count() const noexcept {
    return m_droppedSpans.load(std::memory_order_relaxed);
}

void BatchSpanProcessor::worker_loop() {
    struct WorkerStopGuard {
        WorkerControl* control;
        ~WorkerStopGuard() noexcept {
            try {
                std::lock_guard lock(control->stoppedMutex);
                control->workerStopped.store(true, std::memory_order_release);
            } catch (...) {
                control->workerStopped.store(true, std::memory_order_release);
            }
            control->stoppedCv.notify_all();
        }
    } stopGuard{m_control.get()};

    try {
        std::vector<Span> batch(m_config.max_batch_size);

        auto clear_batch_slots = [&batch](std::size_t count) noexcept {
            for (std::size_t i = 0; i < count; ++i) {
                batch[i] = Span{};
            }
        };

        auto drain_ready_batches = [this, &batch, &clear_batch_slots](bool drainPartial) {
            bool ok = true;
            while (!m_control->shutdownRequested.load(std::memory_order_acquire) &&
                   (m_queue->queued_count() >= m_config.max_batch_size ||
                    (drainPartial && !m_queue->empty()))) {
                const auto count = drain_queue(batch, m_config.max_batch_size);
                if (count == 0) {
                    break;
                }
                ok = export_batch(std::span<const Span>(batch.data(), count)) && ok;
                clear_batch_slots(count);
            }
            return ok;
        };

        auto remaining_timeout = [](std::chrono::steady_clock::time_point deadline) {
            if (deadline == WorkerControl::Clock::time_point::max()) {
                return std::chrono::milliseconds::max();
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                return std::chrono::milliseconds::zero();
            }
            return std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
        };

        auto drain_until_idle = [this, &batch, &clear_batch_slots](std::chrono::steady_clock::time_point deadline) {
            bool ok = true;
            while (std::chrono::steady_clock::now() < std::min(deadline, m_control->shutdown_deadline())) {
                const auto count = drain_queue(batch, m_config.max_batch_size);
                if (count != 0) {
                    ok = export_batch(std::span<const Span>(batch.data(), count)) && ok;
                    clear_batch_slots(count);
                } else if (m_queue->empty()) {
                    return ok;
                } else if (m_control->wait_for(std::chrono::milliseconds(1))) {
                    continue;
                }
            }
            return false;
        };

        bool shutdownDrainOk = true;
        auto complete_flush_request = [this, &drain_until_idle, &remaining_timeout](
                                        const std::shared_ptr<WorkerControl::FlushRequest>& request) {
            bool ok = drain_until_idle(request->deadline);
            const auto deadline = std::min(request->deadline, m_control->shutdown_deadline());
            if (std::chrono::steady_clock::now() >= deadline) {
                ok = false;
            } else if (m_exporter) {
                bool flushOk = false;
                try {
                    flushOk = m_exporter->force_flush(remaining_timeout(deadline));
                } catch (...) {
                    TRACING_LOG_WARN("[batch_processor]", "exporter force_flush threw an exception");
                    flushOk = false;
                }
                ok = flushOk && ok;
            }
            request->ok.store(ok, std::memory_order_release);
            request->done.release();
            return ok;
        };

        auto complete_flush_requests = [this, &complete_flush_request, &shutdownDrainOk] {
            bool completedAny = false;
            std::shared_ptr<WorkerControl::FlushRequest> request;
            while (m_control->flushRequests.try_dequeue(request)) {
                const bool reqOk = complete_flush_request(request);
                if (!reqOk && m_control->shutdownRequested.load(std::memory_order_acquire)) {
                    shutdownDrainOk = false;
                }
                completedAny = true;
            }
            return completedAny;
        };

        while (true) {
            const bool intervalElapsed = !m_control->wait_for(m_config.flush_interval);
            const bool flushed = complete_flush_requests();
            const bool shutdownRequested = m_control->shutdownRequested.load(std::memory_order_acquire);

            if (shutdownRequested) {
                shutdownDrainOk = drain_until_idle(m_control->shutdown_deadline()) && shutdownDrainOk;
                complete_flush_requests();
                const auto shutdownDeadline = m_control->shutdown_deadline();
                const bool deadlineExpired = std::chrono::steady_clock::now() >= shutdownDeadline;
                if (m_control->activeFlushCallers.load(std::memory_order_acquire) == 0 &&
                    (m_queue->empty() || deadlineExpired) &&
                    !complete_flush_requests()) {
                    if (m_exporter && !deadlineExpired) {
                        bool flushOk = false;
                        try {
                            flushOk = m_exporter->force_flush(remaining_timeout(shutdownDeadline));
                        } catch (...) {
                            TRACING_LOG_WARN("[batch_processor]", "exporter force_flush during shutdown threw an exception");
                            flushOk = false;
                        }
                        shutdownDrainOk = flushOk && shutdownDrainOk;
                    }
                    m_control->shutdownDrainOk.store(shutdownDrainOk && m_queue->empty(), std::memory_order_release);
                    break;
                }
                continue;
            }
            if (flushed) {
                continue;
            }

            const bool drainPartial = intervalElapsed || m_config.schedule_mode == BatchSpanScheduleMode::kOnEnd;
            if (!drainPartial && m_queue->queued_count() < m_config.max_batch_size) {
                continue;
            }

            if (!drain_ready_batches(drainPartial)) {
                TRACING_LOG_DEBUG("[batch_processor]", "batch export reported failure during worker drain");
            }
        }
    } catch (...) {
        m_control->shutdownDrainOk.store(false, std::memory_order_release);
        TRACING_LOG_WARN("[batch_processor]", "worker loop terminated due to unexpected exception");
        std::shared_ptr<WorkerControl::FlushRequest> request;
        while (m_control->flushRequests.try_dequeue(request)) {
            request->ok.store(false, std::memory_order_release);
            request->done.release();
        }
    }
}

std::size_t BatchSpanProcessor::drain_queue(std::vector<Span>& batch, std::size_t maxCount) {
    return m_queue->try_pop_bulk(batch, maxCount);
}

bool BatchSpanProcessor::export_batch(std::span<const Span> spans) {
    if (spans.empty() || !m_exporter) {
        return true;
    }

    bool success = false;
    try {
        success = m_exporter->export_spans(spans) == ExportResult::kSuccess;
    } catch (...) {
        TRACING_LOG_WARN("[batch_processor]", "export batch threw an exception span_count={}", spans.size());
        return false;
    }
    if (!success) {
        TRACING_LOG_WARN("[batch_processor]", "export batch failed span_count={}", spans.size());
    } else if (TRACING_LOG_ENABLED(::galay::kernel::LogLevel::kDebug)) {
        TRACING_LOG_DEBUG("[batch_processor]", "export batch succeeded span_count={}", spans.size());
    }
    return success;
}

} // namespace galay::tracing
