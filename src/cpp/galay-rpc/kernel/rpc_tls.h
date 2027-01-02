/**
 * @file rpc_tls.h
 * @brief RPC TLS 传输层（基于 AsyncByteStream / SslSocket）
 * @author galay-rpc
 * @version 2.0.0
 */

#ifndef GALAY_RPC_TLS_H
#define GALAY_RPC_TLS_H

#include <atomic>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(GALAY_SSL_FEATURE_ENABLED)
#include "../common/rpc_log.h"
#include "../details/rpc_server_core.h"
#include "../details/rpc_spin_guard.h"
#include "../protoc/rpc_error.h"
#include "../protoc/rpc_message.h"
#include "rpc_call.h"
#include "rpc_interceptor.h"
#include "rpc_server.h"
#include "rpc_service.h"
#include "../../galay-kernel/async/async_byte_stream.h"
#include "../../galay-kernel/async/async_dns.h"
#include "../../galay-kernel/async/async_mutex.h"
#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-kernel/core/runtime.h"
#include "../../galay-ssl/async/ssl_socket.h"
#include "../../galay-ssl/ssl/ssl_context.h"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <type_traits>
#include <sys/socket.h>
#endif

namespace galay::rpc
{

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

inline bool rpc_tls_compiled() noexcept {
#if defined(GALAY_SSL_FEATURE_ENABLED)
    return true;
#else
    return false;
#endif
}

#if defined(GALAY_SSL_FEATURE_ENABLED)

using namespace galay::kernel;
using namespace galay::async;

namespace tls_detail
{

inline std::optional<std::chrono::milliseconds>
remaining_timeout_ms(const std::optional<RpcClock::time_point>& deadline) noexcept {
    if (!deadline.has_value()) {
        return std::nullopt;
    }
    const auto now = RpcClock::now();
    if (now >= *deadline) {
        return std::chrono::milliseconds(0);
    }
    const auto diff = *deadline - now;
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(diff);
    return (ms.count() == 0 && diff.count() > 0) ? std::chrono::milliseconds(1) : ms;
}

template<typename ErrT>
inline bool is_stream_timeout_error(const ErrT& err) noexcept {
    using CleanErr = std::remove_cvref_t<ErrT>;
    if constexpr (std::is_same_v<CleanErr, galay::ssl::SslError>) {
        return err.code() == galay::ssl::SslErrorCode::kTimeout ||
               err.code() == galay::ssl::SslErrorCode::kHandshakeTimeout;
    } else if constexpr (std::is_same_v<CleanErr, IOError>) {
        return IOError::contains(err.code(), kTimeout);
    } else {
        return false;
    }
}

template<typename TaskRes>
inline auto unwrap_task(TaskRes&& res, const char* msg = "TLS task failed")
    -> std::remove_cvref_t<decltype(*std::forward<TaskRes>(res))> {
    if (!res.has_value()) {
        return std::unexpected(RpcError(RpcErrorCode::kInternalError, msg));
    }
    return *std::forward<TaskRes>(res);
}

inline constexpr size_t kInitialBodyChunk = 64 * 1024;
inline constexpr size_t kMaxRetainedBufferCapacity = 64 * 1024;

inline void shrink_buffer_if_oversized(std::vector<char>& buf,
                                       size_t limit = kMaxRetainedBufferCapacity) noexcept {
    if (buf.capacity() > limit) {
        std::vector<char>().swap(buf);
    } else {
        buf.clear();
    }
}

inline void shutdown_raw_fd(int fd, const char* stage) noexcept {
    if (fd < 0) {
        return;
    }
    int rc = 0;
    do {
        rc = ::shutdown(fd, SHUT_RDWR);
    } while (rc < 0 && errno == EINTR);
    if (rc < 0 && errno != ENOTCONN && errno != EBADF) {
        RPC_LOG_DEBUG("[tls] [shutdown-fd] [fail]", "stage={} fd={} errno={}", stage, fd, errno);
    }
}

template<bool IsWrite, AsyncByteStream Stream, typename BytePtr>
inline Task<std::expected<void, RpcError>>
transfer_exact(Stream& stream, BytePtr buf, size_t len, std::optional<RpcClock::time_point> deadline) {
    if (len == 0) {
        co_return std::expected<void, RpcError>{};
    }

    if constexpr ((IsWrite && requires { stream.write_all(buf, len); }) ||
                  (!IsWrite && requires { stream.read_exact(buf, len); })) {
        auto make_exact_op = [&]() {
            if constexpr (IsWrite) {
                return stream.write_all(buf, len);
            } else {
                return stream.read_exact(buf, len);
            }
        };
        using ExactResult = decltype(make_exact_op().await_resume());
        std::optional<ExactResult> exact_res;
        if (deadline.has_value()) {
            const auto rem = remaining_timeout_ms(deadline);
            if (rem->count() <= 0) {
                co_return std::unexpected(
                    RpcError(RpcErrorCode::kDeadlineExceeded, "TLS RPC call deadline exceeded"));
            }
            if constexpr (requires { make_exact_op().timeout(*rem); }) {
                exact_res.emplace(co_await make_exact_op().timeout(*rem));
            }
        }
        if (!exact_res.has_value()) {
            exact_res.emplace(co_await make_exact_op());
        }
        if (!exact_res->has_value()) {
            const auto fallback = IsWrite ? RpcErrorCode::kInternalError : RpcErrorCode::kConnectionClosed;
            const auto code = (deadline.has_value() && is_stream_timeout_error(exact_res->error()))
                ? RpcErrorCode::kDeadlineExceeded
                : fallback;
            co_return std::unexpected(RpcError(code, exact_res->error().message()));
        }
        co_return std::expected<void, RpcError>{};
    }

    auto make_op = [&](size_t offset) {
        if constexpr (IsWrite) {
            return stream.send(buf + offset, len - offset);
        } else {
            return stream.recv(buf + offset, len - offset);
        }
    };
    using IoResult = decltype(make_op(0).await_resume());

    size_t done = 0;
    while (done < len) {
        std::optional<IoResult> io_res;
        if (deadline.has_value()) {
            const auto rem = remaining_timeout_ms(deadline);
            if (rem->count() <= 0) {
                co_return std::unexpected(RpcError(RpcErrorCode::kDeadlineExceeded, "TLS RPC call deadline exceeded"));
            }
            if constexpr (requires { make_op(0).timeout(*rem); }) {
                io_res.emplace(co_await make_op(done).timeout(*rem));
            }
        }
        if (!io_res.has_value()) {
            io_res.emplace(co_await make_op(done));
        }
        if (!io_res->has_value()) {
            const auto fallback = IsWrite ? RpcErrorCode::kInternalError : RpcErrorCode::kConnectionClosed;
            const auto code = (deadline.has_value() && is_stream_timeout_error(io_res->error()))
                ? RpcErrorCode::kDeadlineExceeded
                : fallback;
            co_return std::unexpected(RpcError(code, io_res->error().message()));
        }
        const size_t n = **io_res;
        if (n == 0) {
            co_return std::unexpected(RpcError(
                RpcErrorCode::kConnectionClosed,
                IsWrite ? "TLS write returned zero bytes" : "TLS peer closed connection"));
        }
        done += n;
    }
    co_return std::expected<void, RpcError>{};
}

template<AsyncByteStream Stream>
inline Task<std::expected<void, RpcError>>
read_exact(Stream& stream, char* dst, size_t len, std::optional<RpcClock::time_point> deadline = std::nullopt) {
    return transfer_exact<false>(stream, dst, len, deadline);
}

template<AsyncByteStream Stream>
inline Task<std::expected<void, RpcError>>
write_exact(Stream& stream, const char* src, size_t len, std::optional<RpcClock::time_point> deadline = std::nullopt) {
    return transfer_exact<true>(stream, src, len, deadline);
}

template<AsyncByteStream Stream>
inline Task<std::expected<RpcHeader, RpcError>>
read_rpc_frame(Stream& stream,
               std::vector<char>& body_out,
               std::optional<RpcMessageType> expected_type = std::nullopt,
               std::optional<RpcClock::time_point> deadline = std::nullopt) {
    char header_buf[RPC_HEADER_SIZE];
    if (auto hr = unwrap_task(co_await read_exact(stream, header_buf, RPC_HEADER_SIZE, deadline)); !hr) {
        co_return std::unexpected(hr.error());
    }
    RpcHeader header;
    if (!header.deserialize(header_buf) ||
        (header.m_reserved & static_cast<uint8_t>(~RPC_RESERVED_KNOWN_MASK)) != 0 ||
        header.m_body_length > RPC_MAX_BODY_SIZE ||
        (header.m_type == static_cast<uint8_t>(RpcMessageType::HEARTBEAT) && header.m_body_length != 0) ||
        (expected_type.has_value()
             ? header.m_type != static_cast<uint8_t>(*expected_type)
             : (header.m_type != static_cast<uint8_t>(RpcMessageType::REQUEST) &&
                header.m_type != static_cast<uint8_t>(RpcMessageType::HEARTBEAT)))) {
        const auto code = expected_type.has_value() ? RpcErrorCode::kInvalidResponse : RpcErrorCode::kInvalidRequest;
        co_return std::unexpected(RpcError(code, "Invalid TLS RPC frame header"));
    }
    const size_t body_len = static_cast<size_t>(header.m_body_length);
    body_out.clear();
    if (body_len > 0) {
        size_t filled = 0;
        size_t chunk_cap = std::min(body_len, kInitialBodyChunk);
        while (filled < body_len) {
            const size_t target_size = std::min(body_len, chunk_cap);
            body_out.resize(target_size);
            const size_t to_read = target_size - filled;
            if (auto br = unwrap_task(co_await read_exact(stream, body_out.data() + filled, to_read, deadline)); !br) {
                body_out.resize(filled);
                co_return std::unexpected(br.error());
            }
            filled = target_size;
            if (chunk_cap < body_len) {
                chunk_cap = (chunk_cap > body_len / 2) ? body_len : (chunk_cap * 2);
            }
        }
    }
    co_return header;
}

template<AsyncByteStream Stream, typename Message>
inline Task<std::expected<void, RpcError>>
write_rpc_message(Stream& stream,
                  const Message& message,
                  std::vector<char>& wire_buf,
                  std::optional<RpcClock::time_point> deadline = std::nullopt,
                  bool* io_started = nullptr) {
    wire_buf.clear();
    if (auto enc = message.append_serialized(wire_buf); !enc) {
        co_return std::unexpected(enc.error());
    }
    if (io_started != nullptr) {
        *io_started = true;
    }
    co_return unwrap_task(co_await write_exact(stream, wire_buf.data(), wire_buf.size(), deadline));
}

template<AsyncByteStream Stream>
inline Task<std::expected<void, RpcError>>
write_heartbeat_frame(Stream& stream,
                      uint32_t request_id,
                      std::optional<RpcClock::time_point> deadline = std::nullopt) {
    auto frame = rpc_build_heartbeat_frame(request_id);
    co_return unwrap_task(co_await write_exact(stream, frame.data(), frame.size(), deadline));
}

inline std::expected<galay::ssl::SslContext, RpcError>
make_tls_context(galay::ssl::SslMethod method, const RpcTlsConfig& tls_cfg) {
    galay::ssl::SslContext ctx(method);
    if (!ctx.is_valid()) {
        return std::unexpected(RpcError(RpcErrorCode::kInternalError,
                                        "Failed to initialize SSL context: " + ctx.error().message()));
    }
    auto check_load = [](std::expected<void, galay::ssl::SslError> r, RpcErrorCode code, const char* prefix)
        -> std::expected<void, RpcError> {
        return r ? std::expected<void, RpcError>{}
                 : std::unexpected(RpcError(code, std::string(prefix) + r.error().message()));
    };
    if (!tls_cfg.cert_path.empty()) {
        if (auto r = check_load(ctx.load_certificate(tls_cfg.cert_path),
                                RpcErrorCode::kInvalidRequest, "Failed to load TLS certificate: "); !r) {
            return std::unexpected(r.error());
        }
    }
    if (!tls_cfg.key_path.empty()) {
        if (auto r = check_load(ctx.load_private_key(tls_cfg.key_path),
                                RpcErrorCode::kInvalidRequest, "Failed to load TLS private key: "); !r) {
            return std::unexpected(r.error());
        }
    }
    if (!tls_cfg.ca_path.empty()) {
        if (auto r = check_load(ctx.load_ca_certificate(tls_cfg.ca_path),
                                RpcErrorCode::kInvalidRequest, "Failed to load TLS CA certificate: "); !r) {
            return std::unexpected(r.error());
        }
    } else if (method == galay::ssl::SslMethod::TLS_Client && tls_cfg.verify_peer) {
        if (auto r = check_load(ctx.use_default_ca(),
                                RpcErrorCode::kInternalError, "Failed to load default CA: "); !r) {
            return std::unexpected(r.error());
        }
    }

    if (tls_cfg.verify_peer) {
        const auto verify_mode = method == galay::ssl::SslMethod::TLS_Server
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
        if (auto ktls_res = ctx.enable_ktls(true); !ktls_res) {
            RPC_LOG_DEBUG("[tls] [ktls] [fallback]", "reason={}", ktls_res.error().message());
        }
    }
    return ctx;
}

inline Task<void>
close_ssl_socket_logged(galay::ssl::SslSocket& sock, const char* stage, bool send_close_notify) {
    if (send_close_notify) {
        if (auto sd_res = co_await sock.shutdown(); !sd_res) {
            RPC_LOG_DEBUG("[tls] [shutdown] [skip]", "stage={} reason={}", stage, sd_res.error().message());
        }
    }
    if (auto cl_res = co_await sock.close(); !cl_res) {
        RPC_LOG_DEBUG("[tls] [close] [fail]", "stage={} reason={}", stage, cl_res.error().message());
    }
    co_return;
}

inline Task<void> close_tcp_socket_logged(AsyncTcpSocket& sock, const char* stage) {
    if (auto cl_res = co_await sock.close(); !cl_res) {
        RPC_LOG_DEBUG("[tls] [tcp-close] [fail]", "stage={} reason={}", stage, cl_res.error().message());
    }
    co_return;
}

} // namespace tls_detail

class RpcTlsClient {
public:
    explicit RpcTlsClient(RpcTlsConfig tls_config = {}, bool tcp_no_delay = true)
        : m_tls_config(std::move(tls_config)), m_tcp_no_delay(tcp_no_delay) {}

