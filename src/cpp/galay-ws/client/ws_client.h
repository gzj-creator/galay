/**
 * @file ws_client.h
 * @brief WebSocket 客户端，支持 ws:// 和 wss:// 连接与升级
 * @author galay-http
 * @version 1.0.0
 *
 * @details 提供 WsClientImpl 和 WssClient 模板类，支持 WebSocket 连接的
 *          建立、TLS 握手和协议升级。内部使用状态机驱动升级流程。
 */

#ifndef GALAY_WS_CLIENT_H
#define GALAY_WS_CLIENT_H

#include "ws_session.h"
#include "ws_url.h"
#include "../../galay-http/protoc/http_header.h"
#include "../../galay-kernel/async/async_dns.h"
#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-kernel/core/task.h"
#include <cerrno>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>

#ifdef GALAY_SSL_FEATURE_ENABLED
#include "../../galay-ssl/async/ssl_socket.h"
#include "../../galay-ssl/ssl/ssl_context.h"
#endif

namespace galay::websocket
{

using namespace galay::async;
using namespace galay::kernel;
using namespace galay::http;

template<typename SocketType>
class WsClientImpl;


/**
 * @brief WebSocket 客户端配置
 */
struct WsClientConfig
{
    bool tcp_no_delay = true; ///< 是否为连接 socket 启用 TCP_NODELAY
};

/**
 * @brief WebSocket 客户端 builder
 * @details builder 只收集升级请求所需的头部策略，不直接持有网络资源。
 */
class WsClientBuilder {
public:
    WsClientBuilder& tcp_no_delay(bool v) { m_config.tcp_no_delay = v; return *this; }
    WsClientImpl<AsyncTcpSocket> build() const;
    WsClientConfig build_config() const { return m_config; }

private:
    WsClientConfig m_config;
};

template<typename SocketType>
class WsClientImpl
{
public:
    explicit WsClientImpl(const WsClientConfig& config = WsClientConfig())
        : m_socket(nullptr)
        , m_config(config)
    {
    }

    ~WsClientImpl() = default;

    WsClientImpl(const WsClientImpl&) = delete;
    WsClientImpl& operator=(const WsClientImpl&) = delete;
    WsClientImpl(WsClientImpl&&) noexcept = default;
    WsClientImpl& operator=(WsClientImpl&&) noexcept = default;

    /**
     * @brief 发起到底层 WebSocket 目标的 TCP 连接
     * @param url 形如 `ws://host[:port][/path]` 的目标地址
     * @return 连接任务；失败通过 expected 错误传播
     * @note 对明文 `WsClient` 而言，若 URL 为 `wss://`，必须改用 `WssClient`
     */
    Task<std::expected<void, IOError>> connect(const std::string& url) {
        auto parsed_url = WsUrl::parse(url);
        if (!parsed_url) {
            co_return std::unexpected(IOError(kParamInvalid, 0));
        }

        m_url = parsed_url.value();

        if constexpr (std::is_same_v<SocketType, AsyncTcpSocket>) {
            if (m_url.is_secure) {
                co_return std::unexpected(IOError(kParamInvalid, 0));
            }
        }

        auto resolved = co_await galay::kernel::async_resolve_host(
            m_url.host, static_cast<uint16_t>(m_url.port));
        if (!resolved) {
            co_return std::unexpected(resolved.error());
        }

        const IPType ip_type = resolved->is_ipv6() ? IPType::IPV6 : IPType::IPV4;
        m_socket.reset(::galay::utils::make_raw_nothrow<SocketType>(ip_type));
        if (!m_socket || m_socket->handle().fd < 0) {
            m_socket.reset();
            co_return std::unexpected(IOError(kOpenFailed, errno));
        }

        auto nonblock_result = m_socket->option().handle_non_block();
        if (!nonblock_result) {
            m_socket.reset();
            co_return std::unexpected(nonblock_result.error());
        }
        if (m_config.tcp_no_delay) {
            auto nodelay_result = m_socket->option().handle_tcp_no_delay();
            if (!nodelay_result) {
                m_socket.reset();
                co_return std::unexpected(nodelay_result.error());
            }
        }

        auto connect_result = co_await m_socket->connect(*resolved);
        if (!connect_result) {
            m_socket.reset();
            co_return std::unexpected(connect_result.error());
        }
        co_return std::expected<void, IOError>{};
    }

