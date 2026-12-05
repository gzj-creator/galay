/**
 * @file rpc_tls.h
 * @brief RPC TLS 传输层（基于 AsyncByteStream / SslSocket）
 * @author galay-rpc
 * @version 2.0.0
 *
 * @details 当构建启用 `GALAY_SSL_FEATURE_ENABLED` 时，提供基于 `galay::ssl::SslSocket`
 *          （满足 `galay::async::HandleBackedAsyncByteStream`）的异步加密 RPC 客户端
 *          `RpcTlsClient` 与服务端 `RpcTlsServer`，复用标准 `RpcRequest`/`RpcResponse`
 *          线协议、拦截器与 `RpcService` 路由。
 */

#ifndef GALAY_RPC_TLS_H
#define GALAY_RPC_TLS_H

#include <atomic>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(GALAY_SSL_FEATURE_ENABLED)
#include "../common/rpc_log.h"
#include "../protoc/rpc_error.h"
#include "../protoc/rpc_message.h"
#include "../utils/runtime_compat.h"
#include "rpc_interceptor.h"
#include "rpc_server.h"
#include "rpc_service.h"
#include "../../galay-kernel/async/async_byte_stream.h"
#include "../../galay-kernel/async/async_mutex.h"
#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-kernel/core/runtime.h"
#include "../../galay-ssl/async/ssl_socket.h"
#include "../../galay-ssl/ssl/ssl_context.h"

#include <array>
#include <cerrno>
#include <cstring>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace galay::rpc
{

/**
 * @brief RPC TLS 传输配置
 */
struct RpcTlsConfig {
    bool enabled = false;             ///< 是否启用 TLS
    std::string cert_path;            ///< 证书路径（服务端必填，双向认证客户端可选）
    std::string key_path;             ///< 私钥路径（服务端必填，双向认证客户端可选）
    std::string ca_path;              ///< CA 证书路径（客户端/mTLS 校验用）
    std::string sni_hostname;         ///< 客户端 SNI 主机名（默认使用连接 host）
    bool verify_peer = true;          ///< 是否校验对端证书
    int verify_depth = 4;             ///< 证书链校验深度
    bool enable_session_cache = true; ///< 是否启用 TLS 会话缓存
    bool enable_ktls = false;         ///< 是否尝试启用 kTLS 选项
};

/**
 * @brief 查询当前构建是否已编入 RPC TLS 能力
 */
inline bool rpc_tls_compiled() noexcept
{
#if defined(GALAY_SSL_FEATURE_ENABLED) || defined(GALAY_ENABLE_SSL) || defined(GALAY_RPC_ENABLE_TLS)
    return true;
#else
    return false;
#endif
}

#if defined(GALAY_SSL_FEATURE_ENABLED)

namespace tls_detail
{

template<galay::async::AsyncByteStream Stream>
inline galay::kernel::Task<std::expected<void, RpcError>>
read_exact(Stream& stream, char* dst, size_t len)
{
    size_t received = 0;
    while (received < len) {
        auto r = co_await stream.recv(dst + received, len - received);
        if (!r.has_value()) {
            co_return std::unexpected(RpcError(RpcErrorCode::kConnectionClosed, r.error().message()));
        }
        if (*r == 0) {
            co_return std::unexpected(RpcError(RpcErrorCode::kConnectionClosed, "TLS peer closed connection"));
        }
        received += *r;
    }
    co_return std::expected<void, RpcError>{};
}

template<galay::async::AsyncByteStream Stream>
inline galay::kernel::Task<std::expected<void, RpcError>>
write_exact(Stream& stream, const char* src, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        auto w = co_await stream.send(src + sent, len - sent);
        if (!w.has_value()) {
            co_return std::unexpected(RpcError(RpcErrorCode::kInternalError, w.error().message()));
        }
        if (*w == 0) {
            co_return std::unexpected(RpcError(RpcErrorCode::kConnectionClosed, "TLS write returned zero bytes"));
        }
        sent += *w;
    }
    co_return std::expected<void, RpcError>{};
}

inline std::expected<galay::ssl::SslContext, RpcError>
make_tls_context(galay::ssl::SslMethod method, const RpcTlsConfig& tls_cfg)
{
    galay::ssl::SslContext ctx(method);
    if (!ctx.is_valid()) {
        return std::unexpected(RpcError(RpcErrorCode::kInternalError,
                                        "Failed to initialize SSL context: " + ctx.error().message()));
    }

    if (!tls_cfg.cert_path.empty()) {
        if (auto r = ctx.load_certificate(tls_cfg.cert_path); !r) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                            "Failed to load TLS certificate: " + r.error().message()));
        }
    }
    if (!tls_cfg.key_path.empty()) {
        if (auto r = ctx.load_private_key(tls_cfg.key_path); !r) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                            "Failed to load TLS private key: " + r.error().message()));
        }
    }
    if (!tls_cfg.ca_path.empty()) {
        if (auto r = ctx.load_ca_certificate(tls_cfg.ca_path); !r) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                            "Failed to load TLS CA certificate: " + r.error().message()));
        }
    } else if (method == galay::ssl::SslMethod::TLS_Client && tls_cfg.verify_peer) {
        if (auto r = ctx.use_default_ca(); !r) {
            return std::unexpected(RpcError(RpcErrorCode::kInternalError,
                                            "Failed to load default CA: " + r.error().message()));
        }
    }

    if (tls_cfg.verify_peer) {
        const auto verify_mode =
            method == galay::ssl::SslMethod::TLS_Server
                ? static_cast<galay::ssl::SslVerifyMode>(
                      static_cast<uint32_t>(galay::ssl::SslVerifyMode::Peer) |
                      static_cast<uint32_t>(galay::ssl::SslVerifyMode::FailIfNoPeerCert))
                : galay::ssl::SslVerifyMode::Peer;
        ctx.set_verify_mode(verify_mode);
        ctx.set_verify_depth(tls_cfg.verify_depth);
    } else {
        ctx.set_verify_mode(galay::ssl::SslVerifyMode::None);
    }

    if (!tls_cfg.enable_session_cache) {
        ctx.disable_session_cache();
    }
    if (tls_cfg.enable_ktls) {
        // kTLS 属内核加速选项，不支持的平台静默回退至用户态 OpenSSL
        (void)ctx.enable_ktls(true);
    }
    return ctx;
}

} // namespace tls_detail