    RpcTlsClient(const RpcTlsClient&) = delete;
    RpcTlsClient& operator=(const RpcTlsClient&) = delete;
    RpcTlsClient(RpcTlsClient&&) = delete;
    RpcTlsClient& operator=(RpcTlsClient&&) = delete;
    ~RpcTlsClient() = default;

    Task<std::expected<void, RpcError>> connect(std::string host, uint16_t port);

    Task<std::expected<RpcResponse, RpcError>>
    call(std::string service, std::string method, std::string payload, const RpcCallOptions& options = {});

    Task<std::expected<void, RpcError>> send_heartbeat(const RpcCallOptions& options = {});

    Task<std::expected<void, RpcError>> close();

    [[nodiscard]] bool is_connected() const noexcept {
        return m_connected.load(std::memory_order_acquire);
    }
    [[nodiscard]] const galay::ssl::SslSocket* socket() const noexcept { return m_socket.get(); }

private:
    struct UnlockGuard {
        AsyncMutex* mutex;
        ~UnlockGuard() {
            if (mutex != nullptr) {
                mutex->unlock();
            }
        }
    };

    using RawFdSpinGuard = detail::SpinGuard;

    class IoActiveGuard {
    public:
        IoActiveGuard() noexcept = default;
        IoActiveGuard(RpcTlsClient* client, bool require_completion) noexcept
            : m_client(client)
            , m_require_completion(require_completion) {}
        IoActiveGuard(const IoActiveGuard&) = delete;
        IoActiveGuard& operator=(const IoActiveGuard&) = delete;
        IoActiveGuard(IoActiveGuard&& other) noexcept
            : m_client(std::exchange(other.m_client, nullptr))
            , m_require_completion(other.m_require_completion)
            , m_completed_cleanly(other.m_completed_cleanly) {}
        IoActiveGuard& operator=(IoActiveGuard&&) = delete;
        ~IoActiveGuard() { release(); }

