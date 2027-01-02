/**
 * @file http_client.h
 * @brief HTTP/HTTPS 客户端
 * @author galay-http
 * @version 1.0.0
 *
 * @details 提供 HTTP 与 HTTPS 客户端的模板实现，支持 URL 解析、
 *          TCP/TLS 连接、Session 创建与 Socket 所有权转移（协议升级）。
 */

#ifndef GALAY_HTTP_CLIENT_H
#define GALAY_HTTP_CLIENT_H

#include "../kernel/http_session.h"
#include "../common/http_log.h"
#include "../../galay-kernel/async/async_dns.h"
#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-kernel/async/async_waiter.h"
#include "../../galay-kernel/core/scheduler.hpp"
#include "../../galay-kernel/core/task.h"
#include "../protoc/http_header.h"
#include <algorithm>
#include <cerrno>
#include <cctype>
#include <charconv>
#include <exception>
#include <expected>
#include <functional>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <system_error>
#include <type_traits>
#include <optional>
#include <utility>

namespace galay::http
{

using namespace galay::async;
using namespace galay::kernel;

/**
 * @brief HTTP URL 解析结果
 */
struct HttpUrl {
    std::string scheme;    ///< 协议（http/https）
    std::string host;      ///< 主机名
    std::string path;      ///< 路径
    int port = 0;          ///< 端口号
    bool is_secure = false; ///< 是否为安全连接（HTTPS）

