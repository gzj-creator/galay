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
#include "ws_url.h"
#include "../../galay-http/protoc/http_response.h"
#include "../../galay-http/builder/http_builder.h"
#include "../../galay-utils/buffer/bytes.hpp"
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

using namespace galay::async;
using namespace galay::kernel;
using ::galay::utils::Bytes;
using ::galay::utils::RingBuffer;
using namespace galay::http;

template<typename SocketType,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class WsSessionImpl;

template<typename SocketType,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class WsSessionUpgraderImpl;

namespace detail {
template<typename SocketType,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector,
         bool IsSsl = is_ssl_socket_v<SocketType>>
class WsSessionUpgradeOperation;
template<typename SocketType,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
struct WsSessionTcpUpgradeFlow;
#ifdef GALAY_SSL_FEATURE_ENABLED
template<typename SocketType,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
struct WsSessionSslUpgradeState;
#endif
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
        return detail::WsSessionUpgradeOperation<SocketType, Strategy>(this);
    }

    friend class detail::WsSessionUpgradeOperation<SocketType, Strategy, false>;
    friend struct detail::WsSessionTcpUpgradeFlow<SocketType, Strategy>;
#ifdef GALAY_SSL_FEATURE_ENABLED
    friend class detail::WsSessionUpgradeOperation<SocketType, Strategy, true>;
    friend struct detail::WsSessionSslUpgradeState<SocketType, Strategy>;
#endif

private:
    WsSessionImpl<SocketType, Strategy>* m_session;
};

namespace detail {

inline std::string_view trim_ws_header_ascii(std::string_view value) noexcept {
    size_t begin = 0;
    size_t end = value.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(value[begin]))) {
        ++begin;
    }
    while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1]))) {
        --end;
    }
    return value.substr(begin, end - begin);
}

inline bool equals_ws_ascii_ci(std::string_view lhs, std::string_view rhs) noexcept {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (size_t i = 0; i < lhs.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(lhs[i])) !=
            std::tolower(static_cast<unsigned char>(rhs[i]))) {
            return false;
        }
    }
    return true;
}

inline bool ws_header_contains_token_ci(std::string_view raw,
                                        std::string_view expected_token) noexcept {
    size_t pos = 0;
    while (pos < raw.size()) {
        const size_t comma = raw.find(',', pos);
        const size_t end = (comma == std::string_view::npos) ? raw.size() : comma;
        const std::string_view token = trim_ws_header_ascii(raw.substr(pos, end - pos));
        if (!token.empty() && equals_ws_ascii_ci(token, expected_token)) {
            return true;
        }
        if (comma == std::string_view::npos) {
            break;
        }
        pos = comma + 1;
    }
    return false;
}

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
    auto request = Http1_1RequestBuilder::get(url.path)
        .header("Host", format_ws_host_header(url))
        .header("Upgrade", "websocket")
        .header("Connection", "Upgrade")
        .header("Sec-WebSocket-Key", out_ws_key)
        .header("Sec-WebSocket-Version", "13")
        .build();
    return request.to_string();
}

inline std::optional<WsError> validate_ws_upgrade_response_headers(
    HttpResponse& response,
    const std::string& ws_key) {
    if (response.header().version() != HttpVersion::HttpVersion_1_1) {
        return WsError(kWsUpgradeFailed, "Invalid HTTP version in upgrade response");
    }
    if (response.header().code() != HttpStatusCode::SwitchingProtocol_101) {
        return WsError(
            kWsUpgradeFailed,
            "Upgrade failed with status " +
                std::to_string(static_cast<int>(response.header().code())));
    }
    auto& headers = response.header().header_pairs();
    if (!headers.has_key("Upgrade") ||
        !ws_header_contains_token_ci(headers.get_value("Upgrade"), "websocket")) {
        return WsError(kWsUpgradeFailed, "Missing or invalid Upgrade header");
    }
    if (!headers.has_key("Connection") ||
        !ws_header_contains_token_ci(headers.get_value("Connection"), "upgrade")) {
        return WsError(kWsUpgradeFailed, "Missing or invalid Connection header");
    }
    if (!headers.has_key("Sec-WebSocket-Accept")) {
        return WsError(kWsUpgradeFailed, "Missing Sec-WebSocket-Accept header");
    }
    const std::string raw_accept_key = headers.get_value("Sec-WebSocket-Accept");
    if (trim_ws_header_ascii(raw_accept_key) != WsUpgrade::generate_accept_key(ws_key)) {
        return WsError(kWsUpgradeFailed, "Invalid Sec-WebSocket-Accept value");
    }
    if (headers.has_key("Sec-WebSocket-Extensions") &&
        !trim_ws_header_ascii(headers.get_value("Sec-WebSocket-Extensions")).empty()) {
        return WsError(kWsUpgradeFailed, "Unsolicited Sec-WebSocket-Extensions header");
    }
    if (headers.has_key("Sec-WebSocket-Protocol") &&
        !trim_ws_header_ascii(headers.get_value("Sec-WebSocket-Protocol")).empty()) {
        return WsError(kWsUpgradeFailed, "Unsolicited Sec-WebSocket-Protocol header");
    }
    return std::nullopt;
}

