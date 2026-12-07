/**
 * @file file_span_exporter.cc
 * @brief 基于文件的 Span 导出器实现
 * @author galay-tracing
 * @version 1.0.0
 *
 * @details 将 Span 以 JSON Lines 格式追加写入本地文件，
 * 内部使用互斥锁保证线程安全的批量写入和文件刷新。
 */

#include "file_span_exporter.h"

#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <span>
#include <string>
#include <string_view>

namespace galay::tracing {

namespace {

[[nodiscard]] constexpr bool is_utf8_cont(unsigned char b) noexcept {
    return (b & 0xC0U) == 0x80U;
}

void append_json_string(std::string& out, std::string_view value) {
    static constexpr char kHex[] = "0123456789abcdef";

    out.push_back('"');
    const std::size_t n = value.size();
    for (std::size_t i = 0; i < n;) {
        const auto ch = static_cast<unsigned char>(value[i]);
        if (ch < 0x80U) {
            ++i;
            switch (ch) {
            case '"':
                out.append("\\\"");
                break;
            case '\\':
                out.append("\\\\");
                break;
            case '\b':
                out.append("\\b");
                break;
            case '\f':
                out.append("\\f");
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
                    out.append("\\u00");
                    out.push_back(kHex[ch >> 4U]);
                    out.push_back(kHex[ch & 0x0FU]);
                } else {
                    out.push_back(static_cast<char>(ch));
                }
                break;
            }
            continue;
        }

        if (ch >= 0xC2U && ch <= 0xDFU) {
            if (i + 1 < n && is_utf8_cont(static_cast<unsigned char>(value[i + 1]))) {
                out.append(value.data() + i, 2);
                i += 2;
                continue;
            }
            out.append("\\uFFFD");
            ++i;
            continue;
        }

        if (ch >= 0xE0U && ch <= 0xEFU) {
            if (i + 2 < n) {
                const auto b1 = static_cast<unsigned char>(value[i + 1]);
                const auto b2 = static_cast<unsigned char>(value[i + 2]);
                const bool valid_b1 = is_utf8_cont(b1) &&
                    !(ch == 0xE0U && b1 < 0xA0U) &&
                    !(ch == 0xEDU && b1 >= 0xA0U);
                if (valid_b1 && is_utf8_cont(b2)) {
                    out.append(value.data() + i, 3);
                    i += 3;
                    continue;
                }
                if (valid_b1) {
                    out.append("\\uFFFD");
                    i += 2;
                    continue;
                }
            } else if (i + 1 < n) {
                const auto b1 = static_cast<unsigned char>(value[i + 1]);
                const bool valid_b1 = is_utf8_cont(b1) &&
                    !(ch == 0xE0U && b1 < 0xA0U) &&
                    !(ch == 0xEDU && b1 >= 0xA0U);
                if (valid_b1) {
                    out.append("\\uFFFD");
                    i += 2;
                    continue;
                }
            }
            out.append("\\uFFFD");
            ++i;
            continue;
        }

        if (ch >= 0xF0U && ch <= 0xF4U) {
            const bool has1 = (i + 1 < n);
            const auto b1 = has1 ? static_cast<unsigned char>(value[i + 1]) : 0U;
            const bool valid_b1 = has1 && is_utf8_cont(b1) &&
                !(ch == 0xF0U && b1 < 0x90U) &&
                !(ch == 0xF4U && b1 >= 0x90U);
            if (valid_b1) {
                const bool valid_b2 = (i + 2 < n) && is_utf8_cont(static_cast<unsigned char>(value[i + 2]));
                if (valid_b2) {
                    const bool valid_b3 = (i + 3 < n) && is_utf8_cont(static_cast<unsigned char>(value[i + 3]));
                    if (valid_b3) {
                        out.append(value.data() + i, 4);
                        i += 4;
                        continue;
                    }
                    out.append("\\uFFFD");
                    i += 3;
                    continue;
                }
                out.append("\\uFFFD");
                i += 2;
                continue;
            }
            out.append("\\uFFFD");
            ++i;
            continue;
        }

        out.append("\\uFFFD");
        ++i;
    }
    out.push_back('"');
}

template <typename Number>
void append_number(std::string& out, Number value) {
    std::array<char, 32> buffer{};
    auto [end, error] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
    if (error == std::errc{}) {
        out.append(buffer.data(), static_cast<std::size_t>(end - buffer.data()));
    } else {
        out.push_back('0');
    }
}

[[nodiscard]] std::int64_t steady_to_unix_nano(Span::Clock::time_point timestamp) noexcept {
    static const auto kSteadyBase = Span::Clock::now();
    static const auto kSystemBase = std::chrono::system_clock::now();
    const auto delta = timestamp - kSteadyBase;
    const auto wall = kSystemBase + std::chrono::duration_cast<std::chrono::system_clock::duration>(delta);
    return std::chrono::duration_cast<std::chrono::nanoseconds>(wall.time_since_epoch()).count();
}

[[nodiscard]] std::string_view span_kind_name(SpanKind kind) noexcept {
    switch (kind) {
    case SpanKind::kServer:
        return "SERVER";
    case SpanKind::kClient:
        return "CLIENT";
    case SpanKind::kProducer:
        return "PRODUCER";
    case SpanKind::kConsumer:
        return "CONSUMER";
    case SpanKind::kInternal:
    default:
        return "INTERNAL";
    }
}

[[nodiscard]] std::string_view span_status_code_name(SpanStatusCode code) noexcept {
    switch (code) {
    case SpanStatusCode::kOk:
        return "OK";
    case SpanStatusCode::kError:
        return "ERROR";
    case SpanStatusCode::kUnset:
    default:
        return "UNSET";
    }
}

void append_attribute_value(std::string& out, const SpanAttributeValue& value) {
    switch (value.type()) {
    case SpanAttributeType::kInt64:
        append_number(out, value.as_int64());
        break;
    case SpanAttributeType::kUInt64:
        append_number(out, value.as_uint64());
        break;
    case SpanAttributeType::kDouble: {
        const double d = value.as_double();
        if (!std::isfinite(d)) {
            out.push_back('0');
        } else {
            append_number(out, d);
        }
        break;
    }
    case SpanAttributeType::kBool:
        out.append(value.as_bool() ? "true" : "false");
        break;
    case SpanAttributeType::kString:
        append_json_string(out, value.as_string());
        break;
    }
}

void append_attributes(std::string& out, std::span<const SpanAttribute> attributes) {
    out.push_back('[');
    for (std::size_t i = 0; i < attributes.size(); ++i) {
        if (i != 0) {
            out.push_back(',');
        }
        out.append("{\"key\":");
        append_json_string(out, attributes[i].name);
        out.append(",\"value\":");
        append_attribute_value(out, attributes[i].value);
        out.push_back('}');
    }
    out.push_back(']');
}

void append_events(std::string& out, std::span<const SpanEvent> events) {
    out.append(",\"events\":[");
    for (std::size_t i = 0; i < events.size(); ++i) {
        if (i != 0) {
            out.push_back(',');
        }
        out.append("{\"name\":");
        append_json_string(out, events[i].name);
        if (events[i].timestamp != Span::Clock::time_point{}) {
            out.append(",\"time_unix_nano\":");
            append_number(out, steady_to_unix_nano(events[i].timestamp));
        }
        out.append(",\"attributes\":");
        append_attributes(out, events[i].attributes);
        out.push_back('}');
    }
    out.push_back(']');
}

void append_links(std::string& out, std::span<const SpanLink> links) {
    out.append(",\"links\":[");
    for (std::size_t i = 0; i < links.size(); ++i) {
        if (i != 0) {
            out.push_back(',');
        }
        out.append("{\"trace_id\":\"");
        out.append(links[i].context.trace_id().to_hex());
        out.append("\",\"span_id\":\"");
        out.append(links[i].context.span_id().to_hex());
        out.push_back('"');
        if (!links[i].tracestate.empty()) {
            out.append(",\"tracestate\":");
            append_json_string(out, links[i].tracestate);
        }
        out.append(",\"attributes\":");
        append_attributes(out, links[i].attributes);
        out.push_back('}');
    }
    out.push_back(']');
}

[[nodiscard]] std::string render_span_json(const Span& span) {
    const auto& context = span.span_context();
    std::string line;
    line.reserve(256);
    line.append("{\"name\":");
    append_json_string(line, span.name());
    line.append(",\"trace_id\":\"");
    line.append(context.trace_id().to_hex());
    line.append("\",\"span_id\":\"");
    line.append(context.span_id().to_hex());
    line.push_back('"');
    if (context.parent_span_id().has_value()) {
        line.append(",\"parent_span_id\":\"");
        line.append(context.parent_span_id()->to_hex());
        line.push_back('"');
    }
    if (!span.tracestate().empty()) {
        line.append(",\"tracestate\":");
        append_json_string(line, span.tracestate());
    }
    line.append(",\"kind\":\"");
    line.append(span_kind_name(span.kind()));
    line.append("\",\"sampled\":");
    line.append(context.sampled() ? "true" : "false");
    if (span.started_at() != Span::Clock::time_point{}) {
        line.append(",\"start_time_unix_nano\":");
        append_number(line, steady_to_unix_nano(span.started_at()));
    }
    if (span.ended_at() != Span::Clock::time_point{}) {
        line.append(",\"end_time_unix_nano\":");
        append_number(line, steady_to_unix_nano(span.ended_at()));
    }
    line.append(",\"status\":{\"code\":\"");
    line.append(span_status_code_name(span.status().code));
    line.push_back('"');
    if (!span.status().message.empty()) {
        line.append(",\"message\":");
        append_json_string(line, span.status().message);
    }
    line.push_back('}');
    line.append(",\"attributes\":");
    append_attributes(line, span.attributes());
    if (!span.events().empty()) {
        append_events(line, span.events());
    }
    if (!span.links().empty()) {
        append_links(line, span.links());
    }
    line.push_back('}');
    return line;
}

} // namespace

FileSpanExporter::FileSpanExporter(const std::filesystem::path& path)
    : m_out(path, std::ios::out | std::ios::app) {
}

ExportResult FileSpanExporter::export_spans(std::span<const Span> spans) {
    std::lock_guard lock(m_mutex);
    if (!m_out) {
        return ExportResult::kFailure;
    }

    for (const auto& span : spans) {
        m_out << render_span_json(span) << '\n';
    }
    return m_out ? ExportResult::kSuccess : ExportResult::kFailure;
}

bool FileSpanExporter::force_flush(std::chrono::milliseconds) {
    std::lock_guard lock(m_mutex);
    m_out.flush();
    return static_cast<bool>(m_out);
}

bool FileSpanExporter::shutdown([[maybe_unused]] std::chrono::milliseconds timeout) {
    std::lock_guard lock(m_mutex);
    m_out.flush();
    m_out.close();
    return true;
}

} // namespace galay::tracing