    /**
     * @brief 从 URL 字符串解析各组成部分
     * @param url 完整的 URL 字符串
     * @return 解析成功返回 HttpUrl，失败返回 std::nullopt
     */
    static std::optional<HttpUrl> parse(const std::string& raw_url) {
        const std::string_view url_view = std::string_view(raw_url).substr(0, raw_url.find('#'));
        for (const unsigned char ch : url_view) {
            if (ch <= 0x20U || ch == 0x7FU) {
                return std::nullopt;
            }
        }
        const std::string url(url_view);
        const auto scheme_end = url.find("://");
        if (scheme_end == std::string::npos || scheme_end == 0) {
            return std::nullopt;
        }

        HttpUrl result;
        result.scheme = url.substr(0, scheme_end);
        std::transform(result.scheme.begin(), result.scheme.end(), result.scheme.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (result.scheme != "http" && result.scheme != "https") {
            return std::nullopt;
        }
        result.is_secure = (result.scheme == "https");

        const size_t authority_begin = scheme_end + 3;
        const size_t slash_pos = url.find('/', authority_begin);
        const size_t query_pos = url.find('?', authority_begin);
        size_t path_begin = std::string::npos;
        if (slash_pos != std::string::npos && query_pos != std::string::npos) {
            path_begin = std::min(slash_pos, query_pos);
        } else {
            path_begin = (slash_pos != std::string::npos) ? slash_pos : query_pos;
        }
        const std::string authority = path_begin == std::string::npos
            ? url.substr(authority_begin)
            : url.substr(authority_begin, path_begin - authority_begin);
        if (authority.empty()) {
            return std::nullopt;
        }

        if (authority.front() == '[') {
            const size_t close_bracket = authority.find(']');
            if (close_bracket == std::string::npos || close_bracket == 1) {
                return std::nullopt;
            }
            result.host = authority.substr(1, close_bracket - 1);
            if (close_bracket + 1 == authority.size()) {
                result.port = result.is_secure ? 443 : 80;
            } else if (authority[close_bracket + 1] == ':') {
                const std::string port_text = authority.substr(close_bracket + 2);
                if (port_text.empty()) {
                    return std::nullopt;
                }
                int port = 0;
                const auto* begin = port_text.data();
                const auto* end = begin + port_text.size();
                auto [ptr, ec] = std::from_chars(begin, end, port);
                if (ec != std::errc{} || ptr != end || port <= 0 || port > 65535) {
                    return std::nullopt;
                }
                result.port = port;
            } else {
                return std::nullopt;
            }
        } else {
            const size_t colon = authority.find(':');
            if (colon == std::string::npos) {
                result.host = authority;
                result.port = result.is_secure ? 443 : 80;
            } else {
                result.host = authority.substr(0, colon);
                const std::string port_text = authority.substr(colon + 1);
                if (result.host.empty() || port_text.empty() ||
                    port_text.find(':') != std::string::npos) {
                    return std::nullopt;
                }
                int port = 0;
                const auto* begin = port_text.data();
                const auto* end = begin + port_text.size();
                auto [ptr, ec] = std::from_chars(begin, end, port);
                if (ec != std::errc{} || ptr != end || port <= 0 || port > 65535) {
                    return std::nullopt;
                }
                result.port = port;
            }
        }

        if (result.host.empty()) {
            return std::nullopt;
        }

        if (path_begin == std::string::npos) {
            result.path = "/";
        } else if (url[path_begin] == '?') {
            result.path = "/" + url.substr(path_begin);
        } else {
            result.path = url.substr(path_begin);
        }

        return result;
    }

    std::string host_header_value() const {
        const bool is_ipv6_literal = host.find(':') != std::string::npos;
        const std::string formatted_host = is_ipv6_literal ? ("[" + host + "]") : host;
        const int default_port = is_secure ? 443 : 80;
        if (port == default_port || port <= 0) {
            return formatted_host;
        }
        return formatted_host + ":" + std::to_string(port);
    }
};

// 前向声明
template<typename SocketType>
class HttpClientImpl;

/**
 * @brief HTTP客户端配置
 * @details
 * - `tcp_no_delay` 控制连接 socket 是否启用 TCP_NODELAY。
 * - 配置会在 `build()` 时复制到客户端对象；后续修改 builder 不影响已构建实例。
 */
struct HttpClientConfig
{
    bool tcp_no_delay = true; ///< 是否为连接 socket 启用 TCP_NODELAY
};

/**
 * @brief HTTP 客户端 builder
 * @details builder 本身不持有 socket 或网络资源，只负责收集构造参数。
 */
class HttpClientBuilder {
public:
    HttpClientBuilder& tcp_no_delay(bool v) { m_config.tcp_no_delay = v; return *this; }
    HttpClientImpl<AsyncTcpSocket> build() const;
    HttpClientConfig build_config() const                       { return m_config; }
private:
    HttpClientConfig m_config;
};

/**
 * @brief HTTP客户端模板类
 * @details
 * 典型调用顺序：
 * 1. `connect(url)`
 * 2. `get_session()` 或直接访问 `socket()`
 * 3. 通过 `HttpSessionImpl` 发起请求/读取响应
 * 4. `close()`，或让底层 socket 在析构路径上释放
 *
 * 所有权说明：
 * - 客户端独占持有一个 `SocketType`
 * - `get_session()` 返回的 Session 只借用 socket，不转移所有权
 * - `release_socket()` 会把 socket 所有权转移给调用方，适合协议升级场景
 *
     * 失败语义：
     * - URL 非法、协议与客户端类型不匹配、socket 初始化失败、网络连接失败都通过返回值传播
     * - 不通过异常向业务层报告运行期错误
 */
template<typename SocketType>
class HttpClientImpl
{
public:
    HttpClientImpl(const HttpClientConfig& config = HttpClientConfig())
        : m_socket(nullptr)
        , m_owner_scheduler(nullptr)
        , m_config(config)
    {
    }

    HttpClientImpl(SocketType&& socket, const HttpClientConfig& config = HttpClientConfig())
        : m_socket(std::make_unique<SocketType>(std::move(socket)))
        , m_owner_scheduler(nullptr)
        , m_config(config)
    {
        if (m_socket) {
            if (auto* ctrl = m_socket->controller(); ctrl != nullptr) {
                ctrl->m_track_owner_scheduler = true;
            }
            m_owner_scheduler = resolve_socket_owner_scheduler(*m_socket);
            if (m_owner_scheduler == nullptr) {
                if (auto* cur = galay::kernel::detail::current_scheduler();
                    cur != nullptr && cur->type() == kIOScheduler) {
                    m_owner_scheduler = cur;
                }
            }
        }
    }

    virtual ~HttpClientImpl() = default;

    HttpClientImpl(const HttpClientImpl&) = delete;
    HttpClientImpl& operator=(const HttpClientImpl&) = delete;
    HttpClientImpl(HttpClientImpl&& other) noexcept
        : m_socket(std::move(other.m_socket))
        , m_owner_scheduler(std::exchange(other.m_owner_scheduler, nullptr))
        , m_config(std::move(other.m_config))
        , m_url(std::move(other.m_url))
    {
    }
    HttpClientImpl& operator=(HttpClientImpl&& other) noexcept
    {
        if (this != &other) {
            m_socket = std::move(other.m_socket);
            m_owner_scheduler = std::exchange(other.m_owner_scheduler, nullptr);
            m_config = std::move(other.m_config);
            m_url = std::move(other.m_url);
        }
        return *this;
    }