template<typename Derived, typename InnerOperation>
class WsSessionUpgradeAwaitableBase
    : public SequenceAwaitableBase
    , public galay::kernel::TimeoutMethods<Derived>
{
public:
    using ResultType = std::expected<bool, WsError>;
    using result_type = ResultType;

    explicit WsSessionUpgradeAwaitableBase(IOController* controller, bool already_upgraded)
        : SequenceAwaitableBase(controller)
        , m_result(true)
        , m_ready(already_upgraded) {}

    ~WsSessionUpgradeAwaitableBase() {
        cleanup_inner_if_armed();
    }

    WsSessionUpgradeAwaitableBase(const WsSessionUpgradeAwaitableBase&) = delete;
    WsSessionUpgradeAwaitableBase& operator=(const WsSessionUpgradeAwaitableBase&) = delete;

    WsSessionUpgradeAwaitableBase(WsSessionUpgradeAwaitableBase&& other) noexcept
        : SequenceAwaitableBase(std::move(other))
        , galay::kernel::TimeoutMethods<Derived>(std::move(other))
        , m_result(std::move(other.m_result))
        , m_inner_operation(std::move(other.m_inner_operation))
        , m_ready(other.m_ready)
        , m_inner_armed(std::exchange(other.m_inner_armed, false))
        , m_inner_completed(std::exchange(other.m_inner_completed, false)) {}

    WsSessionUpgradeAwaitableBase& operator=(WsSessionUpgradeAwaitableBase&& other) noexcept {
        if (this != &other) {
            cleanup_inner_if_armed();
            m_inner_operation.reset();
            SequenceAwaitableBase::operator=(std::move(other));
            galay::kernel::TimeoutMethods<Derived>::operator=(std::move(other));
            m_result = std::move(other.m_result);
            m_inner_operation = std::move(other.m_inner_operation);
            m_ready = other.m_ready;
            m_inner_armed = std::exchange(other.m_inner_armed, false);
            m_inner_completed = std::exchange(other.m_inner_completed, false);
        }
        return *this;
    }

    bool await_ready() noexcept {
        return m_ready || (m_inner_operation != nullptr && m_inner_operation->await_ready());
    }

    template<typename Promise>
    decltype(auto) await_suspend(std::coroutine_handle<Promise> handle) {
        if (m_inner_operation == nullptr) {
            cancel_bound_timeout_timer();
            return false;
        }
        forward_bound_timeout_timer(*m_inner_operation);
        m_inner_armed = true;
        return m_inner_operation->await_suspend(handle);
    }

    void bind_timeout_timer(TimeoutTimer* timer) noexcept {
        SequenceAwaitableBase::bind_timeout_timer(timer);
    }

    ResultType await_resume() {
        if (!m_result.has_value()) {
            cleanup_inner_if_armed();
            const auto& io_error = m_result.error();
            if (IOError::contains(io_error.code(), kTimeout)) {
                return std::unexpected(WsError(kWsTimeout, "Upgrade timeout"));
            }
            if (IOError::contains(io_error.code(), kDisconnectError)) {
                return std::unexpected(WsError(kWsConnectionClosed, io_error.message()));
            }
            return std::unexpected(WsError(kWsConnectionError, io_error.message()));
        }

        if (m_ready) {
            return true;
        }
        m_inner_completed = true;
        return m_inner_operation->await_resume();
    }

    IOTask* front() override {
        return m_inner_operation ? m_inner_operation->front() : nullptr;
    }

    const IOTask* front() const override {
        return m_inner_operation ? m_inner_operation->front() : nullptr;
    }

    void pop_front() override {
        if (m_inner_operation) {
            m_inner_operation->pop_front();
        }
    }

    bool empty() const override {
        return m_inner_operation == nullptr || m_inner_operation->empty();
    }

#ifdef USE_IOURING
    SequenceProgress prepare_for_submit() override {
        return m_inner_operation ? m_inner_operation->prepare_for_submit() : SequenceProgress::kCompleted;
    }

    SequenceProgress on_active_event(struct io_uring_cqe* cqe, GHandle handle) override {
        return m_inner_operation ? m_inner_operation->on_active_event(cqe, handle) : SequenceProgress::kCompleted;
    }
#else
    SequenceProgress prepare_for_submit(GHandle handle) override {
        return m_inner_operation ? m_inner_operation->prepare_for_submit(handle) : SequenceProgress::kCompleted;
    }

    SequenceProgress on_active_event(GHandle handle) override {
        return m_inner_operation ? m_inner_operation->on_active_event(handle) : SequenceProgress::kCompleted;
    }
#endif

    std::expected<bool, galay::kernel::IOError> m_result;

protected:
    void cleanup_inner_if_armed() {
        if (m_inner_operation != nullptr && m_inner_armed && !m_inner_completed) {
            m_inner_operation->on_completed();
            m_inner_completed = true;
        }
    }

    std::unique_ptr<InnerOperation> m_inner_operation;
    bool m_ready = false;
    bool m_inner_armed = false;
    bool m_inner_completed = false;
};