/**
 * @brief 基于 `SslSocket` 的异步加密 RPC 客户端
 * @details 遵循 `SslSocket` 单 owner 串行驱动语义，通过无阻塞 `AsyncMutex`
 *          协调同连接并发调用，全程零异常、显式 `std::expected` 错误传播。
 */
class RpcTlsClient
{
public:
    explicit RpcTlsClient(RpcTlsConfig tls_config = {}, bool tcp_no_delay = true)
        : m_tls_config(std::move(tls_config))
        , m_tcp_no_delay(tcp_no_delay)
    {
    }

    RpcTlsClient(const RpcTlsClient&) = delete;
    RpcTlsClient& operator=(const RpcTlsClient&) = delete;
    RpcTlsClient(RpcTlsClient&&) = delete;
    RpcTlsClient& operator=(RpcTlsClient&&) = delete;

    ~RpcTlsClient() = default;

    /**
     * @brief 建立 TCP 连接并完成 TLS 握手
     */
    galay::kernel::Task<std::expected<void, RpcError>>
    connect(std::string host, uint16_t port)
    {
        auto ctx_res = tls_detail::make_tls_context(galay::ssl::SslMethod::TLS_Client, m_tls_config);
        if (!ctx_res) {
            co_return std::unexpected(ctx_res.error());
        }

        // 先销毁旧 socket，再替换 SslContext，保持 SslContext 生命周期覆盖所有 SslSocket
        m_socket.reset();
        m_connected = false;
        m_ssl_ctx.emplace(std::move(*ctx_res));

        auto sock = std::make_unique<galay::ssl::SslSocket>(&*m_ssl_ctx, galay::kernel::IPType::IPV4);
        if (!sock->is_valid()) {
            co_return std::unexpected(RpcError(RpcErrorCode::kInternalError, "Failed to create SslSocket"));
        }
        if (auto r = sock->option().handle_non_block(); !r) {
            co_return std::unexpected(RpcError::from(r.error()));
        }
        if (m_tcp_no_delay) {
            if (auto r = sock->option().handle_tcp_no_delay(); !r) {
                co_return std::unexpected(RpcError::from(r.error()));
            }
        }
        const std::string& sni = m_tls_config.sni_hostname.empty() ? host : m_tls_config.sni_hostname;
        if (!sni.empty()) {
            if (auto r = sock->set_hostname(sni); !r) {
                co_return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest, r.error().message()));
            }
        }

        galay::kernel::Host target(galay::kernel::IPType::IPV4, host, port);
        auto conn_res = co_await sock->connect(target);
        if (!conn_res) {
            (void)co_await sock->close();
            co_return std::unexpected(RpcError::from(conn_res.error(), RpcErrorCode::kUnavailable));
        }
        auto hs_res = co_await sock->handshake();
        if (!hs_res) {
            (void)co_await sock->close();
            co_return std::unexpected(RpcError(RpcErrorCode::kUnavailable,
                                               "TLS handshake failed: " + hs_res.error().message()));
        }

        m_socket = std::move(sock);
        m_connected = true;
        co_return std::expected<void, RpcError>{};
    }

    /**
     * @brief 发起一元加密 RPC 调用
     */
    galay::kernel::Task<std::expected<RpcResponse, RpcError>>
    call(std::string service, std::string method, std::string payload)
    {
        if (!m_connected || !m_socket) {
            co_return std::unexpected(RpcError(RpcErrorCode::kConnectionClosed, "TLS RPC client not connected"));
        }

        auto lock_res = co_await m_io_mutex.lock();
        if (!lock_res) {
            co_return std::unexpected(RpcError::from(lock_res.error(), RpcErrorCode::kInternalError));
        }
        struct UnlockGuard {
            galay::kernel::AsyncMutex* mutex;
            ~UnlockGuard() {
                if (mutex != nullptr) {
                    mutex->unlock();
                }
            }
        } guard{&m_io_mutex};

        if (!m_connected || !m_socket) {
            co_return std::unexpected(RpcError(RpcErrorCode::kConnectionClosed, "TLS RPC client closed"));
        }

        const uint32_t req_id = m_next_request_id.fetch_add(1, std::memory_order_relaxed);
        RpcRequest request;
        request.request_id(req_id);
        request.call_mode(RpcCallMode::UNARY);
        request.end_of_stream(true);
        request.service_name(std::move(service));
        request.method_name(std::move(method));
        request.payload(payload.data(), payload.size());

        std::vector<char> wire;
        if (auto enc = request.append_serialized(wire); !enc) {
            co_return std::unexpected(enc.error());
        }

        auto wr = co_await tls_detail::write_exact(*m_socket, wire.data(), wire.size());
        if (!wr.has_value()) {
            m_connected = false;
            co_return std::unexpected(RpcError(RpcErrorCode::kInternalError, "TLS write task failed"));
        }
        if (!wr->has_value()) {
            m_connected = false;
            co_return std::unexpected(wr->error());
        }

        char header_buf[RPC_HEADER_SIZE];
        auto hr = co_await tls_detail::read_exact(*m_socket, header_buf, RPC_HEADER_SIZE);
        if (!hr.has_value()) {
            m_connected = false;
            co_return std::unexpected(RpcError(RpcErrorCode::kInternalError, "TLS header read task failed"));
        }
        if (!hr->has_value()) {
            m_connected = false;
            co_return std::unexpected(hr->error());
        }

        RpcHeader header;
        if (!header.deserialize(header_buf) ||
            header.m_type != static_cast<uint8_t>(RpcMessageType::RESPONSE)) {
            m_connected = false;
            co_return std::unexpected(RpcError(RpcErrorCode::kInvalidResponse, "Invalid TLS RPC response header"));
        }

        std::vector<char> body(header.m_body_length);
        if (header.m_body_length > 0) {
            auto br = co_await tls_detail::read_exact(*m_socket, body.data(), body.size());
            if (!br.has_value()) {
                m_connected = false;
                co_return std::unexpected(RpcError(RpcErrorCode::kInternalError, "TLS body read task failed"));
            }
            if (!br->has_value()) {
                m_connected = false;
                co_return std::unexpected(br->error());
            }
        }

        RpcResponse response;
        response.request_id(header.m_request_id);
        response.call_mode(rpc_decode_call_mode(header.m_flags));
        response.end_of_stream(rpc_is_end_stream(header.m_flags));
        if (!response.deserialize_body(body.data(), body.size())) {
            m_connected = false;
            co_return std::unexpected(RpcError(RpcErrorCode::kInvalidResponse, "Malformed TLS RPC response body"));
        }
        if (response.request_id() != req_id) {
            m_connected = false;
            co_return std::unexpected(RpcError(RpcErrorCode::kInvalidResponse, "Mismatched TLS RPC request id"));
        }
        co_return response;
    }

    /**
     * @brief 发送 HEARTBEAT 并等待加密 pong 响应
     */
    galay::kernel::Task<std::expected<void, RpcError>> send_heartbeat()
    {
        if (!m_connected || !m_socket) {
            co_return std::unexpected(RpcError(RpcErrorCode::kConnectionClosed, "TLS RPC client not connected"));
        }

        auto lock_res = co_await m_io_mutex.lock();
        if (!lock_res) {
            co_return std::unexpected(RpcError::from(lock_res.error(), RpcErrorCode::kInternalError));
        }
        struct UnlockGuard {
            galay::kernel::AsyncMutex* mutex;
            ~UnlockGuard() {
                if (mutex != nullptr) {
                    mutex->unlock();
                }
            }
        } guard{&m_io_mutex};

        const uint32_t hb_id = m_next_request_id.fetch_add(1, std::memory_order_relaxed);
        auto frame = rpc_build_heartbeat_frame(hb_id);
        auto wr = co_await tls_detail::write_exact(*m_socket, frame.data(), frame.size());
        if (!wr.has_value() || !wr->has_value()) {
            m_connected = false;
            co_return std::unexpected(wr.has_value() ? wr->error()
                                                     : RpcError(RpcErrorCode::kInternalError, "TLS heartbeat write failed"));
        }

        char header_buf[RPC_HEADER_SIZE];
        auto hr = co_await tls_detail::read_exact(*m_socket, header_buf, RPC_HEADER_SIZE);
        if (!hr.has_value() || !hr->has_value()) {
            m_connected = false;
            co_return std::unexpected(hr.has_value() ? hr->error()
                                                     : RpcError(RpcErrorCode::kInternalError, "TLS heartbeat read failed"));
        }
        RpcHeader header;
        if (!header.deserialize(header_buf) ||
            header.m_type != static_cast<uint8_t>(RpcMessageType::HEARTBEAT) ||
            header.m_request_id != hb_id) {
            m_connected = false;
            co_return std::unexpected(RpcError(RpcErrorCode::kInvalidResponse, "Invalid TLS heartbeat pong"));
        }
        co_return std::expected<void, RpcError>{};
    }

    /**
     * @brief 执行 TLS shutdown 并关闭底层 socket
     */
    galay::kernel::Task<std::expected<void, RpcError>> close()
    {
        m_connected = false;
        if (!m_socket) {
            co_return std::expected<void, RpcError>{};
        }
        // 关闭阶段对端可能已先关闭，忽略 shutdown 错误继续关闭 fd
        (void)co_await m_socket->shutdown();
        auto close_res = co_await m_socket->close();
        m_socket.reset();
        if (!close_res) {
            co_return std::unexpected(RpcError::from(close_res.error()));
        }
        co_return std::expected<void, RpcError>{};
    }

    [[nodiscard]] bool is_connected() const noexcept { return m_connected && m_socket != nullptr; }
    [[nodiscard]] const galay::ssl::SslSocket* socket() const noexcept { return m_socket.get(); }

