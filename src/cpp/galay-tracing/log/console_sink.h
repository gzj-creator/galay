/**
 * @file console_sink.h
 * @brief 控制台日志输出 Sink
 * @author galay-tracing
 * @version 1.0.0
 *
 * @details 将日志记录格式化并输出到标准输出流（std::cout 或 std::cerr），
 * 适用于开发和调试场景。
 */

#pragma once

#include "log_sink.h"

#include <cstddef>
#include <iosfwd>
#include <memory>

namespace galay::tracing {

/**
 * @brief 控制台日志输出 Sink
 * @details 将 LogRecord 格式化输出到指定的同步输出流（默认为 std::cout）。
 * 协程 IO 调度器热路径建议使用 AsyncLogSink 包装，将底层流写入卸载至后台线程。
 */
class ConsoleSink final : public LogSink {
public:
    /**
     * @brief 构造控制台 Sink，使用指定的输出流
     * @param out 输出流引用
     */
    explicit ConsoleSink(std::ostream& out);

    /**
     * @brief 构造控制台 Sink，使用默认的 std::cout
     */
    ConsoleSink();

    /**
     * @brief 移动构造控制台 Sink，转移输出流指针
     */
    ConsoleSink(ConsoleSink&&) noexcept = default;

    /**
     * @brief 移动赋值控制台 Sink，转移输出流指针
     * @return ConsoleSink& 引用
     */
    ConsoleSink& operator=(ConsoleSink&&) noexcept = default;

    /**
     * @brief 将日志记录写入控制台
     * @param record 日志记录
     * @return 无返回值
     */
    void write(const LogRecord& record) override;

private:
    ConsoleSink(const ConsoleSink&) = delete;
    ConsoleSink& operator=(const ConsoleSink&) = delete;

    std::ostream* m_out; ///< 输出流指针
};

/**
 * @brief 基于无锁队列的异步日志 Sink 包装器（协程热路径安全）
 * @details write() 通过无锁并发队列投递记录并原子唤醒后台刷写线程，不在协程线程持互斥锁或阻塞流 I/O。
 */
class AsyncLogSink final : public LogSink {
public:
    explicit AsyncLogSink(std::shared_ptr<LogSink> target, std::size_t max_queue_size = 8192);
    ~AsyncLogSink() noexcept override;

    AsyncLogSink(AsyncLogSink&&) noexcept;
    AsyncLogSink& operator=(AsyncLogSink&&) noexcept;

    void write(const LogRecord& record) override;
    void flush() noexcept;
    void shutdown() noexcept;
    [[nodiscard]] std::size_t dropped_count() const noexcept;

private:
    AsyncLogSink(const AsyncLogSink&) = delete;
    AsyncLogSink& operator=(const AsyncLogSink&) = delete;

    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace galay::tracing
