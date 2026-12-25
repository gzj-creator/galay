/**
 * @file h2c_client.h
 * @brief HTTP/2 明文（h2c）客户端，支持 HTTP/1.1 到 HTTP/2 的协议升级
 * @author galay-http
 * @version 1.0.0
 *
 * @details 提供 H2cClient 模板类，支持通过 HTTP/1.1 Upgrade 机制
 *          将明文连接升级为 HTTP/2 连接。包含升级状态机和前置请求/响应处理。
 */

#ifndef GALAY_H2C_CLIENT_H
#define GALAY_H2C_CLIENT_H

#include "../kernel/http2_conn.h"
#include "../kernel/http2_stream.h"
#include "../kernel/stream_manager.h"
#include "../details/h2_client_awaitable.h"
#include "../../galay-http/common/iovec_utils.h"
#include "../../galay-http/protoc/http_request.h"
#include "../../galay-http/protoc/http_response.h"
#include "../../galay-http/builder/http_builder.h"
#include "../../galay-kernel/async/async_dns.h"
#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-utils/buffer/ring_buffer.hpp"
#include "../../galay-kernel/core/awaitable.h"
#include "../../galay-kernel/core/task.h"
#include "../../galay-kernel/core/timeout.hpp"
#include "../../galay-utils/encoding/base64.hpp"
#include <memory>
#include <array>
#include <algorithm>
#include <cerrno>
#include <string>
#include <cstring>
#include <optional>
#include <span>

namespace galay::http2
{

using namespace galay::kernel;
using namespace galay::http;
using namespace galay::async;
using ::galay::utils::RingBuffer;
using ::galay::utils::RingBufferBackendStrategy;

struct H2cClientConfig
{
    bool tcp_no_delay = true;
    bool prior_knowledge = false;
    uint32_t max_concurrent_streams = 100;
    uint32_t initial_window_size = 65535;
    uint32_t max_frame_size = 16384;
    uint32_t max_header_list_size = 8192;
    bool ping_enabled = true;
    std::chrono::milliseconds ping_interval{30000};
    std::chrono::milliseconds ping_timeout{10000};
    std::chrono::milliseconds settings_ack_timeout{10000};
    std::chrono::milliseconds graceful_shutdown_rtt{100};
    std::chrono::milliseconds graceful_shutdown_timeout{5000};
    uint32_t flow_control_target_window = kDefaultInitialWindowSize;
    Http2FlowControlStrategy flow_control_strategy;
};

template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class H2cClient;

class H2cClientBuilder {
public:
    H2cClientBuilder& tcp_no_delay(bool v)              { m_config.tcp_no_delay = v; return *this; }
    H2cClientBuilder& prior_knowledge(bool v = true)    { m_config.prior_knowledge = v; return *this; }
    H2cClientBuilder& max_concurrent_streams(uint32_t v)  { m_config.max_concurrent_streams = v; return *this; }
    H2cClientBuilder& initial_window_size(uint32_t v)    { m_config.initial_window_size = v; return *this; }
    H2cClientBuilder& max_frame_size(uint32_t v)         { m_config.max_frame_size = v; return *this; }
    H2cClientBuilder& max_header_list_size(uint32_t v)    { m_config.max_header_list_size = v; return *this; }
    H2cClientBuilder& ping_enabled(bool v)              { m_config.ping_enabled = v; return *this; }
    H2cClientBuilder& ping_interval(std::chrono::milliseconds v) { m_config.ping_interval = v; return *this; }
    H2cClientBuilder& ping_timeout(std::chrono::milliseconds v) { m_config.ping_timeout = v; return *this; }
    H2cClientBuilder& settings_ack_timeout(std::chrono::milliseconds v) { m_config.settings_ack_timeout = v; return *this; }
    H2cClientBuilder& graceful_shutdown_rtt(std::chrono::milliseconds v) { m_config.graceful_shutdown_rtt = v; return *this; }
    H2cClientBuilder& graceful_shutdown_timeout(std::chrono::milliseconds v) { m_config.graceful_shutdown_timeout = v; return *this; }
    H2cClientBuilder& flow_control_target_window(uint32_t v) { m_config.flow_control_target_window = v; return *this; }
    H2cClientBuilder& flow_control_strategy(Http2FlowControlStrategy v) {
        m_config.flow_control_strategy = std::move(v);
        return *this;
    }
    H2cClient<> build() const;
    H2cClientConfig build_config() const {
        return Http2Conn::normalize_settings_config(m_config);
    }
private:
    H2cClientConfig m_config;
};

// Forward declarations
template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class H2cUpgradeAwaitable;

template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
struct H2cUpgradeMachine;

/**
 * @brief H2c 客户端 (HTTP/2 over cleartext)
 */
template<RingBufferBackendStrategy Strategy>
class H2cClient
{
public:
    H2cClient(const H2cClientConfig& config = H2cClientConfig(), size_t ring_buffer_size = 65536)
        : m_config(Http2Conn::normalize_settings_config(config))
        , m_ring_buffer_size(ring_buffer_size)
        , m_port(0)
        , m_upgraded(false) {}

