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
#include "../details/kqueue_listener.h"
#include "../protoc/rpc_error.h"
#include "../protoc/rpc_message.h"
#include "../utils/runtime_compat.h"
#include "rpc_call.h"
#include "rpc_interceptor.h"
#include "rpc_server.h"
#include "rpc_service.h"
#include "../../galay-kernel/async/async_byte_stream.h"
#include "../../galay-kernel/async/async_dns.h"
#include "../../galay-kernel/async/async_mutex.h"
#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-kernel/common/sleep.hpp"
#include "../../galay-kernel/core/runtime.h"
#include <cerrno>
#include "../../galay-ssl/async/ssl_socket.h"
#include "../../galay-ssl/ssl/ssl_context.h"

#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <type_traits>
#include <netinet/in.h>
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

inline void spin_pause() noexcept {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield" ::: "memory");
#endif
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
    body_out.resize(header.m_body_length);
    if (header.m_body_length > 0) {
        if (auto br = unwrap_task(co_await read_exact(stream, body_out.data(), body_out.size(), deadline)); !br) {
            co_return std::unexpected(br.error());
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

    Task<std::expected<void, RpcError>> connect(std::string host, uint16_t port) {
        auto resolved_res = co_await galay::kernel::async_resolve_host(host, port, IPType::AUTO);
        if (!resolved_res.has_value()) {
            co_return std::unexpected(
                RpcError::from(resolved_res.error(), RpcErrorCode::kUnavailable));
        }

        const bool aborted_inflight = mark_disconnected_and_abort_if_busy();
        if (auto lock_err = tls_detail::unwrap_task(co_await acquire_io_lock()); !lock_err) {
            co_return std::unexpected(lock_err.error());
        }
        UnlockGuard guard{&m_io_mutex};

        if (!m_ssl_ctx.has_value()) {
            auto ctx_res = tls_detail::make_tls_context(galay::ssl::SslMethod::TLS_Client, m_tls_config);
            if (!ctx_res) {
                co_return std::unexpected(ctx_res.error());
            }
            m_ssl_ctx.emplace(std::move(*ctx_res));
        }

        m_connected.store(false, std::memory_order_release);
        if (m_socket) {
            if (!aborted_inflight && m_socket->is_handshake_completed()) {
                IoActiveGuard io_guard = enter_raw_fd_io(m_socket->handle().fd);
                if (auto sd_res = co_await m_socket->shutdown(); !sd_res) {
                    RPC_LOG_DEBUG("[tls] [reconnect-cleanup] [shutdown-skip]",
                                  "reason={}",
                                  sd_res.error().message());
                }
            }
            clear_raw_fd();
            if (auto cl_res = co_await m_socket->close(); !cl_res) {
                RPC_LOG_DEBUG("[tls] [reconnect-cleanup] [close-fail]",
                              "reason={}",
                              cl_res.error().message());
            }
            m_socket.reset();
        } else {
            clear_raw_fd();
        }

        const IPType sock_ip_type = resolved_res->is_ipv6() ? IPType::IPV6 : IPType::IPV4;
        auto sock = std::make_unique<galay::ssl::SslSocket>(&*m_ssl_ctx, sock_ip_type);
        if (!sock->is_valid()) {
            co_return std::unexpected(RpcError(RpcErrorCode::kInternalError, "Failed to create SslSocket"));
        }

        std::string_view raw_sni = m_tls_config.sni_hostname.empty()
            ? std::string_view(host)
            : std::string_view(m_tls_config.sni_hostname);
        if (raw_sni.size() >= 2 && raw_sni.front() == '[' && raw_sni.back() == ']') {
            raw_sni.remove_prefix(1);
            raw_sni.remove_suffix(1);
        }
        const std::string sni(raw_sni);
        std::optional<RpcError> err = configure_client_socket(*sock, sni);
        if (!err.has_value()) {
            IoActiveGuard connect_io_guard = enter_raw_fd_io(sock->handle().fd);
            if (auto conn_res = co_await sock->connect(*resolved_res); !conn_res) {
                err.emplace(RpcError::from(conn_res.error(), RpcErrorCode::kUnavailable));
            } else if (auto hs_res = co_await sock->handshake(); !hs_res) {
                err.emplace(RpcError(RpcErrorCode::kUnavailable, "TLS handshake failed: " + hs_res.error().message()));
            }
        }
        if (err.has_value()) {
            clear_raw_fd();
            co_await tls_detail::close_ssl_socket_logged(*sock, "client-connect", false);
            co_return std::unexpected(std::move(*err));
        }

        m_socket = std::move(sock);
        {
            RawFdSpinGuard fd_lock(m_fd_lock);
            m_raw_fd = m_socket->handle().fd;
            m_connected.store(true, std::memory_order_release);
        }
        co_return std::expected<void, RpcError>{};
    }

    Task<std::expected<RpcResponse, RpcError>>
    call(std::string service, std::string method, std::string payload, const RpcCallOptions& options = {}) {
        const auto cancel_token = options.cancellation_token();
        const auto deadline = options.effective_deadline(RpcClock::now());
        if (auto pre = check_call_preconditions(cancel_token, deadline, "TLS RPC client not connected"); !pre) {
            co_return std::unexpected(pre.error());
        }
        if (auto lock_err = tls_detail::unwrap_task(co_await acquire_io_lock(deadline)); !lock_err) {
            co_return std::unexpected(lock_err.error());
        }
        UnlockGuard guard{&m_io_mutex};
        if (auto post = check_call_preconditions(cancel_token, deadline, "TLS RPC client closed"); !post) {
            co_return std::unexpected(post.error());
        }
        auto io_guard = try_enter_connected_io();
        if (!io_guard.has_value()) {
            co_return std::unexpected(RpcError(RpcErrorCode::kConnectionClosed, "TLS RPC client closed"));
        }

        const uint32_t req_id = m_next_request_id.fetch_add(1, std::memory_order_relaxed);
        m_wire_scratch.clear();
        if (auto enc = detail::serialize_request_frame_into(
                m_wire_scratch,
                req_id,
                RpcCallMode::UNARY,
                true,
                service,
                method,
                options.metadata(),
                payload.data(),
                payload.size());
            !enc.has_value()) {
            io_guard->mark_completed();
            co_return std::unexpected(enc.error());
        }

        bool cancelled_during_io = false;
        RpcCancellationRegistration cancel_reg;
        if (cancel_token.has_value()) {
            cancel_reg = cancel_token->register_callback([this, &cancelled_during_io]() noexcept {
                cancelled_during_io = true;
                mark_disconnected_and_abort();
            });
            if (cancelled_during_io) {
                io_guard->mark_completed();
                co_return std::unexpected(RpcError(RpcErrorCode::kCancelled, "TLS RPC call cancelled"));
            }
        }
        auto fail_io = [&](RpcError fallback) -> std::unexpected<RpcError> {
            mark_disconnected_and_abort();
            if (cancelled_during_io || (cancel_token.has_value() && cancel_token->cancelled())) {
                return std::unexpected(RpcError(RpcErrorCode::kCancelled, "TLS RPC call cancelled"));
            }
            return std::unexpected(std::move(fallback));
        };

        if (auto wr = tls_detail::unwrap_task(
                co_await tls_detail::write_exact(*m_socket, m_wire_scratch.data(), m_wire_scratch.size(), deadline));
            !wr) {
            co_return fail_io(wr.error());
        }

        m_body_scratch.clear();
        auto frame_res = tls_detail::unwrap_task(
            co_await tls_detail::read_rpc_frame(*m_socket, m_body_scratch, RpcMessageType::RESPONSE, deadline));
        if (!frame_res.has_value()) {
            co_return fail_io(frame_res.error());
        }
        cancel_reg.deactivate();
        if (cancelled_during_io) {
            mark_disconnected_and_abort();
            co_return std::unexpected(RpcError(RpcErrorCode::kCancelled, "TLS RPC call cancelled"));
        }

        const RpcHeader& header = *frame_res;
        if ((header.m_reserved & RPC_RESERVED_METADATA) != 0) {
            mark_disconnected_and_abort();
            co_return std::unexpected(
                RpcError(RpcErrorCode::kInvalidResponse, "Unexpected metadata flag in TLS RPC response"));
        }
        RpcResponse response;
        response.request_id(header.m_request_id);
        response.call_mode(rpc_decode_call_mode(header.m_flags));
        response.end_of_stream(rpc_is_end_stream(header.m_flags));
        if (!response.deserialize_body(m_body_scratch.data(), m_body_scratch.size())) {
            mark_disconnected_and_abort();
            co_return std::unexpected(RpcError(RpcErrorCode::kInvalidResponse, "Malformed TLS RPC response body"));
        }
        if (response.request_id() != req_id) {
            mark_disconnected_and_abort();
            co_return std::unexpected(RpcError(RpcErrorCode::kInvalidResponse, "Mismatched TLS RPC request id"));
        }
        io_guard->mark_completed();
        co_return response;
    }

    Task<std::expected<void, RpcError>> send_heartbeat(const RpcCallOptions& options = {}) {
        const auto cancel_token = options.cancellation_token();
        const auto deadline = options.effective_deadline(RpcClock::now());
        if (auto pre = check_call_preconditions(cancel_token, deadline, "TLS RPC client not connected"); !pre) {
            co_return std::unexpected(pre.error());
        }
        if (auto lock_err = tls_detail::unwrap_task(co_await acquire_io_lock(deadline)); !lock_err) {
            co_return std::unexpected(lock_err.error());
        }
        UnlockGuard guard{&m_io_mutex};
        if (auto post = check_call_preconditions(cancel_token, deadline, "TLS RPC client closed"); !post) {
            co_return std::unexpected(post.error());
        }
        auto io_guard = try_enter_connected_io();
        if (!io_guard.has_value()) {
            co_return std::unexpected(RpcError(RpcErrorCode::kConnectionClosed, "TLS RPC client closed"));
        }

        bool cancelled_during_io = false;
        RpcCancellationRegistration cancel_reg;
        if (cancel_token.has_value()) {
            cancel_reg = cancel_token->register_callback([this, &cancelled_during_io]() noexcept {
                cancelled_during_io = true;
                mark_disconnected_and_abort();
            });
            if (cancelled_during_io) {
                co_return std::unexpected(RpcError(RpcErrorCode::kCancelled, "TLS RPC heartbeat cancelled"));
            }
        }

        const uint32_t hb_id = m_next_request_id.fetch_add(1, std::memory_order_relaxed);
        if (auto wr = tls_detail::unwrap_task(
                co_await tls_detail::write_heartbeat_frame(*m_socket, hb_id, deadline)); !wr) {
            mark_disconnected_and_abort();
            if (cancelled_during_io || (cancel_token.has_value() && cancel_token->cancelled())) {
                co_return std::unexpected(RpcError(RpcErrorCode::kCancelled, "TLS RPC heartbeat cancelled"));
            }
            co_return std::unexpected(wr.error());
        }
        m_body_scratch.clear();
        auto pong = tls_detail::unwrap_task(
            co_await tls_detail::read_rpc_frame(*m_socket, m_body_scratch, RpcMessageType::HEARTBEAT, deadline));
        cancel_reg.deactivate();
        if (!pong.has_value() || pong->m_request_id != hb_id) {
            mark_disconnected_and_abort();
            if (cancelled_during_io || (cancel_token.has_value() && cancel_token->cancelled())) {
                co_return std::unexpected(RpcError(RpcErrorCode::kCancelled, "TLS RPC heartbeat cancelled"));
            }
            co_return std::unexpected(pong.has_value()
                ? RpcError(RpcErrorCode::kInvalidResponse, "Invalid TLS heartbeat pong")
                : pong.error());
        }
        io_guard->mark_completed();
        co_return std::expected<void, RpcError>{};
    }

    Task<std::expected<void, RpcError>> close() {
        const bool aborted_inflight = mark_disconnected_and_abort_if_busy();
        if (auto lock_err = tls_detail::unwrap_task(co_await acquire_io_lock()); !lock_err) {
            co_return std::unexpected(lock_err.error());
        }
        UnlockGuard guard{&m_io_mutex};
        m_connected.store(false, std::memory_order_release);
        if (!m_socket) {
            clear_raw_fd();
            co_return std::expected<void, RpcError>{};
        }
        if (!aborted_inflight && m_socket->is_handshake_completed()) {
            IoActiveGuard io_guard = enter_raw_fd_io(m_socket->handle().fd);
            if (auto sd_res = co_await m_socket->shutdown(); !sd_res) {
                RPC_LOG_DEBUG("[tls] [client-close] [shutdown-skip]", "reason={}", sd_res.error().message());
            }
        }
        clear_raw_fd();
        auto close_res = co_await m_socket->close();
        m_socket.reset();
        co_return close_res ? std::expected<void, RpcError>{}
                            : std::unexpected(RpcError::from(close_res.error()));
    }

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

    struct RawFdSpinGuard {
        std::atomic_flag& flag;
        explicit RawFdSpinGuard(std::atomic_flag& f) noexcept : flag(f) {
            while (flag.test_and_set(std::memory_order_acquire)) {
                tls_detail::spin_pause();
            }
        }
        ~RawFdSpinGuard() { flag.clear(std::memory_order_release); }
        RawFdSpinGuard(const RawFdSpinGuard&) = delete;
        RawFdSpinGuard& operator=(const RawFdSpinGuard&) = delete;
    };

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
    acquire_io_lock(const std::optional<RpcClock::time_point>& deadline = std::nullopt) {
        if (deadline.has_value()) {
            const auto rem = tls_detail::remaining_timeout_ms(deadline);
            if (rem->count() <= 0) {
                co_return std::unexpected(RpcError(RpcErrorCode::kDeadlineExceeded, "TLS RPC call deadline exceeded"));
            }
            if (auto lock_res = co_await m_io_mutex.lock().timeout(*rem); !lock_res) {
                const auto code = tls_detail::is_stream_timeout_error(lock_res.error())
                    ? RpcErrorCode::kDeadlineExceeded
                    : RpcErrorCode::kInternalError;
                co_return std::unexpected(RpcError::from(lock_res.error(), code));
            }
            co_return std::expected<void, RpcError>{};
        }
        if (auto lock_res = co_await m_io_mutex.lock(); !lock_res) {
            co_return std::unexpected(RpcError::from(lock_res.error(), RpcErrorCode::kInternalError));
        }
        co_return std::expected<void, RpcError>{};
    }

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
    static constexpr size_t kMaxRegisteredServices = RpcServer::kMaxRegisteredServices;

    RpcTlsServer(RpcServerConfig config, RpcTlsConfig tls_config)
        : m_config(std::move(config))
        , m_tls_config(std::move(tls_config))
        , m_runtime(RuntimeBuilder()
                        .io_scheduler_count(resolve_io_scheduler_count(m_config.io_scheduler_count))
                        .parallel_scheduler_count(m_config.parallel_scheduler_count)
                        .apply_affinity(m_config.affinity)
                        .build()) {}

    RpcTlsServer(const RpcTlsServer&) = delete;
    RpcTlsServer& operator=(const RpcTlsServer&) = delete;
    ~RpcTlsServer() { stop(); }

    std::expected<void, RpcError> register_service(RpcService& service) {
        if (m_running.load(std::memory_order_acquire)) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                            "Cannot register RPC service after server start"));
        }
        if (service.name().empty()) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest, "RPC service name is empty"));
        }
        RpcService** slot = find_service_slot(service.name());
        if (slot == nullptr) {
            return std::unexpected(RpcError(RpcErrorCode::kResourceExhausted,
                                            "RPC service registry capacity exceeded"));
        }
        if (*slot != nullptr) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest, "Duplicate RPC service name"));
        }
        *slot = &service;
        return {};
    }

    std::expected<void, RpcError> start() {
        if (m_running.load(std::memory_order_acquire)) {
            return {};
        }
        auto ctx_res = tls_detail::make_tls_context(galay::ssl::SslMethod::TLS_Server, m_tls_config);
        if (!ctx_res) {
            return std::unexpected(ctx_res.error());
        }
        m_ssl_ctx.emplace(std::move(*ctx_res));

        if (auto rt_res = m_runtime.start(); !rt_res) {
            return std::unexpected(RpcError(RpcErrorCode::kInternalError, rt_res.error().message()));
        }
        auto fail_start = [&](RpcError err) -> std::expected<void, RpcError> {
            m_runtime.stop();
            return std::unexpected(std::move(err));
        };

        auto resolved_host = galay::kernel::resolve_host_sync(
            m_config.host, m_config.port, IPType::AUTO);
        if (!resolved_host.has_value()) {
            return fail_start(RpcError::from(resolved_host.error(), RpcErrorCode::kInvalidRequest));
        }
        const IPType bind_ip_type = resolved_host->is_ipv6() ? IPType::IPV6 : IPType::IPV4;

        auto create_listener = [&](bool reuse_port) -> std::expected<AsyncTcpSocket, RpcError> {
            auto listener_res = AsyncTcpSocket::create(bind_ip_type);
            if (!listener_res) {
                return std::unexpected(RpcError::from(listener_res.error()));
            }
            auto sock = std::move(*listener_res);
            if (auto r = sock.option().handle_reuse_addr(); !r) {
                return std::unexpected(RpcError::from(r.error()));
            }
            if (reuse_port) {
                if (auto r = sock.option().handle_reuse_port(); !r) {
                    return std::unexpected(RpcError::from(r.error()));
                }
            }
            if (auto r = sock.option().handle_non_block(); !r) {
                return std::unexpected(RpcError::from(r.error()));
            }
            if (auto r = sock.bind(*resolved_host); !r) {
                return std::unexpected(RpcError::from(r.error()));
            }
            if (auto r = sock.listen(m_config.backlog); !r) {
                return std::unexpected(RpcError::from(r.error()));
            }
            return sock;
        };

        auto query_bound_port = [&](int fd) -> uint16_t {
            sockaddr_storage bound_addr{};
            socklen_t addr_len = sizeof(bound_addr);
            if (::getsockname(fd, reinterpret_cast<sockaddr*>(&bound_addr), &addr_len) == 0) {
                if (bound_addr.ss_family == AF_INET) {
                    return rpc_ntohs(reinterpret_cast<const sockaddr_in*>(&bound_addr)->sin_port);
                }
                if (bound_addr.ss_family == AF_INET6) {
                    return rpc_ntohs(reinterpret_cast<const sockaddr_in6*>(&bound_addr)->sin6_port);
                }
            }
            return m_config.port;
        };

#if defined(__linux__)
        const size_t io_count = m_runtime.get_io_scheduler_count();
        if (m_config.port != 0 && io_count > 1) {
            std::vector<AsyncTcpSocket> listeners;
            listeners.reserve(io_count);
            bool reuseport_ok = true;
            for (size_t i = 0; i < io_count; ++i) {
                auto sock = create_listener(true);
                if (!sock.has_value()) {
                    reuseport_ok = false;
                    break;
                }
                listeners.push_back(std::move(*sock));
            }
            if (reuseport_ok) {
                m_bound_port = query_bound_port(listeners.front().handle().fd);
                {
                    FdSpinGuard lock(m_fd_lock);
                    m_listener_fds.clear();
                    m_listener_fds.reserve(io_count);
                    for (const auto& l : listeners) {
                        m_listener_fds.push_back(l.handle().fd);
                    }
                    m_client_fds.clear();
                    m_running.store(true, std::memory_order_release);
                }
                for (size_t i = 0; i < io_count; ++i) {
                    auto* scheduler = m_runtime.get_io_scheduler(i);
                    m_active_tasks.fetch_add(1, std::memory_order_acq_rel);
                    if (scheduler == nullptr ||
                        !schedule_task(scheduler, accept_loop(std::move(listeners[i]), scheduler, true))) {
                        release_active_task();
                        request_stop();
                        drain_active_tasks();
                        return fail_start(
                            RpcError(RpcErrorCode::kInternalError, "Failed to schedule TLS accept loop"));
                    }
                }
                return {};
            }
        }
#endif

        auto listener_res = create_listener(false);
        if (!listener_res.has_value()) {
            return fail_start(listener_res.error());
        }
        auto listener = std::move(*listener_res);
#ifdef USE_KQUEUE
        auto prepared = m_listener_stop.prepare_accept(m_runtime, listener, m_active_tasks);
        if (!prepared) {
            return fail_start(std::move(prepared.error()));
        }
        auto* scheduler = *prepared;
#endif
        m_bound_port = query_bound_port(listener.handle().fd);

        {
            FdSpinGuard lock(m_fd_lock);
#ifndef USE_KQUEUE
            m_listener_fds.clear();
            m_listener_fds.push_back(listener.handle().fd);
#endif
            m_client_fds.clear();
            m_running.store(true, std::memory_order_release);
        }

#ifndef USE_KQUEUE
        auto* scheduler = m_runtime.get_next_io_scheduler();
        m_active_tasks.fetch_add(1, std::memory_order_acq_rel);
#endif
        if (scheduler == nullptr ||
            !schedule_task(scheduler, accept_loop(std::move(listener), nullptr, true))) {
            release_active_task();
            request_stop();
            return fail_start(RpcError(RpcErrorCode::kInternalError, "Failed to schedule TLS accept loop"));
        }
        return {};
    }

    bool request_stop() noexcept {
        bool should_stop = false;
        {
            FdSpinGuard lock(m_fd_lock);
            should_stop = m_running.exchange(false, std::memory_order_acq_rel);
            if (should_stop) {
                shutdown_tracked_fds_locked();
            }
        }
        if (should_stop) {
            m_active_tasks.notify_all();
        }
        return should_stop;
    }

    void stop() {
        (void)request_stop(); // 状态切换后继续根据执行线程决定是否同步排空
        if (is_on_server_runtime_thread()) {
            return;
        }
        if (!m_running.load(std::memory_order_acquire)) {
            drain_active_tasks();
            m_runtime.stop();
        }
    }

    [[nodiscard]] bool is_running() const noexcept { return m_running.load(std::memory_order_acquire); }
    [[nodiscard]] uint16_t bound_port() const noexcept { return m_bound_port; }
    Runtime& runtime() noexcept { return m_runtime; }