    /**
     * @brief 解析 URL 并发起明文 TCP 连接
     * @param url 形如 `http://host[:port][/path]` 的目标地址
     * @return 连接任务；成功后可通过 `url()` 读取解析结果
     * @note 对明文 `HttpClient` 而言只接受 `http://`；若传入 `https://` 请改用 `HttpsClient`
     */
    Task<std::expected<void, IOError>> connect(
        const std::string& url,
        std::optional<std::chrono::milliseconds> connect_timeout = std::nullopt)
        requires std::is_same_v<SocketType, AsyncTcpSocket>
    {
        auto parsed_url = HttpUrl::parse(url);
        if (parsed_url && parsed_url->is_secure) {
            parsed_url.reset();
        }

        return connect_common(std::move(parsed_url), connect_timeout);
    }

    /**
     * @brief 创建一个借用当前 socket 的 HTTP session
     * @param ring_buffer_size Session 内部 RingBuffer 大小
     * @param reader_setting Reader 行为配置
     * @param writer_setting Writer 行为配置
     * @return 成功返回 Session 指针；未连接返回 HttpError
     * @note 只要 Session 仍在使用，就必须保证客户端对象和内部 socket 继续存活
     */
    std::expected<std::unique_ptr<HttpSessionImpl<SocketType>>, HttpError>
    get_session(size_t ring_buffer_size = 8192,
               const HttpReaderSetting& reader_setting = HttpReaderSetting(),
               const HttpWriterSetting& writer_setting = HttpWriterSetting()) {
        if (!m_socket) {
            return std::unexpected(HttpError(kTcpConnectError, "Client not connected"));
        }
        try {
            return std::make_unique<HttpSessionImpl<SocketType>>(
                *m_socket, ring_buffer_size, reader_setting, writer_setting, m_url.host_header_value());
        } catch (const std::bad_alloc&) {
            return std::unexpected(HttpError(kInternalError, "out of memory"));
        } catch (const std::length_error&) {
            return std::unexpected(HttpError(kInternalError, "size overflow"));
        } catch (const std::exception&) {
            return std::unexpected(HttpError(kInternalError, "session init"));
        } catch (...) {
            return std::unexpected(HttpError(kInternalError, "session init"));
        }
    }

    /**
     * @brief 主动关闭底层 socket
     * @return 底层 socket 的关闭任务
     * @note 如果已经通过 `release_socket()` 转移所有权，则不应再调用该函数
     */
    Task<std::expected<void, IOError>> close() {
        if (!m_socket) {
            co_return std::unexpected(IOError(kNotReady, 0));
        }
        auto sock = std::move(m_socket);
        Scheduler* owner = resolve_socket_owner_scheduler(*sock);
        m_owner_scheduler = nullptr;

        auto* current = galay::kernel::detail::current_scheduler();
        if (owner == nullptr) {
            if (current != nullptr && current->type() == kIOScheduler) {
                co_return co_await sock->close();
            }
            const bool had_valid_fd = (sock->handle() != GHandle::invalid());
            sock.reset();
            if (!had_valid_fd) {
                co_return std::unexpected(IOError(kClosed, 0));
            }
            co_return std::expected<void, IOError>{};
        }

        if (current == owner) {
            co_return co_await sock->close();
        }

        std::shared_ptr<AsyncWaiter<std::expected<void, IOError>>> waiter;
        std::unique_ptr<CrossSchedulerCloseState> state;
        try {
            waiter = std::make_shared<AsyncWaiter<std::expected<void, IOError>>>();
            state = std::make_unique<CrossSchedulerCloseState>();
        } catch (...) {
            sock.reset();
            co_return std::unexpected(IOError(kOutOfMemory, ENOMEM));
        }
        state->sock = std::move(sock);
        state->waiter = waiter;
        auto task = close_on_owner_task(std::move(state));
        bool scheduled = false;
        if (task.is_valid()) {
            auto ref = galay::kernel::detail::TaskAccess::detach_task(std::move(task));
            ref.state()->m_scheduler = owner;
            scheduled = owner->schedule_resume(std::move(ref));
        }
        if (!scheduled) {
            HTTP_LOG_DEBUG("[client] [close-fallback]", "owner scheduler unavailable; closed inline");
        }
        auto waited = co_await waiter->wait();
        if (!waited) {
            co_return std::unexpected(waited.error());
        }
        co_return *waited;
    }

