/**
 * @file ws_session.h
 * @brief WebSocket 会话，整合连接、升级和通信功能
 * @author galay-http
 * @version 1.0.0
 *
 * @details 提供 WsSessionImpl 模板类，整合 WebSocket 连接的升级握手、
 *          消息读写和便捷方法。内部使用状态机驱动 TCP 和 SSL 两种升级流程。
 */

#ifndef GALAY_WS_SESSION_H
#define GALAY_WS_SESSION_H

#include "../kernel/ws_conn.h"
#include "../kernel/ws_reader.h"
#include "../kernel/ws_writer.h"
#include "../server/ws_upgrade.h"
#include "../utils/ws_helper.h"
#include "ws_url.h"
#include "../../galay-http/protoc/http_response.h"
#include "../../galay-http/builder/http_builder.h"
#include "../kernel/ws_ring_buffer.h"
#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-kernel/core/awaitable.h"
#include "../../galay-kernel/core/io_handlers.hpp"
#include "../../galay-utils/encoding/base64.hpp"
#include <algorithm>
#include <concepts>
#include <coroutine>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef GALAY_SSL_FEATURE_ENABLED
#include "../../galay-ssl/async/ssl_await.h"
#include "../../galay-ssl/async/ssl_socket.h"
#endif

namespace galay::websocket
{

template<typename SocketType,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class WsSessionImpl;

template<typename SocketType,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class WsSessionUpgraderImpl;

namespace detail {
template<typename SocketType,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
struct WsSessionTcpUpgradeFlow;
#ifdef GALAY_SSL_FEATURE_ENABLED
template<typename SocketType,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
struct WsSessionSslUpgradeState;
template<typename SocketType,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
struct WsSessionSslUpgradeMachine;
#endif
template<typename SocketType, RingBufferBackendStrategy Strategy>
auto build_upgrade_operation(WsSessionUpgraderImpl<SocketType, Strategy>* upgrader);
}

/**
 * @brief WebSocket Session 升级器
 * @details 管理升级过程中的临时变量和状态
 */
template<typename SocketType, RingBufferBackendStrategy Strategy>
class WsSessionUpgraderImpl
{
public:
    WsSessionUpgraderImpl(WsSessionImpl<SocketType, Strategy>* session)
        : m_session(session)
    {
    }

private:
    WsSessionUpgraderImpl(const WsSessionUpgraderImpl&) = delete;
    WsSessionUpgraderImpl& operator=(const WsSessionUpgraderImpl&) = delete;
public:
    WsSessionUpgraderImpl(WsSessionUpgraderImpl&&) noexcept = default;
    WsSessionUpgraderImpl& operator=(WsSessionUpgraderImpl&&) noexcept = default;

    /**
     * @brief 返回升级 operation
     * @return 可以 co_await 的 operation 对象
     */
    auto operator()() {
        return detail::build_upgrade_operation(this);
    }

