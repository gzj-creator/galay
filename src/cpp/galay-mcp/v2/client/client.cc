#include "client.h"
#include "../../common/mcp_log.h"

#include "../../../galay-http/builder/http_builder.h"
#include "../../../galay-http/client/http_client.h"
#include "../../../galay-kernel/core/runtime.h"

#include <array>
#include <charconv>
#include <map>
#include <thread>

namespace galay::mcp::v2 {

namespace {

struct HttpRequestLease {
    explicit HttpRequestLease(bool& active) noexcept : flag(active) { flag = true; }
    ~HttpRequestLease() { flag = false; }
    HttpRequestLease(const HttpRequestLease&) = delete;
    HttpRequestLease& operator=(const HttpRequestLease&) = delete;
    bool& flag;
};

struct StdioRequestLease {
    std::atomic_flag* flag = nullptr;

    explicit StdioRequestLease(std::atomic_flag* value) noexcept : flag(value) {}

    ~StdioRequestLease()
    {
        if (flag != nullptr) flag->clear(std::memory_order_release);
    }

    StdioRequestLease(const StdioRequestLease&) = delete;
    StdioRequestLease& operator=(const StdioRequestLease&) = delete;
};

template <typename T>
std::expected<std::vector<T>, McpError> parse_items(std::string_view result, const char* key) {
    auto values = json::deserialize_member<std::vector<json::Json>>(result, key);
    if (!values) return std::unexpected(McpError::invalid_response(values.error()));
    std::vector<T> items;
    items.reserve(values->size());
    for (const auto& value : *values) {
        auto item = T::decode(value);
        if (!item) return std::unexpected(item.error());
        items.push_back(std::move(*item));
    }
    return items;
}

std::expected<std::string, McpError> first_text(std::string_view result) {
    auto values = json::deserialize_member<std::vector<TextResource>>(result, "contents");
    if (!values) return std::unexpected(McpError::invalid_response(values.error()));
    if (values->empty()) return std::string{};
    return std::move(values->front().text);
}

std::expected<std::string, McpError> extract_rpc_result(const ParsedResponse& parsed, const RequestId& expected_id) {
    if (parsed.response.hasError) {
        if (!parsed.response.hasNullId && parsed.response.id != expected_id) {
            return std::unexpected(McpError::invalid_response("mismatched response id"));
        }
        auto error = json::decode<JsonRpcError>(parsed.response.error);
        if (!error) return std::unexpected(McpError::invalid_response(error.error()));
        return std::unexpected(McpError::from_json_rpc_error(
            error->code,
            error->message,
            error->data.value_or(std::string{})));
    }
    if (parsed.response.hasNullId || parsed.response.id != expected_id) {
        return std::unexpected(McpError::invalid_response("mismatched response id"));
    }
    auto result = json::serialize(parsed.response.result);
    if (!result) return std::unexpected(McpError::invalid_response(result.error()));
    return std::move(*result);
}

std::expected<std::string, McpError> parse_rpc_result(std::string_view body, const RequestId& expected_id) {
    auto parsed = parse_response(body);
    if (!parsed) return std::unexpected(parsed.error());
    return extract_rpc_result(*parsed, expected_id);
}

std::expected<SubscriptionFilter, McpError> parse_acknowledged_doc(
    const json::Json& doc,
    const RequestId& request_id)
{
    if (!doc.is_object()) {
        return std::unexpected(McpError::invalid_response("subscription acknowledgement must be an object"));
    }
    auto version = doc.at("jsonrpc").as_string();
    auto method = doc.at("method").as_string();
    if (!version || *version != JSONRPC_VERSION ||
        !method || *method != NotificationMethods::SUBSCRIPTIONS_ACKNOWLEDGED) {
        return std::unexpected(McpError::invalid_response("subscription acknowledgement is not first"));
    }
    auto params_node = doc.slice("params");
    if (!params_node.valid()) {
        return std::unexpected(McpError::invalid_response("subscription acknowledgement missing params"));
    }
    auto params = json::decode<SubscriptionParams>(params_node);
    if (!params) return std::unexpected(McpError::invalid_response(params.error()));
    if (params->meta.id != request_id || !params->notifications) {
        return std::unexpected(McpError::invalid_response("invalid subscription acknowledgement"));
    }
    return std::move(*params->notifications);
}

std::expected<bool, McpError> validate_subscription_message_doc(
    const json::Json& doc,
    const RequestId& request_id)
{
    if (!doc.is_object()) {
        return std::unexpected(McpError::invalid_response("subscription message must be an object"));
    }
    auto method_node = doc.at("method");
    if (method_node.valid()) {
        auto version = doc.at("jsonrpc").as_string();
        auto method = method_node.as_string();
        if (!version || *version != JSONRPC_VERSION || !method || doc.at("id").valid()) {
            return std::unexpected(McpError::invalid_response("invalid subscription notification envelope"));
        }
        if (*method != NotificationMethods::TOOLS_LIST_CHANGED &&
            *method != NotificationMethods::RESOURCES_LIST_CHANGED &&
            *method != NotificationMethods::RESOURCES_UPDATED &&
            *method != NotificationMethods::PROMPTS_LIST_CHANGED) {
            return std::unexpected(McpError::invalid_response("unknown subscription notification"));
        }
        auto params_node = doc.slice("params");
        if (!params_node.valid()) {
            return std::unexpected(McpError::invalid_response("missing subscription params"));
        }
        auto params = json::decode<SubscriptionParams>(params_node);
        if (!params) return std::unexpected(McpError::invalid_response(params.error()));
        if (params->meta.id != request_id) {
            return std::unexpected(McpError::invalid_response("mismatched subscription notification id"));
        }
        return true;
    }
    auto parsed = parse_response_doc(doc);
    if (!parsed || !parsed->response.hasResult || parsed->response.hasNullId ||
        parsed->response.id != request_id) {
        return std::unexpected(McpError::invalid_response("invalid subscription completion"));
    }
    auto type = json::decode_member<std::string>(parsed->response.result, "resultType");
    if (!type || *type != "complete") {
        return std::unexpected(McpError::invalid_response("unexpected subscription result"));
    }
    return false;
}

bool has_sse_content_type(http::HttpResponseHeader& header)
{
    auto value = header.header_pairs().get_value("Content-Type");
    if (value.empty()) value = header.header_pairs().get_value("content-type");
    constexpr std::string_view expected = "text/event-stream";
    if (value.size() < expected.size()) return false;
    for (std::size_t i = 0; i < expected.size(); ++i) {
        const char actual = value[i];
        if (actual != expected[i] && actual != expected[i] - ('a' - 'A')) return false;
    }
    return value.size() == expected.size() || value[expected.size()] == ';' ||
           value[expected.size()] == ' ' || value[expected.size()] == '\t';
}

bool is_https_scheme_prefix(std::string_view url) noexcept
{
    if (url.size() < 8) return false;
    constexpr std::string_view kPrefix = "https://";
    for (std::size_t i = 0; i < kPrefix.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(url[i]);
        if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c + ('a' - 'A'));
        if (c != static_cast<unsigned char>(kPrefix[i])) return false;
    }
    return true;
}

template <typename ClientT, typename SessionT>
kernel::Task<void> send_and_consume_sse_stream(
    ClientT& listen_client,
    const std::string& auth_header,
    const RequestMeta& req_meta,
    const RequestId& request_id,
    const SubscriptionFilter& filter,
    std::size_t max_sse_event_bytes,
    McpHttpClient::SubscriptionCallback& callback,
    std::expected<SubscriptionFilter, McpError>& result)
{
    std::unique_ptr<SessionT> http_session;
    bool check_close_error = false;
    do {
        auto session = listen_client.get_session(64 * 1024);
        if (!session) {
            result = std::unexpected(McpError::connection_error(session.error().message()));
            break;
        }
        http_session = std::move(session.value());

        auto fields = json::serialize(
            std::map<std::string, SubscriptionFilter>{{"notifications", filter}});
        if (!fields) {
            result = std::unexpected(McpError::invalid_params(fields.error()));
            break;
        }
        auto params = make_request_params(req_meta, *fields);
        if (!params) {
            result = std::unexpected(params.error());
            break;
        }
        JsonRpcRequest request{};
        request.id = request_id;
        request.method = Methods::SUBSCRIPTIONS_LISTEN;
        request.params = std::move(params.value());

        auto encoded_request = request.encode();
        if (!encoded_request) {
            result = std::unexpected(encoded_request.error());
            break;
        }
        std::string request_body = std::move(*encoded_request);

        http::HttpRequest http_request;
        http::HttpRequestHeader http_header;
        http_header.method() = http::HttpMethod::POST;
        http_header.uri() = listen_client.url().path;
        http_header.version() = http::HttpVersion::HttpVersion_1_1;
        bool hdr_ok =
            http_header.header_pairs().add_header_pair("Host", listen_client.url().host_header_value()) == http::kNoError &&
            http_header.header_pairs().add_header_pair("Accept", "application/json, text/event-stream") == http::kNoError &&
            http_header.header_pairs().add_header_pair("Content-Type", "application/json") == http::kNoError &&
            http_header.header_pairs().add_header_pair("Connection", "close") == http::kNoError &&
            http_header.header_pairs().add_header_pair("MCP-Protocol-Version", MCP_VERSION) == http::kNoError &&
            http_header.header_pairs().add_header_pair("Mcp-Method", Methods::SUBSCRIPTIONS_LISTEN) == http::kNoError &&
            http_header.header_pairs().add_header_pair("Content-Length", std::to_string(request_body.size())) == http::kNoError;
        if (hdr_ok && !auth_header.empty()) {
            hdr_ok = http_header.header_pairs().add_header_pair("Authorization", auth_header) == http::kNoError;
        }
        if (!hdr_ok) {
            result = std::unexpected(McpError::invalid_params("invalid HTTP header value"));
            break;
        }
        http_request.set_header(std::move(http_header));
        http_request.set_body_str(std::move(request_body));

        auto writer = http_session->get_writer();
        auto sent = co_await writer.send_request(http_request);
        if (!sent || !sent.value()) {
            result = std::unexpected(McpError::connection_error(
                sent ? "failed to send subscription request" : sent.error().message()));
            break;
        }
        http::HttpResponseHeader response_header;
        auto header_result = co_await http_session->get_response_header(response_header);
        if (!header_result || !header_result.value() ||
            response_header.code() != http::HttpStatusCode::OK_200 ||
            !has_sse_content_type(response_header)) {
            result = std::unexpected(McpError::invalid_response("invalid subscription SSE response"));
            break;
        }

        const bool is_chunked = response_header.is_chunked();
        std::optional<std::size_t> remaining_content_length;
        if (!is_chunked) {
            auto cl_str = response_header.header_pairs().get_value("Content-Length");
            if (cl_str.empty()) {
                cl_str = response_header.header_pairs().get_value("content-length");
            }
            if (!cl_str.empty()) {
                std::size_t parsed_cl = 0;
                const auto [ptr, ec] = std::from_chars(
                    cl_str.data(), cl_str.data() + cl_str.size(), parsed_cl);
                if (ec != std::errc{} || ptr != cl_str.data() + cl_str.size()) {
                    result = std::unexpected(McpError::invalid_response("invalid SSE Content-Length"));
                    break;
                }
                remaining_content_length = parsed_cl;
            }
        }

        http::ChunkParser chunk_parser;
        std::string chunk;
        std::string sse_buffer;
        std::size_t read_offset = 0;
        std::size_t scan_offset = 0;
        bool acknowledged = false;
        bool completed = false;
        bool stream_failed = false;
        while (!completed && !stream_failed) {
            chunk.clear();
            bool is_last_chunk = false;
            if (is_chunked) {
                auto chunk_result = co_await http_session->get_next_chunk(chunk, chunk_parser);
                if (!chunk_result) {
                    result = std::unexpected(McpError::connection_closed(chunk_result.error().message()));
                    break;
                }
                is_last_chunk = chunk_result.value();
            } else {
                auto& rb = http_session->get_ring_buffer();
                if (rb.readable() > 0 &&
                    (!remaining_content_length.has_value() || *remaining_content_length > 0)) {
                    std::array<struct iovec, 2> iov{};
                    const std::size_t iov_cnt = rb.get_read_iovecs(iov);
                    std::size_t to_take = rb.readable();
                    if (remaining_content_length.has_value()) {
                        to_take = std::min(to_take, *remaining_content_length);
                    }
                    chunk.reserve(to_take);
                    std::size_t copied = 0;
                    for (std::size_t idx = 0; idx < iov_cnt && copied < to_take; ++idx) {
                        const std::size_t seg = std::min(iov[idx].iov_len, to_take - copied);
                        chunk.append(static_cast<const char*>(iov[idx].iov_base), seg);
                        copied += seg;
                    }
                    rb.consume(copied);
                    if (remaining_content_length.has_value()) {
                        *remaining_content_length -= copied;
                        is_last_chunk = (*remaining_content_length == 0);
                    }
                } else if (remaining_content_length.has_value() && *remaining_content_length == 0) {
                    is_last_chunk = true;
                } else {
                    char raw_buf[4096];
                    std::size_t max_read = sizeof(raw_buf);
                    if (remaining_content_length.has_value()) {
                        max_read = std::min(max_read, *remaining_content_length);
                    }
                    auto recv_res = co_await http_session->get_socket().recv(raw_buf, max_read);
                    if (!recv_res) {
                        bool is_eof = false;
                        using ErrT = std::remove_cvref_t<decltype(recv_res.error())>;
                        if constexpr (std::is_same_v<ErrT, kernel::IOError>) {
                            is_eof = kernel::IOError::contains(recv_res.error().code(), kernel::kDisconnectError);
                        }
#ifdef GALAY_SSL_FEATURE_ENABLED
                        else if constexpr (std::is_same_v<ErrT, galay::ssl::SslError>) {
                            is_eof = (recv_res.error().code() == galay::ssl::SslErrorCode::kPeerClosed);
                        }
#endif
                        if (!is_eof) {
                            result = std::unexpected(McpError::connection_closed(recv_res.error().message()));
                            break;
                        }
                        is_last_chunk = true;
                    } else if (*recv_res == 0) {
                        is_last_chunk = true;
                    } else {
                        chunk.assign(raw_buf, *recv_res);
                        if (remaining_content_length.has_value()) {
                            *remaining_content_length -= *recv_res;
                            is_last_chunk = (*remaining_content_length == 0);
                        }
                    }
                }
            }
            const std::size_t unread_before = sse_buffer.size() - read_offset;
            if (max_sse_event_bytes > 0 &&
                chunk.size() > max_sse_event_bytes - std::min(unread_before, max_sse_event_bytes)) {
                result = std::unexpected(McpError::payload_too_large("SSE event exceeds configured limit"));
                stream_failed = true;
                break;
            }
            sse_buffer.append(chunk);
            for (;;) {
                const std::size_t search_from = std::max(read_offset, scan_offset);
                std::size_t delimiter = sse_buffer.find("\n\n", search_from);
                std::size_t delimiter_size = 2;
                const std::size_t crlf = sse_buffer.find("\r\n\r\n", search_from);
                if (crlf != std::string::npos && (delimiter == std::string::npos || crlf < delimiter)) {
                    delimiter = crlf;
                    delimiter_size = 4;
                }
                if (delimiter == std::string::npos) {
                    const std::size_t unread_now = sse_buffer.size() - read_offset;
                    if (max_sse_event_bytes > 0 && unread_now > max_sse_event_bytes) {
                        result = std::unexpected(McpError::payload_too_large("SSE event exceeds configured limit"));
                        stream_failed = true;
                    }
                    scan_offset = sse_buffer.size() > read_offset + 3
                        ? (sse_buffer.size() - 3)
                        : read_offset;
                    break;
                }
                const std::size_t event_end = delimiter + delimiter_size;
                const std::string_view event_view(
                    sse_buffer.data() + read_offset, event_end - read_offset);
                auto event_data = extract_sse_event_data(event_view);
                read_offset = event_end;
                scan_offset = read_offset;
                if (!event_data) continue;
                if (max_sse_event_bytes > 0 && event_data->size() > max_sse_event_bytes) {
                    result = std::unexpected(McpError::payload_too_large("SSE event exceeds configured limit"));
                    stream_failed = true;
                    break;
                }
                auto parsed_doc = json::parse_borrowed(*event_data);
                if (!parsed_doc) {
                    result = std::unexpected(McpError::invalid_response(parsed_doc.error()));
                    stream_failed = true;
                    break;
                }
                if (!acknowledged) {
                    auto accepted = parse_acknowledged_doc(*parsed_doc, request_id);
                    if (!accepted) {
                        result = std::unexpected(accepted.error());
                        stream_failed = true;
                        break;
                    }
                    result = std::move(*accepted);
                    acknowledged = true;
                    continue;
                }
                auto message_state = validate_subscription_message_doc(*parsed_doc, request_id);
                if (!message_state) {
                    result = std::unexpected(message_state.error());
                    stream_failed = true;
                    break;
                }
                completed = !message_state.value();
                if (!completed && !callback(std::move(*event_data))) {
                    check_close_error = true;
                    completed = true;
                    break;
                }
                if (completed) break;
            }
            if (!completed && !stream_failed) {
                if (read_offset == sse_buffer.size()) {
                    sse_buffer.clear();
                    read_offset = 0;
                    scan_offset = 0;
                } else if (read_offset >= 4096 && read_offset >= sse_buffer.size() / 2) {
                    sse_buffer.erase(0, read_offset);
                    scan_offset = (scan_offset >= read_offset) ? (scan_offset - read_offset) : 0;
                    read_offset = 0;
                }
            }
            if (!completed && !stream_failed && is_last_chunk) {
                result = std::unexpected(McpError::connection_closed(
                    "subscription SSE stream ended before completion"));
                break;
            }
        }
    } while (false);

    http_session.reset();
    auto closed = co_await listen_client.close();
    if (!closed) {
        if (check_close_error) {
            result = std::unexpected(McpError::connection_error(
                std::string(closed.error().message())));
        } else {
            MCP_LOG_DEBUG("[v2_http_client]", "listen close task failed error={}",
                          closed.error().message());
        }
    } else if (!*closed &&
               closed->error().code() != kernel::kNotReady &&
               closed->error().code() != kernel::kClosed) {
        if (check_close_error) {
            result = std::unexpected(McpError::connection_error(
                std::string(closed->error().message())));
        } else {
            MCP_LOG_DEBUG("[v2_http_client]", "listen socket close failed error={}",
                          closed->error().message());
        }
    }
    co_return;
}

struct MetaOnlyRequestParams {
    RequestMeta meta;
};
constexpr auto reflect_fields(std::type_identity<MetaOnlyRequestParams>) {
    return std::make_tuple(json::make_field("_meta", &MetaOnlyRequestParams::meta));
}

struct ResourceRequestParams {
    RequestMeta meta;
    std::string uri;
};
constexpr auto reflect_fields(std::type_identity<ResourceRequestParams>) {
    return std::make_tuple(
        json::make_field("_meta", &ResourceRequestParams::meta),
        json::make_field("uri", &ResourceRequestParams::uri));
}

struct NamedRequestParams {
    RequestMeta meta;
    std::string name;
    json::Json arguments;
};
constexpr auto reflect_fields(std::type_identity<NamedRequestParams>) {
    return std::make_tuple(
        json::make_field("_meta", &NamedRequestParams::meta),
        json::make_field("name", &NamedRequestParams::name),
        json::make_field("arguments", &NamedRequestParams::arguments));
}

template <typename ParamsT>
struct OutboundRpcEnvelope {
    std::string jsonrpc{JSONRPC_VERSION};
    RequestId id;
    std::string method;
    ParamsT params;
};
template <typename ParamsT>
constexpr auto reflect_fields(std::type_identity<OutboundRpcEnvelope<ParamsT>>) {
    return std::make_tuple(
        json::make_field("jsonrpc", &OutboundRpcEnvelope<ParamsT>::jsonrpc),
        json::make_field("id", &OutboundRpcEnvelope<ParamsT>::id),
        json::make_field("method", &OutboundRpcEnvelope<ParamsT>::method),
        json::make_field("params", &OutboundRpcEnvelope<ParamsT>::params));
}

template <typename ClientT, typename SessionT>
kernel::Task<void> post_json_rpc_http(
    ClientT& client,
    std::unique_ptr<SessionT>& session_slot,
    const std::string& path,
    const std::string& body,
    const std::map<std::string, std::string>& headers,
    const RequestId& expected_id,
    std::expected<std::string, McpError>& result)
{
    if (!session_slot) {
        auto session = client.get_session();
        if (!session) {
            result = std::unexpected(McpError::connection_error(session.error().message()));
            co_return;
        }
        session_slot = std::move(session.value());
    }
    auto response = session_slot->post(path, body, "application/json", headers);
    while (true) {
        auto received = co_await response;
        if (!received) {
            session_slot.reset();
            if (auto old_socket = client.release_socket()) {
                auto closed = co_await old_socket->close();
                if (!closed &&
                    closed.error().code() != kernel::kNotReady &&
                    closed.error().code() != kernel::kClosed) {
                    MCP_LOG_DEBUG("[v2_http_client]", "socket close failed error={}",
                                  closed.error().message());
                }
            }
            result = std::unexpected(McpError::connection_error(std::string(received.error().message())));
            co_return;
        }
        if (!received.value()) continue;
        auto value = std::move(received.value().value());
        if (value.header().is_connection_close() || !value.header().is_keep_alive()) {
            session_slot.reset();
            if (auto old_socket = client.release_socket()) {
                auto closed = co_await old_socket->close();
                if (!closed &&
                    closed.error().code() != kernel::kNotReady &&
                    closed.error().code() != kernel::kClosed) {
                    MCP_LOG_DEBUG("[v2_http_client]", "socket close failed error={}",
                                  closed.error().message());
                }
            }
        }
        if (value.header().code() != http::HttpStatusCode::OK_200) {
            auto rpc_error = parse_rpc_result(value.get_body_str(), expected_id);
            if (!rpc_error) {
                result = std::unexpected(rpc_error.error());
            } else {
                result = std::unexpected(McpError::connection_error(
                    "HTTP error: " + std::to_string(static_cast<int>(value.header().code()))));
            }
            co_return;
        }
        result = parse_rpc_result(value.get_body_str(), expected_id);
        co_return;
    }
}

} // namespace

