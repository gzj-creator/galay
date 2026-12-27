/**
 * @file log_format_utils.h
 * @brief galay-tracing 内部日志格式化共享工具（仅限 .cc 实现文件包含）
 */

#pragma once

#include "log_level.h"
#include "log_record.h"

#include <array>
#include <charconv>
#include <cstddef>
#include <string>
#include <string_view>

namespace galay::tracing::detail {

inline void append_escaped_log_text(std::string& out, std::string_view text) {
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
            if (ch < 0x20U) {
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

[[nodiscard]] inline std::string format_log_record(const LogRecord& record, bool append_newline) {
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
    if (append_newline) {
        line.append("\"\n");
    } else {
        line.push_back('"');
    }
    return line;
}

} // namespace galay::tracing::detail