    friend struct detail::WsSessionTcpUpgradeFlow<SocketType, Strategy>;
    friend auto detail::build_upgrade_operation<SocketType, Strategy>(
        WsSessionUpgraderImpl<SocketType, Strategy>*);
#ifdef GALAY_SSL_FEATURE_ENABLED
    friend struct detail::WsSessionSslUpgradeState<SocketType, Strategy>;
#endif

private:
    WsSessionImpl<SocketType, Strategy>* m_session;
};

namespace detail {

inline std::string format_ws_host_header(const WsUrl& url) {
    std::string host_part = url.host;
    if (host_part.find(':') != std::string::npos &&
        (host_part.empty() || host_part.front() != '[')) {
        host_part = "[" + host_part + "]";
    }
    const int default_port = url.is_secure ? 443 : 80;
    if (url.port > 0 && url.port != default_port) {
        return host_part + ":" + std::to_string(url.port);
    }
    return host_part;
}

inline std::string build_ws_upgrade_request_string(const WsUrl& url, std::string& out_ws_key) {
    out_ws_key = generate_web_socket_key();
    auto request = galay::http::Http1_1RequestBuilder::get(url.path)
        .header("Host", format_ws_host_header(url))
        .header("Upgrade", "websocket")
        .header("Connection", "Upgrade")
        .header("Sec-WebSocket-Key", out_ws_key)
        .header("Sec-WebSocket-Version", "13")
        .build();
    return request.to_string();
}

inline std::optional<WsError> validate_ws_upgrade_response_headers(
    galay::http::HttpResponse& response,
    std::string_view ws_key) {
    if (response.header().version() != galay::http::HttpVersion::HttpVersion_1_1) {
        return WsError(kWsUpgradeFailed, "Invalid HTTP version in upgrade response");
    }
    if (response.header().code() != galay::http::HttpStatusCode::SwitchingProtocol_101) {
        return WsError(
            kWsUpgradeFailed,
            "Upgrade failed with status " +
                std::to_string(static_cast<int>(response.header().code())));
    }
    const auto& headers = response.header().header_pairs();
    const auto* upgrade = headers.get_value_ptr("Upgrade");
    if (upgrade == nullptr || !ws_header_contains_token_ci(*upgrade, "websocket")) {
        return WsError(kWsUpgradeFailed, "Missing or invalid Upgrade header");
    }
    const auto* connection = headers.get_value_ptr("Connection");
    if (connection == nullptr || !ws_header_contains_token_ci(*connection, "upgrade")) {
        return WsError(kWsUpgradeFailed, "Missing or invalid Connection header");
    }
    const auto* raw_accept_key = headers.get_value_ptr("Sec-WebSocket-Accept");
    if (raw_accept_key == nullptr) {
        return WsError(kWsUpgradeFailed, "Missing Sec-WebSocket-Accept header");
    }
    if (trim_ws_header_ascii(*raw_accept_key) != WsUpgrade::generate_accept_key(ws_key)) {
        return WsError(kWsUpgradeFailed, "Invalid Sec-WebSocket-Accept value");
    }
    if (const auto* ext = headers.get_value_ptr("Sec-WebSocket-Extensions");
        ext != nullptr && !trim_ws_header_ascii(*ext).empty()) {
        return WsError(kWsUpgradeFailed, "Unsolicited Sec-WebSocket-Extensions header");
    }
    if (const auto* proto = headers.get_value_ptr("Sec-WebSocket-Protocol");
        proto != nullptr && !trim_ws_header_ascii(*proto).empty()) {
        return WsError(kWsUpgradeFailed, "Unsolicited Sec-WebSocket-Protocol header");
    }
    return std::nullopt;
}

struct WsSessionUpgradeFlowBase {
    using ResultType = std::expected<bool, WsError>;

    template<typename SessionT>
    explicit WsSessionUpgradeFlowBase(SessionT& session)
        : m_send_buffer(session.m_upgraded
                            ? std::string{}
                            : build_ws_upgrade_request_string(session.m_url, m_ws_key)) {}

    WsSessionUpgradeFlowBase(const WsSessionUpgradeFlowBase&) = delete;
    WsSessionUpgradeFlowBase& operator=(const WsSessionUpgradeFlowBase&) = delete;
    WsSessionUpgradeFlowBase(WsSessionUpgradeFlowBase&&) noexcept = default;
    WsSessionUpgradeFlowBase& operator=(WsSessionUpgradeFlowBase&&) noexcept = default;