    ~H2cClient() = default;
    H2cClient(const H2cClient&) = delete;
    H2cClient& operator=(const H2cClient&) = delete;
    H2cClient(H2cClient&&) noexcept = default;
    H2cClient& operator=(H2cClient&&) noexcept = default;

    auto connect(const std::string& host, uint16_t port) {
        return connect_impl(host, port, m_config.prior_knowledge);
    }

    auto connect(const std::string& host, uint16_t port, bool prior_knowledge) {
        return connect_impl(host, port, prior_knowledge);
    }

    auto connect_prior_knowledge(const std::string& host, uint16_t port) {
        return connect_impl(host, port, true);
    }

    Task<std::expected<void, IOError>> connect_impl(
        const std::string& host,
        uint16_t port,
        bool prior_knowledge = false) {
        if (m_scheduler && m_scheduler != galay::kernel::detail::current_scheduler()) {
            co_return std::unexpected(IOError(kNotRunningOnIOScheduler, 0));
        }
        if (m_upgraded) {
            auto closed = co_await shutdown();
            if (!closed || !*closed || !**closed) {
                co_return std::unexpected(IOError(kDisconnectError, 0));
            }
        }
        m_host = host;
        m_port = port;
        if (m_host.find(':') != std::string::npos &&
            !(m_host.front() == '[' && m_host.back() == ']')) {
            m_authority = "[" + m_host + "]:" + std::to_string(m_port);
        } else {
            m_authority = m_host + ":" + std::to_string(m_port);
        }
        m_upgraded = false;
        m_next_stream_id = 1;
        m_upgrade_stream.reset();
        m_conn.reset();
        m_scheduler = nullptr;

        co_await detail::CaptureSchedulerAwaitable(&m_scheduler);

        auto resolved = co_await galay::kernel::async_resolve_host(host, port);
        if (!resolved) {
            co_return std::unexpected(resolved.error());
        }
        const IPType ip_type = resolved->is_ipv6() ? IPType::IPV6 : IPType::IPV4;
        m_socket = std::make_unique<AsyncTcpSocket>(ip_type);
        m_ring_buffer = std::make_unique<RingBuffer<Strategy, std::dynamic_extent>>(m_ring_buffer_size);
        auto r = m_socket->option().handle_non_block();
        if (!r) {
            m_socket.reset();
            m_ring_buffer.reset();
            co_return std::unexpected(r.error());
        }
        if (m_config.tcp_no_delay) {
            auto nodelay_result = m_socket->option().handle_tcp_no_delay();
            if (!nodelay_result) {
                m_socket.reset();
                m_ring_buffer.reset();
                co_return std::unexpected(nodelay_result.error());
            }
        }
        auto connect_res = co_await m_socket->connect(*resolved);
        if (!connect_res) {
            m_socket.reset();
            m_ring_buffer.reset();
            co_return std::unexpected(connect_res.error());
        }
        if (prior_knowledge && !init_prior_knowledge()) {
            // AsyncTcpSocket/Http2ConnImpl 析构已负责单次关闭底层 fd，禁止手工二次 ::close(fd)
            m_conn.reset();
            m_socket.reset();
            m_ring_buffer.reset();
            co_return std::unexpected(IOError(kConnectFailed, 0));
        }
        co_return std::expected<void, IOError>{};
    }