private:
    RpcTlsConfig m_tls_config;
    bool m_tcp_no_delay = true;
    // m_ssl_ctx 必须先于 m_socket 声明，确保 m_socket 先析构
    std::optional<galay::ssl::SslContext> m_ssl_ctx;
    std::unique_ptr<galay::ssl::SslSocket> m_socket;
    galay::kernel::AsyncMutex m_io_mutex;
    std::atomic<uint32_t> m_next_request_id{1};
    bool m_connected = false;
};

/**
 * @brief 基于 `SslSocket` 的异步加密 RPC 服务端
 */
class RpcTlsServer
{
public:
    static constexpr size_t kMaxRegisteredServices = RpcServer::kMaxRegisteredServices;

    RpcTlsServer(RpcServerConfig config, RpcTlsConfig tls_config)
        : m_config(std::move(config))
        , m_tls_config(std::move(tls_config))
        , m_runtime(galay::kernel::RuntimeBuilder()
                        .io_scheduler_count(resolve_io_scheduler_count(m_config.io_scheduler_count))
                        .parallel_scheduler_count(m_config.parallel_scheduler_count)
                        .apply_affinity(m_config.affinity)
                        .build())
    {
    }

    RpcTlsServer(const RpcTlsServer&) = delete;
    RpcTlsServer& operator=(const RpcTlsServer&) = delete;

