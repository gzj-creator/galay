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
#include "../kernel/ws_conn.h"
#include "../server/ws_upgrade.h"
#include "../../galay-http/common/iovec_utils.h"
#include "../../galay-http/protoc/http_header.h"
#include "../../galay-http/protoc/http_request.h"
#include "../../galay-http/protoc/http_response.h"
#include "../../galay-http/builder/http_builder.h"
#include "../../galay-kernel/async/async_dns.h"
#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-utils/buffer/bytes.hpp"
#include "../kernel/ws_ring_buffer.h"
#include "../../galay-kernel/core/awaitable.h"
#include "../../galay-kernel/core/task.h"
#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <expected>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <vector>

#ifdef GALAY_SSL_FEATURE_ENABLED
#include "../../galay-ssl/async/ssl_await.h"
#include "../../galay-ssl/async/ssl_socket.h"
#include "../../galay-ssl/ssl/ssl_context.h"
#endif

namespace galay::websocket
{

using namespace galay::async;
using namespace galay::kernel;
using ::galay::utils::Bytes;
using ::galay::utils::RingBuffer;
using namespace galay::http;

template<typename SocketType>
class WsClientImpl;

template<typename SocketType,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class WsUpgraderImpl;

/**
 * @brief WebSocket 客户端配置
 */
struct WsClientConfig
{
    bool tcp_no_delay = true; ///< 是否为连接 socket 启用 TCP_NODELAY
    HeaderPair::Mode header_mode = HeaderPair::Mode::ClientSide; ///< HTTP 头部归一化策略
};

/**
 * @brief WebSocket 客户端 builder
 * @details builder 只收集升级请求所需的头部策略，不直接持有网络资源。
 */
class WsClientBuilder {
public:
    WsClientBuilder& tcp_no_delay(bool v) { m_config.tcp_no_delay = v; return *this; }
    WsClientBuilder& header_mode(HeaderPair::Mode v) { m_config.header_mode = v; return *this; }
    WsClientImpl<AsyncTcpSocket> build() const;
    WsClientConfig build_config() const { return m_config; }

private:
    WsClientConfig m_config;
};

namespace detail {

template<typename SocketType,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
struct WsClientUpgradeState {
    using ResultType = std::expected<bool, WsError>;
    using RingBufferType = WsRingBufferOf<Strategy>;

    WsClientUpgradeState(SocketType* socket,
                         RingBufferType* ring_buffer,
                         WsUrl url,
                         std::unique_ptr<WsConnImpl<SocketType, Strategy>>* ws_conn_ptr)
        : m_socket(socket)
        , m_ring_buffer(ring_buffer)
        , m_url(std::move(url))
        , m_ws_conn_ptr(ws_conn_ptr)
    {
        initialize();
    }

private:
    WsClientUpgradeState(const WsClientUpgradeState&) = delete;
    WsClientUpgradeState& operator=(const WsClientUpgradeState&) = delete;
public:
    WsClientUpgradeState(WsClientUpgradeState&&) = delete;
    WsClientUpgradeState& operator=(WsClientUpgradeState&&) = delete;

    bool is_finished() const {
        return m_result.has_value() || m_error.has_value();
    }

    ResultType take_result() {
        if (m_error.has_value()) {
            return std::unexpected(std::move(*m_error));
        }
        return m_result.value_or(ResultType(true));
    }

    bool has_pending_send() const {
        return !is_finished() && m_send_offset < m_send_buffer.size();
    }

    const char* send_data() const {
        return m_send_buffer.data() + m_send_offset;
    }

    size_t remaining_send_bytes() const {
        return m_send_buffer.size() - m_send_offset;
    }

    void prepare_send_window() {
        if (!has_pending_send()) {
            m_send_iovecs[0] = {.iov_base = nullptr, .iov_len = 0};
            return;
        }

        m_send_iovecs[0] = {
            .iov_base = const_cast<char*>(send_data()),
            .iov_len = remaining_send_bytes()
        };
    }

    const struct iovec* send_iovecs_data() const {
        return m_send_iovecs.data();
    }

    size_t send_iovecs_count() const {
        return has_pending_send() ? 1 : 0;
    }

    void on_bytes_sent(size_t sent_bytes) {
        if (sent_bytes == 0) {
            return;
        }
        if (sent_bytes > remaining_send_bytes()) {
            set_protocol_error("Send progress overflow");
            return;
        }
        m_send_offset += sent_bytes;
    }

    bool prepare_recv_window() {
        if (!ensure_resources()) {
            return false;
        }
        m_write_iovecs = borrow_write_iovecs(*m_ring_buffer);
        return !m_write_iovecs.empty();
    }