private:
    static constexpr uint64_t kFnvOffset = 1469598103934665603ull;
    static constexpr uint64_t kFnvPrime = 1099511628211ull;
    static constexpr size_t kInvalidSlot = std::numeric_limits<size_t>::max();

    struct FdSpinGuard {
        std::atomic_flag& flag;
        explicit FdSpinGuard(std::atomic_flag& f) noexcept : flag(f) {
            while (flag.test_and_set(std::memory_order_acquire)) {
                tls_detail::spin_pause();
            }
        }
        ~FdSpinGuard() { flag.clear(std::memory_order_release); }
        FdSpinGuard(const FdSpinGuard&) = delete;
        FdSpinGuard& operator=(const FdSpinGuard&) = delete;
    };

    class ClientFdGuard {
    public:
        ClientFdGuard(RpcTlsServer& server, int fd) : m_server(&server) {
            FdSpinGuard lock(server.m_fd_lock);
            if (!server.m_running.load(std::memory_order_acquire)) {
                return;
            }
            for (size_t i = 0; i < server.m_client_fds.size(); ++i) {
                if (server.m_client_fds[i] < 0) {
                    server.m_client_fds[i] = fd;
                    m_slot = i;
                    return;
                }
            }
            m_slot = server.m_client_fds.size();
            server.m_client_fds.push_back(fd);
        }
        ClientFdGuard(const ClientFdGuard&) = delete;
        ClientFdGuard& operator=(const ClientFdGuard&) = delete;
        ~ClientFdGuard() { release(); }

        [[nodiscard]] bool active() const noexcept { return m_slot != kInvalidSlot; }

        void release() noexcept {
            const size_t slot = std::exchange(m_slot, kInvalidSlot);
            if (slot != kInvalidSlot && m_server != nullptr) {
                FdSpinGuard lock(m_server->m_fd_lock);
                if (slot < m_server->m_client_fds.size()) {
                    m_server->m_client_fds[slot] = -1;
                }
            }
        }

    private:
        RpcTlsServer* m_server = nullptr;
        size_t m_slot = kInvalidSlot;
    };

    RpcService** find_service_slot(std::string_view name) noexcept {
        uint64_t h = kFnvOffset;
        for (unsigned char ch : name) {
            h ^= static_cast<uint64_t>(ch);
            h *= kFnvPrime;
        }
        const size_t initial = static_cast<size_t>(h % kMaxRegisteredServices);
        for (size_t probe = 0; probe < m_services.size(); ++probe) {
            RpcService*& slot = m_services[(initial + probe) % m_services.size()];
            if (slot == nullptr || slot->name() == name) {
                return &slot;
            }
        }
        return nullptr;
    }

    std::expected<RpcMethodHandler*, RpcErrorCode> resolve_method(const RpcRequest& req) {
        RpcService** slot = find_service_slot(req.service_name());
        if (slot == nullptr || *slot == nullptr) {
            return std::unexpected(RpcErrorCode::kServiceNotFound);
        }
        auto* handler = (*slot)->find_method(req.method_name(), req.call_mode());
        return handler != nullptr ? std::expected<RpcMethodHandler*, RpcErrorCode>(handler)
                                  : std::unexpected(RpcErrorCode::kMethodNotFound);
    }

    void shutdown_tracked_fds_locked() noexcept {
#ifdef USE_KQUEUE
        m_listener_stop.request_close();
#else
        for (int fd : m_listener_fds) {
            tls_detail::shutdown_raw_fd(fd, "server-listener");
        }
        m_listener_fds.clear();
#endif
        for (int& fd : m_client_fds) {
            tls_detail::shutdown_raw_fd(std::exchange(fd, -1), "server-client");
        }
    }

    struct ActiveTaskGuard {
        std::atomic<size_t>& counter;
        ActiveTaskGuard(std::atomic<size_t>& c, bool pre_counted) noexcept
            : counter(c)
        {
            if (!pre_counted) {
                counter.fetch_add(1, std::memory_order_acq_rel);
            }
        }
        ~ActiveTaskGuard() {
            if (counter.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                counter.notify_all();
            }
        }
    };

    bool is_on_server_runtime_thread() noexcept {
        if (galay::kernel::detail::current_runtime() == &m_runtime) {
            return true;
        }
        auto* cur = galay::kernel::detail::current_scheduler();
        if (cur == nullptr) {
            return false;
        }
        const size_t io_count = m_runtime.get_io_scheduler_count();
        for (size_t i = 0; i < io_count; ++i) {
            if (m_runtime.get_io_scheduler(i) == cur) {
                return true;
            }
        }
        const size_t parallel_count = m_runtime.get_parallel_scheduler_count();
        for (size_t i = 0; i < parallel_count; ++i) {
            if (m_runtime.get_parallel_scheduler(i) == cur) {
                return true;
            }
        }
        return false;
    }

    void release_active_task() noexcept {
        if (m_active_tasks.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            m_active_tasks.notify_all();
        }
    }

    void drain_active_tasks() noexcept {
        size_t active = m_active_tasks.load(std::memory_order_acquire);
        while (active > 0) {
            m_active_tasks.wait(active, std::memory_order_acquire);
            active = m_active_tasks.load(std::memory_order_acquire);
        }
    }

    Task<void> accept_loop(AsyncTcpSocket listener,
                           Scheduler* pinned_scheduler,
                           bool pre_counted = false) {
        ActiveTaskGuard task_guard{m_active_tasks, pre_counted};
        while (m_running.load(std::memory_order_acquire)) {
            Host client_host;
            auto acc = co_await listener.accept(&client_host);
            if (!acc) {
                if (!m_running.load(std::memory_order_acquire)) {
                    break;
                }
                const uint32_t sys_err = static_cast<uint32_t>(acc.error().code() >> 32);
                if (sys_err == EBADF || sys_err == EINVAL || sys_err == ENOTSOCK) {
                    break;
                }
                if (sys_err == EMFILE || sys_err == ENFILE || sys_err == ENOMEM || sys_err == ENOBUFS) {
                    co_await galay::kernel::sleep(std::chrono::milliseconds(10));
                }
                continue;
            }
            if (!m_running.load(std::memory_order_acquire)) {
                AsyncTcpSocket rejected(*acc);
                co_await tls_detail::close_tcp_socket_logged(rejected, "accept-after-stop");
                break;
            }
            auto* scheduler = pinned_scheduler != nullptr
                ? pinned_scheduler
                : m_runtime.get_next_io_scheduler();
            m_active_tasks.fetch_add(1, std::memory_order_acq_rel);
            if (scheduler == nullptr || !schedule_task(scheduler, handle_tls_connection(*acc, true))) {
                release_active_task();
                AsyncTcpSocket fallback(*acc);
                co_await tls_detail::close_tcp_socket_logged(fallback, "accept-schedule-fail");
            }
        }
#ifdef USE_KQUEUE
        if (listener.handle() != GHandle::invalid()) {
            if (auto closed = co_await CloseAwaitable(listener.controller()); !closed) {
                RPC_LOG_WARN("[tls] [listener] [close-fail]", "error={}", closed.error().message());
            }
        }
#else
        co_await tls_detail::close_tcp_socket_logged(listener, "accept-loop-exit");
#endif
        co_return;
    }

    Task<void> handle_tls_connection(GHandle accepted_handle, bool pre_counted = false) {
        ActiveTaskGuard task_guard{m_active_tasks, pre_counted};
        galay::ssl::SslSocket sock(&*m_ssl_ctx, accepted_handle);
        if (!sock.is_valid()) {
            AsyncTcpSocket fallback(accepted_handle);
            co_await tls_detail::close_tcp_socket_logged(fallback, "ssl-socket-invalid");
            co_return;
        }
        if (auto non_block_res = sock.option().handle_non_block(); !non_block_res) {
            RPC_LOG_WARN("[tls-server] [nonblock] [fail]", "error={}", non_block_res.error().message());
            co_await tls_detail::close_ssl_socket_logged(sock, "server-nonblock", false);
            co_return;
        }
        if (m_config.tcp_no_delay) {
            if (auto nodelay_res = sock.option().handle_tcp_no_delay(); !nodelay_res) {
                RPC_LOG_WARN("[tls-server] [nodelay] [fail]", "error={}", nodelay_res.error().message());
            }
        }

        bool handshaked = false;
        {
            ClientFdGuard fd_guard(*this, sock.handle().fd);
            if (fd_guard.active()) {
                if (auto hs = co_await sock.handshake(); hs.has_value()) {
                    handshaked = true;
                    std::vector<char> body_buf;
                    std::vector<char> write_buf;
                    while (m_running.load(std::memory_order_acquire)) {
                        auto frame_res = tls_detail::unwrap_task(co_await tls_detail::read_rpc_frame(sock, body_buf));
                        if (!frame_res.has_value()) {
                            break;
                        }
                        const RpcHeader& header = *frame_res;
                        if (header.m_type == static_cast<uint8_t>(RpcMessageType::HEARTBEAT)) {
                            if (!tls_detail::unwrap_task(
                                    co_await tls_detail::write_heartbeat_frame(sock, header.m_request_id))) {
                                break;
                            }
                            continue;
                        }

                        RpcRequest request;
                        request.request_id(header.m_request_id);
                        request.call_mode(rpc_decode_call_mode(header.m_flags));
                        request.end_of_stream(rpc_is_end_stream(header.m_flags));
                        if (!request.deserialize_body(body_buf.data(), body_buf.size(),
                                                      (header.m_reserved & RPC_RESERVED_METADATA) != 0)) {
                            break;
                        }

                        RpcResponse response;
                        response.reset(request.request_id(), request.call_mode(), true, RpcErrorCode::kOk);

                        std::optional<RpcError> rejected;
                        if (m_config.interceptor) {
                            if (auto decision = m_config.interceptor(request); !decision) {
                                rejected.emplace(std::move(decision.error()));
                            }
                        }
                        if (rejected.has_value()) {
                            response.error_code(rejected->code());
                            response.payload(rejected->message().data(), rejected->message().size());
                        } else if (auto handler = resolve_method(request); !handler) {
                            response.error_code(handler.error());
                        } else {
                            RpcContext ctx(request, response);
                            co_await (**handler)(ctx);
                        }

                        if (!tls_detail::unwrap_task(co_await tls_detail::write_rpc_message(sock, response, write_buf))) {
                            break;
                        }
                    }
                    if (handshaked && m_running.load(std::memory_order_acquire)) {
                        if (auto sd_res = co_await sock.shutdown(); !sd_res) {
                            RPC_LOG_DEBUG("[tls] [shutdown] [skip]",
                                          "stage=server-conn-exit reason={}",
                                          sd_res.error().message());
                        }
                    }
                }
                fd_guard.release();
            }
        }

        if (auto cl_res = co_await sock.close(); !cl_res) {
            RPC_LOG_DEBUG("[tls] [close] [fail]",
                          "stage=server-conn-exit reason={}",
                          cl_res.error().message());
        }
        co_return;
    }

    RpcServerConfig m_config;
    RpcTlsConfig m_tls_config;
    std::optional<galay::ssl::SslContext> m_ssl_ctx; // 先于 m_runtime 声明，确保 m_runtime 先销毁挂起协程
    std::array<RpcService*, kMaxRegisteredServices> m_services{};
    std::atomic_flag m_fd_lock = ATOMIC_FLAG_INIT;
#ifdef USE_KQUEUE
    detail::KqueueListenerStop m_listener_stop;
#else
    std::vector<int> m_listener_fds;
#endif
    std::vector<int> m_client_fds;
    std::atomic<bool> m_running{false};
    std::atomic<size_t> m_active_tasks{0};
    uint16_t m_bound_port = 0;
    Runtime m_runtime; // 最后声明，确保析构时最先停止并销毁所有挂起协程
};

#endif // GALAY_SSL_FEATURE_ENABLED

} // namespace galay::rpc

#endif // GALAY_RPC_TLS_H
