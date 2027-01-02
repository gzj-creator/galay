/**
 * @file h2_client.h
 * @brief HTTP/2 客户端，支持多路复用流和 HPACK 头部压缩
 * @author galay-http
 * @version 1.0.0
 *
 * @details 提供 H2Client 模板类，支持 HTTP/2 协议的客户端功能，
 *          包括 SETTINGS 握手、流管理和请求发送。
 */

#ifndef GALAY_H2_CLIENT_H
#define GALAY_H2_CLIENT_H

#include "../kernel/http2_conn.h"
#include "../kernel/http2_stream.h"
#include "../kernel/stream_manager.h"
#include "../details/h2_client_awaitable.h"
#include "../../galay-http/common/http_log.h"
#include "../protoc/http2_base.h"
#include "../protoc/http2_frame.h"
#include "../../galay-kernel/async/async_dns.h"
#include "../../galay-kernel/core/awaitable.h"
#include "../../galay-kernel/core/task.h"
#include "../../galay-kernel/core/timeout.hpp"
#ifdef GALAY_SSL_FEATURE_ENABLED
#include "../../galay-ssl/async/ssl_await.h"
#include "../../galay-ssl/async/ssl_socket.h"
#include "../../galay-ssl/ssl/ssl_context.h"
#endif
#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <memory>
#include <optional>
#include <vector>

namespace galay::http2
{

#ifdef GALAY_SSL_FEATURE_ENABLED
using namespace galay::kernel;
using ::galay::utils::RingBuffer;

struct H2ClientConfig : Http2ClientConfigBase
{
    bool verify_peer = true;
    std::string ca_path;
};

class H2Client;

namespace detail
{
class H2StreamRequestAwaitable;

auto build_request_operation(H2Client& client, Http2Request&& request);

} // namespace detail

/**
 * @brief HTTP/2 over TLS 客户端 builder
 * @details 负责收集连接前的协议参数与 TLS 验证策略，不直接建立网络连接。
 */
class H2ClientBuilder : public Http2ClientBuilderBase<H2ClientBuilder, H2ClientConfig> {
public:
    H2ClientBuilder() = default;
    explicit H2ClientBuilder(H2ClientConfig config)
        : Http2ClientBuilderBase<H2ClientBuilder, H2ClientConfig>(std::move(config)) {}
    H2ClientBuilder& verify_peer(bool v)               { this->m_config.verify_peer = v; return *this; }
    H2ClientBuilder& ca_path(std::string v)            { this->m_config.ca_path = std::move(v); return *this; }
    H2Client build() const;
};

/**
 * @brief HTTP/2 over TLS 客户端
 * @details
 * 典型调用顺序：
 * 1. `connect(host, port)` 建立 TCP 连接、执行 TLS 握手并完成 HTTP/2 preface
 * 2. `request(...)` 或 `get()/post()` 创建流并发送请求
 * 3. 读取 `Http2Stream` 上的响应帧/聚合响应
 * 4. `close()`
 *
 * 连接完成语义：
 * - `connect()` 成功返回后，ALPN 已被校验为 `h2`
 * - 内部连接对象和 stream manager 已进入可用状态
 *
 * 所有权说明：
 * - 客户端独占持有 TLS socket 与 `Http2ConnImpl`
 * - 返回给调用方的 `Http2Stream::ptr` 共享持有具体流对象，但连接生命周期仍由客户端控制
 */
class H2Client
{
public:
    using ConnectAwaitable = Task<std::expected<bool, Http2ErrorCode>>;

    H2Client(const H2ClientConfig& config = H2ClientConfig());
    ~H2Client() = default;

