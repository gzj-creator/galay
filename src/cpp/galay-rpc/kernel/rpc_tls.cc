#include "rpc_tls.h"

#if defined(GALAY_SSL_FEATURE_ENABLED)

namespace galay::rpc
{

Task<std::expected<void, RpcError>> RpcTlsClient::connect(std::string host, uint16_t port) {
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
RpcTlsClient::call(std::string service, std::string method, std::string payload, const RpcCallOptions& options) {
    const auto cancel_token = options.cancellation_token();
    const auto deadline = options.effective_deadline(RpcClock::now());
    const RpcMetadata metadata = options.metadata();
    if (auto pre = check_call_preconditions(cancel_token, deadline, "TLS RPC client not connected"); !pre) {
        co_return std::unexpected(pre.error());
    }
    if (auto lock_err = tls_detail::unwrap_task(co_await acquire_io_lock(deadline)); !lock_err) {
        co_return std::unexpected(lock_err.error());
    }
    UnlockGuard guard{&m_io_mutex};
    struct ScratchShrinkGuard {
        std::vector<char>* wire;
        std::vector<char>* body;
        ~ScratchShrinkGuard() {
            tls_detail::shrink_buffer_if_oversized(*wire);
            tls_detail::shrink_buffer_if_oversized(*body);
        }
    } scratch_guard{&m_wire_scratch, &m_body_scratch};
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
            metadata,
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

Task<std::expected<void, RpcError>> RpcTlsClient::send_heartbeat(const RpcCallOptions& options) {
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
    if (cancelled_during_io) {
        mark_disconnected_and_abort();
        co_return std::unexpected(RpcError(RpcErrorCode::kCancelled, "TLS RPC heartbeat cancelled"));
    }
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

Task<std::expected<void, RpcError>> RpcTlsClient::close() {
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

Task<std::expected<void, RpcError>>
RpcTlsClient::acquire_io_lock(const std::optional<RpcClock::time_point>& deadline) {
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

Task<void> RpcTlsServer::handle_tls_connection(GHandle accepted_handle,
                                               Scheduler* /*scheduler*/,
                                               bool pre_counted) {
    detail::RpcServerCore::ActiveTaskGuard task_guard{m_core.active_tasks(), pre_counted};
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

    detail::RpcServerCore::TrackedFd fd_guard(m_core.find_running_fd_lane(), sock.handle().fd);
    if (!fd_guard.active()) {
        co_await tls_detail::close_ssl_socket_logged(sock, "server-stopped", false);
        co_return;
    }

    bool handshaked = false;
    if (auto hs = co_await sock.handshake(); hs.has_value()) {
        handshaked = true;
        std::vector<char> body_buf;
        std::vector<char> write_buf;
        while (is_running()) {
            struct FrameBufferShrinkGuard {
                std::vector<char>* body;
                std::vector<char>* write;
                ~FrameBufferShrinkGuard() {
                    tls_detail::shrink_buffer_if_oversized(*body);
                    tls_detail::shrink_buffer_if_oversized(*write);
                }
            } frame_shrink_guard{&body_buf, &write_buf};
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
                auto handler_res = co_await (**handler)(ctx);
                if (!handler_res.has_value()) {
                    const RpcError err(RpcErrorCode::kInternalError, handler_res.error().message());
                    m_core.record_last_error(err);
                    RPC_LOG_WARN("[tls-server] [handler] [fail]",
                                 "service={} method={} error={}",
                                 request.service_name(),
                                 request.method_name(),
                                 err.message());
                    response.error_code(RpcErrorCode::kInternalError);
                }
            }

            if (!tls_detail::unwrap_task(co_await tls_detail::write_rpc_message(sock, response, write_buf))) {
                break;
            }
        }
        if (handshaked && is_running()) {
            if (auto sd_res = co_await sock.shutdown(); !sd_res) {
                RPC_LOG_DEBUG("[tls] [shutdown] [skip]",
                              "stage=server-conn-exit reason={}",
                              sd_res.error().message());
            }
        }
    }
    fd_guard.release();

    if (auto cl_res = co_await sock.close(); !cl_res) {
        RPC_LOG_DEBUG("[tls] [close] [fail]",
                      "stage=server-conn-exit reason={}",
                      cl_res.error().message());
    }
    co_return;
}

} // namespace galay::rpc

#endif // GALAY_SSL_FEATURE_ENABLED