    std::expected<std::reference_wrapper<SocketType>, HttpError> socket() {
        if (!m_socket) {
            return std::unexpected(HttpError(kTcpConnectError, "Client not connected"));
        }
        return std::ref(*m_socket);
    }
    const HttpUrl& url() const { return m_url; }

    /**
     * @brief 释放底层 socket 的所有权
     * @return 一个 `unique_ptr<SocketType>`；调用后客户端不再拥有 socket
     * @details 用于 HTTP -> WebSocket 等协议升级，调用方需负责后续关闭与生命周期管理
     */
    std::unique_ptr<SocketType> release_socket() {
        m_owner_scheduler = nullptr;
        return std::move(m_socket);
    }

protected:
    virtual std::unique_ptr<SocketType> create_socket(IPType ip_type)
    {
        if constexpr (std::is_constructible_v<SocketType, IPType>) {
            try {
                return std::make_unique<SocketType>(ip_type);
            } catch (...) {
                return nullptr;
            }
        } else {
            return nullptr;
        }
    }

    virtual std::expected<void, IOError> prepare_socket(SocketType&)
    {
        return {};
    }

    Task<std::expected<void, IOError>> connect_common(
        std::optional<HttpUrl> parsed_url,
        std::optional<std::chrono::milliseconds> connect_timeout)
    {
        if (!parsed_url) {
            co_return std::unexpected(IOError(kParamInvalid, 0));
        }

        if (m_socket) {
            (void)co_await close();
        }

        m_url = std::move(*parsed_url);

        auto resolved = co_await galay::kernel::async_resolve_host(
            m_url.host, static_cast<uint16_t>(m_url.port));
        if (!resolved) {
            co_return std::unexpected(resolved.error());
        }

        const IPType ip_type = resolved->is_ipv6() ? IPType::IPV6 : IPType::IPV4;
        errno = 0;
        std::unique_ptr<SocketType> sock = create_socket(ip_type);
        if (!sock || sock->handle().fd < 0) {
            const int saved_errno = !sock ? ENOMEM : errno;
            sock.reset();
            co_return std::unexpected(IOError(kOpenFailed, saved_errno));
        }
        if (auto* ctrl = sock->controller(); ctrl != nullptr) {
            ctrl->m_track_owner_scheduler = true;
        }
        m_socket = std::move(sock);
        if (auto* cur = galay::kernel::detail::current_scheduler();
            cur != nullptr && cur->type() == kIOScheduler) {
            m_owner_scheduler = cur;
        }

        auto nonblock_result = m_socket->option().handle_non_block();
        if (!nonblock_result) {
            (void)co_await close();
            co_return std::unexpected(nonblock_result.error());
        }
        if (m_config.tcp_no_delay) {
            auto nodelay_result = m_socket->option().handle_tcp_no_delay();
            if (!nodelay_result) {
                (void)co_await close();
                co_return std::unexpected(nodelay_result.error());
            }
        }

        auto pre_result = prepare_socket(*m_socket);
        if (!pre_result) {
            (void)co_await close();
            co_return std::unexpected(pre_result.error());
        }

        auto connect_result = connect_timeout.has_value()
            ? co_await m_socket->connect(*resolved).timeout(*connect_timeout)
            : co_await m_socket->connect(*resolved);
        if (!connect_result) {
            (void)co_await close();
            co_return std::unexpected(connect_result.error());
        }
        m_owner_scheduler = resolve_socket_owner_scheduler(*m_socket);
        co_return std::expected<void, IOError>{};
    }

    Scheduler* resolve_socket_owner_scheduler(SocketType& sock) const noexcept
    {
        if (auto* ctrl = sock.controller(); ctrl != nullptr) {
            if (auto* tracked = ctrl->m_owner_scheduler.load(std::memory_order_acquire);
                tracked != nullptr && tracked->type() == kIOScheduler) {
                return tracked;
            }
#ifdef USE_IOURING
            if (auto* uring_owner = ctrl->m_uring_multishot_scheduler;
                uring_owner != nullptr) {
                return uring_owner;
            }
#endif
        }
        return m_owner_scheduler;
    }

