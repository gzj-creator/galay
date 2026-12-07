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

#include "../log/log_level.h"

#include <spdlog/logger.h>
#include <spdlog/spdlog.h>

#include <string>
#include <string_view>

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

[[nodiscard]] std::string render_record(const LogRecord& record) {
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
    line.append(std::to_string(record.source.line));
    line.append(" msg=\"");
    append_escaped_log_text(line, record.message);
    line.push_back('"');
    return line;
}

} // namespace

SpdlogSink::SpdlogSink(std::shared_ptr<spdlog::logger> logger)
    : m_logger(std::move(logger)) {
}

void SpdlogSink::write(const LogRecord& record) {
    if (!m_logger) {
        return;
    }

    m_logger->log(to_spdlog_level(record.level), "{}", render_record(record));
}

} // namespace galay::tracing