    std::string m_ws_key;
    std::string m_send_buffer;
    galay::http::HttpResponse m_upgrade_response;
};

template<typename SessionT>
inline bool parse_session_upgrade_buffer(SessionT& session,
                                         galay::http::HttpResponse& response,
                                         std::string_view ws_key,
                                         std::optional<WsError>& out_error) {
    auto iovecs = galay::kernel::borrow_read_iovecs(session.m_ring_buffer);
    if (iovecs.empty()) {
        return false;
    }

    std::vector<iovec> parse_iovecs;
    if (galay::kernel::IoVecWindow::build_window(iovecs, parse_iovecs) == 0) {
        return false;
    }

    auto [error_code, consumed] = response.from_io_vec(parse_iovecs);
    if (consumed > 0) {
        session.m_ring_buffer.consume(consumed);
    }

    if (error_code == galay::http::kIncomplete || error_code == galay::http::kHeaderInComplete) {
        if (session.m_ring_buffer.full()) {
            out_error = WsError(kWsProtocolError, "Upgrade response too large");
            return true;
        }
        return false;
    }

    if (error_code != galay::http::kNoError) {
        out_error = WsError(kWsProtocolError, "Failed to parse upgrade response");
        return true;
    }

    if (!response.is_complete()) {
        if (session.m_ring_buffer.full()) {
            out_error = WsError(kWsProtocolError, "Upgrade response too large");
            return true;
        }
        return false;
    }

    if (auto err = validate_ws_upgrade_response_headers(response, ws_key); err.has_value()) {
        out_error = std::move(*err);
        return true;
    }

    session.m_upgraded = true;
    return true;
}

template<typename SocketType, RingBufferBackendStrategy Strategy>
struct WsSessionTcpUpgradeFlow : WsSessionUpgradeFlowBase {
    using result_type = ResultType;

    explicit WsSessionTcpUpgradeFlow(WsSessionUpgraderImpl<SocketType, Strategy>* upgrader)
        : WsSessionUpgradeFlowBase(*upgrader->m_session)
        , m_session(upgrader->m_session)
        , m_finished(m_session->m_upgraded) {}

    WsSessionTcpUpgradeFlow(const WsSessionTcpUpgradeFlow&) = delete;
    WsSessionTcpUpgradeFlow& operator=(const WsSessionTcpUpgradeFlow&) = delete;
    WsSessionTcpUpgradeFlow(WsSessionTcpUpgradeFlow&&) noexcept = default;
    WsSessionTcpUpgradeFlow& operator=(WsSessionTcpUpgradeFlow&&) noexcept = default;

    galay::kernel::MachineAction<ResultType> advance() {
        if (m_finished) {
            return galay::kernel::MachineAction<ResultType>::complete(take_result());
        }

        if (m_send_offset < m_send_buffer.size()) {
            m_send_iovecs[0].iov_base = m_send_buffer.data() + m_send_offset;
            m_send_iovecs[0].iov_len = m_send_buffer.size() - m_send_offset;
            return galay::kernel::MachineAction<ResultType>::wait_writev(m_send_iovecs.data(), 1);
        }

        if (parse_session_upgrade_buffer(*m_session, m_upgrade_response, m_ws_key, m_error)) {
            m_finished = true;
            return galay::kernel::MachineAction<ResultType>::complete(take_result());
        }

        m_write_iovecs = galay::kernel::borrow_write_iovecs(m_session->m_ring_buffer);
        if (m_write_iovecs.empty()) {
            m_error = WsError(kWsProtocolError, "Upgrade response too large");
            m_finished = true;
            return galay::kernel::MachineAction<ResultType>::complete(take_result());
        }

        return galay::kernel::MachineAction<ResultType>::wait_readv(
            m_write_iovecs.data(), m_write_iovecs.size());
    }

    void on_write(std::expected<size_t, galay::kernel::IOError> result) {
        if (!result) {
            const auto& error = result.error();
            const auto code = galay::kernel::IOError::contains(error.code(), galay::kernel::kTimeout)
                ? kWsTimeout
                : kWsSendError;
            m_error = WsError(code, error.message());
            m_finished = true;
            return;
        }

        const size_t sent_bytes = result.value();
        if (sent_bytes == 0) {
            m_error = WsError(kWsSendError, "Send returned 0 bytes");
            m_finished = true;
            return;
        }
        if (sent_bytes > m_send_buffer.size() - m_send_offset) {
            m_error = WsError(kWsProtocolError, "Send progress overflow");
            m_finished = true;
            return;
        }
        m_send_offset += sent_bytes;
    }