    std::unique_ptr<SocketType> m_socket;
    Scheduler* m_owner_scheduler = nullptr;
    HttpClientConfig m_config;
    HttpUrl m_url;

private:
    struct CrossSchedulerCloseState {
        std::unique_ptr<SocketType> sock;
        std::shared_ptr<AsyncWaiter<std::expected<void, IOError>>> waiter;
        bool completed = false;

        ~CrossSchedulerCloseState() {
            if (!completed) {
                const bool had_valid_fd = (sock && sock->handle() != GHandle::invalid());
                sock.reset();
                if (waiter != nullptr) {
                    (void)waiter->notify(had_valid_fd
                        ? std::expected<void, IOError>{}
                        : std::unexpected(IOError(kClosed, 0)));
                }
            }
        }
    };

    static Task<void> close_on_owner_task(std::unique_ptr<CrossSchedulerCloseState> state)
    {
        auto close_res = co_await state->sock->close();
        state->sock.reset();
        state->completed = true;
        (void)state->waiter->notify(std::move(close_res));
        co_return;
    }
};

// 类型别名 - HTTP (AsyncTcpSocket)
using HttpClient = HttpClientImpl<AsyncTcpSocket>;
inline HttpClient HttpClientBuilder::build() const { return HttpClient(m_config); }

} // namespace galay::http

#ifdef GALAY_SSL_FEATURE_ENABLED
#include "../../galay-ssl/async/ssl_socket.h"
#include "../../galay-ssl/ssl/ssl_context.h"

namespace galay::http {

/**
 * @brief HTTPS 客户端配置
 * @details
 * - `ca_path` 为空时不额外加载 CA 文件
 * - `verify_peer=false` 时不会校验证书链，适合本地自签名测试，不适合生产环境
 * - `tcp_no_delay` 控制底层 TCP 连接 socket 是否启用 TCP_NODELAY
 */
struct HttpsClientConfig
{
    // SSL 配置
    std::string ca_path;            // CA 证书路径（可选，用于验证服务器）
    int verify_depth = 4;           // 证书链验证深度
    bool verify_peer = true;        // 是否验证服务器证书（默认开启）
    bool tcp_no_delay = true;       ///< 是否为底层 TCP 连接启用 TCP_NODELAY
};

class HttpsClient;

/**
 * @brief HTTPS 客户端 builder
 * @details builder 只负责收集 TLS 与 HTTP 头部策略配置，不直接建立网络连接。
 */
class HttpsClientBuilder {
public:
    HttpsClientBuilder& ca_path(std::string v)              { m_config.ca_path = std::move(v); return *this; }
    HttpsClientBuilder& verify_peer(bool v)                 { m_config.verify_peer = v; return *this; }
    HttpsClientBuilder& verify_depth(int v)                 { m_config.verify_depth = v; return *this; }
    HttpsClientBuilder& tcp_no_delay(bool v)                 { m_config.tcp_no_delay = v; return *this; }
    HttpsClient build() const;
    HttpsClientConfig build_config() const                  { return m_config; }
private:
    HttpsClientConfig m_config;
};

/**
 * @brief HTTPS 客户端类
 * @details
 * 典型调用顺序：
 * 1. `connect(https_url)`
 * 2. `handshake()`
 * 3. `get_session()` 发起 HTTP 请求
 * 4. `close()` 或由上层协议关闭
 *
 * `connect()` 只负责 TCP 连接和 TLS socket 初始化，不会隐式完成 SSL 握手。
 * 若在握手前直接开始读写，会得到未定义的协议行为或底层错误。
 */
class HttpsClient : public HttpClientImpl<galay::ssl::SslSocket>
{
public:
    HttpsClient(const HttpsClientConfig& config = HttpsClientConfig())
        : HttpClientImpl<galay::ssl::SslSocket>(convert_config(config))
        , m_https_config(config)
        , m_ssl_ctx(galay::ssl::SslMethod::TLS_Client)
    {
        init_ssl_context();
    }

    ~HttpsClient() = default;

    HttpsClient(const HttpsClient&) = delete;
    HttpsClient& operator=(const HttpsClient&) = delete;
    HttpsClient(HttpsClient&&) noexcept = default;
    HttpsClient& operator=(HttpsClient&&) noexcept = default;