    H2Client(const H2Client&) = delete;
    H2Client& operator=(const H2Client&) = delete;
    H2Client(H2Client&& other) noexcept
        : m_config(std::move(other.m_config))
        , m_host(std::move(other.m_host))
        , m_authority(std::move(other.m_authority))
        , m_port(std::exchange(other.m_port, 0))
        , m_connected(std::exchange(other.m_connected, false))
        , m_next_stream_id(std::exchange(other.m_next_stream_id, 1))
        , m_alpn_protocol(std::move(other.m_alpn_protocol))
        , m_scheduler(std::exchange(other.m_scheduler, nullptr))
        , m_ssl_ctx(std::move(other.m_ssl_ctx))
        , m_ssl_context_ready(std::exchange(other.m_ssl_context_ready, false))
        , m_socket(std::move(other.m_socket))
        , m_conn(std::move(other.m_conn))
    {
        other.m_host.clear();
        other.m_authority.clear();
        other.m_alpn_protocol.clear();
    }
    H2Client& operator=(H2Client&& other) noexcept {
        if (this != &other) {
            // 保持与 ~H2Client() 一致的逆序释放顺序：先销毁依赖 SSL_CTX 的连接与套接字，再覆盖 m_ssl_ctx。
            m_conn.reset();
            m_socket.reset();
            m_config = std::move(other.m_config);
            m_host = std::move(other.m_host);
            m_authority = std::move(other.m_authority);
            m_port = std::exchange(other.m_port, 0);
            m_connected = std::exchange(other.m_connected, false);
            m_next_stream_id = std::exchange(other.m_next_stream_id, 1);
            m_alpn_protocol = std::move(other.m_alpn_protocol);
            m_scheduler = std::exchange(other.m_scheduler, nullptr);
            m_ssl_ctx = std::move(other.m_ssl_ctx);
            m_ssl_context_ready = std::exchange(other.m_ssl_context_ready, false);
            m_socket = std::move(other.m_socket);
            m_conn = std::move(other.m_conn);
            other.m_host.clear();
            other.m_authority.clear();
            other.m_alpn_protocol.clear();
        }
        return *this;
    }

    /**
     * @brief 建立到目标主机的 h2 连接
     * @param host 目标主机名，会同时用于 TCP 连接与 TLS SNI / authority 语义
     * @param port 目标端口，默认 443
     * @return `Task<std::expected<bool, Http2ErrorCode>>`；成功后连接进入可发起 stream 的状态
     */
    ConnectAwaitable connect(std::string host, uint16_t port = 443);

    /**
     * @brief 发送一个完整的 HTTP/2 请求
     * @param request 待发送的请求对象，按值传入并在内部移动消费
     * @return 请求 awaitable；成功后可获得与该请求绑定的 `Http2Stream`
     * @note 调用前必须已经成功完成 `connect()`
     */
    auto request(Http2Request request);

    /**
     * @brief 创建 GET 请求流
     * @param path 请求路径
     * @return 共享流对象，后续可从中读取响应帧与聚合响应
     */
    Http2Stream::ptr get(const std::string& path);

    /**
     * @brief 创建 POST 请求流
     * @param path 请求路径
     * @param body 请求体
     * @param content_type `content-type` 首部值
     * @return 共享流对象，后续可从中读取响应帧与聚合响应
     */
    Http2Stream::ptr post(const std::string& path,
                          const std::string& body,
                          const std::string& content_type = "application/x-www-form-urlencoded");

    /**
     * @brief 优雅关闭连接
     * @return `Task<std::expected<bool, Http2ErrorCode>>`
     * @details 结果反映 GOAWAY / 关闭流程是否成功完成；若连接已损坏，错误会通过 `Http2ErrorCode` 返回
     */
    Task<std::expected<bool, Http2ErrorCode>> close();

    bool is_connected() const { return m_connected; }

    std::string get_alpn_protocol() const {
        if (m_socket) {
            return m_socket->get_alpn_protocol();
        }
        return m_alpn_protocol;
    }

private:
    friend class detail::H2StreamRequestAwaitable;
    friend auto detail::build_request_operation(
        H2Client& client,
        Http2Request&& request);

    H2ClientConfig m_config;
    std::string m_host;
    std::string m_authority;
    uint16_t m_port = 0;
    bool m_connected = false;
    uint32_t m_next_stream_id = 1;
    std::string m_alpn_protocol;
    Scheduler* m_scheduler = nullptr;

    galay::ssl::SslContext m_ssl_ctx;
    bool m_ssl_context_ready = false;
    std::unique_ptr<galay::ssl::SslSocket> m_socket;
    std::unique_ptr<Http2ConnImpl<galay::ssl::SslSocket>> m_conn;