McpStdioClient::McpStdioClient(std::istream& input,
                               std::ostream& output,
                               ClientConfig config)
    : m_input(&input), m_output(&output), m_config(std::move(config))
{
}

RequestMeta McpStdioClient::meta() const
{
    RequestMeta value;
    value.clientCapabilities = m_config.clientCapabilities;
    value.clientInfo = Implementation{.name = m_config.clientName, .version = m_config.clientVersion};
    return value;
}

std::int64_t McpStdioClient::next_id() noexcept
{
    return m_nextId.fetch_add(1, std::memory_order_relaxed) + 1;
}

std::expected<void, McpError> McpStdioClient::write(std::string_view message)
{
    if (m_input == nullptr || m_output == nullptr) {
        return std::unexpected(McpError::invalid_params("stdio stream is null"));
    }
    (*m_output) << message << '\n' << std::flush;
    if (!*m_output) return std::unexpected(McpError::write_error("stdio write failed"));
    return {};
}

std::expected<std::string, McpError> McpStdioClient::read()
{
    if (m_input == nullptr) {
        return std::unexpected(McpError::connection_closed("stdio input closed"));
    }
    return read_bounded_stdio_line(*m_input, m_config.maxStdioLineBytes);
}

std::expected<std::string, McpError> McpStdioClient::request(std::string_view method,
                                                            std::string fields)
{
    if (m_requestActive.test_and_set(std::memory_order_acquire)) {
        return std::unexpected(McpError::overload("stdio client request already active"));
    }
    StdioRequestLease lease{&m_requestActive};
    const RequestId id = next_id();
    auto params = make_request_params(meta(), fields);
    if (!params) return std::unexpected(params.error());
    JsonRpcRequest request{};
    request.id = id;
    request.method = std::string(method);
    request.params = std::move(params.value());
    auto encoded = request.encode();
    if (!encoded) return std::unexpected(encoded.error());
    auto write_result = write(*encoded);
    if (!write_result) return std::unexpected(write_result.error());
    while (true) {
        auto line = read();
        if (!line) return std::unexpected(line.error());
        if (auto doc = json::parse_borrowed(*line);
            doc && doc->is_object() && doc->at("method").valid() && !doc->at("id").valid()) {
            continue;
        }
        auto response = parse_response(*line);
        if (!response) return std::unexpected(response.error());
        if (response->response.hasError) {
            if (response->response.hasNullId || response->response.id == id) {
                return extract_rpc_result(*response, id);
            }
            continue;
        }
        if (response->response.hasNullId || response->response.id != id) continue;
        return extract_rpc_result(*response, id);
    }
}