    bool init_prior_knowledge() {
        if (m_conn && m_conn->stream_manager()) {
            return true;
        }
        if (!m_socket || !m_ring_buffer || !m_scheduler) {
            return false;
        }
        m_conn = std::make_unique<Http2ConnImpl<AsyncTcpSocket, Strategy>>(
            std::move(*m_socket), std::move(*m_ring_buffer));
        m_socket.reset();
        m_ring_buffer.reset();

        auto local_settings = Http2Conn::make_settings_frame_from_config(m_config, 0);
        local_settings.header().stream_id = 0;
        if (m_conn->apply_local_settings(local_settings) != Http2ErrorCode::kNoError) {
            m_conn.reset();
            return false;
        }
        m_conn->runtime_config().from(m_config);
        m_conn->set_is_client(true);
        m_conn->init_stream_manager();
        auto* manager = m_conn->stream_manager();
        if (manager == nullptr) {
            m_conn.reset();
            return false;
        }
        m_next_stream_id = 1;
        manager->set_next_local_stream_id(1);

        // 0-RTT Prior-Knowledge: pipeline client connection preface + initial SETTINGS
        // directly into the outgoing frame channel ahead of the first stream HEADERS.
        std::string preface_and_settings(
            kHttp2ConnectionPreface.begin(), kHttp2ConnectionPreface.end());
        preface_and_settings.append(local_settings.serialize());
        manager->enqueue_send_bytes(std::move(preface_and_settings));
        m_conn->mark_settings_sent();

        if (!manager->start_with_scheduler(
                m_scheduler,
                [](Http2Stream::ptr) -> Task<void> { co_return; })) {
            m_conn.reset();
            return false;
        }
        m_upgraded = true;
        return true;
    }

    H2cUpgradeAwaitable<Strategy> upgrade(const std::string& path = "/");
    Http2Stream::ptr upgrade_stream() const { return m_upgrade_stream; }
    uint32_t next_stream_id() const noexcept { return m_next_stream_id; }
    Http2Stream::ptr get(const std::string& path);
    Http2Stream::ptr post(const std::string& path,
                          const std::string& body,
                          const std::string& content_type = "application/x-www-form-urlencoded");
    Task<std::expected<bool, Http2Error>> shutdown();

    bool is_upgraded() const { return m_upgraded; }
    Http2ConnImpl<AsyncTcpSocket, Strategy>* get_conn() { return m_conn.get(); }

private:
    friend struct H2cUpgradeMachine<Strategy>;
    friend class H2cUpgradeAwaitable<Strategy>;

    H2cClientConfig m_config;
    std::string m_host;
    std::string m_authority;
    uint16_t m_port;
    size_t m_ring_buffer_size;
    uint32_t m_next_stream_id = 1;
    Scheduler* m_scheduler = nullptr;
    std::unique_ptr<AsyncTcpSocket> m_socket;
    std::unique_ptr<RingBuffer<Strategy, std::dynamic_extent>> m_ring_buffer;
    std::unique_ptr<Http2ConnImpl<AsyncTcpSocket, Strategy>> m_conn;
    Http2Stream::ptr m_upgrade_stream;
    std::optional<Http2SettingsFrame> m_pending_peer_settings;
    bool m_upgraded;
    std::expected<bool, Http2Error> m_upgrade_result{true};
    std::expected<bool, Http2Error> m_shutdown_result{true};
};

/**
 * @brief H2c 升级状态机
 * @details IO 顺序：SEND upgrade → RECV 101 → SEND preface+settings → RECV settings → SEND ACK
 */
template<RingBufferBackendStrategy Strategy>
struct H2cUpgradeMachine {
    using result_type = std::expected<bool, Http2Error>;

