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

#include <array>
#include <charconv>
#include <iostream>
#include <mutex>
#include <string>

namespace galay::tracing {

namespace {

std::mutex g_console_sink_mutex;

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
    std::lock_guard lock(g_console_sink_mutex);
    m_out->write(line.data(), static_cast<std::streamsize>(line.size()));
}

} // namespace galay::tracing