std::expected<DiscoverResult, McpError> McpStdioClient::discover()
{
    auto value = request(Methods::SERVER_DISCOVER);
    if (!value) return std::unexpected(value.error());
    auto result = json::deserialize<DiscoverResult>(*value);
    if (!result) return std::unexpected(McpError::invalid_response(result.error()));
    return std::move(*result);
}

std::expected<std::vector<Tool>, McpError> McpStdioClient::list_tools()
{
    auto value = request(Methods::TOOLS_LIST);
    if (!value) return std::unexpected(value.error());
    return parse_items<Tool>(value.value(), "tools");
}

std::expected<std::string, McpError> McpStdioClient::call_tool(std::string name, std::string arguments)
{
    auto finished = json::serialize(
        PromptParams{name, arguments.empty() ? std::string("{}") : arguments});
    if (!finished) {
        return std::unexpected(McpError::invalid_message(
            "failed to encode JSON: " + finished.error()));
    }
    return request(Methods::TOOLS_CALL, std::move(*finished));
}

std::expected<std::vector<Resource>, McpError> McpStdioClient::list_resources()
{
    auto value = request(Methods::RESOURCES_LIST);
    if (!value) return std::unexpected(value.error());
    return parse_items<Resource>(value.value(), "resources");
}

std::expected<std::string, McpError> McpStdioClient::read_resource(std::string uri)
{
    auto finished = json::serialize(ResourceParams{uri});
    if (!finished) {
        return std::unexpected(McpError::invalid_message(
            "failed to encode JSON: " + finished.error()));
    }
    auto value = request(Methods::RESOURCES_READ, std::move(*finished));
    if (!value) return std::unexpected(value.error());
    return first_text(value.value());
}