        void mark_completed() noexcept { m_completed_cleanly = true; }

        void release() noexcept {
            if (auto* client = std::exchange(m_client, nullptr); client != nullptr) {
                RawFdSpinGuard lock(client->m_fd_lock);
                client->m_io_active = false;
                if (m_require_completion && !m_completed_cleanly) {
                    // 外部 .timeout() 或任务取消导致中途退出时，必须在释放锁前毒化连接，防止帧错位。
                    client->m_connected.store(false, std::memory_order_release);
                    tls_detail::shutdown_raw_fd(client->m_raw_fd, "client-incomplete-io");
                }
            }
        }

    private:
        RpcTlsClient* m_client = nullptr;
        bool m_require_completion = false;
        bool m_completed_cleanly = false;
    };

    IoActiveGuard enter_raw_fd_io(int fd) noexcept {
        RawFdSpinGuard lock(m_fd_lock);
        m_raw_fd = fd;
        m_io_active = true;
        return IoActiveGuard(this, false);
    }

    std::optional<IoActiveGuard> try_enter_connected_io() noexcept {
        RawFdSpinGuard lock(m_fd_lock);
        if (!m_connected.load(std::memory_order_acquire) || !m_socket) {
            return std::nullopt;
        }
        m_io_active = true;
        return IoActiveGuard(this, true);
    }