    bool prepare_recv_window(char*& buffer, size_t& length) {
        if (!prepare_recv_window()) {
            buffer = nullptr;
            length = 0;
            return false;
        }

        if (!IoVecWindow::bind_first_non_empty(m_write_iovecs, buffer, length)) {
            buffer = nullptr;
            length = 0;
            return false;
        }

        return length > 0;
    }

    const struct iovec* recv_iovecs_data() const {
        return m_write_iovecs.data();
    }

    size_t recv_iovecs_count() const {
        return m_write_iovecs.size();
    }

    void on_bytes_received(size_t recv_bytes) {
        if (ensure_resources()) {
            m_ring_buffer->produce(recv_bytes);
        }
    }

    bool try_parse_upgrade_response() {
        if (!ensure_resources()) {
            return true;
        }

        auto read_iovecs = borrow_read_iovecs(*m_ring_buffer);
        if (read_iovecs.empty()) {
            return false;
        }

        std::vector<iovec> parse_iovecs;
        if (IoVecWindow::build_window(read_iovecs, parse_iovecs) == 0) {
            return false;
        }

        auto [error_code, consumed] = m_upgrade_response.from_io_vec(parse_iovecs);
        if (consumed > 0) {
            m_ring_buffer->consume(consumed);
        }

        if (error_code == HttpErrorCode::kIncomplete ||
            error_code == HttpErrorCode::kHeaderInComplete) {
            return false;
        }

        if (error_code != HttpErrorCode::kNoError) {
            set_protocol_error("Failed to parse upgrade response");
            return true;
        }

        if (!m_upgrade_response.is_complete()) {
            return false;
        }

        if (!validate_upgrade_response()) {
            return true;
        }

        *m_ws_conn_ptr = std::make_unique<WsConnImpl<SocketType, Strategy>>(
            std::move(*m_socket),
            std::move(*m_ring_buffer),
            false);
        m_result = true;
        return true;
    }

    void set_send_error(const galay::kernel::IOError& io_error) {
        if (galay::kernel::IOError::contains(io_error.code(), galay::kernel::kTimeout)) {
            m_error = WsError(kWsTimeout, io_error.message());
            return;
        }
        m_error = WsError(kWsSendError, io_error.message());
    }

    void set_recv_error(const galay::kernel::IOError& io_error) {
        if (galay::kernel::IOError::contains(io_error.code(), galay::kernel::kTimeout)) {
            m_error = WsError(kWsTimeout, io_error.message());
            return;
        }
        if (galay::kernel::IOError::contains(io_error.code(), galay::kernel::kDisconnectError)) {
            m_error = WsError(kWsConnectionClosed, io_error.message());
            return;
        }
        m_error = WsError(kWsConnectionError, io_error.message());
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    void set_ssl_send_error(const galay::ssl::SslError& error) {
        m_error = WsError(error);
    }

    void set_ssl_recv_error(const galay::ssl::SslError& error) {
        m_error = WsError(error);
    }
#endif

    void set_protocol_error(std::string message) {
        m_error = WsError(kWsProtocolError, std::move(message));
    }

private:
    void initialize() {
        if (!ensure_resources()) {
            return;
        }
        if (*m_ws_conn_ptr != nullptr) {
            m_result = true;
            return;
        }
        m_send_buffer = build_ws_upgrade_request_string(m_url, m_ws_key);
    }

    bool validate_upgrade_response() {
        if (auto err = validate_ws_upgrade_response_headers(m_upgrade_response, m_ws_key);
            err.has_value()) {
            m_error = std::move(*err);
            return false;
        }
        return true;
    }

    bool ensure_resources() {
        if (m_socket != nullptr && m_ring_buffer != nullptr && m_ws_conn_ptr != nullptr) {
            return true;
        }

        if (!m_error.has_value()) {
            m_error = WsError(kWsConnectionError, "WsClient not connected. Call connect() first.");
        }
        return false;
    }

    const char* log_scheme() const {
        if constexpr (std::is_same_v<SocketType, AsyncTcpSocket>) {
            return "ws";
        } else {
            return "wss";
        }
    }

    SocketType* m_socket = nullptr;
    RingBufferType* m_ring_buffer = nullptr;
    WsUrl m_url;
    std::unique_ptr<WsConnImpl<SocketType, Strategy>>* m_ws_conn_ptr = nullptr;
    std::string m_ws_key;
    std::string m_send_buffer;
    size_t m_send_offset = 0;
    HttpResponse m_upgrade_response;
    std::array<struct iovec, 1> m_send_iovecs{};
    BorrowedIovecs<2> m_write_iovecs;
    std::optional<ResultType> m_result;
    std::optional<WsError> m_error;
};

template<typename StateT>
struct WsClientTcpUpgradeMachine {
    using result_type = typename StateT::ResultType;