std::expected<std::vector<Prompt>, McpError> McpStdioClient::list_prompts()
{
    auto value = request(Methods::PROMPTS_LIST);
    if (!value) return std::unexpected(value.error());
    return parse_items<Prompt>(value.value(), "prompts");
}

std::expected<std::string, McpError> McpStdioClient::get_prompt(std::string name, std::string arguments)
{
    auto finished = json::serialize(
        PromptParams{name, arguments.empty() ? std::string("{}") : arguments});
    if (!finished) {
        return std::unexpected(McpError::invalid_message(
            "failed to encode JSON: " + finished.error()));
    }
    return request(Methods::PROMPTS_GET, std::move(*finished));
}

struct McpHttpClient::Transport {
    explicit Transport(bool tcp_no_delay)
        : client(http::HttpClientBuilder().tcp_no_delay(tcp_no_delay).build())
    {
    }

    http::HttpClient client;
    std::unique_ptr<http::HttpSession> session;
#ifdef GALAY_SSL_FEATURE_ENABLED
    std::unique_ptr<http::HttpsClient> https_client;
    std::unique_ptr<http::HttpsSession> https_session;
#endif
};

McpHttpClient::~McpHttpClient() = default;

McpHttpClient::McpHttpClient(kernel::Runtime& runtime,
                             std::string url,
                             ClientConfig config)
    : McpHttpClient(runtime.get_io_scheduler(0), std::move(url), std::move(config))
{
}