    void clear_raw_fd() noexcept {
        RawFdSpinGuard lock(m_fd_lock);
        m_raw_fd = -1;
        m_io_active = false;
    }

    std::optional<RpcError> configure_client_socket(galay::ssl::SslSocket& sock, const std::string& sni) const {
        if (auto r = sock.option().handle_non_block(); !r) {
            return RpcError::from(r.error());
        }
        if (m_tcp_no_delay) {
            if (auto r = sock.option().handle_tcp_no_delay(); !r) {
                return RpcError::from(r.error());
            }
        }
        if (!sni.empty()) {
            if (auto r = sock.set_hostname(sni); !r) {
                return RpcError(RpcErrorCode::kInvalidRequest, r.error().message());
            }
        }
        return std::nullopt;
    }

    std::expected<void, RpcError>
    check_call_preconditions(const std::optional<RpcCancellationToken>& cancel_token,
                             const std::optional<RpcClock::time_point>& deadline,
                             const char* disconnected_msg) const {
        if (cancel_token.has_value() && cancel_token->cancelled()) {
            return std::unexpected(RpcError(RpcErrorCode::kCancelled, "TLS RPC call cancelled"));
        }
        if (deadline.has_value() && RpcClock::now() >= *deadline) {
            return std::unexpected(RpcError(RpcErrorCode::kDeadlineExceeded, "TLS RPC call deadline exceeded"));
        }
        if (!is_connected()) {
            return std::unexpected(RpcError(RpcErrorCode::kConnectionClosed, disconnected_msg));
        }
        return {};
    }