    /**
     * @brief 创建一个绑定当前 socket 与 URL 的 WebSocket session
     * @param writer_setting Writer 行为配置
     * @param ring_buffer_size Session RingBuffer 大小
     * @param reader_setting Reader 行为配置
     * @return 成功返回 Session 指针；未连接返回 WsError
     * @details 客户端典型顺序是：`connect()` -> `get_session()` -> `session.upgrade()`
     */
    template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
    std::expected<std::unique_ptr<WsSessionImpl<SocketType, Strategy>>, WsError>
    get_session(const WsWriterSetting& writer_setting,
               size_t ring_buffer_size = 8192,
               const WsReaderSetting& reader_setting = WsReaderSetting()) {
        if (!m_socket) {
            return std::unexpected(WsError(kWsConnectionError, "WsClient not connected. Call connect() first."));
        }
        return std::make_unique<WsSessionImpl<SocketType, Strategy>>(
            *m_socket, m_url, writer_setting, ring_buffer_size, reader_setting);
    }

    /**
     * @brief 关闭底层 socket
     * @return 关闭任务；未连接返回 IOError
     */
    Task<std::expected<void, IOError>> close() {
        if (!m_socket) {
            co_return std::unexpected(IOError(kNotReady, 0));
        }
        co_return co_await m_socket->close();
    }

    SocketType* get_socket() {
        return m_socket.get();
    }

    /**
     * @brief 对支持 TLS 的 socket 执行握手
     * @return 明文客户端直接成功；未连接返回 IOError
     * @note 明文 `WsClient` 一般不需要显式调用；`WssClient` 则应在升级前先完成 TLS 握手
     */
    Task<std::expected<void, IOError>> handshake()
    requires std::is_same_v<SocketType, AsyncTcpSocket>
    {
        if (!m_socket) {
            co_return std::unexpected(IOError(kNotReady, 0));
        }
        co_return std::expected<void, IOError>{};
    }

    /**
     * @brief 检查底层握手是否已经完成
     * @return 未连接返回 false；明文 socket 视为已完成；TLS socket 返回真实握手状态
     */
    bool is_handshake_completed() const {
        if (!m_socket) {
            return false;
        }
        if constexpr (requires { m_socket->is_handshake_completed(); }) {
            return m_socket->is_handshake_completed();
        }
        return true;
    }

    const WsUrl& url() const { return m_url; }

protected:
    std::unique_ptr<SocketType> m_socket;
    WsClientConfig m_config;
    WsUrl m_url;
};

using WsClient = WsClientImpl<AsyncTcpSocket>;
inline WsClient WsClientBuilder::build() const { return WsClient(m_config); }

#ifdef GALAY_SSL_FEATURE_ENABLED
/**
 * @brief WSS 客户端配置
 */
struct WssClientConfig
{
    std::string ca_path;            ///< CA 证书路径
    bool verify_peer = true;        ///< 是否校验服务端证书（默认开启）
    int verify_depth = 4;           ///< 证书链校验深度
    bool tcp_no_delay = true;       ///< 是否为底层 TCP 连接启用 TCP_NODELAY
};

class WssClient;

/**
 * @brief WSS 客户端 builder
 * @details 用于配置 TLS 验证策略和升级请求头部策略。
 */
class WssClientBuilder {
public:
    WssClientBuilder& ca_path(std::string v) { m_config.ca_path = std::move(v); return *this; }
    WssClientBuilder& verify_peer(bool v) { m_config.verify_peer = v; return *this; }
    WssClientBuilder& verify_depth(int v) { m_config.verify_depth = v; return *this; }
    WssClientBuilder& tcp_no_delay(bool v) { m_config.tcp_no_delay = v; return *this; }
    WssClient build() const;
    WssClientConfig build_config() const { return m_config; }

private:
    WssClientConfig m_config;
};

class WssClient : public WsClientImpl<galay::ssl::SslSocket>
{
public:
    WssClient(const WssClientConfig& config = WssClientConfig())
        : WsClientImpl<galay::ssl::SslSocket>(convert_config(config))
        , m_wss_config(config)
        , m_ssl_ctx(galay::ssl::SslMethod::TLS_Client)
    {
        init_ssl_context();
    }

    ~WssClient() = default;