McpHttpClient::McpHttpClient(kernel::Scheduler* owner,
                             std::string url,
                             ClientConfig config)
    : m_transport(std::make_unique<Transport>(config.tcpNoDelay))
    , m_config(std::move(config))
    , m_url(std::move(url))
    , m_owner(owner)
    , m_isSecure(is_https_scheme_prefix(m_url))
{
#ifdef GALAY_SSL_FEATURE_ENABLED
    if (m_isSecure) {
        m_transport->https_client = std::make_unique<http::HttpsClient>(
            http::HttpsClientBuilder()
                .ca_path(m_config.caPath)
                .verify_peer(m_config.verifyPeer)
                .tcp_no_delay(m_config.tcpNoDelay)
                .build_config());
    }
#endif
}

bool McpHttpClient::on_owner() const noexcept
{
    return m_owner != nullptr && m_owner->thread_id() == std::this_thread::get_id();
}

std::string McpHttpClient::effective_authorization() const
{
    if (!m_config.authorization.empty()) {
        return m_config.authorization;
    }
    if (!m_config.bearerToken.empty()) {
        return "Bearer " + m_config.bearerToken;
    }
    return {};
}

#ifdef GALAY_SSL_FEATURE_ENABLED
McpHttpClient::ConnectAwaitable McpHttpClient::connect_https()
{
    if (!m_transport->https_client) {
        co_return std::unexpected(kernel::IOError{kernel::kParamInvalid, 0});
    }
    auto tcp_connected = co_await m_transport->https_client->connect(m_url);
    if (!tcp_connected) {
        co_return std::unexpected(kernel::IOError{kernel::kConnectFailed, 0});
    }
    if (!*tcp_connected) {
        co_return std::unexpected(tcp_connected->error());
    }
    auto hs = co_await m_transport->https_client->handshake();
    if (!hs || !*hs) {
        (void)co_await m_transport->https_client->close();
        (void)m_transport->https_client->release_socket();
        co_return std::unexpected(kernel::IOError{kernel::kConnectFailed, 0});
    }
    co_return std::expected<void, kernel::IOError>{};
}
#endif