    explicit H2cUpgradeMachine(H2cClient<Strategy>& client, const std::string& path)
        : m_client(&client)
        , m_ring_buffer(client.m_ring_buffer.get())
    {
        if (client.m_socket == nullptr || m_ring_buffer == nullptr) {
            set_connect_error("not connected");
            return;
        }

        client.m_pending_peer_settings.reset();
        prepare_upgrade_request(path);
        prepare_preface_and_settings();
        prepare_ack();
    }

    MachineAction<result_type> advance() {
        if (m_result.has_value()) {
            return MachineAction<result_type>::complete(std::move(*m_result));
        }

        for (;;) {
            switch (m_phase) {
            case Phase::kSendUpgrade:
                if (send_completed(m_upgrade_request_buf, Phase::kRecvUpgradeResponse)) {
                    continue;
                }
                return wait_send(m_upgrade_request_buf);
            case Phase::kRecvUpgradeResponse:
                if (parse_upgrade_response()) {
                    if (m_result.has_value()) {
                        return MachineAction<result_type>::complete(std::move(*m_result));
                    }
                    m_phase = Phase::kSendPrefaceSettings;
                    continue;
                }
                if (!prepare_recv_window("RingBuffer full while waiting 101")) {
                    return MachineAction<result_type>::complete(std::move(*m_result));
                }
                return MachineAction<result_type>::wait_readv(m_read_iov_storage.data(), m_read_iov_count);
            case Phase::kSendPrefaceSettings:
                if (send_completed(m_preface_settings_buf, Phase::kRecvSettings)) {
                    continue;
                }
                return wait_send(m_preface_settings_buf);
            case Phase::kRecvSettings:
                if (try_consume_settings_frame()) {
                    if (m_result.has_value()) {
                        return MachineAction<result_type>::complete(std::move(*m_result));
                    }
                    m_phase = Phase::kSendAck;
                    continue;
                }
                if (!prepare_recv_window("RingBuffer full while waiting SETTINGS")) {
                    return MachineAction<result_type>::complete(std::move(*m_result));
                }
                return MachineAction<result_type>::wait_readv(m_read_iov_storage.data(), m_read_iov_count);
            case Phase::kSendAck:
                if (send_completed(m_ack_buf, Phase::kDone)) {
                    m_result = true;
                    return MachineAction<result_type>::complete(std::move(*m_result));
                }
                return wait_send(m_ack_buf);
            case Phase::kDone:
                return MachineAction<result_type>::complete(
                    m_result.value_or(std::unexpected(Http2Error(Http2ErrorCode::kInternalError, "upgrade incomplete"))));
            }
        }
    }

    void on_read(std::expected<size_t, IOError> result) {
        if (!result) {
            set_recv_error(result.error());
            return;
        }

        if (result.value() == 0) {
            if (m_phase == Phase::kRecvUpgradeResponse) {
                set_protocol_error("peer closed while waiting 101");
            } else {
                set_protocol_error("peer closed while waiting SETTINGS");
            }
            return;
        }

        m_ring_buffer->produce(result.value());
    }

    void on_write(std::expected<size_t, IOError> result) {
        if (!result) {
            set_send_error(result.error());
            return;
        }

        if (result.value() == 0) {
            set_send_error(IOError(kSendFailed, 0));
            return;
        }

        const auto& payload = current_payload();
        m_send_offset += result.value();
        if (m_send_offset > payload.size()) {
            set_send_error(IOError(kSendFailed, 0));
            return;
        }
    }

private:
    enum class Phase : uint8_t {
        kSendUpgrade,
        kRecvUpgradeResponse,
        kSendPrefaceSettings,
        kRecvSettings,
        kSendAck,
        kDone,
    };

    MachineAction<result_type> wait_send(const std::string& payload) const {
        return MachineAction<result_type>::wait_write(payload.data() + m_send_offset,
                                                     payload.size() - m_send_offset);
    }

    bool send_completed(const std::string& payload, Phase next_phase) {
        if (m_send_offset < payload.size()) {
            return false;
        }
        m_send_offset = 0;
        m_phase = next_phase;
        return true;
    }