    explicit WsClientTcpUpgradeMachine(std::shared_ptr<StateT> state)
        : m_state(std::move(state)) {}

private:
    WsClientTcpUpgradeMachine(const WsClientTcpUpgradeMachine&) = delete;
    WsClientTcpUpgradeMachine& operator=(const WsClientTcpUpgradeMachine&) = delete;
public:
    WsClientTcpUpgradeMachine(WsClientTcpUpgradeMachine&&) noexcept = default;
    WsClientTcpUpgradeMachine& operator=(WsClientTcpUpgradeMachine&&) noexcept = default;

    MachineAction<result_type> advance() {
        if (m_state->is_finished()) {
            return MachineAction<result_type>::complete(m_state->take_result());
        }

        if (m_state->has_pending_send()) {
            m_state->prepare_send_window();
            return MachineAction<result_type>::wait_writev(
                m_state->send_iovecs_data(),
                m_state->send_iovecs_count());
        }

        if (m_state->try_parse_upgrade_response()) {
            return MachineAction<result_type>::complete(m_state->take_result());
        }

        if (!m_state->prepare_recv_window()) {
            if (!m_state->is_finished()) {
                m_state->set_protocol_error("Upgrade response too large");
            }
            return MachineAction<result_type>::complete(m_state->take_result());
        }

        return MachineAction<result_type>::wait_readv(
            m_state->recv_iovecs_data(),
            m_state->recv_iovecs_count());
    }

    void on_read(std::expected<size_t, IOError> result) {
        if (!result) {
            m_state->set_recv_error(result.error());
            return;
        }

        if (result.value() == 0) {
            m_state->set_protocol_error("Connection closed");
            return;
        }

        m_state->on_bytes_received(result.value());
    }

    void on_write(std::expected<size_t, IOError> result) {
        if (!result) {
            m_state->set_send_error(result.error());
            return;
        }

        m_state->on_bytes_sent(result.value());
    }

    std::shared_ptr<StateT> m_state;
};

#ifdef GALAY_SSL_FEATURE_ENABLED
template<typename StateT>
struct WsClientSslUpgradeMachine {
    using result_type = typename StateT::ResultType;

    explicit WsClientSslUpgradeMachine(std::shared_ptr<StateT> state)
        : m_state(std::move(state)) {}

private:
    WsClientSslUpgradeMachine(const WsClientSslUpgradeMachine&) = delete;
    WsClientSslUpgradeMachine& operator=(const WsClientSslUpgradeMachine&) = delete;
public:
    WsClientSslUpgradeMachine(WsClientSslUpgradeMachine&&) noexcept = default;
    WsClientSslUpgradeMachine& operator=(WsClientSslUpgradeMachine&&) noexcept = default;

    galay::ssl::SslMachineAction<result_type> advance() {
        if (m_state->is_finished()) {
            return galay::ssl::SslMachineAction<result_type>::complete(m_state->take_result());
        }

        if (m_state->has_pending_send()) {
            return galay::ssl::SslMachineAction<result_type>::send(
                m_state->send_data(),
                m_state->remaining_send_bytes());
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
            m_state->set_ssl_recv_error(result.error());
            return;
        }

        const size_t recv_bytes = result.value();
        if (recv_bytes == 0) {
            m_state->set_protocol_error("Connection closed");
            return;
        }

        m_state->on_bytes_received(recv_bytes);
    }

    void on_send(std::expected<size_t, galay::ssl::SslError> result) {
        if (!result) {
            m_state->set_ssl_send_error(result.error());
            return;
        }

        m_state->on_bytes_sent(result.value());
    }

    void on_shutdown(std::expected<void, galay::ssl::SslError>) {}