std::expected<McpHttpClient::ConnectAwaitable, McpError> McpHttpClient::connect()
{
    if (!on_owner()) return std::unexpected(McpError::invalid_params("HTTP client requires its owner scheduler"));
    if (m_requestActive) return std::unexpected(McpError::overload("HTTP request already active"));
    m_transport->session.reset();
#ifdef GALAY_SSL_FEATURE_ENABLED
    m_transport->https_session.reset();
#endif
    m_tool_annotations.clear();
    if (m_isSecure) {
#ifdef GALAY_SSL_FEATURE_ENABLED
        return connect_https();
#else
        return std::unexpected(McpError::invalid_params("HTTPS requires GALAY_SSL_FEATURE_ENABLED"));
#endif
    }
    return m_transport->client.connect(m_url);
}

std::expected<McpHttpClient::CloseAwaitable, McpError> McpHttpClient::close()
{
    if (!on_owner()) return std::unexpected(McpError::invalid_params("HTTP client requires its owner scheduler"));
    if (m_requestActive) return std::unexpected(McpError::overload("HTTP request already active"));
    m_transport->session.reset();
    m_tool_annotations.clear();
    if (m_isSecure) {
#ifdef GALAY_SSL_FEATURE_ENABLED
        m_transport->https_session.reset();
        if (!m_transport->https_client) {
            return m_transport->client.close();
        }
        return m_transport->https_client->close();
#else
        return std::unexpected(McpError::invalid_params("HTTPS requires GALAY_SSL_FEATURE_ENABLED"));
#endif
    }
    return m_transport->client.close();
}

RequestMeta McpHttpClient::meta() const
{
    RequestMeta value;
    value.clientCapabilities = m_config.clientCapabilities;
    value.clientInfo = Implementation{.name = m_config.clientName, .version = m_config.clientVersion};
    return value;
}

std::int64_t McpHttpClient::next_id() noexcept
{
    return ++m_nextId;
}