    void on_read(std::expected<size_t, galay::kernel::IOError> result) {
        if (!result) {
            const auto& error = result.error();
            WsErrorCode code = kWsConnectionError;
            if (galay::kernel::IOError::contains(error.code(), galay::kernel::kTimeout)) {
                code = kWsTimeout;
            } else if (galay::kernel::IOError::contains(error.code(), galay::kernel::kDisconnectError)) {
                code = kWsConnectionClosed;
            }
            m_error = WsError(code, error.message());
            m_finished = true;
            return;
        }

        const size_t recv_bytes = result.value();
        if (recv_bytes == 0) {
            m_error = WsError(kWsConnectionClosed, "Connection closed");
            m_finished = true;
            return;
        }

        m_session->m_ring_buffer.produce(recv_bytes);
    }

private:
    ResultType take_result() {
        if (m_error.has_value()) {
            return std::unexpected(std::move(*m_error));
        }
        return true;
    }

    WsSessionImpl<SocketType, Strategy>* m_session;
    size_t m_send_offset = 0;
    std::array<struct iovec, 1> m_send_iovecs{};
    galay::kernel::BorrowedIovecs<2> m_write_iovecs;
    std::optional<WsError> m_error;
    bool m_finished = false;
};

#ifdef GALAY_SSL_FEATURE_ENABLED
template<typename SocketType, RingBufferBackendStrategy Strategy>
struct WsSessionSslUpgradeState : WsSessionUpgradeFlowBase {
    explicit WsSessionSslUpgradeState(WsSessionUpgraderImpl<SocketType, Strategy>* upgrader)
        : WsSessionUpgradeFlowBase(*upgrader->m_session)
        , m_session(upgrader->m_session)
    {
        if (m_session->m_upgraded) {
            m_result = true;
        }
    }

    WsSessionSslUpgradeState(const WsSessionSslUpgradeState&) = delete;
    WsSessionSslUpgradeState& operator=(const WsSessionSslUpgradeState&) = delete;
    WsSessionSslUpgradeState(WsSessionSslUpgradeState&&) noexcept = default;
    WsSessionSslUpgradeState& operator=(WsSessionSslUpgradeState&&) noexcept = default;

    bool is_finished() const { return m_result.has_value() || m_error.has_value(); }

    ResultType take_result() {
        if (m_error.has_value()) {
            return std::unexpected(std::move(*m_error));
        }
        return m_result.value_or(ResultType(true));
    }

    bool has_pending_send() const { return !is_finished() && m_send_offset < m_send_buffer.size(); }
    const char* send_data() const { return m_send_buffer.data() + m_send_offset; }
    size_t remaining_send_bytes() const { return m_send_buffer.size() - m_send_offset; }

    void on_bytes_sent(size_t sent_bytes) {
        if (sent_bytes == 0) {
            set_protocol_error("Connection closed");
            return;
        }
        if (sent_bytes > remaining_send_bytes()) {
            set_protocol_error("Send progress overflow");
            return;
        }
        m_send_offset += sent_bytes;
    }

    bool prepare_recv_window(char*& buffer, size_t& length) {
        m_write_iovecs = galay::kernel::borrow_write_iovecs(m_session->m_ring_buffer);
        if (m_write_iovecs.empty() ||
            !galay::kernel::IoVecWindow::bind_first_non_empty(m_write_iovecs, buffer, length)) {
            buffer = nullptr;
            length = 0;
            return false;
        }
        return length > 0;
    }

    void on_bytes_received(size_t recv_bytes) {
        if (recv_bytes > m_session->m_ring_buffer.writable()) {
            set_protocol_error("Upgrade response too large");
            return;
        }
        m_session->m_ring_buffer.produce(recv_bytes);
    }

    bool try_parse_upgrade_response() {
        if (!parse_session_upgrade_buffer(
                *m_session, m_upgrade_response, m_ws_key, m_error)) {
            return false;
        }
        if (!m_error.has_value()) {
            m_result = true;
        }
        return true;
    }

    void set_ssl_error(const galay::ssl::SslError& error) { m_error = WsError(error); }
    void set_protocol_error(std::string message) {
        m_error = WsError(kWsProtocolError, std::move(message));
    }

    WsSessionImpl<SocketType, Strategy>* m_session;
    size_t m_send_offset = 0;
    galay::kernel::BorrowedIovecs<2> m_write_iovecs;
    std::optional<ResultType> m_result;
    std::optional<WsError> m_error;
};

template<typename SocketType, RingBufferBackendStrategy Strategy>
struct WsSessionSslUpgradeMachine {
    using result_type = std::expected<bool, WsError>;