    ~RpcTlsServer()
    {
        // 先停止运行时再析构 m_ssl_ctx，防止连接协程访问已销毁上下文
        stop();
    }

    std::expected<void, RpcError> register_service(RpcService& service)
    {
        if (m_running.load(std::memory_order_acquire)) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                            "Cannot register RPC service after server start"));
        }
        if (service.name().empty()) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest, "RPC service name is empty"));
        }
        const size_t initial_index = service_bucket_index(service.name());
        for (size_t probe = 0; probe < m_services.size(); ++probe) {
            RpcService*& slot = m_services[(initial_index + probe) % m_services.size()];
            if (slot == nullptr) {
                slot = &service;
                return {};
            }
            if (slot->name() == service.name()) {
                return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest, "Duplicate RPC service name"));
            }
        }
        return std::unexpected(RpcError(RpcErrorCode::kResourceExhausted,
                                        "RPC service registry capacity exceeded"));
    }

    std::expected<void, RpcError> start()
    {
        if (m_running.load(std::memory_order_acquire)) {
            return {};
        }
        auto ctx_res = tls_detail::make_tls_context(galay::ssl::SslMethod::TLS_Server, m_tls_config);
        if (!ctx_res) {
            return std::unexpected(ctx_res.error());
        }
        m_ssl_ctx.emplace(std::move(*ctx_res));

        auto rt_res = m_runtime.start();
        if (!rt_res) {
            return std::unexpected(RpcError(RpcErrorCode::kInternalError, rt_res.error().message()));
        }

        auto listener_res = galay::async::AsyncTcpSocket::create(galay::kernel::IPType::IPV4);
        if (!listener_res) {
            m_runtime.stop();
            return std::unexpected(RpcError::from(listener_res.error()));
        }
        auto listener = std::move(*listener_res);
        if (auto r = listener.option().handle_reuse_addr(); !r) {
            m_runtime.stop();
            return std::unexpected(RpcError::from(r.error()));
        }
        if (auto r = listener.option().handle_non_block(); !r) {
            m_runtime.stop();
            return std::unexpected(RpcError::from(r.error()));
        }
        galay::kernel::Host host(galay::kernel::IPType::IPV4, m_config.host, m_config.port);
        if (auto r = listener.bind(host); !r) {
            m_runtime.stop();
            return std::unexpected(RpcError::from(r.error()));
        }
        if (auto r = listener.listen(m_config.backlog); !r) {
            m_runtime.stop();
            return std::unexpected(RpcError::from(r.error()));
        }

        sockaddr_in bound_addr{};
        socklen_t addr_len = sizeof(bound_addr);
        if (::getsockname(listener.handle().fd, reinterpret_cast<sockaddr*>(&bound_addr), &addr_len) == 0) {
            m_bound_port = ntohs(bound_addr.sin_port);
        } else {
            m_bound_port = m_config.port;
        }

        m_listener_fds.clear();
        m_listener_fds.push_back(listener.handle().fd);
        m_running.store(true, std::memory_order_release);

        auto* scheduler = m_runtime.get_next_io_scheduler();
        if (scheduler == nullptr || !galay::kernel::schedule_task(scheduler, accept_loop(std::move(listener)))) {
            m_running.store(false, std::memory_order_release);
            shutdown_listeners();
            m_runtime.stop();
            return std::unexpected(RpcError(RpcErrorCode::kInternalError, "Failed to schedule TLS accept loop"));
        }
        return {};
    }

    void stop()
    {
        if (m_running.exchange(false, std::memory_order_acq_rel)) {
            shutdown_listeners();
            m_runtime.stop();
        }
    }

    [[nodiscard]] bool is_running() const noexcept { return m_running.load(std::memory_order_acquire); }
    [[nodiscard]] uint16_t bound_port() const noexcept { return m_bound_port; }
    galay::kernel::Runtime& runtime() noexcept { return m_runtime; }

