#include "http2_router.h"

#include <algorithm>
#include <array>
#include <charconv>

namespace galay::http2::server_detail {
namespace {

std::expected<http::HttpRequest, http::HttpError> normalize_request(http2::Http2Request& source)
{
    http::HttpRequest request;
    auto& header = request.header();
    header.method() = http::string_to_http_method(source.method);
    header.version() = http::HttpVersion::HttpVersion_2_0;
    if (std::any_of(source.path.begin(), source.path.end(), [](unsigned char character) {
            return character <= 0x20 || character == 0x7f;
        })) return std::unexpected(http::HttpError{http::kBadRequest, "invalid HTTP/2 :path"});
    if (const auto error = header.set_request_target(source.path); error != http::kNoError) {
        return std::unexpected(http::HttpError{error, "HTTP/2 :path"});
    }
    auto& headers = header.header_pairs();
    bool has_host = false;
    if (!source.authority.empty()) {
        const auto added = headers.add_header_pair("Host", source.authority);
        if (added != http::kNoError) return std::unexpected(http::HttpError{added, "HTTP/2 :authority"});
        has_host = true;
    }
    for (const auto& field : source.headers) {
        if (http2::detail::equals_lower_ascii(field.name, "host")) {
            if (has_host) {
                continue;
            }
            const auto added = headers.add_header_pair("Host", field.value);
            if (added != http::kNoError) return std::unexpected(http::HttpError{added, "HTTP/2 header host"});
            has_host = true;
            continue;
        }
        const auto added = headers.add_header_pair(field.name, field.value);
        if (added != http::kNoError) return std::unexpected(http::HttpError{added, "HTTP/2 header " + field.name});
    }
    // StreamManager stores these fields in its common-header cache, not headers.
    constexpr std::array names{"content-length", "content-type", "accept-encoding", "user-agent"};
    for (const auto* name : names) {
        const auto value = source.get_header(name);
        if (!value.empty()) {
            const auto added = headers.add_header_pair(name, value);
            if (added != http::kNoError) return std::unexpected(http::HttpError{added, "HTTP/2 header " + std::string(name)});
        }
    }
    request.set_body_str(source.take_coalesced_body());
    return request;
}

bool valid_content_length(const http2::Http2Request& request)
{
    const auto value = request.get_header("content-length");
    if (value.empty()) return true;
    std::size_t length = 0;
    const auto converted = std::from_chars(value.data(), value.data() + value.size(), length);
    return converted.ec == std::errc{} && converted.ptr == value.data() + value.size() && length == request.body_size();
}

bool is_hop_by_hop_or_managed_header(std::string_view lower) noexcept
{
    return lower == "connection" || lower == "keep-alive" || lower == "proxy-connection" ||
           lower == "transfer-encoding" || lower == "upgrade" || lower == "content-length";
}

void push_normalized_h2_header(std::vector<http2::Http2HeaderField>& headers,
                               std::string_view name,
                               std::string_view value)
{
    std::string lower(name);
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char character) {
        return character >= 'A' && character <= 'Z' ? static_cast<char>(character + ('a' - 'A')) : static_cast<char>(character);
    });
    if (is_hop_by_hop_or_managed_header(lower)) return;
    headers.push_back({std::move(lower), std::string(value)});
}

kernel::Task<void> send_h2_parts(http2::Http2Stream::ptr stream,
                                 int status,
                                 std::vector<http2::Http2HeaderField> headers,
                                 std::string body,
                                 bool head,
                                 std::optional<std::size_t> explicit_content_length = std::nullopt)
{
    if (stream->is_frame_queue_closed()) co_return;
    const bool bodyless_status =
        (status >= 100 && status < 200) || status == 204 || status == 205 || status == 304;
    const bool suppress_body = head || bodyless_status || body.empty();
    if (status == 205) {
        headers.push_back({"content-length", "0"});
    } else if (status == 304) {
        if (explicit_content_length.has_value()) {
            headers.push_back({"content-length", std::to_string(*explicit_content_length)});
        }
    } else if (!(status >= 100 && status < 200) && status != 204) {
        const std::size_t cl = explicit_content_length.value_or(body.size());
        headers.push_back({"content-length", std::to_string(cl)});
    }
    const auto sent = suppress_body
        ? co_await stream->reply_header(headers, true)
        : co_await stream->reply_headers_and_data(headers, std::move(body));
    if (!sent && !stream->is_frame_queue_closed()) {
        HTTP_LOG_ERROR("[api-h2] [send-fail]", "stream={} error={}", stream->stream_id(), sent.error().message());
        const auto reset = co_await stream->reply_rst(http2::Http2ErrorCode::kInternalError);
        if (!reset) HTTP_LOG_WARN("[api-h2] [reset-fail]", "stream={} error={}", stream->stream_id(), reset.error().message());
    }
}