    Task<std::expected<void, RpcError>>
    acquire_io_lock(const std::optional<RpcClock::time_point>& deadline = std::nullopt);

    void mark_disconnected_and_abort() noexcept {
        RawFdSpinGuard lock(m_fd_lock);
        m_connected.store(false, std::memory_order_release);
        tls_detail::shutdown_raw_fd(m_raw_fd, "client-abort");
    }

    bool mark_disconnected_and_abort_if_busy() noexcept {
        RawFdSpinGuard lock(m_fd_lock);
        m_connected.store(false, std::memory_order_release);
        if (m_io_active && m_raw_fd >= 0) {
            tls_detail::shutdown_raw_fd(m_raw_fd, "client-abort");
            return true;
        }
        return false;
    }

    RpcTlsConfig m_tls_config;
    bool m_tcp_no_delay = true;
    std::optional<galay::ssl::SslContext> m_ssl_ctx; // 先于 m_socket 声明，确保 m_socket 先析构并跨重连缓存会话
    std::unique_ptr<galay::ssl::SslSocket> m_socket;
    std::vector<char> m_wire_scratch;
    std::vector<char> m_body_scratch;
    AsyncMutex m_io_mutex;
    mutable std::atomic_flag m_fd_lock = ATOMIC_FLAG_INIT;
    int m_raw_fd = -1;
    bool m_io_active = false;
    std::atomic<uint32_t> m_next_request_id{1};
    std::atomic<bool> m_connected{false};
};

class RpcTlsServer {
public:
    static constexpr size_t kMaxRegisteredServices =
        detail::RpcServiceRegistry::kMaxRegisteredServices;

