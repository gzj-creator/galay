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

#include "span_json_utils.h"

#include <cmath>
#include <span>
#include <string>
#include <string_view>

namespace galay::tracing {

namespace {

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
        detail::append_number(out, value.as_int64());
        break;
    case SpanAttributeType::kUInt64:
        detail::append_number(out, value.as_uint64());
        break;
    case SpanAttributeType::kDouble: {
        const double d = value.as_double();
        if (!std::isfinite(d)) {
            out.push_back('0');
        } else {
            detail::append_number(out, d);
        }
        break;
    }
    case SpanAttributeType::kBool:
        out.append(value.as_bool() ? "true" : "false");
        break;
    case SpanAttributeType::kString:
        detail::append_json_string(out, value.as_string());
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
        detail::append_json_string(out, attributes[i].name);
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
        detail::append_json_string(out, events[i].name);
        if (events[i].timestamp != Span::Clock::time_point{}) {
            out.append(",\"time_unix_nano\":");
            detail::append_number(out, detail::steady_to_unix_nano(events[i].timestamp));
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
        detail::append_hex_id(out, links[i].context.trace_id());
        out.append("\",\"span_id\":\"");
        detail::append_hex_id(out, links[i].context.span_id());
        out.push_back('"');
        if (!links[i].tracestate.empty()) {
            out.append(",\"tracestate\":");
            detail::append_json_string(out, links[i].tracestate);
        }
        out.append(",\"attributes\":");
        append_attributes(out, links[i].attributes);
        out.push_back('}');
    }
    out.push_back(']');
}

void append_span_json(std::string& line, const Span& span) {
    const auto& context = span.span_context();
    line.append("{\"name\":");
    detail::append_json_string(line, span.name());
    line.append(",\"trace_id\":\"");
    detail::append_hex_id(line, context.trace_id());
    line.append("\",\"span_id\":\"");
    detail::append_hex_id(line, context.span_id());
    line.push_back('"');
    if (context.parent_span_id().has_value()) {
        line.append(",\"parent_span_id\":\"");
        detail::append_hex_id(line, *context.parent_span_id());
        line.push_back('"');
    }
    if (!span.tracestate().empty()) {
        line.append(",\"tracestate\":");
        detail::append_json_string(line, span.tracestate());
    }
    line.append(",\"kind\":\"");
    line.append(span_kind_name(span.kind()));
    line.append("\",\"sampled\":");
    line.append(context.sampled() ? "true" : "false");
    if (span.started_at() != Span::Clock::time_point{}) {
        line.append(",\"start_time_unix_nano\":");
        detail::append_number(line, detail::steady_to_unix_nano(span.started_at()));
    }
    if (span.ended_at() != Span::Clock::time_point{}) {
        line.append(",\"end_time_unix_nano\":");
        detail::append_number(line, detail::steady_to_unix_nano(span.ended_at()));
    }
    line.append(",\"status\":{\"code\":\"");
    line.append(span_status_code_name(span.status().code));
    line.push_back('"');
    if (!span.status().message.empty()) {
        line.append(",\"message\":");
        detail::append_json_string(line, span.status().message);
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
}

} // namespace

FileSpanExporter::FileSpanExporter(const std::filesystem::path& path)
    : m_out(path, std::ios::out | std::ios::app) {
}

ExportResult FileSpanExporter::export_spans(std::span<const Span> spans) {
    try {
        std::string batch;
        if (!spans.empty()) {
            batch.reserve(spans.size() * 256);
            for (const auto& span : spans) {
                append_span_json(batch, span);
                batch.push_back('\n');
            }
        }

        std::lock_guard lock(m_mutex);
        if (!m_out.is_open() || !m_out) {
            return ExportResult::kFailure;
        }
        if (!batch.empty()) {
            m_out.write(batch.data(), static_cast<std::streamsize>(batch.size()));
        }
        return m_out ? ExportResult::kSuccess : ExportResult::kFailure;
    } catch (...) {
        return ExportResult::kFailure;
    }
}

bool FileSpanExporter::force_flush(std::chrono::milliseconds) {
    try {
        std::lock_guard lock(m_mutex);
        if (!m_out.is_open()) {
            return false;
        }
        m_out.flush();
        return static_cast<bool>(m_out);
    } catch (...) {
        return false;
    }
}

bool FileSpanExporter::shutdown([[maybe_unused]] std::chrono::milliseconds timeout) {
    try {
        std::lock_guard lock(m_mutex);
        if (m_out.is_open()) {
            m_out.flush();
            const bool flush_ok = static_cast<bool>(m_out);
            m_out.close();
            return flush_ok && static_cast<bool>(m_out);
        }
        return static_cast<bool>(m_out);
    } catch (...) {
        return false;
    }
}

} // namespace galay::tracing