    std::shared_ptr<StateT> m_state;
};
#endif

template<typename SocketType,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
auto build_ws_client_upgrade_operation(SocketType* socket,
                                   WsRingBufferOf<Strategy>* ring_buffer,
                                   const WsUrl& url,
                                   std::unique_ptr<WsConnImpl<SocketType, Strategy>>* ws_conn_ptr) {
    using StateT = WsClientUpgradeState<SocketType, Strategy>;
    using ResultType = typename StateT::ResultType;

    auto state = std::make_shared<StateT>(socket, ring_buffer, url, ws_conn_ptr);

    if constexpr (std::is_same_v<SocketType, AsyncTcpSocket>) {
        IOController* controller = socket != nullptr ? socket->controller() : nullptr;
        if (ws_conn_ptr != nullptr && *ws_conn_ptr != nullptr) {
            controller = (*ws_conn_ptr)->socket().controller();
        }

        return AwaitableBuilder<ResultType>::from_state_machine(
                   controller,
                   WsClientTcpUpgradeMachine<StateT>(std::move(state)))
            .build();
    } else {
#ifdef GALAY_SSL_FEATURE_ENABLED
        auto* active_socket = socket;
        if (ws_conn_ptr != nullptr && *ws_conn_ptr != nullptr) {
            active_socket = &(*ws_conn_ptr)->socket();
        }

        return galay::ssl::SslAwaitableBuilder<ResultType>::from_state_machine(
                   active_socket->controller(),
                   active_socket,
                   WsClientSslUpgradeMachine<StateT>(std::move(state)))
            .build();
#else
        static_assert(!sizeof(SocketType), "SSL support is disabled");
#endif
    }
}

} // namespace detail

template<typename SocketType, RingBufferBackendStrategy Strategy>
class WsUpgraderImpl
{
public:
    using RingBufferType = WsRingBufferOf<Strategy>;

    WsUpgraderImpl(SocketType* socket,
                   RingBufferType* ring_buffer,
                   const WsUrl& url,
                   const WsReaderSetting& reader_setting,
                   const WsWriterSetting& writer_setting,
                   std::unique_ptr<WsConnImpl<SocketType, Strategy>>* ws_conn_ptr)
        : m_socket(socket)
        , m_ring_buffer(ring_buffer)
        , m_url(url)
        , m_reader_setting(reader_setting)
        , m_writer_setting(writer_setting)
        , m_ws_conn_ptr(ws_conn_ptr)
    {
    }

private:
    WsUpgraderImpl(const WsUpgraderImpl&) = delete;
    WsUpgraderImpl& operator=(const WsUpgraderImpl&) = delete;
public:
    WsUpgraderImpl(WsUpgraderImpl&&) noexcept = default;
    WsUpgraderImpl& operator=(WsUpgraderImpl&&) noexcept = delete;

    Task<std::expected<bool, WsError>> operator()() {
        if (m_socket == nullptr || m_ring_buffer == nullptr || m_ws_conn_ptr == nullptr) {
            co_return std::unexpected(WsError(
                kWsConnectionError,
                "WsClient not connected. Call connect() first."));
        }

        auto operation = detail::build_ws_client_upgrade_operation<SocketType, Strategy>(
            m_socket,
            m_ring_buffer,
            m_url,
            m_ws_conn_ptr);
        co_return co_await operation;
    }

private:
    SocketType* m_socket;
    RingBufferType* m_ring_buffer;
    WsUrl m_url;
    WsReaderSetting m_reader_setting;
    WsWriterSetting m_writer_setting;
    std::unique_ptr<WsConnImpl<SocketType, Strategy>>* m_ws_conn_ptr;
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
        m_socket.reset(new (std::nothrow) SocketType(ip_type));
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

using WsUpgrader = WsUpgraderImpl<AsyncTcpSocket>;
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
    HeaderPair::Mode header_mode = HeaderPair::Mode::ClientSide; ///< HTTP 头部归一化策略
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
    WssClientBuilder& header_mode(HeaderPair::Mode v) { m_config.header_mode = v; return *this; }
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

        std::string sni_host = m_url.host;
        if (sni_host.size() >= 2 && sni_host.front() == '[' && sni_host.back() == ']') {
            sni_host = sni_host.substr(1, sni_host.size() - 2);
        }
        in_addr ipv4_tmp{};
        in6_addr ipv6_tmp{};
        const bool is_ip_literal =
            ::inet_pton(AF_INET, sni_host.c_str(), &ipv4_tmp) == 1 ||
            ::inet_pton(AF_INET6, sni_host.c_str(), &ipv6_tmp) == 1;
        if (!sni_host.empty() && !is_ip_literal) {
            auto sni_result = m_socket->set_hostname(sni_host);
            if (!sni_result) {
                m_socket.reset();
                co_return std::unexpected(IOError(kParamInvalid, 0));
            }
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
        base_config.header_mode = config.header_mode;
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

using WssUpgrader = WsUpgraderImpl<galay::ssl::SslSocket>;
inline WssClient WssClientBuilder::build() const { return WssClient(m_config); }
#endif

} // namespace galay::websocket

#endif // GALAY_WS_CLIENT_H