    const std::string& current_payload() const {
        switch (m_phase) {
        case Phase::kSendUpgrade:
            return m_upgrade_request_buf;
        case Phase::kSendPrefaceSettings:
            return m_preface_settings_buf;
        case Phase::kSendAck:
            return m_ack_buf;
        case Phase::kRecvUpgradeResponse:
        case Phase::kRecvSettings:
        case Phase::kDone:
            break;
        }
        return m_ack_buf;
    }

    bool prepare_recv_window(std::string_view error_message) {
        const size_t iov_count = m_ring_buffer->get_write_iovecs(
            m_read_iov_storage.data(), m_read_iov_storage.size());
        m_read_iov_count = compact_iovecs(m_read_iov_storage, iov_count);
        if (m_read_iov_count == 0) {
            set_protocol_error(std::string(error_message));
            return false;
        }
        return true;
    }

    void prepare_upgrade_request(const std::string& path) {
        auto settings_frame = Http2Conn::make_settings_frame_from_config(
            m_client->m_config,
            0);
        std::string serialized = settings_frame.serialize();
        std::string base64_settings = galay::utils::Base64Util::base64_encode(
            reinterpret_cast<const unsigned char*>(serialized.data() + kHttp2FrameHeaderLength),
            serialized.size() - kHttp2FrameHeaderLength);
        for (char& c : base64_settings) {
            if (c == '+') {
                c = '-';
            } else if (c == '/') {
                c = '_';
            }
        }
        base64_settings.erase(std::remove(base64_settings.begin(), base64_settings.end(), '='), base64_settings.end());

        auto request = Http1_1RequestBuilder::get(path)
            .host(m_client->m_authority)
            .header("Connection", "Upgrade, HTTP2-Settings")
            .header("Upgrade", "h2c")
            .header("HTTP2-Settings", base64_settings)
            .build();
        m_upgrade_request_buf = request.to_string();
    }

    void prepare_preface_and_settings() {
        std::string preface(kHttp2ConnectionPreface.begin(), kHttp2ConnectionPreface.end());
        auto settings = Http2Conn::make_settings_frame_from_config(
            m_client->m_config,
            0);
        settings.header().stream_id = 0;
        m_preface_settings_buf = std::move(preface);
        m_preface_settings_buf.append(settings.serialize());
    }

    void prepare_ack() {
        Http2SettingsFrame ack;
        ack.set_ack(true);
        ack.header().stream_id = 0;
        m_ack_buf = ack.serialize();
    }

    void set_send_error(const IOError& error) {
        set_result(Http2Error(Http2ErrorCode::kInternalError, error.message()));
    }

    void set_recv_error(const IOError& error) {
        if (IOError::contains(error.code(), kDisconnectError)) {
            set_result(Http2Error(Http2ErrorCode::kConnectError, "connection closed"));
            return;
        }
        set_result(Http2Error(Http2ErrorCode::kInternalError, error.message()));
    }

    void set_protocol_error(std::string message) {
        set_result(Http2Error(Http2ErrorCode::kProtocolError, std::move(message)));
    }

    void set_connect_error(std::string message) {
        set_result(Http2Error(Http2ErrorCode::kConnectError, std::move(message)));
    }

    void set_result(Http2Error error) {
        if (!m_result.has_value()) {
            m_result = std::unexpected(std::move(error));
        }
    }

    bool parse_upgrade_response() {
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

        if (error_code == HttpErrorCode::kHeaderInComplete || error_code == HttpErrorCode::kIncomplete) {
            return false;
        }
        if (error_code != HttpErrorCode::kNoError) {
            set_protocol_error("HTTP parse error during upgrade");
            return true;
        }
        if (!m_upgrade_response.is_complete()) {
            return false;
        }
        if (m_upgrade_response.header().code() != HttpStatusCode::SwitchingProtocol_101) {
            set_protocol_error("expected 101, got " +
                             std::to_string(static_cast<int>(m_upgrade_response.header().code())));
            return true;
        }
        if (!m_upgrade_response.header().header_pairs().has_key("Upgrade")) {
            set_protocol_error("missing Upgrade header");
            return true;
        }
        const std::string upgrade_value = m_upgrade_response.header().header_pairs().get_value("Upgrade");
        if (upgrade_value != "h2c") {
            set_protocol_error("invalid Upgrade value: " + upgrade_value);
            return true;
        }
        return true;
    }