    explicit WsSessionSslUpgradeMachine(WsSessionUpgraderImpl<SocketType, Strategy>* upgrader)
        : m_state(upgrader) {}

    WsSessionSslUpgradeMachine(const WsSessionSslUpgradeMachine&) = delete;
    WsSessionSslUpgradeMachine& operator=(const WsSessionSslUpgradeMachine&) = delete;
    WsSessionSslUpgradeMachine(WsSessionSslUpgradeMachine&&) noexcept = default;
    WsSessionSslUpgradeMachine& operator=(WsSessionSslUpgradeMachine&&) noexcept = default;

    galay::ssl::SslMachineAction<result_type> advance() {
        if (m_state.is_finished()) {
            return galay::ssl::SslMachineAction<result_type>::complete(m_state.take_result());
        }
        if (m_state.has_pending_send()) {
            return galay::ssl::SslMachineAction<result_type>::send(
                m_state.send_data(), m_state.remaining_send_bytes());
        }
        if (m_state.try_parse_upgrade_response()) {
            return galay::ssl::SslMachineAction<result_type>::complete(m_state.take_result());
        }
        char* recv_buffer = nullptr;
        size_t recv_length = 0;
        if (!m_state.prepare_recv_window(recv_buffer, recv_length)) {
            if (!m_state.is_finished()) {
                m_state.set_protocol_error("Upgrade response too large");
            }
            return galay::ssl::SslMachineAction<result_type>::complete(m_state.take_result());
        }
        return galay::ssl::SslMachineAction<result_type>::recv(recv_buffer, recv_length);
    }

    void on_handshake(std::expected<void, galay::ssl::SslError>) {}

    void on_recv(std::expected<size_t, galay::ssl::SslError> result) {
        if (!result) {
            m_state.set_ssl_error(result.error());
            return;
        }
        if (result.value() == 0) {
            m_state.set_protocol_error("Connection closed");
            return;
        }
        m_state.on_bytes_received(result.value());
    }

    void on_send(std::expected<size_t, galay::ssl::SslError> result) {
        if (!result) {
            m_state.set_ssl_error(result.error());
            return;
        }
        m_state.on_bytes_sent(result.value());
    }

    void on_shutdown(std::expected<void, galay::ssl::SslError>) {}

    WsSessionSslUpgradeState<SocketType, Strategy> m_state;
};
#endif

template<typename SocketType, RingBufferBackendStrategy Strategy>
auto build_upgrade_operation(WsSessionUpgraderImpl<SocketType, Strategy>* upgrader) {
    using ResultType = std::expected<bool, WsError>;
    if constexpr (is_ssl_socket_v<SocketType>) {
#ifdef GALAY_SSL_FEATURE_ENABLED
        return galay::ssl::SslAwaitableBuilder<ResultType>::from_state_machine(
                   upgrader->m_session->m_socket.controller(),
                   &upgrader->m_session->m_socket,
                   WsSessionSslUpgradeMachine<SocketType, Strategy>(upgrader))
            .build();
#else
        static_assert(!sizeof(SocketType), "SSL support is disabled");
#endif
    } else {
        return galay::kernel::AwaitableBuilder<ResultType>::from_state_machine(
                   upgrader->m_session->m_socket.controller(),
                   WsSessionTcpUpgradeFlow<SocketType, Strategy>(upgrader))
            .build();
    }
}

} // namespace detail

/**
 * @brief WebSocket会话模板类
 * @details 持有 socket、ring_buffer、reader 和 writer，负责WebSocket升级和通信
 */
template<typename SocketType, RingBufferBackendStrategy Strategy>
class WsSessionImpl
{
public:
    using RingBufferType = WsRingBufferOf<Strategy>;
    WsSessionImpl(SocketType& socket,
                  WsUrl url,
                  const WsWriterSetting& writer_setting,
                  size_t ring_buffer_size = 8192,
                  const WsReaderSetting& reader_setting = WsReaderSetting())
        : m_socket_owner(nullptr)
        , m_socket(socket)
        , m_url(std::move(url))
        , m_ring_buffer(ring_buffer_size)
        , m_write_mutex()
        , m_write_poisoned(std::make_shared<std::atomic<bool>>(false))
        , m_ssl_io_gate(make_initial_ssl_io_gate())
        , m_reader(m_ring_buffer,
                   reader_setting,
                   socket,
                   false,
                   std::make_shared<detail::WsFragmentProgress>(),
                   m_ssl_io_gate)  // is_server=false (客户端)
        , m_writer(writer_setting, socket, &m_write_mutex, m_write_poisoned, m_ssl_io_gate)
        , m_upgraded(false)
    {
    }

