/**
 * @file rpc_client.h
 * @brief RPC客户端
 * @author galay-rpc
 * @version 1.0.0
 *
 * @details 提供RPC客户端功能，支持异步调用和超时控制。
 *
 * @example
 * @code
 * Task<void> call_echo(Runtime& runtime) {
 *     RpcClient client;
 *     auto connect_result = co_await client.connect("127.0.0.1", 9000);
 *     if (!connect_result) {
 *         co_return;
 *     }
 *
 *     auto result = co_await client.call("EchoService", "echo", "Hello").timeout(std::chrono::milliseconds(5000));
 *     if (result && result.value()) {
 *         auto& response = result.value().value();
 *         // 处理响应
 *     }
 *
 *     co_await client.close();
 * }
 * @endcode
 */

#ifndef GALAY_RPC_CLIENT_H
#define GALAY_RPC_CLIENT_H

#include "../common/rpc_log.h"
#include "rpc_channel.h"
#include "rpc_call.h"
#include "rpc_conn.h"
#include "rpc_reconnect.h"
#include "rpc_stream.h"
#include "../protoc/rpc_error.h"
#include "../protoc/rpc_message.h"
#include "../../galay-kernel/common/sleep.hpp"
#include "../../galay-kernel/core/awaitable.h"
#include "../../galay-kernel/core/timeout.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace galay::rpc
{

using namespace galay::kernel;
using ::galay::utils::RingBuffer;

// 前向声明
template<typename SocketType>
class RpcClientImpl;

/// @brief RPC调用结果类型
using RpcCallResult = std::expected<std::optional<RpcResponse>, RpcError>;

/// @brief RPC调用等待体实现类型
template<typename SocketType>
using RpcCallAwaitableImpl = Task<RpcCallResult>;

/**
 * @brief RPC客户端配置
 */
struct RpcClientConfig {
    bool tcp_no_delay = true;                   ///< 是否为连接 socket 启用 TCP_NODELAY
    RpcReaderSetting reader_setting;            ///< 读取器配置
    RpcWriterSetting writer_setting;            ///< 写入器配置
    size_t ring_buffer_size = kDefaultRpcRingBufferSize;  ///< 环形缓冲区大小
    RpcChannelOptions channel_options;          ///< 通道配置
};

/**
 * @brief RPC客户端构建器
 *
 * @details 使用Builder模式配置并创建RpcClient实例。
 */
class RpcClientBuilder {
public:
    /// @brief 设置读取器配置
    /// @param setting 配置
    /// @return 当前对象引用
    RpcClientBuilder& reader_setting(RpcReaderSetting setting) { m_config.reader_setting = std::move(setting); return *this; }
    /// @brief 设置写入器配置
    /// @param setting 配置
    /// @return 当前对象引用
    RpcClientBuilder& writer_setting(RpcWriterSetting setting) { m_config.writer_setting = std::move(setting); return *this; }
    /// @brief 设置环形缓冲区大小
    /// @param size 环形缓冲区字节数
    /// @return 当前对象引用
    RpcClientBuilder& ring_buffer_size(size_t size)             { m_config.ring_buffer_size = size; return *this; }
    /// @brief 设置连接 socket 是否启用 TCP_NODELAY
    /// @param value 是否启用该选项
    /// @return 当前对象引用
    RpcClientBuilder& tcp_no_delay(bool value)                   { m_config.tcp_no_delay = value; return *this; }
    /// @brief 设置metrics回调
    /// @param callback 回调函数
    /// @return 当前对象引用
    RpcClientBuilder& metrics_callback(RpcMetricCallback callback) { m_config.channel_options.metrics_callback = std::move(callback); return *this; }
    /// @brief 构建RpcClient实例
    /// @return 按当前配置创建的 RpcClientImpl<AsyncTcpSocket> 对象
    RpcClientImpl<AsyncTcpSocket> build() const;
    /// @brief 仅导出配置
    /// @return 当前构建器的配置快照
    RpcClientConfig build_config() const                       { return m_config; }

private:
    RpcClientConfig m_config;  ///< 客户端配置
};

/**
 * @brief RPC客户端模板类
 *
 * @details 提供RPC客户端的完整功能，包括连接、一元调用、流式调用和流会话管理。
 *          支持超时控制，使用协程进行异步IO操作。
 * @tparam SocketType 底层Socket类型，默认为TcpSocket
 */
template<typename SocketType>
class RpcClientImpl {
public:
    using ChannelType = RpcChannelImpl<SocketType>;

    /**
     * @brief 构造函数
     * @param config 客户端配置
     */
    explicit RpcClientImpl(const RpcClientConfig& config = RpcClientConfig())
        : m_channel(std::make_shared<ChannelType>(
              config.reader_setting,
              config.writer_setting,
              config.ring_buffer_size,
              config.channel_options,
              config.tcp_no_delay))
        , m_config(config)
        , m_stream_id(1)
    {
    }

    ~RpcClientImpl() = default;

    // 禁止拷贝和移动
    RpcClientImpl(const RpcClientImpl&) = delete;
    RpcClientImpl& operator=(const RpcClientImpl&) = delete;
    RpcClientImpl(RpcClientImpl&&) = delete;
    RpcClientImpl& operator=(RpcClientImpl&&) = delete;

    /**
     * @brief 连接到服务器
     * @param host 服务器地址
     * @param port 服务器端口
     * @return 连接任务；成功返回void，失败返回最后一次IOError
     *
     * @details 启用重连策略时会在失败后通过协程sleep异步退避并重试，不阻塞OS线程。
     */
    Task<std::expected<void, IOError>> connect(const std::string& host, uint16_t port) {
        RPC_LOG_INFO("[client] [connect]", "host={} port={}", host, port);
        auto lock_res = co_await m_connect_mutex.lock();
        if (!lock_res.has_value()) {
            co_return std::unexpected(lock_res.error());
        }
        UnlockGuard guard{&m_connect_mutex};

        m_host = host;
        m_port = port;
        m_has_endpoint.store(true, std::memory_order_release);
        auto result = co_await connect_with_policy_locked();
        if (!result.has_value()) {
            co_return std::unexpected(IOError(kConnectFailed, 0));
        }
        co_return std::move(result.value());
    }

    /**
     * @brief 设置客户端重连策略
     * @param policy 重连策略；max_attempts<=1表示保持默认不重试
     * @return 当前客户端，便于链式配置
     *
     * @note 该策略只影响后续connect和新call前的重连，不会自动重放已发送的pending调用。
     */
    RpcClientImpl& reconnect_policy(RpcReconnectPolicy policy) {
        if (policy.max_attempts == 0) {
            policy.max_attempts = 1;
        }
        m_reconnect_policy = policy;
        return *this;
    }

    /**
     * @brief 调用远程方法
     * @param service 服务名
     * @param method 方法名
     * @param payload 请求数据
     * @param payload_len 数据长度
     * @return RPC调用等待体（支持超时）
     */
    RpcCallAwaitableImpl<SocketType> call(std::string_view service,
                                          std::string_view method,
                                          const char* payload,
                                          size_t payload_len) {
        return call_with_mode(service, method, RpcCallMode::UNARY, true, payload, payload_len);
    }

    /**
     * @brief 按调用模式发送RPC帧（为流式RPC预留）
     */
    RpcCallAwaitableImpl<SocketType> call_with_mode(std::string_view service,
                                                    std::string_view method,
                                                    RpcCallMode mode,
                                                    bool end_of_stream,
                                                    const char* payload,
                                                    size_t payload_len) {
        return dispatch_view_or_reconnect(
            service, method, mode, end_of_stream, payload, payload_len, RpcCallOptions{});
    }

    /**
     * @brief 按调用模式发送RPC帧并应用调用选项
     */
    RpcCallAwaitableImpl<SocketType> call_with_mode(std::string_view service,
                                                    std::string_view method,
                                                    RpcCallMode mode,
                                                    bool end_of_stream,
                                                    const char* payload,
                                                    size_t payload_len,
                                                    const RpcCallOptions& options) {
        return dispatch_view_or_reconnect(
            service, method, mode, end_of_stream, payload, payload_len, options);
    }

    /**
     * @brief 调用远程方法（字符串视图payload，零临时std::string分配）
     */
    RpcCallAwaitableImpl<SocketType> call(std::string_view service,
                                          std::string_view method,
                                          std::string_view payload) {
        return call_with_mode(service, method, RpcCallMode::UNARY, true, payload.data(), payload.size());
    }

    /**
     * @brief 调用远程方法（字符串视图payload，带调用选项）
     */
    RpcCallAwaitableImpl<SocketType> call(std::string_view service,
                                          std::string_view method,
                                          std::string_view payload,
                                          const RpcCallOptions& options) {
        return call_with_mode(
            service, method, RpcCallMode::UNARY, true, payload.data(), payload.size(), options);
    }

    /**
     * @brief 调用远程方法（buffer payload，带调用选项）
     */
    RpcCallAwaitableImpl<SocketType> call(std::string_view service,
                                          std::string_view method,
                                          const char* payload,
                                          size_t payload_len,
                                          const RpcCallOptions& options) {
        return call_with_mode(service, method, RpcCallMode::UNARY, true, payload, payload_len, options);
    }

    /**
     * @brief 调用远程方法（无payload）
     */
    RpcCallAwaitableImpl<SocketType> call(std::string_view service,
                                          std::string_view method) {
        return call_with_mode(service, method, RpcCallMode::UNARY, true, nullptr, 0);
    }

    /**
     * @brief 调用远程方法（无payload，带调用选项）
     */
    RpcCallAwaitableImpl<SocketType> call(std::string_view service,
                                          std::string_view method,
                                          const RpcCallOptions& options) {
        return call_with_mode(service, method, RpcCallMode::UNARY, true, nullptr, 0, options);
    }

    /**
     * @brief 客户端流帧发送（N frame -> 1 response）
     */
    RpcCallAwaitableImpl<SocketType> call_client_stream_frame(std::string_view service,
                                                              std::string_view method,
                                                              const char* payload,
                                                              size_t payload_len,
                                                              bool end_of_stream) {
        return call_with_mode(service, method, RpcCallMode::CLIENT_STREAMING, end_of_stream, payload, payload_len);
    }

    /**
     * @brief 服务端流请求（1 request -> N response frame）
     */
    RpcCallAwaitableImpl<SocketType> call_server_stream_request(std::string_view service,
                                                                std::string_view method,
                                                                const char* payload,
                                                                size_t payload_len) {
        return call_with_mode(service, method, RpcCallMode::SERVER_STREAMING, true, payload, payload_len);
    }

    /**
     * @brief 双向流帧发送（N frame <-> N frame）
     */
    RpcCallAwaitableImpl<SocketType> call_bidi_stream_frame(std::string_view service,
                                                            std::string_view method,
                                                            const char* payload,
                                                            size_t payload_len,
                                                            bool end_of_stream) {
        return call_with_mode(service, method, RpcCallMode::BIDI_STREAMING, end_of_stream, payload, payload_len);
    }

    /**
     * @brief 调用远程方法（移动拥有参数，避免二次拷贝）
     */
    RpcCallAwaitableImpl<SocketType> call_owned(std::string service,
                                                std::string method,
                                                std::vector<char> payload,
                                                RpcCallOptions options = {}) {
        return call_with_mode_owned(std::move(service),
                                    std::move(method),
                                    RpcCallMode::UNARY,
                                    true,
                                    std::move(payload),
                                    std::move(options));
    }

    /**
     * @brief 发送调用侧已预编码的请求帧（<= 256 B 零堆分配，单连接稳态免外层包装协程）
     */
    RpcCallAwaitableImpl<SocketType> call_preencoded(detail::RpcSmallWireFrame frame,
                                                     RpcCallOptions options = {}) {
        if (m_stream_created.load(std::memory_order_acquire)) {
            return make_client_error_call(RpcError(
                RpcErrorCode::kInvalidRequest,
                "Cannot perform unary RPC call on RpcClient after stream creation"));
        }
        if (m_reconnect_policy.max_attempts <= 1 && m_connected.load(std::memory_order_acquire)) {
            auto channel = load_channel();
            if (channel && !channel->is_closed()) {
                auto* raw_channel = channel.get();
                return raw_channel->call_preencoded(
                    std::move(frame), std::move(options), std::move(channel));
            }
        }
        return call_preencoded_with_reconnect(std::move(frame), std::move(options));
    }

    /**
     * @brief 发送一次HEARTBEAT并等待pong
     * @return 协程任务，完成后返回 RpcHeartbeatResult 结果
     */
    Task<RpcHeartbeatResult> send_heartbeat(const RpcCallOptions& options = {}) {
        if (m_stream_created.load(std::memory_order_acquire)) {
            co_return RpcHeartbeatResult(std::unexpected(RpcError(
                RpcErrorCode::kInvalidRequest,
                "Cannot send unary heartbeat on RpcClient after stream creation")));
        }
        auto channel = load_channel();
        if (!channel || !m_connected.load(std::memory_order_acquire)) {
            co_return RpcHeartbeatResult(std::unexpected(
                RpcError(RpcErrorCode::kConnectionClosed, "RPC channel is not connected")));
        }
        auto hb_res = co_await channel->send_heartbeat(options);
        if (!hb_res.has_value()) {
            co_return RpcHeartbeatResult(std::unexpected(
                RpcError(RpcErrorCode::kInternalError, "Failed to schedule RPC heartbeat")));
        }
        co_return std::move(hb_res.value());
    }

    /**
     * @brief 创建流会话（自动分配 stream_id）
     *
     * @param service 服务名称
     * @param method 方法名称
     * @return 成功时返回 RpcStreamImpl<SocketType>，失败时返回 RpcError 错误
     * @note 仅创建会话对象，不会自动执行 STREAM_INIT。
     */
    std::expected<RpcStreamImpl<SocketType>, RpcError> create_stream(const std::string& service,
                                                                               const std::string& method) {
        const uint32_t stream_id = m_stream_id.fetch_add(1, std::memory_order_relaxed);
        return create_stream(stream_id, service, method);
    }

    /**
     * @brief 创建流会话（显式指定 stream_id）
     *
     * @param stream_id 流标识符
     * @param service 服务名称
     * @param method 方法名称
     * @return 成功时返回 RpcStreamImpl<SocketType>，失败时返回 RpcError 错误
     * @note 仅创建会话对象，不会自动执行 STREAM_INIT。
     */
    std::expected<RpcStreamImpl<SocketType>, RpcError> create_stream(uint32_t stream_id,
                                                                               const std::string& service = {},
                                                                               const std::string& method = {}) {
        auto channel = load_channel();
        if (!channel || !m_connected.load(std::memory_order_acquire) || !channel->ready()) {
            RPC_LOG_WARN("[client] [stream] [not-connected]",
                         "stream_id={} service={} method={}",
                         stream_id,
                         service,
                         method);
            return std::unexpected(RpcError(RpcErrorCode::kConnectionClosed,
                                            "Client is not connected"));
        }
        if (channel->loops_started()) {
            return std::unexpected(RpcError(
                RpcErrorCode::kInvalidRequest,
                "Cannot create stream on RpcClient after unary channel loops have started"));
        }
        m_stream_created.store(true, std::memory_order_release);
        return RpcStreamImpl<SocketType>(
            channel->socket(),
            channel->ring_buffer(),
            stream_id,
            service,
            method,
            channel);
    }

    /**
     * @brief 关闭连接
     * @return 协程任务，完成后返回 std::expected<void, IOError> 结果
     */
    Task<std::expected<void, IOError>> close() {
        auto lock_res = co_await m_connect_mutex.lock();
        if (!lock_res.has_value()) {
            co_return std::unexpected(lock_res.error());
        }
        UnlockGuard guard{&m_connect_mutex};

        m_connected.store(false, std::memory_order_release);
        m_stream_created.store(false, std::memory_order_release);
        auto channel = load_channel();
        if (!channel) {
            co_return std::expected<void, IOError>{};
        }
        auto result = co_await channel->close();
        if (!result.has_value()) {
            co_return std::unexpected(IOError(kDisconnectError, 0));
        }
        co_return std::move(result.value());
    }

    /**
     * @brief 获取读取器
     * @return 绑定当前连接的读取器
     */
    RpcReaderImpl<SocketType> get_reader() {
        return load_channel()->get_reader();
    }

    /**
     * @brief 获取写入器
     * @return 绑定当前连接的写入器
     */
    RpcWriterImpl<SocketType> get_writer() {
        return load_channel()->get_writer();
    }

    /**
     * @brief 获取底层socket
     * @return SocketType& 引用
     */
    SocketType& socket() { return load_channel()->socket(); }

    /**
     * @brief 获取RingBuffer
     * @return RpcRingBuffer& 引用
     */
    RpcRingBuffer& ring_buffer() { return load_channel()->ring_buffer(); }

    /**
     * @brief 获取读取配置
     * @return const RpcReaderSetting& 只读引用
     */
    const RpcReaderSetting& reader_setting() const { return m_config.reader_setting; }

    /**
     * @brief 当前是否处于已连接且底层通道就绪状态
     */
    bool is_connected() const noexcept {
        if (!m_connected.load(std::memory_order_acquire)) {
            return false;
        }
        auto channel = load_channel();
        return channel && channel->ready() && !channel->is_closed();
    }

private:
    struct UnlockGuard {
        AsyncMutex* mutex;
        ~UnlockGuard() {
            if (mutex != nullptr) {
                mutex->unlock();
            }
        }
    };

    static void spin_pause() noexcept {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        __asm__ __volatile__("yield" ::: "memory");
#endif
    }

    struct ChannelSpinGuard {
        std::atomic_flag& flag;
        explicit ChannelSpinGuard(std::atomic_flag& f) noexcept : flag(f) {
            while (flag.test_and_set(std::memory_order_acquire)) {
                spin_pause();
            }
        }
        ~ChannelSpinGuard() { flag.clear(std::memory_order_release); }
        ChannelSpinGuard(const ChannelSpinGuard&) = delete;
        ChannelSpinGuard& operator=(const ChannelSpinGuard&) = delete;
    };

    std::shared_ptr<ChannelType> load_channel() const noexcept {
        ChannelSpinGuard lock(m_channel_lock);
        return m_channel;
    }

    void store_channel(std::shared_ptr<ChannelType> channel) noexcept {
        ChannelSpinGuard lock(m_channel_lock);
        m_channel = std::move(channel);
    }

    std::shared_ptr<ChannelType> exchange_channel(std::shared_ptr<ChannelType> channel) noexcept {
        ChannelSpinGuard lock(m_channel_lock);
        return std::exchange(m_channel, std::move(channel));
    }

    static std::vector<char> copy_payload(const char* payload, size_t payload_len) {
        if (payload == nullptr || payload_len == 0) {
            return {};
        }
        return std::vector<char>(payload, payload + payload_len);
    }

    static Task<RpcCallResult> make_client_error_call(RpcError err) {
        co_return RpcCallResult(std::unexpected(std::move(err)));
    }

    RpcCallAwaitableImpl<SocketType> dispatch_view_or_reconnect(
        std::string_view service,
        std::string_view method,
        RpcCallMode mode,
        bool end_of_stream,
        const char* payload,
        size_t payload_len,
        const RpcCallOptions& options) {
        if (m_stream_created.load(std::memory_order_acquire)) {
            return make_client_error_call(RpcError(
                RpcErrorCode::kInvalidRequest,
                "Cannot perform unary RPC call on RpcClient after stream creation"));
        }
        if (m_reconnect_policy.max_attempts <= 1 && m_connected.load(std::memory_order_acquire)) {
            auto channel = load_channel();
            if (channel && !channel->is_closed()) {
                // 单连接稳态快速路径：直接返回 channel 协程并附带所有权守卫，省去外层包装协程与二次拷贝。
                auto* raw_channel = channel.get();
                return raw_channel->call_with_mode_view(
                    service, method, mode, end_of_stream, payload, payload_len, options, std::move(channel));
            }
        }
        return call_with_mode_owned(
            std::string(service),
            std::string(method),
            mode,
            end_of_stream,
            copy_payload(payload, payload_len),
            options);
    }

    RpcCallAwaitableImpl<SocketType> call_with_mode_owned(std::string service,
                                                       std::string method,
                                                       RpcCallMode mode,
                                                       bool end_of_stream,
                                                       std::vector<char> payload,
                                                       RpcCallOptions options) {
        if (m_stream_created.load(std::memory_order_acquire)) {
            co_return RpcCallResult(std::unexpected(RpcError(
                RpcErrorCode::kInvalidRequest,
                "Cannot perform unary RPC call on RpcClient after stream creation")));
        }
        if (auto reconnect_result = co_await ensure_connected_for_next_call(); !reconnect_result.has_value()) {
            co_return RpcCallResult(std::unexpected(
                RpcError(RpcErrorCode::kUnavailable, "Failed to schedule RPC reconnect")));
        } else if (!reconnect_result.value().has_value()) {
            co_return RpcCallResult(std::unexpected(
                RpcError::from(reconnect_result.value().error(), RpcErrorCode::kUnavailable)));
        }
        if (m_stream_created.load(std::memory_order_acquire)) {
            co_return RpcCallResult(std::unexpected(RpcError(
                RpcErrorCode::kInvalidRequest,
                "Cannot perform unary RPC call on RpcClient after stream creation")));
        }
        auto channel = load_channel();
        if (!channel) {
            co_return RpcCallResult(std::unexpected(
                RpcError(RpcErrorCode::kConnectionClosed, "RPC channel is not connected")));
        }
        auto call_result = co_await channel->call_with_mode_owned(std::move(service),
                                                                  std::move(method),
                                                                  mode,
                                                                  end_of_stream,
                                                                  std::move(payload),
                                                                  std::move(options));
        if (!call_result.has_value()) {
            co_return RpcCallResult(std::unexpected(
                RpcError(RpcErrorCode::kInternalError, "Failed to schedule RPC call")));
        }
        mark_disconnected_if_connection_error(call_result.value(), channel);
        co_return std::move(call_result.value());
    }

    RpcCallAwaitableImpl<SocketType> call_preencoded_with_reconnect(
        detail::RpcSmallWireFrame frame,
        RpcCallOptions options) {
        if (m_stream_created.load(std::memory_order_acquire)) {
            co_return RpcCallResult(std::unexpected(RpcError(
                RpcErrorCode::kInvalidRequest,
                "Cannot perform unary RPC call on RpcClient after stream creation")));
        }
        if (auto reconnect_result = co_await ensure_connected_for_next_call(); !reconnect_result.has_value()) {
            co_return RpcCallResult(std::unexpected(
                RpcError(RpcErrorCode::kUnavailable, "Failed to schedule RPC reconnect")));
        } else if (!reconnect_result.value().has_value()) {
            co_return RpcCallResult(std::unexpected(
                RpcError::from(reconnect_result.value().error(), RpcErrorCode::kUnavailable)));
        }
        if (m_stream_created.load(std::memory_order_acquire)) {
            co_return RpcCallResult(std::unexpected(RpcError(
                RpcErrorCode::kInvalidRequest,
                "Cannot perform unary RPC call on RpcClient after stream creation")));
        }
        auto channel = load_channel();
        if (!channel) {
            co_return RpcCallResult(std::unexpected(
                RpcError(RpcErrorCode::kConnectionClosed, "RPC channel is not connected")));
        }
        auto call_result = co_await channel->call_preencoded(
            std::move(frame), std::move(options));
        if (!call_result.has_value()) {
            co_return RpcCallResult(std::unexpected(
                RpcError(RpcErrorCode::kInternalError, "Failed to schedule RPC call")));
        }
        mark_disconnected_if_connection_error(call_result.value(), channel);
        co_return std::move(call_result.value());
    }

    std::shared_ptr<ChannelType> make_channel() const {
        return std::make_shared<ChannelType>(
            m_config.reader_setting,
            m_config.writer_setting,
            m_config.ring_buffer_size,
            m_config.channel_options,
            m_config.tcp_no_delay);
    }

    Task<std::expected<void, IOError>> connect_with_policy_locked() {
        std::expected<void, IOError> last_error = {};
        const size_t attempts = m_reconnect_policy.max_attempts == 0 ? 1 : m_reconnect_policy.max_attempts;
        for (size_t attempt = 0; attempt < attempts; ++attempt) {
            m_connected.store(false, std::memory_order_release);
            if (auto old_channel = exchange_channel(nullptr)) {
                auto close_result = co_await old_channel->close();
                // kClosed 表示旧通道已被之前的 close() 释放，重连可直接继续
                if (!close_result.has_value() ||
                    (!close_result.value().has_value() &&
                     close_result.value().error().code() != kClosed)) {
                    co_return std::unexpected(IOError(kDisconnectError, 0));
                }
            }
            m_stream_created.store(false, std::memory_order_release);
            auto channel = make_channel();
            auto task_result = co_await channel->connect(m_host, m_port);
            if (!task_result.has_value()) {
                last_error = std::unexpected(IOError(kConnectFailed, 0));
                m_connected.store(false, std::memory_order_release);
                if (attempt + 1 < attempts && m_reconnect_policy.backoff.count() > 0) {
                    co_await sleep(m_reconnect_policy.backoff);
                }
                continue;
            }

            auto result = std::move(task_result.value());
            if (result.has_value()) {
                store_channel(std::move(channel));
                m_stream_created.store(false, std::memory_order_release);
                m_connected.store(true, std::memory_order_release);
                co_return std::move(result);
            }

            last_error = std::unexpected(result.error());
            m_connected.store(false, std::memory_order_release);
            if (attempt + 1 < attempts && m_reconnect_policy.backoff.count() > 0) {
                co_await sleep(m_reconnect_policy.backoff);
            }
        }
        co_return last_error;
    }

    Task<std::expected<void, IOError>> ensure_connected_for_next_call() {
        if (m_connected.load(std::memory_order_acquire)) {
            co_return std::expected<void, IOError>{};
        }
        if (!m_has_endpoint.load(std::memory_order_acquire) || m_reconnect_policy.max_attempts <= 1) {
            co_return std::unexpected(IOError(kConnectFailed, 0));
        }
        auto lock_res = co_await m_connect_mutex.lock();
        if (!lock_res.has_value()) {
            co_return std::unexpected(lock_res.error());
        }
        UnlockGuard guard{&m_connect_mutex};

        if (m_connected.load(std::memory_order_acquire)) {
            co_return std::expected<void, IOError>{};
        }
        if (!m_has_endpoint.load(std::memory_order_acquire) || m_reconnect_policy.max_attempts <= 1) {
            co_return std::unexpected(IOError(kConnectFailed, 0));
        }
        auto result = co_await connect_with_policy_locked();
        if (!result.has_value()) {
            co_return std::unexpected(IOError(kConnectFailed, 0));
        }
        co_return std::move(result.value());
    }

    void mark_disconnected_if_connection_error(const RpcCallResult& result,
                                               const std::shared_ptr<ChannelType>& used_channel) {
        if (result.has_value()) {
            return;
        }
        const auto code = result.error().code();
        if (code == RpcErrorCode::kConnectionClosed || code == RpcErrorCode::kUnavailable) {
            ChannelSpinGuard lock(m_channel_lock);
            if (m_channel.get() == used_channel.get()) {
                m_connected.store(false, std::memory_order_release);
            }
        }
    }

    mutable std::atomic_flag m_channel_lock = ATOMIC_FLAG_INIT;  ///< m_channel 快照读写自旋保护
    std::shared_ptr<ChannelType> m_channel;       ///< 一元RPC连接通道
    RpcClientConfig m_config;                     ///< 客户端配置
    AsyncMutex m_connect_mutex;                   ///< 串行化连接/关闭/自动重连避免并发替换通道
    std::atomic<uint32_t> m_stream_id;            ///< 自增流ID
    RpcReconnectPolicy m_reconnect_policy;        ///< opt-in重连策略
    std::string m_host;                            ///< 最近一次连接地址
    uint16_t m_port = 0;                           ///< 最近一次连接端口
    std::atomic<bool> m_has_endpoint{false};       ///< 是否已有可重连端点
    std::atomic<bool> m_connected{false};          ///< 最近一次连接是否成功
    std::atomic<bool> m_stream_created{false};     ///< 当前连接是否已创建流会话
};

/// @brief RPC调用等待体类型别名（AsyncTcpSocket）
using RpcCallAwaitable = RpcCallAwaitableImpl<AsyncTcpSocket>;
/// @brief RPC客户端类型别名（AsyncTcpSocket）
using RpcClient = RpcClientImpl<AsyncTcpSocket>;
inline RpcClient RpcClientBuilder::build() const { return RpcClient(m_config); }

} // namespace galay::rpc

#include "../details/client_awaitable.h"

#endif // GALAY_RPC_CLIENT_H