kernel::Task<void> McpHttpClient::request(std::string method,
                                          std::optional<std::string> target_name,
                                          std::optional<std::string> raw_arguments,
                                          std::expected<std::string, McpError>& result)
{
    if (!on_owner()) {
        result = std::unexpected(McpError::invalid_params("HTTP client requires its owner scheduler"));
        co_return;
    }
    if (m_requestActive) {
        result = std::unexpected(McpError::overload("HTTP request already active"));
        co_return;
    }
    HttpRequestLease lease{m_requestActive};

    if (m_isSecure) {
#ifndef GALAY_SSL_FEATURE_ENABLED
        result = std::unexpected(McpError::invalid_params("HTTPS requires GALAY_SSL_FEATURE_ENABLED"));
        co_return;
#endif
    }

    if (target_name.has_value() && target_name->empty()) {
        result = std::unexpected(McpError::invalid_params("empty name/uri"));
        co_return;
    }

    bool needs_connect = false;
    if (m_isSecure) {
#ifdef GALAY_SSL_FEATURE_ENABLED
        auto socket = m_transport->https_client ? m_transport->https_client->socket()
            : std::expected<std::reference_wrapper<galay::ssl::SslSocket>, http::HttpError>(
                  std::unexpected(http::HttpError{http::kTcpConnectError, "Client not connected"}));
        needs_connect = !socket || socket->get().handle() == GHandle::invalid() ||
                        !m_transport->https_client->is_handshake_completed();
#endif
    } else {
        auto socket = m_transport->client.socket();
        needs_connect = !socket || socket->get().handle() == GHandle::invalid();
    }

    json::Json parsed_arguments;
    if (raw_arguments.has_value()) {
        const std::string_view args_sv =
            raw_arguments->empty() ? std::string_view("{}") : std::string_view(*raw_arguments);
        if (args_sv == "{}") {
            parsed_arguments = json::empty_object();
        } else {
            auto parsed = needs_connect ? json::parse(args_sv) : json::parse_borrowed(args_sv);
            if (!parsed) {
                result = std::unexpected(McpError::invalid_message(
                    "failed to encode JSON: " + parsed.error()));
                co_return;
            }
            parsed_arguments = std::move(*parsed);
        }
    }

    if (needs_connect) {
        if (m_isSecure) {
#ifdef GALAY_SSL_FEATURE_ENABLED
            m_transport->https_session.reset();
            auto connected = co_await connect_https();
            if (!connected) {
                result = std::unexpected(McpError::connection_error(std::string(connected.error().message())));
                co_return;
            }
            if (!*connected) {
                result = std::unexpected(McpError::connection_error(std::string(connected->error().message())));
                co_return;
            }
#endif
        } else {
            m_transport->session.reset();
            auto connected = co_await m_transport->client.connect(m_url);
            if (!connected) {
                result = std::unexpected(McpError::connection_error(std::string(connected.error().message())));
                co_return;
            }
            if (!*connected) {
                result = std::unexpected(McpError::connection_error(std::string(connected->error().message())));
                co_return;
            }
        }
    }

    const http::HttpUrl& active_url = [&]() -> const http::HttpUrl& {
#ifdef GALAY_SSL_FEATURE_ENABLED
        if (m_isSecure && m_transport->https_client) {
            return m_transport->https_client->url();
        }
#endif
        return m_transport->client.url();
    }();

    std::map<std::string, std::string> headers{
        {"Host", active_url.host_header_value()},
        {"Accept", "application/json, text/event-stream"},
        {"MCP-Protocol-Version", MCP_VERSION},
        {"Mcp-Method", method}};

    const std::string auth = effective_authorization();
    if (!auth.empty()) {
        headers.emplace("Authorization", auth);
    }

    const RequestId id = next_id();
    std::string body;
    if (!target_name.has_value()) {
        auto encoded_body = json::serialize(
            OutboundRpcEnvelope<MetaOnlyRequestParams>{
                JSONRPC_VERSION, id, method, MetaOnlyRequestParams{meta()}});
        if (!encoded_body) {
            result = std::unexpected(McpError::invalid_params(encoded_body.error()));
            co_return;
        }
        body = std::move(*encoded_body);
    } else {
        headers.emplace("Mcp-Name", encode_header_value(*target_name));
        if (!raw_arguments.has_value()) {
            auto encoded_body = json::serialize(
                OutboundRpcEnvelope<ResourceRequestParams>{
                    JSONRPC_VERSION,
                    id,
                    method,
                    ResourceRequestParams{meta(), std::move(*target_name)}});
            if (!encoded_body) {
                result = std::unexpected(McpError::invalid_message(
                    "failed to encode JSON: " + encoded_body.error()));
                co_return;
            }
            body = std::move(*encoded_body);
        } else {
            if (method == Methods::TOOLS_CALL) {
                auto it = m_tool_annotations.find(*target_name);
                if (it != m_tool_annotations.end() && !it->second.empty()) {
                    if (!parsed_arguments.is_object()) {
                        result = std::unexpected(McpError::invalid_params(
                            "tool arguments must be a JSON object"));
                        co_return;
                    }
                    for (const auto& annotation : it->second) {
                        auto value = argument_header_value(parsed_arguments, annotation);
                        if (!value) {
                            result = std::unexpected(value.error());
                            co_return;
                        }
                        if (*value) {
                            headers.emplace("Mcp-Param-" + annotation.name,
                                            encode_header_value(**value));
                        }
                    }
                }
            }
            auto encoded_body = json::serialize(
                OutboundRpcEnvelope<NamedRequestParams>{
                    JSONRPC_VERSION,
                    id,
                    method,
                    NamedRequestParams{meta(), std::move(*target_name), std::move(parsed_arguments)}});
            if (!encoded_body) {
                result = std::unexpected(McpError::invalid_message(
                    "failed to encode JSON: " + encoded_body.error()));
                co_return;
            }
            body = std::move(*encoded_body);
        }
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    if (m_isSecure) {
        auto post_status = co_await post_json_rpc_http<http::HttpsClient, http::HttpsSession>(
            *m_transport->https_client, m_transport->https_session, active_url.path, body, headers, id, result);
        if (!post_status) {
            result = std::unexpected(McpError::internal_error(std::string(post_status.error().message())));
        }
        co_return;
    }
#endif
    auto post_status = co_await post_json_rpc_http<http::HttpClient, http::HttpSession>(
        m_transport->client, m_transport->session, active_url.path, body, headers, id, result);
    if (!post_status) {
        result = std::unexpected(McpError::internal_error(std::string(post_status.error().message())));
    }
}

kernel::Task<void> McpHttpClient::discover(std::expected<DiscoverResult, McpError>& result)
{
    std::expected<std::string, McpError> value;
    auto req_status = co_await request(Methods::SERVER_DISCOVER, std::nullopt, std::nullopt, value);
    if (!req_status) {
        result = std::unexpected(McpError::internal_error(std::string(req_status.error().message())));
        co_return;
    }
    if (!value) { result = std::unexpected(value.error()); co_return; }
    result = json::deserialize<DiscoverResult>(*value)
        .transform_error([](const std::string& message) { return McpError::invalid_response(message); });
}

kernel::Task<void> McpHttpClient::list_tools(std::expected<std::vector<Tool>, McpError>& result)
{
    std::expected<std::string, McpError> value;
    auto req_status = co_await request(Methods::TOOLS_LIST, std::nullopt, std::nullopt, value);
    if (!req_status) {
        result = std::unexpected(McpError::internal_error(std::string(req_status.error().message())));
        co_return;
    }
    if (!value) { result = std::unexpected(value.error()); co_return; }
    auto parsed = parse_items<Tool>(value.value(), "tools");
    if (!parsed) { result = std::unexpected(parsed.error()); co_return; }
    std::vector<Tool> valid;
    m_tool_annotations.clear();
    m_tool_annotations.reserve(parsed->size());
    for (auto& tool : parsed.value()) {
        auto annotations = tool_header_annotations(tool);
        if (!annotations) continue;
        if (!annotations->empty()) {
            m_tool_annotations.insert_or_assign(tool.name, std::move(*annotations));
        }
        valid.push_back(std::move(tool));
    }
    result = std::move(valid);
}

kernel::Task<void> McpHttpClient::call_tool(std::string name, std::string arguments,
                                           std::expected<std::string, McpError>& result)
{
    auto req_status = co_await request(
        Methods::TOOLS_CALL,
        std::move(name),
        arguments.empty() ? std::string("{}") : std::move(arguments),
        result);
    if (!req_status) {
        result = std::unexpected(McpError::internal_error(std::string(req_status.error().message())));
        co_return;
    }
}

kernel::Task<void> McpHttpClient::list_resources(std::expected<std::vector<Resource>, McpError>& result)
{
    std::expected<std::string, McpError> value;
    auto req_status = co_await request(Methods::RESOURCES_LIST, std::nullopt, std::nullopt, value);
    if (!req_status) {
        result = std::unexpected(McpError::internal_error(std::string(req_status.error().message())));
        co_return;
    }
    if (!value) { result = std::unexpected(value.error()); co_return; }
    result = parse_items<Resource>(value.value(), "resources");
}

kernel::Task<void> McpHttpClient::read_resource(std::string uri,
                                               std::expected<std::string, McpError>& result)
{
    std::expected<std::string, McpError> value;
    auto req_status = co_await request(
        Methods::RESOURCES_READ, std::move(uri), std::nullopt, value);
    if (!req_status) {
        result = std::unexpected(McpError::internal_error(std::string(req_status.error().message())));
        co_return;
    }
    if (!value) { result = std::unexpected(value.error()); co_return; }
    result = first_text(value.value());
}

kernel::Task<void> McpHttpClient::list_prompts(std::expected<std::vector<Prompt>, McpError>& result)
{
    std::expected<std::string, McpError> value;
    auto req_status = co_await request(Methods::PROMPTS_LIST, std::nullopt, std::nullopt, value);
    if (!req_status) {
        result = std::unexpected(McpError::internal_error(std::string(req_status.error().message())));
        co_return;
    }
    if (!value) { result = std::unexpected(value.error()); co_return; }
    result = parse_items<Prompt>(value.value(), "prompts");
}

kernel::Task<void> McpHttpClient::get_prompt(std::string name, std::string arguments,
                                            std::expected<std::string, McpError>& result)
{
    auto req_status = co_await request(
        Methods::PROMPTS_GET,
        std::move(name),
        arguments.empty() ? std::string("{}") : std::move(arguments),
        result);
    if (!req_status) {
        result = std::unexpected(McpError::internal_error(std::string(req_status.error().message())));
        co_return;
    }
}

kernel::Task<void> McpHttpClient::listen(
    SubscriptionFilter filter,
    SubscriptionCallback callback,
    std::expected<SubscriptionFilter, McpError>& result)
{
    if (!on_owner()) {
        result = std::unexpected(McpError::invalid_params("HTTP client requires its owner scheduler"));
        co_return;
    }
    if (!callback) {
        result = std::unexpected(McpError::invalid_params("subscription callback is empty"));
        co_return;
    }

    const RequestId request_id = next_id();
    const RequestMeta req_meta = meta();
    const std::string auth_header = effective_authorization();

    if (m_isSecure) {
#ifndef GALAY_SSL_FEATURE_ENABLED
        result = std::unexpected(McpError::invalid_params("HTTPS requires GALAY_SSL_FEATURE_ENABLED"));
        co_return;
#else
        http::HttpsClient listen_client{
            http::HttpsClientBuilder()
                .ca_path(m_config.caPath)
                .verify_peer(m_config.verifyPeer)
                .tcp_no_delay(m_config.tcpNoDelay)
                .build_config()};
        auto connected = co_await listen_client.connect(m_url);
        if (!connected) {
            result = std::unexpected(McpError::connection_error(
                std::string(connected.error().message())));
            co_return;
        }
        if (!*connected) {
            result = std::unexpected(McpError::connection_error(
                std::string(connected->error().message())));
            co_return;
        }
        auto hs = co_await listen_client.handshake();
        if (!hs) {
            (void)co_await listen_client.close();
            result = std::unexpected(McpError::connection_error(
                std::string(hs.error().message())));
            co_return;
        }
        if (!*hs) {
            (void)co_await listen_client.close();
            result = std::unexpected(McpError::connection_error(hs->error().message()));
            co_return;
        }
        auto sub_status = co_await send_and_consume_sse_stream<http::HttpsClient, http::HttpsSession>(
            listen_client,
            auth_header,
            req_meta,
            request_id,
            filter,
            m_config.maxSseEventBytes,
            callback,
            result);
        if (!sub_status && result) {
            result = std::unexpected(McpError::internal_error(std::string(sub_status.error().message())));
        }
        co_return;
#endif
    }

    http::HttpClient listen_client{
        http::HttpClientBuilder().tcp_no_delay(m_config.tcpNoDelay).build()};
    auto connected = co_await listen_client.connect(m_url);
    if (!connected) {
        result = std::unexpected(McpError::connection_error(
            std::string(connected.error().message())));
        co_return;
    }
    if (!*connected) {
        result = std::unexpected(McpError::connection_error(
            std::string(connected->error().message())));
        co_return;
    }
    auto sub_status = co_await send_and_consume_sse_stream<http::HttpClient, http::HttpSession>(
        listen_client,
        auth_header,
        req_meta,
        request_id,
        filter,
        m_config.maxSseEventBytes,
        callback,
        result);
    if (!sub_status && result) {
        result = std::unexpected(McpError::internal_error(std::string(sub_status.error().message())));
    }
    co_return;
}

} // namespace galay::mcp::v2