    bool ensure_active_stream_manager();
};

namespace detail
{

class H2StreamRequestAwaitable
    : public galay::kernel::TimeoutSupport<H2StreamRequestAwaitable>
{
public:
    using result_type = std::expected<std::optional<Http2Response>, Http2ErrorCode>;

    H2StreamRequestAwaitable(H2Client& client, Http2Request request)
        : m_client(&client)
    {
        try {
            if (!client.ensure_active_stream_manager()) {
                m_error = Http2ErrorCode::kConnectError;
                return;
            }
            if (client.m_conn->is_draining() || client.m_conn->is_goaway_received()) {
                m_error = Http2ErrorCode::kRefusedStream;
                return;
            }

            auto* manager = client.m_conn->stream_manager();
            auto stream = manager->allocate_stream();
            client.m_next_stream_id = manager->next_local_stream_id_value();
            if (!stream) {
                m_error = Http2ErrorCode::kRefusedStream;
                return;
            }
            stream->set_frame_queue_enabled(false);

            std::vector<Http2HeaderField> headers;
            headers.reserve(8 + request.headers.size());
            headers.push_back({":method", request.method.empty() ? "GET" : request.method});
            headers.push_back({":scheme", request.scheme.empty() ? "https" : request.scheme});
            headers.push_back({":authority", request.authority.empty() ? client.m_authority : request.authority});
            headers.push_back({":path", request.path.empty() ? "/" : request.path});
            constexpr std::array<Http2RequestCommonHeaderIndex, 4> kCommonIndices{
                Http2RequestCommonHeaderIndex::ContentLength,
                Http2RequestCommonHeaderIndex::ContentType,
                Http2RequestCommonHeaderIndex::AcceptEncoding,
                Http2RequestCommonHeaderIndex::UserAgent,
            };
            for (const auto idx : kCommonIndices) {
                const auto val = request.common_header_view(idx);
                if (!val.has_value()) {
                    continue;
                }
                const auto name = http2_request_common_header_name(idx);
                const bool already_in_headers = std::any_of(
                    request.headers.begin(),
                    request.headers.end(),
                    [name](const Http2HeaderField& field) {
                        return equals_lower_ascii(field.name, name);
                    });
                if (!already_in_headers) {
                    headers.push_back({std::string(name), std::string(*val)});
                }
            }
            for (const auto& header : request.headers) {
                headers.push_back(header);
            }

            const bool body_empty = request.body.empty();
            if (!stream->try_send_headers(headers, body_empty, true)) {
                client.m_conn->remove_stream(stream->stream_id());
                m_error = Http2ErrorCode::kProtocolError;
                return;
            }

            if (!body_empty) {
                if (!stream->try_send_data(request.take_coalesced_body(), true)) {
                    stream->send_rst_stream(Http2ErrorCode::kInternalError);
                    stream->close_frame_queue();
                    client.m_conn->remove_stream(stream->stream_id());
                    m_error = Http2ErrorCode::kProtocolError;
                    return;
                }
            }

            m_stream = std::move(stream);
            m_wait_op.emplace(m_stream->wait_response_complete());
        } catch (...) {
            m_stream.reset();
            m_wait_op.reset();
            m_error = Http2ErrorCode::kInternalError;
        }
    }

    bool await_ready() const noexcept {
        return m_error.has_value() || !m_wait_op.has_value() || m_wait_op->await_ready();
    }

    template<typename Handle>
    bool await_suspend(Handle handle) noexcept {
        if (m_error.has_value() || !m_wait_op.has_value()) {
            return false;
        }
        return m_wait_op->await_suspend(handle);
    }

    void bind_timeout_timer(const galay::kernel::TimeoutTimer::ptr& timer) noexcept {
        if (m_wait_op.has_value()) {
            m_wait_op->bind_timeout_timer(timer);
        }
    }

    void mark_timeout() noexcept {
        m_timed_out = true;
        if (m_wait_op.has_value()) {
            m_wait_op->mark_timeout();
        }
    }

    result_type await_resume() {
        try {
            if (m_error.has_value()) {
                return std::unexpected(*m_error);
            }
            if (!m_wait_op.has_value() || !m_stream) {
                return std::unexpected(Http2ErrorCode::kInternalError);
            }
            auto wait_res = m_wait_op->await_resume();
            if (!wait_res) {
                if (m_timed_out || galay::kernel::IOError::contains(wait_res.error().code(), kTimeout)) {
                    m_stream->send_rst_stream(Http2ErrorCode::kCancel);
                    m_stream->close_frame_queue();
                    if (m_client && m_client->m_conn && m_client->m_conn->stream_manager()) {
                        m_client->m_conn->stream_manager()->request_retire_stream(m_stream->stream_id());
                    }
                }
                return std::unexpected(Http2ErrorCode::kCancel);
            }
            if (m_stream->has_invalid_response_headers()) {
                return std::unexpected(Http2ErrorCode::kProtocolError);
            }
            if (m_stream->has_go_away_error()) {
                return std::unexpected(m_stream->go_away_error()->error_code);
            }
            if (!m_stream->is_response_completed()) {
                if (m_client && m_client->m_conn && m_client->m_conn->is_goaway_received() &&
                    m_client->m_conn->goaway_error_code() != Http2ErrorCode::kNoError) {
                    return std::unexpected(m_client->m_conn->goaway_error_code());
                }
                return std::unexpected(Http2ErrorCode::kStreamClosed);
            }
            return std::optional<Http2Response>(std::move(m_stream->response()));
        } catch (...) {
            return std::unexpected(Http2ErrorCode::kInternalError);
        }
    }

private:
    H2Client* m_client = nullptr;
    Http2Stream::ptr m_stream;
    std::optional<Http2Stream::CompletionAwaitable> m_wait_op;
    std::optional<Http2ErrorCode> m_error;
    bool m_timed_out = false;
};

inline auto build_request_operation(H2Client& client, Http2Request&& request) {
    return H2StreamRequestAwaitable(client, std::move(request));
}

} // namespace detail

inline H2Client::H2Client(const H2ClientConfig& config)
    : m_config(Http2ConnImpl<galay::ssl::SslSocket>::normalize_settings_config(config))
    , m_connected(false)
    , m_next_stream_id(1)
    , m_ssl_ctx(galay::ssl::SslMethod::TLS_Client)
{
    try {
        if (!m_ssl_ctx.is_valid()) return;
        if (auto alpn_result = m_ssl_ctx.set_alpn_protocols({"h2"}); !alpn_result) {
            HTTP_LOG_ERROR("[h2-client] [alpn-fail]", "msg={}", alpn_result.error().message());
            return;
        }

        if (config.verify_peer) {
            m_ssl_ctx.set_verify_mode(galay::ssl::SslVerifyMode::Peer);
            if (!config.ca_path.empty()) {
                if (auto ca_result = m_ssl_ctx.load_ca_certificate(config.ca_path); !ca_result) {
                    HTTP_LOG_ERROR("[h2-client] [load-ca-fail]", "path={} msg={}",
                                   config.ca_path, ca_result.error().message());
                    return;
                }
            } else {
                if (auto ca_result = m_ssl_ctx.use_default_ca(); !ca_result) {
                    HTTP_LOG_ERROR("[h2-client] [default-ca-fail]", "msg={}",
                                   ca_result.error().message());
                    return;
                }
            }
        } else {
            m_ssl_ctx.set_verify_mode(galay::ssl::SslVerifyMode::None);
        }
        m_ssl_context_ready = true;
    } catch (...) {
        m_ssl_context_ready = false;
    }
}

inline H2Client::ConnectAwaitable H2Client::connect(
    std::string host,
    uint16_t port) {
    const auto discard_socket = [](std::unique_ptr<galay::ssl::SslSocket>& socket) {
        // SslSocket 析构函数已负责单次关闭底层 fd 并置为 invalid，禁止手工二次 ::close(fd)
        socket.reset();
    };

    const auto discard_transport = [this, &discard_socket]() {
        if (m_conn) {
            m_conn.reset();
        }
        discard_socket(m_socket);
        m_connected = false;
        m_scheduler = nullptr;
    };

    const auto finalize_transport = [this]() -> bool {
        if (m_socket == nullptr) {
            return false;
        }

        m_conn = std::make_unique<Http2ConnImpl<galay::ssl::SslSocket>>(std::move(*m_socket));
        m_socket.reset();
        m_conn->set_is_client(true);
        auto local_settings = Http2ConnImpl<galay::ssl::SslSocket>::make_settings_frame_from_config(
            m_config,
            0);
        if (m_conn->apply_local_settings(local_settings) != Http2ErrorCode::kNoError) {
            m_conn.reset();
            return false;
        }
        m_conn->runtime_config().from(m_config);
        m_conn->mark_settings_sent();
        m_connected = true;
        return true;
    };

    if (m_scheduler && m_scheduler != galay::kernel::detail::current_scheduler()) {
        co_return std::unexpected(Http2ErrorCode::kConnectError);
    }
    // close() clears m_connected before the manager finishes using m_conn.
    if (m_conn && !m_connected) {
        co_return std::unexpected(Http2ErrorCode::kConnectError);
    }
    if (m_connected) {
        auto closed = co_await close();
        if (!closed || !*closed || !**closed) {
            co_return std::unexpected(Http2ErrorCode::kConnectError);
        }
    }
    m_connected = false;
    m_host = std::move(host);
    m_port = port;
    m_authority = detail::format_http2_authority(m_host, m_port);
    m_next_stream_id = 1;
    m_alpn_protocol.clear();
    m_scheduler = nullptr;
    m_conn.reset();
    m_socket.reset();
    if (!m_ssl_context_ready) {
        co_return std::unexpected(Http2ErrorCode::kConnectError);
    }

    co_await detail::CaptureSchedulerAwaitable(&m_scheduler);
    if (m_scheduler == nullptr) {
        HTTP_LOG_ERROR("[h2] [connect]", "scheduler missing");
        discard_transport();
        co_return std::unexpected(Http2ErrorCode::kConnectError);
    }

    auto resolved = co_await galay::kernel::async_resolve_host(m_host, m_port);
    if (!resolved) {
        HTTP_LOG_ERROR("[h2] [dns-fail]", "host={} error={}", m_host, resolved.error().message());
        discard_transport();
        co_return std::unexpected(Http2ErrorCode::kConnectError);
    }

    const IPType ip_type = resolved->is_ipv6() ? IPType::IPV6 : IPType::IPV4;
    m_socket = std::make_unique<galay::ssl::SslSocket>(&m_ssl_ctx, ip_type);

    auto nonblock_result = m_socket->option().handle_non_block();
    if (!nonblock_result) {
        HTTP_LOG_ERROR("[h2] [connect] [nonblock-fail]",
                       "error={}",
                       nonblock_result.error().message());
        discard_transport();
        co_return std::unexpected(Http2ErrorCode::kConnectError);
    }
    if (m_config.tcp_no_delay) {
        auto nodelay_result = m_socket->option().handle_tcp_no_delay();
        if (!nodelay_result) {
            HTTP_LOG_ERROR("[h2] [connect] [nodelay-fail]",
                           "error={}",
                           nodelay_result.error().message());
            discard_transport();
            co_return std::unexpected(Http2ErrorCode::kConnectError);
        }
    }

    if (auto identity = m_socket->set_hostname(m_host); !identity) {
        HTTP_LOG_ERROR("[h2] [hostname-fail]", "error={}", identity.error().message());
        discard_transport();
        co_return std::unexpected(Http2ErrorCode::kConnectError);
    }

    auto connect_result = co_await m_socket->connect(*resolved);
    if (!connect_result) {
        HTTP_LOG_ERROR("[h2] [connect-fail]",
                       "error={}",
                       connect_result.error().message());
        discard_transport();
        co_return std::unexpected(Http2ErrorCode::kConnectError);
    }

    auto handshake_result = co_await m_socket->handshake();
    if (!handshake_result) {
        HTTP_LOG_ERROR("[h2] [handshake-fail]",
                       "error={}",
                       handshake_result.error().message());
        discard_transport();
        co_return std::unexpected(Http2ErrorCode::kConnectError);
    }

    m_alpn_protocol = m_socket->get_alpn_protocol();
    if (m_alpn_protocol != "h2") {
        HTTP_LOG_ERROR("[h2] [alpn-fail]", "got={} expect=h2", m_alpn_protocol);
        discard_transport();
        co_return std::unexpected(Http2ErrorCode::kConnectError);
    }

    std::string preface(kHttp2ConnectionPreface.begin(), kHttp2ConnectionPreface.end());
    auto settings = Http2ConnImpl<galay::ssl::SslSocket>::make_settings_frame_from_config(
        m_config,
        0);
    settings.header().stream_id = 0;
    preface.append(settings.serialize());

    size_t offset = 0;
    while (offset < preface.size()) {
        auto send_result = co_await m_socket->send(preface.data() + offset, preface.size() - offset);
        if (!send_result) {
            HTTP_LOG_ERROR("[h2] [preface-send-fail]",
                           "error={}",
                           send_result.error().message());
            discard_transport();
            co_return std::unexpected(Http2ErrorCode::kConnectError);
        }
        if (send_result.value() == 0) {
            HTTP_LOG_ERROR("[h2] [preface-send-fail]", "short-write");
            discard_transport();
            co_return std::unexpected(Http2ErrorCode::kConnectError);
        }
        offset += send_result.value();
    }

    if (!finalize_transport() || !ensure_active_stream_manager()) {
        discard_transport();
        co_return std::unexpected(Http2ErrorCode::kConnectError);
    }
    HTTP_LOG_INFO("[connect] [h2]", "host={} port={}", m_host, m_port);

    co_return std::expected<bool, Http2ErrorCode>(true);
}

inline auto H2Client::request(Http2Request request) {
    return detail::build_request_operation(*this, std::move(request));
}

inline bool H2Client::ensure_active_stream_manager() {
    try {
        if (!m_connected || !m_conn ||
            m_scheduler != galay::kernel::detail::current_scheduler()) {
            return false;
        }

        if (m_conn->stream_manager()) {
            return true;
        }

        if (m_scheduler == nullptr) {
            HTTP_LOG_ERROR("[h2] [stream-manager]", "scheduler missing");
            return false;
        }

        m_conn->runtime_config().from(m_config);
        m_conn->init_stream_manager();

        auto* manager = m_conn->stream_manager();
        if (manager == nullptr) {
            HTTP_LOG_ERROR("[h2] [stream-manager]", "init failed");
            return false;
        }
        manager->set_next_local_stream_id(m_next_stream_id == 0 ? 1u : m_next_stream_id);

        if (!manager->start_with_scheduler(m_scheduler)) {
            HTTP_LOG_ERROR("[h2] [stream-manager]", "schedule failed");
            return false;
        }
        return true;
    } catch (...) {
        return false;
    }
}

inline Http2Stream::ptr H2Client::get(const std::string& path) {
    try {
        if (!ensure_active_stream_manager()) {
            HTTP_LOG_ERROR("[h2] [get]", "client not ready");
            return nullptr;
        }
        return detail::open_client_request_stream(
            *m_conn, m_next_stream_id, "GET", "https", m_authority, path);
    } catch (...) {
        return nullptr;
    }
}

inline Http2Stream::ptr H2Client::post(const std::string& path,
                                                 const std::string& body,
                                                 const std::string& content_type) {
    try {
        if (!ensure_active_stream_manager()) {
            HTTP_LOG_ERROR("[h2] [post]", "client not ready");
            return nullptr;
        }
        return detail::open_client_request_stream(
            *m_conn, m_next_stream_id, "POST", "https", m_authority, path, &body, &content_type);
    } catch (...) {
        return nullptr;
    }
}

inline Task<std::expected<bool, Http2ErrorCode>> H2Client::close() {
    if (m_scheduler && m_scheduler != galay::kernel::detail::current_scheduler()) {
        co_return std::unexpected(Http2ErrorCode::kConnectError);
    }
    if (!m_connected && m_conn) {
        co_return std::unexpected(Http2ErrorCode::kConnectError);
    }
    m_connected = false;
    std::expected<bool, Http2ErrorCode> result{true};

    if (m_conn) {
        if (auto* manager = m_conn->stream_manager()) {
            auto closed = co_await manager->shutdown(Http2ErrorCode::kNoError);
            if (!closed || !*closed) {
                m_connected = true;
                co_return std::unexpected(Http2ErrorCode::kConnectError);
            }
        } else {
            auto close_result = co_await m_conn->close();
            if (!close_result) {
                result = std::unexpected(Http2ErrorCode::kConnectError);
            }
        }
    } else if (m_socket) {
        auto close_result = co_await m_socket->close();
        if (!close_result) {
            result = std::unexpected(Http2ErrorCode::kConnectError);
        }
    }

    m_conn.reset();
    m_socket.reset();
    m_scheduler = nullptr;
    co_return result;
}

inline H2Client H2ClientBuilder::build() const {
    try {
        return H2Client(Http2Conn::normalize_settings_config(m_config));
    } catch (...) {
        return H2Client{};
    }
}

#endif // GALAY_SSL_FEATURE_ENABLED

} // namespace galay::http2

#endif // GALAY_H2_CLIENT_H