struct WsSessionUpgradeFlowBase {
    using ResultType = std::expected<bool, WsError>;

    template<typename SessionT>
    explicit WsSessionUpgradeFlowBase(SessionT& session)
        : m_send_buffer(build_ws_upgrade_request_string(session.m_url, m_ws_key))
        , m_recv_buffer(std::max<size_t>(session.m_ring_buffer.capacity(), 1)) {}

    WsSessionUpgradeFlowBase(const WsSessionUpgradeFlowBase&) = delete;
    WsSessionUpgradeFlowBase& operator=(const WsSessionUpgradeFlowBase&) = delete;
    WsSessionUpgradeFlowBase(WsSessionUpgradeFlowBase&&) noexcept = default;
    WsSessionUpgradeFlowBase& operator=(WsSessionUpgradeFlowBase&&) noexcept = default;

    std::string m_ws_key;
    std::string m_send_buffer;
    HttpResponse m_upgrade_response;
    std::vector<char> m_recv_buffer;
};

template<typename SessionT>
inline bool parse_session_upgrade_buffer(SessionT& session,
                                         HttpResponse& response,
                                         const std::string& ws_key,
                                         std::optional<WsError>& out_error) {
    auto iovecs = borrow_read_iovecs(session.m_ring_buffer);
    if (iovecs.empty()) {
        return false;
    }

    std::vector<iovec> parse_iovecs;
    if (IoVecWindow::build_window(iovecs, parse_iovecs) == 0) {
        return false;
    }

    auto [error_code, consumed] = response.from_io_vec(parse_iovecs);
    if (consumed > 0) {
        session.m_ring_buffer.consume(consumed);
    }

    if (error_code == kIncomplete || error_code == kHeaderInComplete) {
        if (session.m_ring_buffer.full()) {
            out_error = WsError(kWsProtocolError, "Upgrade response too large");
            return true;
        }
        return false;
    }

    if (error_code != kNoError) {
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
        , m_session(upgrader->m_session) {}

    WsSessionTcpUpgradeFlow(const WsSessionTcpUpgradeFlow&) = delete;
    WsSessionTcpUpgradeFlow& operator=(const WsSessionTcpUpgradeFlow&) = delete;
    WsSessionTcpUpgradeFlow(WsSessionTcpUpgradeFlow&&) noexcept = default;
    WsSessionTcpUpgradeFlow& operator=(WsSessionTcpUpgradeFlow&&) noexcept = default;

    MachineAction<ResultType> advance() {
        if (m_finished) {
            return MachineAction<ResultType>::complete(take_result());
        }

        if (m_send_offset < m_send_buffer.size()) {
            m_send_iovecs[0].iov_base = m_send_buffer.data() + m_send_offset;
            m_send_iovecs[0].iov_len = m_send_buffer.size() - m_send_offset;
            return MachineAction<ResultType>::wait_writev(m_send_iovecs.data(), 1);
        }

        if (parse_session_upgrade_buffer(*m_session, m_upgrade_response, m_ws_key, m_error)) {
            m_finished = true;
            return MachineAction<ResultType>::complete(take_result());
        }

        m_write_iovecs = borrow_write_iovecs(m_session->m_ring_buffer);
        if (m_write_iovecs.empty()) {
            m_error = WsError(kWsProtocolError, "Upgrade response too large");
            m_finished = true;
            return MachineAction<ResultType>::complete(take_result());
        }

        return MachineAction<ResultType>::wait_readv(
            m_write_iovecs.data(), m_write_iovecs.size());
    }

    void on_write(std::expected<size_t, IOError> result) {
        if (!result) {
            const auto& error = result.error();
            const auto code = IOError::contains(error.code(), kTimeout)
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

    void on_read(std::expected<size_t, IOError> result) {
        if (!result) {
            const auto& error = result.error();
            WsErrorCode code = kWsConnectionError;
            if (IOError::contains(error.code(), kTimeout)) {
                code = kWsTimeout;
            } else if (IOError::contains(error.code(), kDisconnectError)) {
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
    BorrowedIovecs<2> m_write_iovecs;
    std::optional<WsError> m_error;
    bool m_finished = false;
};

template<typename SocketType, RingBufferBackendStrategy Strategy>
class WsSessionUpgradeOperation<SocketType, Strategy, false>
    : public WsSessionUpgradeAwaitableBase<
          WsSessionUpgradeOperation<SocketType, Strategy, false>,
          galay::kernel::StateMachineAwaitable<
              WsSessionTcpUpgradeFlow<SocketType, Strategy>>>
{
    using FlowType = WsSessionTcpUpgradeFlow<SocketType, Strategy>;
    using InnerOp = galay::kernel::StateMachineAwaitable<FlowType>;
    using Base = WsSessionUpgradeAwaitableBase<WsSessionUpgradeOperation<SocketType, Strategy, false>, InnerOp>;

public:
    using typename Base::ResultType;

    explicit WsSessionUpgradeOperation(WsSessionUpgraderImpl<SocketType, Strategy>* upgrader)
        : Base(upgrader->m_session->m_socket.controller(), upgrader->m_session->m_upgraded)
    {
        if (this->m_ready) {
            return;
        }

        this->m_inner_operation = std::make_unique<InnerOp>(
            AwaitableBuilder<ResultType>::from_state_machine(
                upgrader->m_session->m_socket.controller(),
                FlowType(upgrader))
                .build());
    }

    ~WsSessionUpgradeOperation() {
        this->cleanup_inner_if_armed();
        this->m_inner_operation.reset();
    }

    WsSessionUpgradeOperation(const WsSessionUpgradeOperation&) = delete;
    WsSessionUpgradeOperation& operator=(const WsSessionUpgradeOperation&) = delete;
    WsSessionUpgradeOperation(WsSessionUpgradeOperation&&) noexcept = default;

    WsSessionUpgradeOperation& operator=(WsSessionUpgradeOperation&& other) noexcept {
        if (this != &other) {
            this->cleanup_inner_if_armed();
            this->m_inner_operation.reset();
            Base::operator=(std::move(other));
        }
        return *this;
    }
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
        if (m_session->m_ring_buffer.full()) {
            buffer = nullptr;
            length = 0;
            return false;
        }
        buffer = m_recv_buffer.data();
        length = std::min(m_recv_buffer.size(), m_session->m_ring_buffer.writable());
        return length > 0;
    }

    void on_bytes_received(size_t recv_bytes) {
        auto& session = *m_session;
        if (session.m_ring_buffer.try_write_batch(m_recv_buffer.data(), recv_bytes) != recv_bytes) {
            set_protocol_error("Upgrade response too large");
        }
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
    std::optional<ResultType> m_result;
    std::optional<WsError> m_error;
};

template<typename SocketType,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
struct WsSessionSslUpgradeMachine {
    using result_type = std::expected<bool, WsError>;

    explicit WsSessionSslUpgradeMachine(
        std::shared_ptr<WsSessionSslUpgradeState<SocketType, Strategy>> state)
        : m_state(std::move(state)) {}

    galay::ssl::SslMachineAction<result_type> advance() {
        if (m_state->is_finished()) {
            return galay::ssl::SslMachineAction<result_type>::complete(m_state->take_result());
        }
        if (m_state->has_pending_send()) {
            return galay::ssl::SslMachineAction<result_type>::send(
                m_state->send_data(), m_state->remaining_send_bytes());
        }
        if (m_state->try_parse_upgrade_response()) {
            return galay::ssl::SslMachineAction<result_type>::complete(m_state->take_result());
        }
        char* recv_buffer = nullptr;
        size_t recv_length = 0;
        if (!m_state->prepare_recv_window(recv_buffer, recv_length)) {
            if (!m_state->is_finished()) {
                m_state->set_protocol_error("Upgrade response too large");
            }
            return galay::ssl::SslMachineAction<result_type>::complete(m_state->take_result());
        }
        return galay::ssl::SslMachineAction<result_type>::recv(recv_buffer, recv_length);
    }

    void on_handshake(std::expected<void, galay::ssl::SslError>) {}

    void on_recv(std::expected<size_t, galay::ssl::SslError> result) {
        if (!result) {
            m_state->set_ssl_error(result.error());
            return;
        }
        if (result.value() == 0) {
            m_state->set_protocol_error("Connection closed");
            return;
        }
        m_state->on_bytes_received(result.value());
    }

    void on_send(std::expected<size_t, galay::ssl::SslError> result) {
        if (!result) {
            m_state->set_ssl_error(result.error());
            return;
        }
        m_state->on_bytes_sent(result.value());
    }

    void on_shutdown(std::expected<void, galay::ssl::SslError>) {}

    std::shared_ptr<WsSessionSslUpgradeState<SocketType, Strategy>> m_state;
};

template<typename SocketType, RingBufferBackendStrategy Strategy>
class WsSessionUpgradeOperation<SocketType, Strategy, true>
    : public WsSessionUpgradeAwaitableBase<
          WsSessionUpgradeOperation<SocketType, Strategy, true>,
          galay::ssl::SslStateMachineAwaitable<WsSessionSslUpgradeMachine<SocketType, Strategy>>>
{
    using InnerOp = galay::ssl::SslStateMachineAwaitable<WsSessionSslUpgradeMachine<SocketType, Strategy>>;
    using Base = WsSessionUpgradeAwaitableBase<WsSessionUpgradeOperation<SocketType, Strategy, true>, InnerOp>;

public:
    using typename Base::ResultType;

    explicit WsSessionUpgradeOperation(WsSessionUpgraderImpl<SocketType, Strategy>* upgrader)
        : Base(upgrader->m_session->m_socket.controller(), upgrader->m_session->m_upgraded)
    {
        if (this->m_ready) {
            return;
        }

        auto state = std::make_shared<WsSessionSslUpgradeState<SocketType, Strategy>>(upgrader);
        this->m_inner_operation = std::make_unique<InnerOp>(
            galay::ssl::SslAwaitableBuilder<ResultType>::from_state_machine(
                upgrader->m_session->m_socket.controller(),
                &upgrader->m_session->m_socket,
                WsSessionSslUpgradeMachine<SocketType, Strategy>(std::move(state)))
                .build());
    }
};
#endif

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
        : m_socket(socket)
        , m_url(std::move(url))
        , m_ring_buffer(ring_buffer_size)
        , m_write_mutex()
        , m_writer_setting(writer_setting)
        , m_reader(m_ring_buffer, reader_setting, socket, false, true)  // is_server=false, use_mask=true (客户端)
        , m_writer(writer_setting, socket, &m_write_mutex)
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
        const WsHeartbeatConfig& heartbeat)
    {
        WsWriterImpl<SocketType> control_writer(m_writer_setting, m_socket, &m_write_mutex);
        auto res = co_await WsConnImpl<SocketType, Strategy>::read_ws_message_with_heartbeat(
            m_reader, control_writer, message, opcode, heartbeat);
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
    friend class detail::WsSessionUpgradeOperation<SocketType, Strategy, false>;
    friend struct detail::WsSessionTcpUpgradeFlow<SocketType, Strategy>;
    friend bool detail::parse_session_upgrade_buffer<WsSessionImpl<SocketType, Strategy>>(
        WsSessionImpl<SocketType, Strategy>&,
        HttpResponse&,
        const std::string&,
        std::optional<WsError>&);
#ifdef GALAY_SSL_FEATURE_ENABLED
    friend class detail::WsSessionUpgradeOperation<SocketType, Strategy, true>;
    friend struct detail::WsSessionSslUpgradeState<SocketType, Strategy>;
#endif
    friend class WsSessionUpgraderImpl<SocketType, Strategy>;

private:
    SocketType& m_socket;
    WsUrl m_url;
    RingBufferType m_ring_buffer;
    galay::kernel::AsyncMutex m_write_mutex;
    WsWriterSetting m_writer_setting;
    WsReaderImpl<SocketType, Strategy> m_reader;
    WsWriterImpl<SocketType> m_writer;
    bool m_upgraded;
};

using WsSession = WsSessionImpl<AsyncTcpSocket>;

} // namespace galay::websocket

#ifdef GALAY_SSL_FEATURE_ENABLED
#include "../../galay-ssl/async/ssl_socket.h"

namespace galay::websocket {

using WssSession = WsSessionImpl<galay::ssl::SslSocket>;

} // namespace galay::websocket
#endif

#endif // GALAY_WS_SESSION_H