    WsSessionImpl(std::shared_ptr<SocketType> socket_owner,
                  WsUrl url,
                  const WsWriterSetting& writer_setting,
                  size_t ring_buffer_size = 8192,
                  const WsReaderSetting& reader_setting = WsReaderSetting())
        : m_socket_owner(std::move(socket_owner))
        , m_socket(*m_socket_owner)
        , m_url(std::move(url))
        , m_ring_buffer(ring_buffer_size)
        , m_write_mutex()
        , m_write_poisoned(std::make_shared<std::atomic<bool>>(false))
        , m_ssl_io_gate(make_initial_ssl_io_gate())
        , m_reader(m_ring_buffer,
                   reader_setting,
                   m_socket,
                   false,
                   std::make_shared<detail::WsFragmentProgress>(),
                   m_ssl_io_gate)  // is_server=false (客户端)
        , m_writer(writer_setting, m_socket, &m_write_mutex, m_write_poisoned, m_ssl_io_gate)
        , m_upgraded(false)
    {
    }

private:
    WsSessionImpl(const WsSessionImpl&) = delete;
    WsSessionImpl& operator=(const WsSessionImpl&) = delete;
public:
    WsSessionImpl(WsSessionImpl&&) = delete;
    WsSessionImpl& operator=(WsSessionImpl&&) = delete;

    WsReaderImpl<SocketType, Strategy>& get_reader() {
        return m_reader;
    }

    WsWriterImpl<SocketType>& get_writer() {
        return m_writer;
    }

    /**
     * @brief 执行WebSocket升级握手
     * @return 升级器对象
     */
    WsSessionUpgraderImpl<SocketType, Strategy> upgrade() {
        return WsSessionUpgraderImpl<SocketType, Strategy>(this);
    }

    bool is_upgraded() const {
        return m_upgraded;
    }

    // 便捷方法：发送文本消息
    auto send_text(const std::string& text, bool fin = true) {
        return m_writer.send_text(text, fin);
    }

    // 便捷方法：发送文本消息（移动语义）
    auto send_text(std::string&& text, bool fin = true) {
        return m_writer.send_text(std::move(text), fin);
    }

    // 便捷方法：发送文本消息（借用视图）
    template<std::same_as<std::string_view> View>
    auto send_text(View text, bool fin = true) {
        return m_writer.send_text(text, fin);
    }

    // 便捷方法：发送二进制消息
    auto send_binary(const std::string& data, bool fin = true) {
        return m_writer.send_binary(data, fin);
    }

    // 便捷方法：发送二进制消息（移动语义）
    auto send_binary(std::string&& data, bool fin = true) {
        return m_writer.send_binary(std::move(data), fin);
    }

    // 便捷方法：发送二进制消息（借用视图）
    template<std::same_as<std::string_view> View>
    auto send_binary(View data, bool fin = true) {
        return m_writer.send_binary(data, fin);
    }

    // 便捷方法：发送Ping
    auto send_ping(const std::string& data = "") {
        return m_writer.send_ping(data);
    }

    template<std::same_as<std::string_view> View>
    auto send_ping(View data) {
        return m_writer.send_ping(data);
    }

    // 便捷方法：发送Pong
    auto send_pong(const std::string& data = "") {
        return m_writer.send_pong(data);
    }

    template<std::same_as<std::string_view> View>
    auto send_pong(View data) {
        return m_writer.send_pong(data);
    }