    RpcTlsServer(RpcServerConfig config, RpcTlsConfig tls_config)
        : m_config(std::move(config))
        , m_tls_config(std::move(tls_config))
        , m_core(m_config.io_scheduler_count,
                 m_config.parallel_scheduler_count,
                 m_config.affinity) {}

    RpcTlsServer(const RpcTlsServer&) = delete;
    RpcTlsServer& operator=(const RpcTlsServer&) = delete;
    ~RpcTlsServer() { stop(); }

    std::expected<void, RpcError> register_service(RpcService& service) {
        return m_services.register_service(service, is_running());
    }

    std::expected<void, RpcError> start() {
        if (is_running()) {
            return {};
        }
        if (m_core.has_active_tasks()) {
            return std::unexpected(
                RpcError(RpcErrorCode::kUnavailable, "RPC server shutdown is in progress"));
        }
        auto ctx_res = tls_detail::make_tls_context(galay::ssl::SslMethod::TLS_Server, m_tls_config);
        if (!ctx_res) {
            return std::unexpected(ctx_res.error());
        }
        m_ssl_ctx.emplace(std::move(*ctx_res));

        return m_core.start(
            m_config.host,
            m_config.port,
            m_config.backlog,
            "tls-server",
            [this](GHandle handle, Scheduler* scheduler, bool pre_counted) {
                return handle_tls_connection(handle, scheduler, pre_counted);
            });
    }

    bool request_stop() noexcept {
        return m_core.request_stop();
    }

    void stop() {
        m_core.stop("tls-server", m_config.port);
    }

    [[nodiscard]] bool is_running() const noexcept { return m_core.is_running(); }
    [[nodiscard]] uint16_t bound_port() const noexcept { return m_core.bound_port(); }
    Runtime& runtime() noexcept { return m_core.runtime(); }
    [[nodiscard]] std::optional<RpcError> last_error() const noexcept { return m_core.last_error(); }

private:
    std::expected<RpcMethodHandler*, RpcErrorCode> resolve_method(const RpcRequest& req) const noexcept {
        return m_services.resolve_method_handler(req);
    }

    Task<void> handle_tls_connection(GHandle accepted_handle,
                                     Scheduler* scheduler = nullptr,
                                     bool pre_counted = false);

    RpcServerConfig m_config;
    RpcTlsConfig m_tls_config;
    detail::RpcServiceRegistry m_services;
    std::optional<galay::ssl::SslContext> m_ssl_ctx; // 先于 m_core 声明，确保 m_core.runtime() 先排空销毁挂起协程
    detail::RpcServerCore m_core;
};

#endif // GALAY_SSL_FEATURE_ENABLED

} // namespace galay::rpc

#endif // GALAY_RPC_TLS_H