    bool try_consume_settings_frame() {
        auto read_iovecs = borrow_read_iovecs(*m_ring_buffer);
        size_t available = 0;
        for (const auto& iov : read_iovecs) {
            available += iov.iov_len;
        }
        if (available < kHttp2FrameHeaderLength) {
            return false;
        }

        uint8_t header[kHttp2FrameHeaderLength];
        size_t copied = 0;
        for (const auto& iov : read_iovecs) {
            const size_t take_count = std::min(kHttp2FrameHeaderLength - copied, iov.iov_len);
            std::memcpy(header + copied, iov.iov_base, take_count);
            copied += take_count;
            if (copied >= kHttp2FrameHeaderLength) {
                break;
            }
        }

        auto frame_header = Http2FrameHeader::deserialize(header);
        if (frame_header.length > kDefaultMaxFrameSize) {
            set_protocol_error("SETTINGS frame exceeds max_frame_size");
            return true;
        }
        const size_t frame_size = kHttp2FrameHeaderLength + static_cast<size_t>(frame_header.length);
        if (available < frame_size) {
            return false;
        }
        if (frame_header.type != Http2FrameType::Settings) {
            set_protocol_error("expected SETTINGS, got " + http2_frame_type_to_string(frame_header.type));
            return true;
        }
        if ((frame_header.flags & Http2FrameFlags::kAck) != 0) {
            set_protocol_error("unexpected SETTINGS ACK as server connection preface");
            return true;
        }
        std::string frame_bytes(frame_size, '\0');
        size_t copied_frame = 0;
        for (const auto& iov : read_iovecs) {
            const size_t take_count = std::min(frame_size - copied_frame, iov.iov_len);
            std::memcpy(frame_bytes.data() + copied_frame, iov.iov_base, take_count);
            copied_frame += take_count;
            if (copied_frame >= frame_size) {
                break;
            }
        }
        auto frame_result = Http2FrameParser::parse_frame(
            reinterpret_cast<const uint8_t*>(frame_bytes.data()),
            frame_bytes.size());
        m_ring_buffer->consume(frame_size);
        if (!frame_result.has_value() || !frame_result.value() || !frame_result.value()->is_settings()) {
            set_protocol_error("invalid SETTINGS frame");
            return true;
        }
        auto* settings = frame_result.value()->as_settings();
        Http2ErrorCode error = Http2ErrorCode::kNoError;
        if (m_client->m_conn == nullptr) {
            error = Http2Conn::validate_settings_frame(*settings);
            if (error == Http2ErrorCode::kNoError) {
                m_client->m_pending_peer_settings.emplace(settings->clone());
            }
        } else {
            error = m_client->m_conn->apply_peer_settings(*settings);
        }
        if (error != Http2ErrorCode::kNoError) {
            set_protocol_error("invalid peer SETTINGS");
            return true;
        }
        return true;
    }