kernel::Task<void> send_response(http2::Http2Stream::ptr stream, http::HttpResponse response, bool head)
{
    if (stream->is_frame_queue_closed()) co_return;
    const int status = static_cast<int>(response.header().code());
    std::vector<http2::Http2HeaderField> headers{{":status", std::to_string(status)}};
    std::optional<std::size_t> explicit_cl;
    const std::string cl_str = response.header().header_pairs().get_value("Content-Length");
    if (!cl_str.empty()) {
        std::size_t parsed_cl = 0;
        const auto [ptr, ec] = std::from_chars(cl_str.data(), cl_str.data() + cl_str.size(), parsed_cl);
        if (ec == std::errc{} && ptr == cl_str.data() + cl_str.size()) {
            explicit_cl = parsed_cl;
        }
    }
    response.header().header_pairs().for_each_header([&](std::string_view name, std::string_view value) {
        push_normalized_h2_header(headers, name, value);
    });
    const auto sent = co_await send_h2_parts(
        stream, status, std::move(headers), response.get_body_str(), head, explicit_cl);
    if (!sent) {
        HTTP_LOG_ERROR("[api-h2] [send-task-fail]", "stream={} error={}", stream->stream_id(), sent.error().message());
    }
}

} // namespace

kernel::Task<void> execute_http2_route(std::shared_ptr<http::HttpRouter> router, http2::Http2Stream::ptr stream)
{
    // Keep both the route table and stream alive through receive, handler and send.
    stream->set_frame_queue_enabled(false);
    const auto complete = co_await stream->wait_request_complete();
    if (!complete || stream->is_frame_queue_closed() || !stream->is_end_stream_received()) co_return;
    if (!valid_content_length(stream->request())) {
        HTTP_LOG_WARN("[api-h2] [content-length-mismatch]", "stream={} declared={} received={}",
            stream->stream_id(), stream->request().get_header("content-length"), stream->request().body_size());
        const auto reset = co_await stream->reply_rst(http2::Http2ErrorCode::kProtocolError);
        if (!reset) HTTP_LOG_WARN("[api-h2] [reset-fail]", "stream={} error={}", stream->stream_id(), reset.error().message());
        co_return;
    }
    const bool head = stream->request().method == "HEAD";
    auto request = normalize_request(stream->request());
    http::HttpResponseResult response = std::unexpected(http::HttpError{http::kInternalError});
    if (!request) {
        http::HttpResponse invalid;
        invalid.header().code() = http::HttpStatusCode::BadRequest_400;
        const auto added = invalid.header().header_pairs().add_header_pair("Content-Type", "text/plain");
        if (added != http::kNoError) response = std::unexpected(http::HttpError{added});
        else {
            invalid.set_body_str(request.error().message());
            response = std::move(invalid);
        }
    } else {
        auto match = router->find_handler(request->header().method(), request->header().uri());
        request->set_route_params(std::move(match.params));
        if (match.fast_handler) {
            http::HttpRequestView req_view;
            auto& hdr = request->header();
            const std::string_view raw_target = stream->request().path;
            const std::size_t qpos = raw_target.find('?');
            const std::string_view raw_query =
                (qpos == std::string_view::npos) ? std::string_view{} : raw_target.substr(qpos + 1);
            req_view.populate_from(hdr.method(),
                                   hdr.version(),
                                   raw_target,
                                   hdr.uri(),
                                   raw_query,
                                   request->body_str(),
                                   true,
                                   false,
                                   false);
            hdr.header_pairs().for_each_header(
                [&req_view](std::string_view key, std::string_view value) {
                    req_view.mutable_headers().add(key, value);
                });
            for (const auto& [k, v] : request->route_params()) {
                req_view.mutable_route_params().emplace(k, v);
            }
            std::string fast_body;
            http::HttpResponseWriter resp_writer(fast_body, head, http::HttpBodyCaptureTag{});
            (*match.fast_handler)(req_view, resp_writer);
            if (!resp_writer.is_committed()) {
                resp_writer.finish();
            }
            if (stream->is_frame_queue_closed()) co_return;
            if (resp_writer.used_raw_response()) {
                http::HttpResponse parsed_raw;
                std::vector<iovec> views{{.iov_base = fast_body.data(), .iov_len = fast_body.size()}};
                const auto [parse_err, consumed] = parsed_raw.from_io_vec(views);
                if (parse_err != http::kNoError || consumed == 0) {
                    const auto reset = co_await stream->reply_rst(http2::Http2ErrorCode::kInternalError);
                    if (!reset) HTTP_LOG_WARN("[api-h2] [reset-fail]", "stream={} error={}", stream->stream_id(), reset.error().message());
                    co_return;
                }
                const auto sent = co_await send_response(stream, std::move(parsed_raw), head);
                if (!sent) HTTP_LOG_ERROR("[api-h2] [send-task-fail]", "stream={} error={}", stream->stream_id(), sent.error().message());
                co_return;
            }
            const int status = static_cast<int>(resp_writer.status_code());
            std::vector<http2::Http2HeaderField> headers{{":status", std::to_string(status)}};
            if (!resp_writer.content_type_view().empty() && status != 204 && status != 304) {
                headers.push_back({"content-type", std::string(resp_writer.content_type_view())});
            }
            std::optional<std::size_t> explicit_cl;
            resp_writer.for_each_header([&](std::string_view name, std::string_view value) {
                if (name.size() == 14) {
                    bool is_cl = true;
                    constexpr std::string_view kCl = "content-length";
                    for (std::size_t i = 0; i < 14; ++i) {
                        const char c = (name[i] >= 'A' && name[i] <= 'Z')
                            ? static_cast<char>(name[i] + ('a' - 'A'))
                            : name[i];
                        if (c != kCl[i]) {
                            is_cl = false;
                            break;
                        }
                    }
                    if (is_cl) {
                        std::size_t parsed = 0;
                        const auto [ptr, ec] =
                            std::from_chars(value.data(), value.data() + value.size(), parsed);
                        if (ec == std::errc{} && ptr == value.data() + value.size()) {
                            explicit_cl = parsed;
                        }
                    }
                }
                push_normalized_h2_header(headers, name, value);
            });
            if (!explicit_cl.has_value() && head) {
                explicit_cl = resp_writer.captured_body_length();
            }
            const auto sent = co_await send_h2_parts(
                stream, status, std::move(headers), std::move(fast_body), head, explicit_cl);
            if (!sent) HTTP_LOG_ERROR("[api-h2] [send-task-fail]", "stream={} error={}", stream->stream_id(), sent.error().message());
            co_return;
        }
        if (!match.request_handler) {
            http::HttpResponse missing;
            missing.header().code() = http::HttpStatusCode::NotFound_404;
            const auto added = missing.header().header_pairs().add_header_pair("Content-Type", "text/plain");
            if (added != http::kNoError) response = std::unexpected(http::HttpError{added});
            else {
                missing.set_body_str("404 Not Found");
                response = std::move(missing);
            }
        } else {
            auto handled = co_await (*match.request_handler)(std::move(*request));
            if (handled) response = std::move(*handled);
            else response = std::unexpected(http::HttpError{http::kInternalError, std::string(handled.error().message())});
        }
    }
    // Reset/connection close may have occurred while the application suspended.
    if (stream->is_frame_queue_closed()) co_return;
    if (!response) {
        HTTP_LOG_ERROR("[api-h2] [handler-fail]", "stream={} error={}", stream->stream_id(), response.error().message());
        const auto reset = co_await stream->reply_rst(http2::Http2ErrorCode::kInternalError);
        if (!reset) HTTP_LOG_WARN("[api-h2] [reset-fail]", "stream={} error={}", stream->stream_id(), reset.error().message());
        co_return;
    }
    const auto sent = co_await send_response(stream, std::move(*response), head);
    if (!sent) HTTP_LOG_ERROR("[api-h2] [send-task-fail]", "stream={} error={}", stream->stream_id(), sent.error().message());
}

} // namespace galay::http2::server_detail