    /**
     * @brief 解析 HTTPS URL、初始化 TLS socket 并发起 TCP 连接
     * @param url 形如 `https://host[:port][/path]` 的目标地址
     * @return 连接任务；URL 非法或 socket 初始化失败时返回错误
     * @note 该函数不会自动执行 TLS 握手；成功连接后仍需显式调用 `handshake()`
     */
    Task<std::expected<void, IOError>> connect(
        const std::string& url,
        std::optional<std::chrono::milliseconds> connect_timeout = std::nullopt) {
        auto parsed_url = m_ssl_context_ready ? HttpUrl::parse(url) : std::nullopt;
        if (parsed_url && !parsed_url->is_secure) {
            HTTP_LOG_ERROR("[connect] [scheme]", "non-secure URL rejected by HttpsClient");
            parsed_url.reset();
        }

        return this->connect_common(std::move(parsed_url), connect_timeout);
    }

    /**
     * @brief 执行 SSL 握手（协议完成后再唤醒）
     * @return TLS 握手任务；未连接时返回 SSL 错误
     */
    Task<std::expected<void, galay::ssl::SslError>> handshake() {
        if (!m_socket) {
            co_return std::unexpected(galay::ssl::SslError(galay::ssl::SslErrorCode::kUnknown));
        }
        co_return co_await m_socket->handshake();
    }

    /**
     * @brief 检查握手是否完成
     * @return 已完成握手则返回 true；未连接或握手未完成则返回 false
     */
    bool is_handshake_completed() const {
        return m_socket && m_socket->is_handshake_completed();
    }

protected:
    std::unique_ptr<galay::ssl::SslSocket> create_socket(IPType ip_type) override {
        try {
            return std::make_unique<galay::ssl::SslSocket>(&m_ssl_ctx, ip_type);
        } catch (...) {
            return nullptr;
        }
    }

    std::expected<void, IOError> prepare_socket(galay::ssl::SslSocket& sock) override {
        // 统一对域名与 IP 字面量配置证书身份校验（SslEngine::set_hostname 内部对 IP 仅设置 IP SAN 校验而不发 SNI）
        auto hostname_result = sock.set_hostname(this->m_url.host);
        if (!hostname_result) {
            if (m_https_config.verify_peer) {
                HTTP_LOG_ERROR("[connect] [hostname-verify] [fail]", "host={}", this->m_url.host);
                return std::unexpected(IOError(kConnectFailed, EINVAL));
            }
            HTTP_LOG_WARN("[connect] [sni] [fail]", "host={}", this->m_url.host);
        }
        return {};
    }

private:
    void init_ssl_context() {
        if (!m_ssl_ctx.is_valid()) {
            m_ssl_context_ready = false;
            return;
        }
        m_ssl_context_ready = true;

        // 加载 CA 证书
        if (!m_https_config.ca_path.empty()) {
            auto result = m_ssl_ctx.load_ca_certificate(m_https_config.ca_path);
            if (!result) {
                HTTP_LOG_ERROR("[ssl] [ca] [fail]", "path={}", m_https_config.ca_path);
                m_ssl_context_ready = false;
                return;
            }
        } else if (m_https_config.verify_peer) {
            auto default_ca_res = m_ssl_ctx.use_default_ca();
            if (!default_ca_res) {
                HTTP_LOG_ERROR("[ssl] [default-ca] [fail]", "err={}", default_ca_res.error().message());
                m_ssl_context_ready = false;
                return;
            }
        }

        // 设置验证模式
        if (m_https_config.verify_peer) {
            m_ssl_ctx.set_verify_mode(galay::ssl::SslVerifyMode::Peer);
            m_ssl_ctx.set_verify_depth(m_https_config.verify_depth);
        } else {
            m_ssl_ctx.set_verify_mode(galay::ssl::SslVerifyMode::None);
        }
    }

    static HttpClientConfig convert_config(const HttpsClientConfig& config) {
        HttpClientConfig base_config;
        base_config.tcp_no_delay = config.tcp_no_delay;
        return base_config;
    }

    HttpsClientConfig m_https_config;
    galay::ssl::SslContext m_ssl_ctx;
    bool m_ssl_context_ready = true;
};

inline HttpsClient HttpsClientBuilder::build() const { return HttpsClient(m_config); }

} // namespace galay::http
#endif

#endif // GALAY_HTTP_CLIENT_H