private:
    static constexpr uint64_t kFnvOffset = 1469598103934665603ull;
    static constexpr uint64_t kFnvPrime = 1099511628211ull;

    static size_t service_bucket_index(std::string_view name) noexcept
    {
        uint64_t h = kFnvOffset;
        for (unsigned char ch : name) {
            h ^= static_cast<uint64_t>(ch);
            h *= kFnvPrime;
        }
        return static_cast<size_t>(h % kMaxRegisteredServices);
    }

    std::expected<RpcMethodHandler*, RpcErrorCode> resolve_method(const RpcRequest& req)
    {
        const size_t initial = service_bucket_index(req.service_name());
        for (size_t probe = 0; probe < m_services.size(); ++probe) {
            RpcService* svc = m_services[(initial + probe) % m_services.size()];
            if (svc == nullptr) {
                break;
            }
            if (svc->name() == req.service_name()) {
                auto* handler = svc->find_method(req.method_name(), req.call_mode());
                if (handler == nullptr) {
                    return std::unexpected(RpcErrorCode::kMethodNotFound);
                }
                return handler;
            }
        }
        return std::unexpected(RpcErrorCode::kServiceNotFound);
    }

    void shutdown_listeners() noexcept
    {
        for (int fd : m_listener_fds) {
            if (fd >= 0) {
                int rc = 0;
                do {
                    rc = ::shutdown(fd, SHUT_RDWR);
                } while (rc < 0 && errno == EINTR);
                (void)rc; // 停机唤醒 accept 时忽略已关闭错误
            }
        }
        m_listener_fds.clear();
    }

    galay::kernel::Task<void> accept_loop(galay::async::AsyncTcpSocket listener)
    {
        while (m_running.load(std::memory_order_acquire)) {
            galay::kernel::Host client_host;
            auto acc = co_await listener.accept(&client_host);
            if (!acc) {
                continue;
            }
            auto* scheduler = m_runtime.get_next_io_scheduler();
            if (scheduler == nullptr ||
                !galay::kernel::schedule_task(scheduler, handle_tls_connection(*acc))) {
                galay::async::AsyncTcpSocket fallback(*acc);
                (void)co_await fallback.close();
            }
        }
        (void)co_await listener.close();
        co_return;
    }

    galay::kernel::Task<void> handle_tls_connection(GHandle accepted_handle)
    {
        galay::ssl::SslSocket sock(&*m_ssl_ctx, accepted_handle);
        if (!sock.is_valid()) {
            galay::async::AsyncTcpSocket fallback(accepted_handle);
            (void)co_await fallback.close();
            co_return;
        }
        (void)sock.option().handle_non_block();
        if (m_config.tcp_no_delay) {
            (void)sock.option().handle_tcp_no_delay();
        }

        auto hs = co_await sock.handshake();
        if (!hs) {
            (void)co_await sock.close();
            co_return;
        }

        std::vector<char> body_buf;
        std::vector<char> write_buf;
        while (m_running.load(std::memory_order_acquire)) {
            char header_buf[RPC_HEADER_SIZE];
            auto hr = co_await tls_detail::read_exact(sock, header_buf, RPC_HEADER_SIZE);
            if (!hr.has_value() || !hr->has_value()) {
                break;
            }

            RpcHeader header;
            if (!header.deserialize(header_buf)) {
                break;
            }

            if (header.m_type == static_cast<uint8_t>(RpcMessageType::HEARTBEAT)) {
                auto pong = rpc_build_heartbeat_frame(header.m_request_id);
                auto wr = co_await tls_detail::write_exact(sock, pong.data(), pong.size());
                if (!wr.has_value() || !wr->has_value()) {
                    break;
                }
                continue;
            }

            if (header.m_type != static_cast<uint8_t>(RpcMessageType::REQUEST) ||
                (header.m_reserved & static_cast<uint8_t>(~RPC_RESERVED_KNOWN_MASK)) != 0) {
                break;
            }

            body_buf.resize(header.m_body_length);
            if (header.m_body_length > 0) {
                auto br = co_await tls_detail::read_exact(sock, body_buf.data(), body_buf.size());
                if (!br.has_value() || !br->has_value()) {
                    break;
                }
            }

            RpcRequest request;
            request.request_id(header.m_request_id);
            request.call_mode(rpc_decode_call_mode(header.m_flags));
            request.end_of_stream(rpc_is_end_stream(header.m_flags));
            const bool has_metadata = (header.m_reserved & RPC_RESERVED_METADATA) != 0;
            if (!request.deserialize_body(body_buf.data(), body_buf.size(), has_metadata)) {
                break;
            }

            RpcResponse response;
            response.reset(request.request_id(), request.call_mode(), true, RpcErrorCode::kOk);

            if (m_config.interceptor) {
                auto decision = m_config.interceptor(request);
                if (!decision) {
                    response.error_code(decision.error().code());
                    const auto& msg = decision.error().message();
                    response.payload(msg.data(), msg.size());
                } else {
                    auto handler = resolve_method(request);
                    if (!handler) {
                        response.error_code(handler.error());
                    } else {
                        RpcContext ctx(request, response);
                        co_await (**handler)(ctx);
                    }
                }
            } else {
                auto handler = resolve_method(request);
                if (!handler) {
                    response.error_code(handler.error());
                } else {
                    RpcContext ctx(request, response);
                    co_await (**handler)(ctx);
                }
            }

            write_buf.clear();
            if (!response.append_serialized(write_buf).has_value()) {
                break;
            }
            auto wr = co_await tls_detail::write_exact(sock, write_buf.data(), write_buf.size());
            if (!wr.has_value() || !wr->has_value()) {
                break;
            }
        }

        (void)co_await sock.shutdown();
        (void)co_await sock.close();
        co_return;
    }

    RpcServerConfig m_config;
    RpcTlsConfig m_tls_config;
    // m_ssl_ctx 必须先于 m_runtime 声明，确保所有连接协程退出后再销毁上下文
    std::optional<galay::ssl::SslContext> m_ssl_ctx;
    galay::kernel::Runtime m_runtime;
    std::array<RpcService*, kMaxRegisteredServices> m_services{};
    std::vector<int> m_listener_fds;
    std::atomic<bool> m_running{false};
    uint16_t m_bound_port = 0;
};

#endif // GALAY_SSL_FEATURE_ENABLED

} // namespace galay::rpc

#endif // GALAY_RPC_TLS_H
