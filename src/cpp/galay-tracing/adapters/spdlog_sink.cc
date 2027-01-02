/**
 * @file spdlog_sink.cc
 * @brief 基于 spdlog 的日志输出适配器实现
 * @author galay-tracing
 * @version 1.0.0
 *
 * @details 将 galay-tracing 的 LogRecord 格式化为字符串并转发到 spdlog::logger，
 * 自动映射日志级别到 spdlog 对应的级别枚举。
 */

#include "spdlog_sink.h"

#include "../log/log_format_utils.h"

#include <spdlog/logger.h>
#include <spdlog/spdlog.h>

namespace galay::tracing {

namespace {

[[nodiscard]] spdlog::level::level_enum to_spdlog_level(LogLevel level) noexcept {
    switch (level) {
    case LogLevel::kTrace:
        return spdlog::level::trace;
    case LogLevel::kDebug:
        return spdlog::level::debug;
    case LogLevel::kInfo:
        return spdlog::level::info;
    case LogLevel::kWarn:
        return spdlog::level::warn;
    case LogLevel::kError:
        return spdlog::level::err;
    case LogLevel::kOff:
        return spdlog::level::off;
    }
    return spdlog::level::info;
}

} // namespace

SpdlogSink::SpdlogSink(std::shared_ptr<spdlog::logger> logger)
    : m_logger(std::move(logger)) {
}

void SpdlogSink::write(const LogRecord& record) {
    if (!m_logger) {
        return;
    }

    try {
        m_logger->log(to_spdlog_level(record.level), "{}", detail::format_log_record(record, false));
    } catch (...) {
    }
}

} // namespace galay::tracing
