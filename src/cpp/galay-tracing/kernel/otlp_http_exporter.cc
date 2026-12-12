/**
 * @file otlp_http_exporter.cc
 * @brief OTLP/HTTP JSON Span 导出器实现
 * @author galay-tracing
 * @version 1.0.0
 *
 * @details 实现 Span 到 OTLP JSON 的序列化、请求构建和 HTTP 传输。
 * 可选启用基于 galay-http 协程的内置传输，或由用户提供自定义传输函数。
 */

#include "otlp_http_exporter.h"

#include "../common/tracing_log.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <cmath>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <type_traits>

#if defined(GALAY_TRACING_ENABLE_OTLP_HTTP)
#include "../../galay-http/client/http_client.h"
#include "../../galay-kernel/async/async_dns.h"
#include "../../galay-kernel/core/runtime.h"

#include <cerrno>
#include <map>
#include <new>
#include <sys/socket.h>
#endif

namespace galay::tracing {

namespace {

[[nodiscard]] bool ascii_equals_ignore_case(std::string_view lhs, std::string_view rhs) noexcept {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (std::size_t i = 0; i < lhs.size(); ++i) {
        const auto lower_lhs = static_cast<char>(std::tolower(static_cast<unsigned char>(lhs[i])));
        const auto lower_rhs = static_cast<char>(std::tolower(static_cast<unsigned char>(rhs[i])));
        if (lower_lhs != lower_rhs) {
            return false;
        }
    }
    return true;
}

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
            case '\\':
                out.push_back('\\');
                out.push_back(static_cast<char>(ch));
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

[[nodiscard]] bool has_header(std::span<const OtlpHttpHeader> headers, std::string_view name) {
    return std::ranges::any_of(headers, [name](const OtlpHttpHeader& header) {
        return ascii_equals_ignore_case(header.name, name);
    });
}

template <typename Id>
void append_hex_id(std::string& out, const Id& id) {
    const auto hex = id.to_hex_array();
    out.append(hex.data(), hex.size());
}

[[nodiscard]] std::string_view otlp_span_kind_name(SpanKind kind) noexcept {
    switch (kind) {
    case SpanKind::kServer:
        return "SPAN_KIND_SERVER";
    case SpanKind::kClient:
        return "SPAN_KIND_CLIENT";
    case SpanKind::kProducer:
        return "SPAN_KIND_PRODUCER";
    case SpanKind::kConsumer:
        return "SPAN_KIND_CONSUMER";
    case SpanKind::kInternal:
    default:
        return "SPAN_KIND_INTERNAL";
    }
}

[[nodiscard]] std::string_view otlp_status_code_name(SpanStatusCode code) noexcept {
    switch (code) {
    case SpanStatusCode::kOk:
        return "STATUS_CODE_OK";
    case SpanStatusCode::kError:
        return "STATUS_CODE_ERROR";
    case SpanStatusCode::kUnset:
    default:
        return "STATUS_CODE_UNSET";
    }
}

template <typename Number>
void append_number(std::string& out, Number value) {
    std::array<char, 32> buffer{};
    auto [end, error] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
    if (error == std::errc{}) {
        out.append(buffer.data(), static_cast<std::size_t>(end - buffer.data()));
    }
}

void append_attribute_value(std::string& out, const SpanAttributeValue& value) {
    switch (value.type()) {
    case SpanAttributeType::kInt64:
        out.append("{\"intValue\":\"");
        append_number(out, value.as_int64());
        out.append("\"}");
        break;
    case SpanAttributeType::kUInt64:
        out.append("{\"intValue\":\"");
        append_number(out, value.as_uint64());
        out.append("\"}");
        break;
    case SpanAttributeType::kDouble: {
        const double d = value.as_double();
        if (!std::isfinite(d)) {
            out.append("{\"doubleValue\":0}");
        } else {
            out.append("{\"doubleValue\":");
            append_number(out, d);
            out.push_back('}');
        }
        break;
    }
    case SpanAttributeType::kBool:
        out.append(value.as_bool() ? "{\"boolValue\":true}" : "{\"boolValue\":false}");
        break;
    case SpanAttributeType::kString:
        out.append("{\"stringValue\":");
        append_json_string(out, value.as_string());
        out.push_back('}');
        break;
    }
}

void append_attribute_array(std::string& out, std::span<const SpanAttribute> attributes) {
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

void append_attributes(std::string& out, std::span<const SpanAttribute> attributes) {
    out.append(",\"attributes\":");
    append_attribute_array(out, attributes);
}

std::int64_t steady_to_unix_nano(Span::Clock::time_point timestamp) noexcept {
    static const auto kSteadyBase = Span::Clock::now();
    static const auto kSystemBase = std::chrono::system_clock::now();
    const auto delta = timestamp - kSteadyBase;
    const auto wall = kSystemBase + std::chrono::duration_cast<std::chrono::system_clock::duration>(delta);
    return std::chrono::duration_cast<std::chrono::nanoseconds>(wall.time_since_epoch()).count();
}

void append_time_unix_nano(std::string& out, Span::Clock::time_point timestamp) {
    out.append("\"timeUnixNano\":\"");
    append_number(out, steady_to_unix_nano(timestamp));
    out.push_back('"');
}

void append_events(std::string& out, std::span<const SpanEvent> events) {
    if (events.empty()) {
        return;
    }
    out.append(",\"events\":[");
    for (std::size_t i = 0; i < events.size(); ++i) {
        if (i != 0) {
            out.push_back(',');
        }
        out.push_back('{');
        bool has_field = false;
        if (events[i].timestamp != Span::Clock::time_point{}) {
            append_time_unix_nano(out, events[i].timestamp);
            has_field = true;
        }
        if (has_field) {
            out.push_back(',');
        }
        out.append("\"name\":");
        append_json_string(out, events[i].name);
        if (!events[i].attributes.empty()) {
            append_attributes(out, events[i].attributes);
        }
        out.push_back('}');
    }
    out.push_back(']');
}

void append_links(std::string& out, std::span<const SpanLink> links) {
    if (links.empty()) {
        return;
    }
    out.append(",\"links\":[");
    for (std::size_t i = 0; i < links.size(); ++i) {
        if (i != 0) {
            out.push_back(',');
        }
        out.append("{\"traceId\":\"");
        append_hex_id(out, links[i].context.trace_id());
        out.append("\",\"spanId\":\"");
        append_hex_id(out, links[i].context.span_id());
        out.push_back('"');
        if (!links[i].tracestate.empty()) {
            out.append(",\"traceState\":");
            append_json_string(out, links[i].tracestate);
        }
        if (!links[i].attributes.empty()) {
            append_attributes(out, links[i].attributes);
        }
        out.push_back('}');
    }
    out.push_back(']');
}

void append_resource(std::string& out, std::span<const SpanAttribute> attributes) {
    if (attributes.empty()) {
        return;
    }
    out.append("\"resource\":{\"attributes\":");
    append_attribute_array(out, attributes);
    out.append("},");
}

void append_scope(std::string& out, const InstrumentationScopeConfig& scope) {
    out.append("\"scope\":{\"name\":");
    append_json_string(out, scope.name);
    if (!scope.version.empty()) {
        out.append(",\"version\":");
        append_json_string(out, scope.version);
    }
    out.push_back('}');
}

void append_status(std::string& out, const SpanStatus& status) {
    if (status.code == SpanStatusCode::kUnset && status.message.empty()) {
        return;
    }
    out.append(",\"status\":{\"code\":\"");
    out.append(otlp_status_code_name(status.code));
    out.push_back('"');
    if (!status.message.empty()) {
        out.append(",\"message\":");
        append_json_string(out, status.message);
    }
    out.push_back('}');
}

void add_attribute_estimate(std::size_t& size, std::span<const SpanAttribute> attributes) noexcept {
    for (const auto& attribute : attributes) {
        size += attribute.name.size() + 48;
        if (attribute.value.type() == SpanAttributeType::kString) {
            size += attribute.value.as_string().size();
        }
    }
}

[[nodiscard]] std::string make_otlp_json_prefix(const OtlpHttpExporterConfig& config) {
    std::string prefix;
    std::size_t approx = 96 + config.scope.name.size() + config.scope.version.size();
    add_attribute_estimate(approx, config.resource_attributes);
    prefix.reserve(approx);
    prefix.append("{\"resourceSpans\":[{");
    append_resource(prefix, config.resource_attributes);
    prefix.append("\"scopeSpans\":[{");
    append_scope(prefix, config.scope);
    prefix.append(",\"spans\":[");
    return prefix;
}

[[nodiscard]] std::size_t estimate_otlp_spans_size(
    std::span<const Span> spans,
    std::size_t prefix_size) noexcept {
    std::size_t size = prefix_size + 16;
    for (const auto& span : spans) {
        size += 160 + span.name().size();
        const auto& context = span.span_context();
        if (context.parent_span_id().has_value()) {
            size += SpanId::kHexLength + 18;
        }
        if (!span.tracestate().empty()) {
            size += span.tracestate().size() + 16;
        }
        if (span.status().code != SpanStatusCode::kUnset || !span.status().message.empty()) {
            size += span.status().message.size() + 64;
        }
        add_attribute_estimate(size, span.attributes());
        for (const auto& event : span.events()) {
            size += event.name.size() + 48;
            add_attribute_estimate(size, event.attributes);
        }
        for (const auto& link : span.links()) {
            size += 128 + link.tracestate.size();
            add_attribute_estimate(size, link.attributes);
        }
    }
    return size;
}

[[nodiscard]] std::string build_otlp_json_body(
    std::span<const Span> spans,
    std::string_view json_prefix,
    std::atomic<std::size_t>& capacity_hint) {
    std::string body;
    const std::size_t estimated = estimate_otlp_spans_size(spans, json_prefix.size());
    const std::size_t current_hint = capacity_hint.load(std::memory_order_relaxed);
    body.reserve(std::max(current_hint, estimated));
    body.append(json_prefix);
    for (std::size_t i = 0; i < spans.size(); ++i) {
        const auto& span = spans[i];
        const auto& context = span.span_context();
        if (i != 0) {
            body.push_back(',');
        }
        body.append("{\"traceId\":\"");
        append_hex_id(body, context.trace_id());
        body.append("\",\"spanId\":\"");
        append_hex_id(body, context.span_id());
        body.append("\",\"name\":");
        append_json_string(body, span.name());
        body.append(",\"kind\":\"");
        body.append(otlp_span_kind_name(span.kind()));
        body.push_back('"');
        if (context.parent_span_id().has_value()) {
            body.append(",\"parentSpanId\":\"");
            append_hex_id(body, *context.parent_span_id());
            body.push_back('"');
        }
        if (!span.tracestate().empty()) {
            body.append(",\"traceState\":");
            append_json_string(body, span.tracestate());
        }
        if (span.started_at() != Span::Clock::time_point{}) {
            body.append(",\"startTimeUnixNano\":\"");
            append_number(body, steady_to_unix_nano(span.started_at()));
            body.push_back('"');
        }
        if (span.ended_at() != Span::Clock::time_point{}) {
            body.append(",\"endTimeUnixNano\":\"");
            append_number(body, steady_to_unix_nano(span.ended_at()));
            body.push_back('"');
        }
        if (!span.attributes().empty()) {
            append_attributes(body, span.attributes());
        }
        append_events(body, span.events());
        append_links(body, span.links());
        append_status(body, span.status());
        body.push_back('}');
    }
    body.append("]}]}]}");
    std::size_t observed_hint = capacity_hint.load(std::memory_order_relaxed);
    while (body.size() > observed_hint &&
           !capacity_hint.compare_exchange_weak(
               observed_hint,
               body.size(),
               std::memory_order_relaxed,
               std::memory_order_relaxed)) {
    }
    return body;
}

[[nodiscard]] std::vector<OtlpHttpHeader> make_headers(const OtlpHttpExporterConfig& config) {
    std::vector<OtlpHttpHeader> headers;
    headers.reserve(config.headers.size() + 1);
    if (!has_header(config.headers, "content-type")) {
        headers.push_back({"content-type", "application/json"});
    }
    headers.insert(headers.end(), config.headers.begin(), config.headers.end());
    return headers;
}

[[nodiscard]] OtlpHttpTransport make_unavailable_transport() {
    return [](OtlpHttpRequest) {
        return OtlpHttpResponse{
            .status_code = 0,
            .error = "built-in galay-http OTLP transport is disabled and no custom OTLP transport was supplied",
        };
    };
}

#if defined(GALAY_TRACING_ENABLE_OTLP_HTTP)
[[nodiscard]] bool has_mapped_header(const std::map<std::string, std::string>& headers, std::string_view name) {
    return std::ranges::any_of(headers, [name](const auto& entry) {
        return ascii_equals_ignore_case(entry.first, name);
    });
}

[[nodiscard]] bool is_http_timeout_error(const galay::http::HttpError& error) noexcept {
    const auto code = error.code();
    return code == galay::http::kRequestTimeOut ||
           code == galay::http::kRecvTimeOut ||
           code == galay::http::kSendTimeOut;
}

[[nodiscard]] bool is_http_timeout_error(const galay::kernel::IOError& error) noexcept {
    return galay::kernel::IOError::contains(error.code(), galay::kernel::kTimeout);
}

using TransportClock = std::chrono::steady_clock;

[[nodiscard]] std::string timeout_error_message() {
    return std::string(galay::kernel::IOError(galay::kernel::kTimeout, 0).message());
}

[[nodiscard]] TransportClock::time_point compute_request_deadline(
    std::chrono::milliseconds timeout) noexcept {
    const auto now = TransportClock::now();
    if (timeout <= std::chrono::milliseconds::zero()) {
        return now;
    }
    const auto max_delta = std::chrono::duration_cast<std::chrono::milliseconds>(
        TransportClock::time_point::max() - now);
    if (timeout >= max_delta) {
        return TransportClock::time_point::max();
    }
    return now + timeout;
}

[[nodiscard]] std::optional<std::chrono::milliseconds> remaining_timeout_budget(
    TransportClock::time_point deadline) noexcept {
    const auto now = TransportClock::now();
    if (now >= deadline) {
        return std::nullopt;
    }
    if (deadline == TransportClock::time_point::max()) {
        return std::chrono::milliseconds::max();
    }
    return std::chrono::ceil<std::chrono::milliseconds>(deadline - now);
}

template <typename Res>
[[nodiscard]] std::optional<std::string> unwrap_void_expected_error(const Res& res) {
    if (!res.has_value()) {
        return std::string(res.error().message());
    }
    using ValueType = typename std::remove_cvref_t<Res>::value_type;
    if constexpr (!std::is_void_v<ValueType>) {
        if (!res.value().has_value()) {
            return std::string(res.value().error().message());
        }
    }
    return std::nullopt;
}

struct ParsedOtlpEndpoint {
    std::string host;
    std::string path;
    std::string origin;
    std::string host_header;
    std::uint16_t port{80};
    bool is_secure{false};
};

[[nodiscard]] std::optional<ParsedOtlpEndpoint> parse_otlp_endpoint(std::string_view url) {
    const auto scheme_end = url.find("://");
    if (scheme_end == std::string_view::npos || scheme_end == 0) {
        return std::nullopt;
    }
    const std::string_view scheme = url.substr(0, scheme_end);
    const bool is_http = ascii_equals_ignore_case(scheme, "http");
    const bool is_https = ascii_equals_ignore_case(scheme, "https");
    if (!is_http && !is_https) {
        return std::nullopt;
    }

    const std::size_t authority_begin = scheme_end + 3;
    const std::size_t path_begin = url.find('/', authority_begin);
    const std::string_view authority = path_begin == std::string_view::npos
        ? url.substr(authority_begin)
        : url.substr(authority_begin, path_begin - authority_begin);
    if (authority.empty()) {
        return std::nullopt;
    }

    ParsedOtlpEndpoint out;
    out.is_secure = is_https;
    out.port = is_https ? 443 : 80;

    std::string_view host_for_header;
    if (authority.front() == '[') {
        const auto close_bracket = authority.find(']');
        if (close_bracket == std::string_view::npos || close_bracket == 1) {
            return std::nullopt;
        }
        out.host.assign(authority.substr(1, close_bracket - 1));
        host_for_header = authority.substr(0, close_bracket + 1);
        if (close_bracket + 1 < authority.size()) {
            if (authority[close_bracket + 1] != ':') {
                return std::nullopt;
            }
            const std::string_view port_text = authority.substr(close_bracket + 2);
            if (port_text.empty()) {
                return std::nullopt;
            }
            int port_val = 0;
            auto [ptr, ec] = std::from_chars(port_text.data(), port_text.data() + port_text.size(), port_val);
            if (ec != std::errc{} || ptr != port_text.data() + port_text.size() ||
                port_val <= 0 || port_val > 65535) {
                return std::nullopt;
            }
            out.port = static_cast<std::uint16_t>(port_val);
        }
    } else {
        const auto colon = authority.rfind(':');
        if (colon != std::string_view::npos && authority.find(':') == colon) {
            const std::string_view host_part = authority.substr(0, colon);
            const std::string_view port_text = authority.substr(colon + 1);
            if (host_part.empty() || port_text.empty()) {
                return std::nullopt;
            }
            int port_val = 0;
            auto [ptr, ec] = std::from_chars(port_text.data(), port_text.data() + port_text.size(), port_val);
            if (ec != std::errc{} || ptr != port_text.data() + port_text.size() ||
                port_val <= 0 || port_val > 65535) {
                return std::nullopt;
            }
            out.host.assign(host_part);
            host_for_header = host_part;
            out.port = static_cast<std::uint16_t>(port_val);
        } else {
            out.host.assign(authority);
            host_for_header = authority;
        }
    }

    if (out.host.empty()) {
        return std::nullopt;
    }

    out.path = path_begin == std::string_view::npos
        ? std::string("/")
        : std::string(url.substr(path_begin));

    const bool default_port = (!out.is_secure && out.port == 80) || (out.is_secure && out.port == 443);
    out.host_header = default_port
        ? std::string(host_for_header)
        : std::string(host_for_header) + ":" + std::to_string(out.port);
    out.origin = std::string(out.is_secure ? "https://" : "http://") +
        std::string(host_for_header) + ":" + std::to_string(out.port);
    return out;
}

class GalayHttpTransportState {
public:
    explicit GalayHttpTransportState(GalayHttpOtlpTransportConfig config)
        : m_config(std::move(config)) {
        m_config.io_scheduler_count = std::max<std::size_t>(m_config.io_scheduler_count, 1);
    }

    ~GalayHttpTransportState() {
        force_shutdown();
    }

    GalayHttpTransportState(const GalayHttpTransportState&) = delete;
    GalayHttpTransportState& operator=(const GalayHttpTransportState&) = delete;

    bool shutdown(std::chrono::milliseconds timeout) {
        m_stopped.store(true, std::memory_order_release);
        const auto clamped_timeout =
            timeout < std::chrono::milliseconds::zero() ? std::chrono::milliseconds::zero() : timeout;

        std::unique_lock<std::timed_mutex> lock(m_mutex, std::defer_lock);
        if (clamped_timeout == std::chrono::milliseconds::zero()) {
            if (!lock.try_lock()) {
                return false;
            }
        } else if (!lock.try_lock_for(clamped_timeout)) {
            return false;
        }

        teardown_locked();
        return true;
    }

    OtlpHttpResponse send(OtlpHttpRequest request) {
        if (m_config.reject_on_runtime_thread && galay::kernel::RuntimeHandle::try_current().has_value()) {
            return OtlpHttpResponse{
                .status_code = 0,
                .error = "synchronous OTLP export is not allowed on a galay scheduler thread",
            };
        }
        if (m_stopped.load(std::memory_order_acquire)) {
            return OtlpHttpResponse{.status_code = 0, .error = "OTLP HTTP transport is shut down"};
        }

        const auto deadline = compute_request_deadline(request.timeout);
        std::unique_lock<std::timed_mutex> lock(m_mutex, std::defer_lock);
        if (request.timeout <= std::chrono::milliseconds::zero()) {
            if (!lock.try_lock()) {
                return OtlpHttpResponse{.status_code = 0, .error = timeout_error_message()};
            }
        } else if (!lock.try_lock_for(request.timeout)) {
            return OtlpHttpResponse{.status_code = 0, .error = timeout_error_message()};
        }

        if (m_stopped.load(std::memory_order_acquire)) {
            return OtlpHttpResponse{.status_code = 0, .error = "OTLP HTTP transport is shut down"};
        }
        const auto remaining = remaining_timeout_budget(deadline);
        if (!remaining.has_value()) {
            return OtlpHttpResponse{.status_code = 0, .error = timeout_error_message()};
        }
        request.timeout = *remaining;

        if (!ensure_runtime()) {
            return OtlpHttpResponse{.status_code = 0, .error = "failed to start OTLP HTTP transport runtime"};
        }
        auto join = spawn_pinned_io(send_on_runtime(std::move(request)));
        if (!join) {
            return OtlpHttpResponse{.status_code = 0, .error = "failed to spawn OTLP HTTP transport task"};
        }
        auto result = join->join();
        if (!result) {
            return OtlpHttpResponse{.status_code = 0, .error = "failed to join OTLP HTTP transport task"};
        }
        return std::move(result.value());
    }

private:
    void force_shutdown() {
        m_stopped.store(true, std::memory_order_release);
        std::lock_guard<std::timed_mutex> lock(m_mutex);
        teardown_locked();
    }

    void teardown_locked() {
        const bool has_client = static_cast<bool>(m_client)
#ifdef GALAY_SSL_FEATURE_ENABLED
            || static_cast<bool>(m_https_client)
#endif
            ;
        if (has_client && m_runtime) {
            auto join = spawn_pinned_io(close_persistent_client());
            if (join) {
                auto joined = join->join();
                (void)joined; // Close persistent socket on owner IOScheduler before runtime stop
            }
        }
        m_client.reset();
#ifdef GALAY_SSL_FEATURE_ENABLED
        m_https_client.reset();
        m_tls_ctx.reset();
        m_tls_ctx_failed = false;
        m_tls_ctx_error.clear();
#endif
        m_connected_origin.clear();
        m_cached_endpoint.clear();
        m_cached_parsed.reset();
        if (m_runtime) {
            m_runtime->stop();
            m_runtime.reset();
        }
    }
    template <typename T>
    std::optional<galay::kernel::JoinHandle<T>> spawn_pinned_io(galay::kernel::Task<T> task) {
        auto* scheduler = m_runtime ? m_runtime->get_io_scheduler(0) : nullptr;
        if (scheduler == nullptr) {
            return std::nullopt;
        }
        const auto& task_ref = galay::kernel::detail::TaskAccess::task_ref(task);
        galay::kernel::detail::set_task_runtime(task_ref, m_runtime.get());
        galay::kernel::detail::set_task_scheduler(task_ref, scheduler);
        if (!scheduler->schedule(task_ref)) {
            return std::nullopt;
        }
        return galay::kernel::JoinHandle<T>(
            galay::kernel::detail::TaskAccess::detach_task(std::move(task)));
    }

    static galay::kernel::Task<void>
    close_tcp_socket_logged(galay::async::AsyncTcpSocket& sock, std::string_view stage) {
        auto close_res = co_await sock.close();
        if (!close_res) {
            TRACING_LOG_DEBUG("[otlp_http]",
                              "close tcp socket on {} failed: {}",
                              stage,
                              close_res.error().message());
        }
        co_return;
    }

    template <typename ClientT>
    static galay::kernel::Task<void>
    close_http_client_logged(ClientT& client, std::string_view stage) {
        auto close_res = co_await client.close();
        if (auto err = unwrap_void_expected_error(close_res); err.has_value()) {
            TRACING_LOG_DEBUG("[otlp_http]",
                              "close http client on {} skipped: {}",
                              stage,
                              *err);
        }
        co_return;
    }

    static galay::kernel::Task<std::expected<std::unique_ptr<galay::http::HttpClient>, std::string>>
    connect_plain_client_with_timeout(const ParsedOtlpEndpoint& parsed,
                                      TransportClock::time_point deadline) {
        const auto resolve_budget = remaining_timeout_budget(deadline);
        if (!resolve_budget.has_value()) {
            co_return std::unexpected(timeout_error_message());
        }
        auto resolved = co_await galay::kernel::async_resolve_host(parsed.host, parsed.port)
            .timeout(*resolve_budget);
        if (!resolved) {
            co_return std::unexpected(std::string(resolved.error().message()));
        }

        galay::async::AsyncTcpSocket sock(
            resolved->is_ipv6() ? galay::kernel::IPType::IPV6 : galay::kernel::IPType::IPV4);
        if (sock.handle().fd < 0) {
            co_return std::unexpected(
                std::string(galay::kernel::IOError(galay::kernel::kOpenFailed, errno).message()));
        }
        if (auto nb = sock.option().handle_non_block(); !nb) {
            co_await close_tcp_socket_logged(sock, "plain-nonblock");
            co_return std::unexpected(std::string(nb.error().message()));
        }
        if (auto nd = sock.option().handle_tcp_no_delay(); !nd) {
            co_await close_tcp_socket_logged(sock, "plain-nodelay");
            co_return std::unexpected(std::string(nd.error().message()));
        }
        const auto conn_budget = remaining_timeout_budget(deadline);
        if (!conn_budget.has_value()) {
            co_await close_tcp_socket_logged(sock, "plain-deadline");
            co_return std::unexpected(timeout_error_message());
        }
        auto conn_res = co_await sock.connect(*resolved).timeout(*conn_budget);
        if (!conn_res) {
            co_await close_tcp_socket_logged(sock, "plain-connect");
            co_return std::unexpected(std::string(conn_res.error().message()));
        }
        co_return std::make_unique<galay::http::HttpClient>(std::move(sock));
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    using PooledHttpsClient = galay::http::HttpClientImpl<galay::ssl::SslSocket>;

    std::optional<std::string> ensure_tls_context() {
        if (m_tls_ctx.has_value()) {
            return std::nullopt;
        }
        if (m_tls_ctx_failed) {
            return m_tls_ctx_error;
        }
        m_tls_ctx.emplace(galay::ssl::SslMethod::TLS_Client);
        if (!m_tls_ctx->is_valid()) {
            m_tls_ctx_failed = true;
            m_tls_ctx_error = m_tls_ctx->error().message();
            m_tls_ctx.reset();
            return m_tls_ctx_error;
        }
        if (!m_config.tls_ca_path.empty()) {
            if (auto r = m_tls_ctx->load_ca_certificate(m_config.tls_ca_path); !r) {
                m_tls_ctx_failed = true;
                m_tls_ctx_error = r.error().message();
                m_tls_ctx.reset();
                return m_tls_ctx_error;
            }
        } else if (m_config.tls_verify_peer) {
            if (auto r = m_tls_ctx->use_default_ca(); !r) {
                m_tls_ctx_failed = true;
                m_tls_ctx_error = r.error().message();
                m_tls_ctx.reset();
                return m_tls_ctx_error;
            }
        }
        m_tls_ctx->set_verify_mode(
            m_config.tls_verify_peer ? galay::ssl::SslVerifyMode::Peer : galay::ssl::SslVerifyMode::None);
        return std::nullopt;
    }

    static galay::kernel::Task<void>
    close_ssl_socket_logged(galay::ssl::SslSocket& sock, std::string_view stage) {
        auto close_res = co_await sock.close();
        if (!close_res) {
            TRACING_LOG_DEBUG("[otlp_http]",
                              "close ssl socket on {} failed: {}",
                              stage,
                              close_res.error().message());
        }
        co_return;
    }
#endif

    bool ensure_runtime() {
        if (m_runtime) {
            return true;
        }

        auto runtime_config = galay::kernel::RuntimeBuilder()
            .io_scheduler_count(m_config.io_scheduler_count)
            .parallel_scheduler_count(0)
            .build_config();
        m_runtime = std::make_unique<galay::kernel::Runtime>(runtime_config);
        auto started = m_runtime->start();
        if (!started.has_value()) {
            m_runtime.reset();
            return false;
        }
        return true;
    }

    galay::kernel::Task<void> close_persistent_client() {
        if (m_client) {
            auto client = std::move(m_client);
            auto close_res = co_await client->close();
            (void)close_res;
        }
#ifdef GALAY_SSL_FEATURE_ENABLED
        if (m_https_client) {
            auto https_client = std::move(m_https_client);
            auto close_res = co_await https_client->close();
            (void)close_res;
        }
#endif
        m_connected_origin.clear();
        co_return;
    }

    template <typename ClientPtrT, typename EnsureFn>
    galay::kernel::Task<OtlpHttpResponse> post_with_persistent_retry(
        ClientPtrT& client_slot,
        EnsureFn&& ensure_connected,
        const std::string& path,
        std::string& request_body,
        const std::string& content_type,
        const std::map<std::string, std::string>& headers,
        TransportClock::time_point deadline,
        bool caller_requested_close,
        const char* proto_label) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            const bool reused_existing = (client_slot != nullptr);
            if (!client_slot) {
                auto ensure_res = co_await ensure_connected();
                if (!ensure_res) {
                    co_return OtlpHttpResponse{
                        .status_code = 0,
                        .error = std::string(ensure_res.error().message()),
                    };
                }
                if (ensure_res.value().has_value()) {
                    co_return OtlpHttpResponse{
                        .status_code = 0,
                        .error = std::move(*ensure_res.value()),
                    };
                }
            }

            auto session_result = client_slot->get_session();
            if (!session_result) {
                co_await close_persistent_client();
                if (reused_existing && attempt == 0 && remaining_timeout_budget(deadline).has_value()) {
                    continue;
                }
                co_return OtlpHttpResponse{
                    .status_code = 0,
                    .error = std::string(session_result.error().message()),
                };
            }

            const auto post_budget = remaining_timeout_budget(deadline);
            if (!post_budget.has_value()) {
                co_await close_persistent_client();
                co_return OtlpHttpResponse{
                    .status_code = 0,
                    .error = timeout_error_message(),
                };
            }

            std::string body_payload = (attempt == 0 && reused_existing)
                ? request_body
                : std::move(request_body);
            auto result = co_await session_result.value()->post(
                path, std::move(body_payload), content_type, headers)
                .timeout(*post_budget);
            if (!result || !result.value().has_value()) {
                const bool timed_out = !result && is_http_timeout_error(result.error());
                const std::string err_msg = !result
                    ? std::string(result.error().message())
                    : (std::string("incomplete OTLP ") + proto_label + " response");
                co_await close_persistent_client();
                if (reused_existing && attempt == 0 && !timed_out &&
                    remaining_timeout_budget(deadline).has_value()) {
                    continue;
                }
                co_return OtlpHttpResponse{.status_code = 0, .error = err_msg};
            }

            bool should_close = false;
            auto out = decode_http_response(
                std::move(result.value().value()), caller_requested_close, should_close);
            if (should_close) {
                co_await close_persistent_client();
            }
            co_return out;
        }
        co_return OtlpHttpResponse{
            .status_code = 0,
            .error = std::string("OTLP ") + proto_label + " transport retry exhausted",
        };
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    galay::kernel::Task<std::optional<std::string>> ensure_https_client_connected(
        const ParsedOtlpEndpoint& parsed,
        TransportClock::time_point deadline) {
        if (auto ctx_err = ensure_tls_context(); ctx_err.has_value()) {
            co_return std::move(*ctx_err);
        }
        const auto resolve_budget = remaining_timeout_budget(deadline);
        if (!resolve_budget.has_value()) {
            co_return timeout_error_message();
        }
        auto resolved = co_await galay::kernel::async_resolve_host(parsed.host, parsed.port)
            .timeout(*resolve_budget);
        if (!resolved) {
            co_return std::string(resolved.error().message());
        }

        galay::ssl::SslSocket sock(
            &*m_tls_ctx,
            resolved->is_ipv6() ? galay::kernel::IPType::IPV6 : galay::kernel::IPType::IPV4);
        if (!sock.is_valid()) {
            co_return std::string(galay::kernel::IOError(galay::kernel::kOpenFailed, errno).message());
        }
        if (auto nb = sock.option().handle_non_block(); !nb) {
            co_await close_ssl_socket_logged(sock, "https-nonblock");
            co_return std::string(nb.error().message());
        }
        if (auto nd = sock.option().handle_tcp_no_delay(); !nd) {
            co_await close_ssl_socket_logged(sock, "https-nodelay");
            co_return std::string(nd.error().message());
        }
        const auto sni_res = m_config.tls_verify_peer
            ? sock.set_hostname(parsed.host)
            : sock.engine()->set_sni_hostname(parsed.host);
        if (!sni_res) {
            co_await close_ssl_socket_logged(sock, "https-sni");
            co_return sni_res.error().message();
        }

        const auto conn_budget = remaining_timeout_budget(deadline);
        if (!conn_budget.has_value()) {
            co_await close_ssl_socket_logged(sock, "https-connect-deadline");
            co_return timeout_error_message();
        }
        auto conn_res = co_await sock.connect(*resolved).timeout(*conn_budget);
        if (!conn_res) {
            co_await close_ssl_socket_logged(sock, "https-connect");
            co_return std::string(conn_res.error().message());
        }

        const auto handshake_budget = remaining_timeout_budget(deadline);
        if (!handshake_budget.has_value()) {
            co_await close_ssl_socket_logged(sock, "https-handshake-deadline");
            co_return timeout_error_message();
        }
        auto hs_res = co_await sock.handshake().timeout(*handshake_budget);
        if (!hs_res) {
            co_await close_ssl_socket_logged(sock, "https-handshake");
            co_return hs_res.error().message();
        }

        m_https_client = std::make_unique<PooledHttpsClient>(std::move(sock));
        m_connected_origin = parsed.origin;
        co_return std::nullopt;
    }
#endif

    galay::kernel::Task<std::optional<std::string>> ensure_plain_client_connected(
        const ParsedOtlpEndpoint& parsed,
        TransportClock::time_point deadline) {
        auto connect_task = co_await connect_plain_client_with_timeout(parsed, deadline);
        if (!connect_task) {
            co_return std::string(connect_task.error().message());
        }
        if (!connect_task.value()) {
            co_return std::move(connect_task.value().error());
        }
        m_client = std::move(*connect_task.value());
        m_connected_origin = parsed.origin;
        co_return std::nullopt;
    }

    static OtlpHttpResponse decode_http_response(
        galay::http::HttpResponse response,
        bool caller_requested_close,
        bool& should_close) {
        auto body = response.get_body_str();
        const int status_code = static_cast<int>(response.header().code());
        should_close = caller_requested_close || response.header().is_connection_close();
        return OtlpHttpResponse{.status_code = status_code, .body = std::move(body)};
    }

    galay::kernel::Task<OtlpHttpResponse> send_on_runtime(OtlpHttpRequest request) {
        const auto deadline = compute_request_deadline(request.timeout);
        if (request.endpoint != m_cached_endpoint || !m_cached_parsed.has_value()) {
            auto parsed = parse_otlp_endpoint(request.endpoint);
            if (!parsed.has_value()) {
                co_return OtlpHttpResponse{.status_code = 0, .error = "invalid OTLP HTTP endpoint"};
            }
            m_cached_endpoint.assign(request.endpoint);
            m_cached_parsed = std::move(*parsed);
        }
        const ParsedOtlpEndpoint& parsed = *m_cached_parsed;
#ifndef GALAY_SSL_FEATURE_ENABLED
        if (parsed.is_secure) {
            co_return OtlpHttpResponse{.status_code = 0, .error = "https OTLP endpoints require TLS support"};
        }
#endif

        std::string content_type = "application/json";
        std::map<std::string, std::string> headers;
        for (const auto& header : request.headers) {
            if (ascii_equals_ignore_case(header.name, "content-type")) {
                content_type = header.value;
                continue;
            }
            headers[header.name] = header.value;
        }
        if (!has_mapped_header(headers, "host")) {
            headers["Host"] = parsed.host_header;
        }
        if (!has_mapped_header(headers, "accept")) {
            headers["Accept"] = "application/json";
        }
        if (!has_mapped_header(headers, "user-agent")) {
            headers["User-Agent"] = "galay-tracing";
        }
        bool caller_requested_close = false;
        if (!has_mapped_header(headers, "connection")) {
            headers["Connection"] = "keep-alive";
        } else {
            for (const auto& [k, v] : headers) {
                if (ascii_equals_ignore_case(k, "connection") && ascii_equals_ignore_case(v, "close")) {
                    caller_requested_close = true;
                    break;
                }
            }
        }

        if (!m_connected_origin.empty() && m_connected_origin != parsed.origin) {
            co_await close_persistent_client();
        }

#ifdef GALAY_SSL_FEATURE_ENABLED
        if (parsed.is_secure) {
            auto post_task = co_await post_with_persistent_retry(
                m_https_client,
                [this, &parsed, deadline]() {
                    return ensure_https_client_connected(parsed, deadline);
                },
                parsed.path,
                request.body,
                content_type,
                headers,
                deadline,
                caller_requested_close,
                "HTTPS");
            if (!post_task) {
                co_return OtlpHttpResponse{
                    .status_code = 0,
                    .error = std::string(post_task.error().message()),
                };
            }
            co_return std::move(post_task.value());
        }
#endif

        auto post_task = co_await post_with_persistent_retry(
            m_client,
            [this, &parsed, deadline]() {
                return ensure_plain_client_connected(parsed, deadline);
            },
            parsed.path,
            request.body,
            content_type,
            headers,
            deadline,
            caller_requested_close,
            "HTTP");
        if (!post_task) {
            co_return OtlpHttpResponse{
                .status_code = 0,
                .error = std::string(post_task.error().message()),
            };
        }
        co_return std::move(post_task.value());
    }

    GalayHttpOtlpTransportConfig m_config;
    std::timed_mutex m_mutex;
    std::unique_ptr<galay::kernel::Runtime> m_runtime;
    std::unique_ptr<galay::http::HttpClient> m_client;
#ifdef GALAY_SSL_FEATURE_ENABLED
    std::optional<galay::ssl::SslContext> m_tls_ctx;
    std::unique_ptr<PooledHttpsClient> m_https_client;
    std::string m_tls_ctx_error;
    bool m_tls_ctx_failed{false};
#endif
    std::string m_connected_origin;
    std::string m_cached_endpoint;
    std::optional<ParsedOtlpEndpoint> m_cached_parsed;
    std::atomic<bool> m_stopped{false};
};
#endif

} // namespace

#if defined(GALAY_TRACING_ENABLE_OTLP_HTTP)
OtlpHttpTransport make_galay_http_otlp_transport(GalayHttpOtlpTransportConfig config) {
    auto state = std::make_shared<GalayHttpTransportState>(std::move(config));
    return [state = std::move(state)](OtlpHttpRequest request) {
        return state->send(std::move(request));
    };
}
#endif

OtlpHttpExporter::OtlpHttpExporter(OtlpHttpExporterConfig config)
    : m_config(std::move(config)),
      m_headers(make_headers(m_config)),
      m_json_prefix(make_otlp_json_prefix(m_config)) {
#if defined(GALAY_TRACING_ENABLE_OTLP_HTTP)
    GalayHttpOtlpTransportConfig transport_config;
    transport_config.tls_ca_path = m_config.tls_ca_path;
    transport_config.tls_verify_peer = m_config.tls_verify_peer;
    auto state = std::make_shared<GalayHttpTransportState>(std::move(transport_config));
    m_transport = [state](OtlpHttpRequest request) {
        return state->send(std::move(request));
    };
    m_shutdown_hook = [state](std::chrono::milliseconds timeout) {
        return state->shutdown(timeout);
    };
#else
    m_transport = make_unavailable_transport();
#endif
}

OtlpHttpExporter::OtlpHttpExporter(OtlpHttpExporterConfig config, OtlpHttpTransport transport)
    : m_config(std::move(config)),
      m_headers(make_headers(m_config)),
      m_json_prefix(make_otlp_json_prefix(m_config)),
      m_transport(std::move(transport)) {
    if (!m_transport) {
        m_transport = make_unavailable_transport();
    }
}

ExportResult OtlpHttpExporter::export_spans(std::span<const Span> spans) {
    if (!m_runtime_state ||
        m_runtime_state->shutting_down.load(std::memory_order_acquire)) {
        return ExportResult::kFailure;
    }
    if (spans.empty()) {
        return ExportResult::kSuccess;
    }

    TRACING_LOG_DEBUG("[otlp_http_exporter]", "export spans span_count={} endpoint={}",
                      spans.size(),
                      m_config.endpoint);

    OtlpHttpResponse response = m_transport(OtlpHttpRequest{
        .method = "POST",
        .endpoint = m_config.endpoint,
        .timeout = m_config.timeout,
        .headers = m_headers,
        .body = build_otlp_json_body(
            spans, m_json_prefix, m_runtime_state->body_capacity_hint),
    });

    if (response.status_code >= 200 && response.status_code < 300) {
        TRACING_LOG_DEBUG("[otlp_http_exporter]", "export succeeded status={} body_size={}",
                          response.status_code,
                          response.body.size());
        return ExportResult::kSuccess;
    }

    TRACING_LOG_WARN("[otlp_http_exporter]", "export failed status={} error={}",
                     response.status_code,
                     response.error);
    return ExportResult::kFailure;
}

bool OtlpHttpExporter::force_flush(std::chrono::milliseconds) {
    return true;
}

bool OtlpHttpExporter::shutdown(std::chrono::milliseconds timeout) {
    if (!m_runtime_state ||
        m_runtime_state->shutdown_completed.load(std::memory_order_acquire)) {
        return true;
    }
    m_runtime_state->shutting_down.store(true, std::memory_order_release);
    if (m_shutdown_hook && !m_shutdown_hook(timeout)) {
        return false;
    }
    m_runtime_state->shutdown_completed.store(true, std::memory_order_release);
    return true;
}

} // namespace galay::tracing