    // 便捷方法：发送Close
    auto send_close(WsCloseCode code = WsCloseCode::Normal, const std::string& reason = "") {
        return m_writer.send_close(code, reason);
    }

    template<std::same_as<std::string_view> View>
    auto send_close(WsCloseCode code, View reason) {
        return m_writer.send_close(code, reason);
    }

    // 便捷方法：发送单帧
    auto send_frame(const WsFrame& frame) {
        return m_writer.send_frame(frame);
    }

    auto send_frame(WsFrame&& frame) {
        return m_writer.send_frame(std::move(frame));
    }

    auto send_frame(WsFrameView frame) {
        return m_writer.send_frame(frame);
    }

    // 便捷方法：批量发送多帧
    auto send_frames(std::span<const WsFrameView> frames) {
        return m_writer.send_frames(frames);
    }

    auto send_frames(std::span<const WsFrame> frames) {
        return m_writer.send_frames(frames);
    }

    // 便捷方法：接收消息
    auto get_message(std::string& message, WsOpcode& opcode) {
        return m_reader.get_message(message, opcode);
    }

    // 便捷方法：接收消息并自动处理 Ping/Pong 空闲心跳与超时断连
    galay::kernel::Task<std::expected<bool, WsError>> read_message_with_heartbeat(
        std::string& message,
        WsOpcode& opcode,
        WsHeartbeatConfig heartbeat)
    {
        auto res = co_await WsConnImpl<SocketType, Strategy>::read_ws_message_with_heartbeat(
            m_reader, m_writer, message, opcode, std::move(heartbeat));
        if (!res) {
            co_return std::unexpected(WsError(kWsConnectionError, "WebSocket heartbeat task failed"));
        }
        co_return std::move(*res);
    }

    // 便捷方法：接收帧
    auto get_frame(WsFrame& frame) {
        return m_reader.get_frame(frame);
    }

    // 便捷方法：批量零拷贝接收当前缓冲内所有完整帧
    template<typename Visitor>
    auto get_frames(Visitor&& visitor) {
        return m_reader.get_frames(std::forward<Visitor>(visitor));
    }

    friend struct detail::WsSessionUpgradeFlowBase;
    friend struct detail::WsSessionTcpUpgradeFlow<SocketType, Strategy>;
    friend auto detail::build_upgrade_operation<SocketType, Strategy>(
        WsSessionUpgraderImpl<SocketType, Strategy>*);
    friend bool detail::parse_session_upgrade_buffer<WsSessionImpl<SocketType, Strategy>>(
        WsSessionImpl<SocketType, Strategy>&,
        galay::http::HttpResponse&,
        std::string_view,
        std::optional<WsError>&);
#ifdef GALAY_SSL_FEATURE_ENABLED
    friend struct detail::WsSessionSslUpgradeState<SocketType, Strategy>;
#endif
    friend class WsSessionUpgraderImpl<SocketType, Strategy>;

private:
    static std::shared_ptr<detail::WsSslIoGate> make_initial_ssl_io_gate() {
        if constexpr (is_ssl_socket_v<SocketType>) {
            return std::make_shared<detail::WsSslIoGate>();
        } else {
            return nullptr;
        }
    }

    std::shared_ptr<SocketType> m_socket_owner;
    SocketType& m_socket;
    WsUrl m_url;
    RingBufferType m_ring_buffer;
    galay::kernel::AsyncMutex m_write_mutex;
    std::shared_ptr<std::atomic<bool>> m_write_poisoned;
    std::shared_ptr<detail::WsSslIoGate> m_ssl_io_gate;
    WsReaderImpl<SocketType, Strategy> m_reader;
    WsWriterImpl<SocketType> m_writer;
    bool m_upgraded;
};

using WsSession = WsSessionImpl<galay::async::AsyncTcpSocket>;

} // namespace galay::websocket

#ifdef GALAY_SSL_FEATURE_ENABLED
#include "../../galay-ssl/async/ssl_socket.h"

namespace galay::websocket {

using WssSession = WsSessionImpl<galay::ssl::SslSocket>;

} // namespace galay::websocket
#endif

#endif // GALAY_WS_SESSION_H