    H2cClient<Strategy>* m_client = nullptr;
    RingBuffer<Strategy, std::dynamic_extent>* m_ring_buffer = nullptr;
    Phase m_phase = Phase::kSendUpgrade;
    size_t m_send_offset = 0;
    std::string m_upgrade_request_buf;
    std::string m_preface_settings_buf;
    std::string m_ack_buf;
    std::array<struct iovec, 2> m_read_iov_storage{};
    size_t m_read_iov_count = 0;
    HttpResponse m_upgrade_response;
    std::optional<result_type> m_result;
};

inline H2cClient<> H2cClientBuilder::build() const {
    return H2cClient<>(Http2Conn::normalize_settings_config(m_config));
}

// ============== get() / post() ==============

template<RingBufferBackendStrategy Strategy>
inline Http2Stream::ptr H2cClient<Strategy>::get(const std::string& path) {
    if (m_scheduler != galay::kernel::detail::current_scheduler()) {
        return nullptr;
    }
    if (!m_conn && m_socket != nullptr) {
        if (!init_prior_knowledge()) {
            return nullptr;
        }
    }
    if (!m_conn || !m_conn->stream_manager()) {
        return nullptr;
    }
    auto* mgr = m_conn->stream_manager();
    auto stream = mgr->allocate_stream();
    m_next_stream_id = mgr->next_local_stream_id_value();
    std::vector<Http2HeaderField> headers;
    headers.reserve(4);
    headers.push_back({":method", "GET"});
    headers.push_back({":scheme", "http"});
    headers.push_back({":authority", m_authority});
    headers.push_back({":path", path.empty() ? "/" : path});
    if (!stream->try_send_headers(headers, true)) {
        m_conn->remove_stream(stream->stream_id());
        return nullptr;
    }
    return stream;
}

template<RingBufferBackendStrategy Strategy>
inline Http2Stream::ptr H2cClient<Strategy>::post(const std::string& path,
                                                  const std::string& body,
                                                  const std::string& content_type) {
    if (m_scheduler != galay::kernel::detail::current_scheduler()) {
        return nullptr;
    }
    if (!m_conn && m_socket != nullptr) {
        if (!init_prior_knowledge()) {
            return nullptr;
        }
    }
    if (!m_conn || !m_conn->stream_manager()) {
        return nullptr;
    }
    auto* mgr = m_conn->stream_manager();
    auto stream = mgr->allocate_stream();
    m_next_stream_id = mgr->next_local_stream_id_value();
    std::vector<Http2HeaderField> headers;
    headers.reserve(5);
    headers.push_back({":method", "POST"});
    headers.push_back({":scheme", "http"});
    headers.push_back({":authority", m_authority});
    headers.push_back({":path", path.empty() ? "/" : path});
    headers.push_back({"content-type", content_type});
    const bool has_body = !body.empty();
    if (!stream->try_send_headers(headers, !has_body)) {
        m_conn->remove_stream(stream->stream_id());
        return nullptr;
    }
    if (has_body && !stream->try_send_data(body, true)) {
        m_conn->remove_stream(stream->stream_id());
        return nullptr;
    }
    return stream;
}

template<RingBufferBackendStrategy Strategy>
inline Task<std::expected<bool, Http2Error>> H2cClient<Strategy>::shutdown() {
    if (m_scheduler && m_scheduler != galay::kernel::detail::current_scheduler()) {
        co_return std::unexpected(Http2Error(Http2ErrorCode::kInternalError, "wrong I/O scheduler"));
    }
    if (m_conn && !m_upgraded) {
        co_return std::unexpected(Http2Error(Http2ErrorCode::kInternalError, "shutdown in progress"));
    }
    m_upgraded = false;
    m_shutdown_result = true;

    if (m_conn && m_conn->stream_manager()) {
        auto closed = co_await m_conn->stream_manager()->shutdown(Http2ErrorCode::kNoError);
        if (!closed || !*closed) {
            m_upgraded = true;
            co_return std::unexpected(Http2Error(Http2ErrorCode::kInternalError, "connection shutdown failed"));
        }
    } else if (m_socket) {
        auto close_result = co_await m_socket->close();
        if (!close_result) {
            m_shutdown_result = std::unexpected(
                Http2Error(Http2ErrorCode::kInternalError, close_result.error().message()));
        }
    }

    m_upgrade_stream.reset();
    m_conn.reset();
    m_socket.reset();
    m_ring_buffer.reset();
    m_scheduler = nullptr;

    if (!m_shutdown_result) {
        co_return m_shutdown_result;
    }

    m_shutdown_result = true;
    co_return m_shutdown_result;
}

} // namespace galay::http2

#include "../details/h2c_client_awaitable.h"

#endif // GALAY_H2C_CLIENT_H