    WssClient(const WssClient&) = delete;
    WssClient& operator=(const WssClient&) = delete;
    WssClient(WssClient&&) noexcept = default;
    WssClient& operator=(WssClient&&) noexcept = default;

    /**
     * @brief 解析 WSS URL、初始化 TLS socket 并发起 TCP 连接
     * @param url 形如 `wss://host[:port][/path]` 的目标地址
     * @return 连接任务；失败通过 expected 错误传播
     * @note 该函数不会自动完成 TLS 握手；成功连接后仍应先 `handshake()` 再执行 `session.upgrade()`
     */
    Task<std::expected<void, IOError>> connect(const std::string& url) {
        auto parsed_url = WsUrl::parse(url);
        if (!parsed_url) {
            co_return std::unexpected(IOError(kParamInvalid, 0));
        }

        m_url = parsed_url.value();

        if (!m_ssl_context_ready) {
            co_return std::unexpected(IOError(kParamInvalid, 0));
        }

        if (!m_url.is_secure) {
            co_return std::unexpected(IOError(kParamInvalid, 0));
        }

        auto resolved = co_await galay::kernel::async_resolve_host(
            m_url.host, static_cast<uint16_t>(m_url.port));
        if (!resolved) {
            co_return std::unexpected(resolved.error());
        }

        const IPType ip_type = resolved->is_ipv6() ? IPType::IPV6 : IPType::IPV4;
        m_socket.reset(new (std::nothrow) galay::ssl::SslSocket(&m_ssl_ctx, ip_type));
        if (!m_socket || m_socket->handle().fd < 0) {
            m_socket.reset();
            co_return std::unexpected(IOError(kOpenFailed, errno));
        }

        auto nonblock_result = m_socket->option().handle_non_block();
        if (!nonblock_result) {
            m_socket.reset();
            co_return std::unexpected(nonblock_result.error());
        }
        if (m_wss_config.tcp_no_delay) {
            auto nodelay_result = m_socket->option().handle_tcp_no_delay();
            if (!nodelay_result) {
                m_socket.reset();
                co_return std::unexpected(nodelay_result.error());
            }
        }

        if (auto identity = m_socket->set_hostname(m_url.host); !identity) {
            m_socket.reset();
            co_return std::unexpected(IOError(kParamInvalid, 0));
        }

        auto connect_result = co_await m_socket->connect(*resolved);
        if (!connect_result) {
            m_socket.reset();
            co_return std::unexpected(connect_result.error());
        }
        co_return std::expected<void, IOError>{};
    }

    Task<std::expected<void, galay::ssl::SslError>> handshake() {
        if (!m_socket) {
            co_return std::unexpected(galay::ssl::SslError(galay::ssl::SslErrorCode::kUnknown));
        }
        co_return co_await m_socket->handshake();
    }

    bool is_handshake_completed() const {
        if (!m_socket) {
            return false;
        }
        return m_socket->is_handshake_completed();
    }

private:
    static WsClientConfig convert_config(const WssClientConfig& config) {
        WsClientConfig base_config;
        base_config.tcp_no_delay = config.tcp_no_delay;
        return base_config;
    }

    void init_ssl_context() {
        if (!m_ssl_ctx.is_valid()) {
            m_ssl_context_ready = false;
            return;
        }
        m_ssl_context_ready = true;

        if (!m_wss_config.ca_path.empty()) {
            auto result = m_ssl_ctx.load_ca_certificate(m_wss_config.ca_path);
            if (!result) {
                m_ssl_context_ready = false;
                return;
            }
        } else if (m_wss_config.verify_peer) {
            auto default_ca_res = m_ssl_ctx.use_default_ca();
            if (!default_ca_res) {
                m_ssl_context_ready = false;
                return;
            }
        }

        if (m_wss_config.verify_peer) {
            m_ssl_ctx.set_verify_mode(galay::ssl::SslVerifyMode::Peer);
            m_ssl_ctx.set_verify_depth(m_wss_config.verify_depth);
        } else {
            m_ssl_ctx.set_verify_mode(galay::ssl::SslVerifyMode::None);
        }
    }

    WssClientConfig m_wss_config;
    galay::ssl::SslContext m_ssl_ctx;
    bool m_ssl_context_ready = true;
};

inline WssClient WssClientBuilder::build() const { return WssClient(m_config); }
#endif

} // namespace galay::websocket

#endif // GALAY_WS_CLIENT_H
