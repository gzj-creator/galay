/**
 * @file http2_server.h
 * @brief HTTP/2 服务器，支持 h2c prior knowledge 和 TLS ALPN 协商
 * @author galay-http
 * @version 1.0.0
 *
 * @details 提供 H2cServer 和 H2Server 模板类，支持两种 HTTP/2 服务模式：
 *          1. h2c 模式：通过 prior knowledge 直接使用 HTTP/2
 *          2. TLS 模式：通过 ALPN 协议协商直接使用 HTTP/2
 */

#ifndef GALAY_HTTP2_SERVER_H
#define GALAY_HTTP2_SERVER_H

#include "../kernel/http2_conn.h"
#include "../kernel/stream_manager.h"
#include "../kernel/http2_stream.h"
#include "h2_static_file.h"
#include "http2_router.h"
#include "../../galay-http/server/server_routes.h"
#include "../../galay-http/common/iovec_utils.h"
#include "../protoc/http2_base.h"
#include "../protoc/http2_frame.h"
#include "../../galay-http/protoc/http_header.h"
#include "../../galay-http/protoc/http_request.h"
#include "../../galay-http/common/http_log.h"
#include "../../galay-http/kernel/http_conn.h"
#include "../../galay-http/builder/http_builder.h"
#include "../../galay-http/plugin/common/defn.h"
#include "../../galay-http/server/server_listener.h"
#include "../../galay-kernel/async/async_byte_stream.h"
#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-kernel/core/runtime.h"
#ifdef GALAY_SSL_FEATURE_ENABLED
#include "../../galay-ssl/ssl/ssl_context.h"
#include "../../galay-ssl/async/ssl_socket.h"
#endif
#include <memory>
#include <atomic>
#include <functional>
#include <algorithm>
#include <cctype>
#include <cstring>
#include <expected>
#include <string>
#include <array>
#include <optional>
#include <chrono>
#include <limits>
#include <thread>
#include <vector>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <unistd.h>

#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif

namespace galay::http2
{

using namespace galay::async;
using namespace galay::kernel;
using ::galay::utils::RingBuffer;

namespace detail
{
inline size_t resolve_scheduler_count_for_affinity(size_t configured) noexcept {
    if (configured != GALAY_RUNTIME_SCHEDULER_COUNT_AUTO) {
        return configured;
    }
    const size_t hw = std::thread::hardware_concurrency();
    return hw > 0 ? hw : 4;
}
} // namespace detail

template<galay::async::HandleBackedAsyncByteStream SocketType>
inline Task<void> run_default_http1_fallback_loop(const char* log_tag,
                                              galay::http::HttpConnImpl<SocketType>&& conn,
                                              galay::http::server_detail::ServerConnections::Scope& connection_scope) {
    bool keep_alive = true;
    while (keep_alive) {
        galay::http::HttpRequest request;
        auto reader = conn.get_reader();
        auto read_result = co_await reader.get_request(request);
        if (!read_result) {
            HTTP_LOG_DEBUG("[h1-fallback]",
                           "{} recv failed: {}",
                           log_tag,
                           read_result.error().message());
            break;
        }

        keep_alive = request.header().is_keep_alive() && !request.header().is_connection_close();

        auto response = galay::http::Http1_1ResponseBuilder()
            .status(galay::http::HttpStatusCode::NotFound_404)
            .header("Content-Type", "text/plain")
            .body("404 Not Found")
            .build_move();
        auto writer = conn.get_writer();
        auto write_result = co_await writer.send_response(response);
        if (!write_result) {
            HTTP_LOG_DEBUG("[h1-fallback]",
                           "{} send failed: {}",
                           log_tag,
                           write_result.error().message());
            break;
        }
    }
    connection_scope.release_handle();
    auto close_result = co_await conn.close();
    if (!close_result) {
        HTTP_LOG_WARN("[h1-fallback] [close-fail]",
                      "{} error={}",
                      log_tag,
                      close_result.error().message());
    }
    co_return;
}

/**
 * @brief HTTP/2 流处理器类型（每个新流创建后 spawn handler(stream)）
 */
using Http2ConnectionHandler = Http2StreamHandler;

/**
 * @brief h2c / h2 服务器共享配置基类
 */
struct Http2ServerConfigBase
{
    std::string host = "0.0.0.0";
    uint16_t port = 8080;
    int backlog = 128;
    bool tcp_no_delay = true;
    size_t io_scheduler_count = GALAY_RUNTIME_SCHEDULER_COUNT_AUTO;
    size_t parallel_scheduler_count = GALAY_RUNTIME_SCHEDULER_COUNT_AUTO;
    RuntimeAffinityConfig affinity;

    // HTTP/2 设置
    uint32_t max_concurrent_streams = 100;
    uint32_t initial_window_size = 65535;
    uint32_t max_frame_size = 16384;
    uint32_t max_header_list_size = 8192;
    bool enable_push = false;  // 默认禁用 Server Push（curl 不支持）

    // 连接运行时策略
    bool ping_enabled = true;
    std::chrono::milliseconds ping_interval{30000};
    std::chrono::milliseconds ping_timeout{10000};
    std::chrono::milliseconds settings_ack_timeout{10000};
    std::chrono::milliseconds graceful_shutdown_rtt{100};
    std::chrono::milliseconds graceful_shutdown_timeout{5000};
    uint32_t flow_control_target_window = kDefaultInitialWindowSize;
    Http2FlowControlStrategy flow_control_strategy;
    size_t max_body_size = 16 * 1024 * 1024;
    Http2ConnectionHandler stream_handler;
    Http2ActiveConnHandler active_conn_handler;
    std::vector<H2StaticRoute> static_routes;
    std::vector<H2StaticFileMount> static_file_mounts;
};

/**
 * @brief h2c / h2 服务器共享 CRTP builder 基类
 */
template<typename Derived, typename Config, bool EnableDocs>
class Http2ServerBuilderBase : public galay::http::server_detail::ServerRoutes<EnableDocs> {
public:
    Http2ServerBuilderBase() = default;
    explicit Http2ServerBuilderBase(Config config) : m_config(std::move(config)) {}

    Derived& host(std::string v)              { m_config.host = std::move(v); return self(); }
    Derived& port(uint16_t v)                 { m_config.port = v; return self(); }
    Derived& backlog(int v)                   { m_config.backlog = v; return self(); }
    Derived& tcp_no_delay(bool v)             { m_config.tcp_no_delay = v; return self(); }
    Derived& io_scheduler_count(size_t v)     { m_config.io_scheduler_count = v; return self(); }
    Derived& parallel_scheduler_count(size_t v) { m_config.parallel_scheduler_count = v; return self(); }
    Derived& max_concurrent_streams(uint32_t v) { m_config.max_concurrent_streams = v; return self(); }
    Derived& initial_window_size(uint32_t v)  { m_config.initial_window_size = v; return self(); }
    Derived& max_frame_size(uint32_t v)       { m_config.max_frame_size = v; return self(); }
    Derived& max_header_list_size(uint32_t v) { m_config.max_header_list_size = v; return self(); }
    Derived& enable_push(bool v)              { m_config.enable_push = v; return self(); }
    Derived& ping_enabled(bool v)             { m_config.ping_enabled = v; return self(); }
    Derived& ping_interval(std::chrono::milliseconds v) { m_config.ping_interval = v; return self(); }
    Derived& ping_timeout(std::chrono::milliseconds v) { m_config.ping_timeout = v; return self(); }
    Derived& settings_ack_timeout(std::chrono::milliseconds v) { m_config.settings_ack_timeout = v; return self(); }
    Derived& graceful_shutdown_rtt(std::chrono::milliseconds v) { m_config.graceful_shutdown_rtt = v; return self(); }
    Derived& graceful_shutdown_timeout(std::chrono::milliseconds v) { m_config.graceful_shutdown_timeout = v; return self(); }
    Derived& flow_control_target_window(uint32_t v) { m_config.flow_control_target_window = v; return self(); }
    Derived& flow_control_strategy(Http2FlowControlStrategy v) {
        m_config.flow_control_strategy = std::move(v);
        return self();
    }
    Derived& max_body_size(size_t v)          { m_config.max_body_size = v; return self(); }
    Derived& stream_handler(Http2ConnectionHandler handler) {
        m_config.stream_handler = std::move(handler);
        return self();
    }
    Derived& active_conn_handler(Http2ActiveConnHandler handler) {
        m_config.active_conn_handler = std::move(handler);
        return self();
    }
    /**
     * @brief 注册 HTTP/2 exact path 静态响应配置。
     * @param path 需要与 request `:path` 精确匹配的路径。
     * @param response 由 builder 移动保存的静态响应配置。
     * @return 当前 builder，支持链式调用。
     * @note 该接口只配置路由，不启动阻塞 I/O，也不改变 stream_handler/active_conn_handler API。
     */
    Derived& static_response(std::string path, H2StaticResponse response) {
        m_config.static_routes.push_back(make_h2_static_route(std::move(path), std::move(response)));
        return self();
    }
    /**
     * @brief 注册 HTTP/2 静态文件挂载点。
     * @param prefix request `:path` 前缀，例如 `/assets`。
     * @param config 静态文件根目录、缓存阈值和 ETag 配置。
     * @return 当前 builder，支持链式调用。
     * @note 该入口只启用 HTTP/2 DATA frame 用户态发送；h2 TLS 不使用 kernel sendfile。
     */
    Derived& static_files(std::string prefix, H2StaticFileConfig config) {
        m_config.static_file_mounts.push_back(
            make_h2_static_file_mount(std::move(prefix), std::move(config)));
        return self();
    }
    Derived& sequential_affinity(size_t io_count, size_t parallel_count) {
        m_config.affinity.mode = RuntimeAffinityConfig::Mode::Sequential;
        m_config.affinity.seq_io_count = io_count;
        m_config.affinity.seq_parallel_count = parallel_count;
        return self();
    }
    bool custom_affinity(std::vector<uint32_t> io_cpus, std::vector<uint32_t> parallel_cpus) {
        try {
            const size_t expected_io =
                detail::resolve_scheduler_count_for_affinity(m_config.io_scheduler_count);
            const size_t expected_parallel =
                detail::resolve_scheduler_count_for_affinity(m_config.parallel_scheduler_count);
            if (io_cpus.size() != expected_io || parallel_cpus.size() != expected_parallel) {
                return false;
            }
            m_config.affinity.mode = RuntimeAffinityConfig::Mode::Custom;
            m_config.affinity.custom_io_cpus = std::move(io_cpus);
            m_config.affinity.custom_parallel_cpus = std::move(parallel_cpus);
            return true;
        } catch (...) {
            return false;
        }
    }
    Config build_config() const {
        return Http2Conn::normalize_settings_config(m_config);
    }

protected:
    Derived& self() noexcept { return static_cast<Derived&>(*this); }

    Config m_config;
};

/**
 * @brief h2c 服务器配置
 */
struct H2cServerConfig : Http2ServerConfigBase
{
};

class H2cServer;

/**
 * @brief H2C 原生 HTTP/2 server builder。
 * @tparam EnableDocs 是否在 build() 时生成并安装 OpenAPI 文档与 Swagger UI；类型化路由在两种模式下均可用。
 */
template<bool EnableDocs = false>
class H2cServerBuilder
    : public Http2ServerBuilderBase<H2cServerBuilder<EnableDocs>, H2cServerConfig, EnableDocs> {
    using Base = Http2ServerBuilderBase<H2cServerBuilder<EnableDocs>, H2cServerConfig, EnableDocs>;
public:
    H2cServerBuilder() = default;
    explicit H2cServerBuilder(H2cServerConfig config) : Base(std::move(config)) {}
    api::ApiResult<std::unique_ptr<H2cServer>> build();
};

/**
 * @brief 协议检测结果
 */
enum class DetectedProtocol {
    Unknown,            // 检测失败
    H2cPriorKnowledge,  // 直接 h2c
    H2cUpgrade,         // HTTP/1.1 Upgrade: h2c
    Http1,              // 普通 HTTP/1.1（降级）
};

/**
 * @brief 判断首字节是否像 HTTP method（大写 ASCII 字母）
 * @param buf 数据缓冲区
 * @return 首字节为大写 ASCII 字母时返回 true，否则返回 false
 */
inline bool looks_like_http_method(const char* buf) {
    return buf[0] >= 'A' && buf[0] <= 'Z';
}

/**
 * @brief 从 RingBuffer 的 iovec 拷贝 n 字节到 buf（不 consume）
 * @param rb 环形缓冲区
 * @param buf 数据缓冲区
 * @param n 数量
 * @return 无返回值
 */
inline void peek_ring_buffer(Http2RingBuffer& rb, char* buf, size_t n) {
    auto iovecs = borrow_read_iovecs(rb);
    size_t copied = 0;
    for (const auto& iov : iovecs) {
        size_t to_copy = std::min(iov.iov_len, n - copied);
        std::memcpy(buf + copied, iov.iov_base, to_copy);
        copied += to_copy;
        if (copied >= n) break;
    }
}

/**
 * @brief 把 RingBuffer 全部数据取出到 string 并 consume
 * @param rb 环形缓冲区
 * @return 处理后的 std::string 结果
 */
inline std::string drain_ring_buffer(Http2RingBuffer& rb) {
    std::string data;
    data.reserve(rb.readable());
    auto iovecs = borrow_read_iovecs(rb);
    for (const auto& iov : iovecs) {
        data.append(static_cast<const char*>(iov.iov_base), iov.iov_len);
    }
    rb.consume(rb.readable());
    return data;
}

/**
 * @brief HTTP/1.1 降级处理器类型
 */
using Http1FallbackHandler = std::function<Task<void>(
    galay::http::HttpConnImpl<AsyncTcpSocket>, galay::http::HttpRequestHeader)>;

/**
 * @brief 基于 HandleBackedAsyncByteStream 的 HTTP/2 服务端 CRTP 公共基类（零虚函数开销）
 * @tparam Derived 具体服务端派生类型（H2cServer / H2Server）
 * @tparam SocketType 底层异步字节流套接字类型
 * @tparam ConfigType 服务端配置结构体类型
 */
template<typename Derived, galay::async::HandleBackedAsyncByteStream SocketType, typename ConfigType>
class Http2ServerBase
{
public:
    explicit Http2ServerBase(const ConfigType& config)
        : m_runtime(RuntimeBuilder().io_scheduler_count(config.io_scheduler_count)
                                   .parallel_scheduler_count(config.parallel_scheduler_count)
                                   .apply_affinity(config.affinity)
                                   .build())
        , m_config(config)
        , m_stream_handler(config.stream_handler)
        , m_active_conn_handler(config.active_conn_handler)
        , m_running(false)
    {
    }

    Http2ServerBase(const ConfigType& config, galay::http::HttpRouter&& router)
        : Http2ServerBase(config)
    {
        m_active_conn_handler = nullptr;
        m_config.active_conn_handler = nullptr;
        m_config.stream_handler = nullptr;
        m_router_mode = true;
        m_stream_handler = [routes = std::make_shared<galay::http::HttpRouter>(std::move(router))](Http2Stream::ptr stream) {
            return server_detail::execute_http2_route(routes, std::move(stream));
        };
    }

    ~Http2ServerBase() {
        stop();
    }

    Http2ServerBase(const Http2ServerBase&) = delete;
    Http2ServerBase& operator=(const Http2ServerBase&) = delete;

    api::ApiResult<void> start() {
        try {
            if (m_running.load()) return std::unexpected(api::ApiError{api::ApiErrorCode::kServerError,
                "server is already running", 409});
            if (m_start_attempted) return std::unexpected(api::ApiError{api::ApiErrorCode::kServerError,
                "server has already attempted to start", 409});
            m_start_attempted = true;
            if (!start_internal()) {
                stop();
                return std::unexpected(api::ApiError{api::ApiErrorCode::kTransportError, m_start_error, 500});
            }
            return {};
        } catch (...) {
            stop();
            return std::unexpected(api::ApiError{api::ApiErrorCode::kServerError, "server start failed", 500});
        }
    }

    api::ApiResult<void> start(Http2ConnectionHandler handler) {
        try {
            if (m_running.load()) return std::unexpected(api::ApiError{api::ApiErrorCode::kServerError,
                "server is already running", 409});
            if (m_start_attempted) return std::unexpected(api::ApiError{api::ApiErrorCode::kServerError,
                "server has already attempted to start", 409});
            m_stream_handler = std::move(handler);
            m_active_conn_handler = nullptr;
            m_config.stream_handler = m_stream_handler;
            m_config.active_conn_handler = nullptr;
            m_router_mode = false;
            return start();
        } catch (...) {
            stop();
            return std::unexpected(api::ApiError{api::ApiErrorCode::kServerError, "server start failed", 500});
        }
    }

    api::ApiResult<void> start(Http2ActiveConnHandler handler) {
        try {
            if (m_running.load()) return std::unexpected(api::ApiError{api::ApiErrorCode::kServerError,
                "server is already running", 409});
            if (m_start_attempted) return std::unexpected(api::ApiError{api::ApiErrorCode::kServerError,
                "server has already attempted to start", 409});
            m_active_conn_handler = std::move(handler);
            m_stream_handler = nullptr;
            m_config.active_conn_handler = m_active_conn_handler;
            m_config.stream_handler = nullptr;
            m_router_mode = false;
            return start();
        } catch (...) {
            stop();
            return std::unexpected(api::ApiError{api::ApiErrorCode::kServerError, "server start failed", 500});
        }
    }

    void stop() {
        if (!m_running.load()) {
            stop_started_plugins();
            m_listeners.clear();
            return;
        }

        m_running.store(false);
        HTTP_LOG_INFO("[http2] [server] [stopping]", "transport={} port={}", Derived::kLogTag, m_config.port);

        stop_started_plugins();
        galay::http::server_detail::close_listeners(m_runtime, m_listeners);
        m_connections.stop(m_runtime);
        m_runtime.stop();
        m_listeners.clear();
        HTTP_LOG_INFO("[http2] [server] [stopped]", "transport={} port={}", Derived::kLogTag, m_config.port);
    }

    bool is_running() const {
        return m_running.load();
    }

    const std::string& start_error() const noexcept { return m_start_error; }

    /**
     * @brief 检查至少一个 HTTP/2 listener 是否已完成 bind/listen。
     * @return 服务器正在运行且已有 listener 可接受连接时返回 true。
     * @note 该查询无锁、不阻塞，供启动编排和测试等待可观测就绪状态。
     */
    bool is_ready() const {
        return m_running.load(std::memory_order_acquire) &&
               m_listening_loop_count.load(std::memory_order_acquire) > 0;
    }

    Runtime& get_runtime() {
        return m_runtime;
    }

    /**
     * @brief 注册 accept 后、HTTP/2 协议处理前执行的插件。
     * @param plugin 由 server 接管生命周期的插件实例。
     * @return 注册成功返回 true；服务器已启动或 plugin 为空时返回 false。
     */
    bool add_accept_plugin(std::unique_ptr<galay::http::plugin::AcceptPlugin<SocketType>> plugin) {
        try {
            if (m_running.load() || !plugin) {
                return false;
            }
            m_accept_plugins.push_back(std::move(plugin));
            return true;
        } catch (...) {
            return false;
        }
    }

protected:
    Derived& derived() noexcept { return static_cast<Derived&>(*this); }
    const Derived& derived() const noexcept { return static_cast<const Derived&>(*this); }

    /**
     * @brief 将 server 拥有的 root task 绑定到当前 Runtime 后提交到指定调度器。
     */
    template <typename T>
    bool schedule_runtime_task(Scheduler* scheduler, Task<T> task) {
        if (scheduler == nullptr || !task.is_valid()) {
            return false;
        }
        TaskRef task_ref = galay::kernel::detail::TaskAccess::detach_task(std::move(task));
        galay::kernel::detail::set_task_runtime(task_ref, &m_runtime);
        galay::kernel::detail::set_task_scheduler(task_ref, scheduler);
        return scheduler->schedule(std::move(task_ref));
    }

    Task<void> close_conn_with_scope(Http2ConnImpl<SocketType>& conn,
                                     galay::http::server_detail::ServerConnections::Scope& connection_scope) {
        connection_scope.release_handle();
        auto close_result = co_await conn.close();
        if (!close_result) {
            HTTP_LOG_WARN("[http2] [close-fail]",
                          "transport={} error={}",
                          Derived::kLogTag,
                          close_result.error().message());
        }
        co_return;
    }

    Task<void> run_http2_stream_manager(Http2ConnImpl<SocketType>& conn,
                                        galay::http::server_detail::ServerConnections::Scope& connection_scope) {
        conn.init_stream_manager();
        auto* mgr = conn.stream_manager();
        HTTP_LOG_DEBUG("[h2] [stream-mgr]", "starting");
        if (m_active_conn_handler) {
            if (const auto ran = co_await mgr->start(m_active_conn_handler); !ran) {
                HTTP_LOG_WARN("[h2] [stream-mgr-fail]", "transport={} error={}", Derived::kLogTag, ran.error().message());
            }
        } else {
            if (const auto ran = co_await mgr->start(m_stream_handler); !ran) {
                HTTP_LOG_WARN("[h2] [stream-mgr-fail]", "transport={} error={}", Derived::kLogTag, ran.error().message());
            }
        }
        HTTP_LOG_DEBUG("[h2] [stream-mgr]", "stopped");
        if (const auto closed = co_await close_conn_with_scope(conn, connection_scope); !closed) {
            HTTP_LOG_WARN("[http2] [close-task-fail]", "transport={} error={}", Derived::kLogTag, closed.error().message());
        }
        co_return;
    }

    static bool has_reactor_registration(SocketType& socket) noexcept {
        if constexpr (requires { socket.controller(); }) {
            const auto* ctrl = socket.controller();
            if (ctrl == nullptr) {
                return false;
            }
            if (ctrl->m_owner_scheduler.load(std::memory_order_acquire) != nullptr ||
                ctrl->m_type != IOEventType::INVALID ||
                ctrl->has_active_registration()) {
                return true;
            }
        }
        return false;
    }

    bool start_internal() {
        if (m_running.load()) {
            m_start_error = "server is already running";
            HTTP_LOG_WARN("[http2] [server]", "transport={} already running", Derived::kLogTag);
            return false;
        }
        m_start_error.clear();
        if (!m_stream_handler && !m_active_conn_handler) {
            m_start_error = "missing HTTP/2 stream handler";
            HTTP_LOG_ERROR("[http2] [handler]", "transport={} missing", Derived::kLogTag);
            return false;
        }
        if (!derived().prepare_transport()) {
            return false;
        }

        auto runtime_start = m_runtime.start();
        if (!runtime_start.has_value()) {
            m_start_error = "runtime: " + std::string(runtime_start.error().message());
            HTTP_LOG_ERROR("[http2] [runtime-start-fail]",
                           "transport={} error={}",
                           Derived::kLogTag,
                           runtime_start.error().message());
            return false;
        }

        m_connections.start(m_runtime);

        if (!start_plugins()) {
            m_start_error = "accept plugin failed to start";
            m_connections.stop(m_runtime);
            m_runtime.stop();
            return false;
        }

        const size_t io_scheduler_count = m_runtime.get_io_scheduler_count();
        if (io_scheduler_count == 0) {
            m_start_error = "server requires at least one IO scheduler";
            stop_started_plugins();
            m_connections.stop(m_runtime);
            m_runtime.stop();
            return false;
        }
#if defined(__APPLE__)
        const size_t listener_count = 1;
#else
        const size_t listener_count = (m_config.port == 0) ? 1 : io_scheduler_count;
#endif
        m_listeners.clear();
        m_listeners.reserve(listener_count);
        for (size_t i = 0; i < listener_count; ++i) {
            auto listener = galay::http::server_detail::create_listener(m_config.host, m_config.port, m_config.backlog);
            if (!listener) {
                m_start_error = "listen " + m_config.host + ":" + std::to_string(m_config.port) + ": " + listener.error().message();
                stop_started_plugins();
                m_connections.stop(m_runtime);
                m_runtime.stop();
                m_listeners.clear();
                return false;
            }
            m_listeners.push_back(std::move(*listener));
        }
        m_running.store(true);
        HTTP_LOG_INFO("[server] [listen]",
                      "transport={} host={} port={}",
                      Derived::kLogTag,
                      m_config.host,
                      m_config.port);

        for (size_t i = 0; i < listener_count; ++i) {
            auto* scheduler = m_runtime.get_io_scheduler(i);
            if (scheduler) {
                auto loop = server_loop(scheduler, &m_listeners[i]);
                if (!schedule_runtime_task(scheduler, std::move(loop))) {
                    m_start_error = "failed to schedule server loop " + std::to_string(i);
                    HTTP_LOG_ERROR("[http2] [schedule-fail]", "transport={} server-loop", Derived::kLogTag);
                    m_running.store(false);
                    stop_started_plugins();
                    galay::http::server_detail::close_listeners(m_runtime, m_listeners);
                    m_connections.stop(m_runtime);
                    m_runtime.stop();
                    m_listeners.clear();
                    return false;
                }
            }
        }

        return true;
    }

    Task<void> server_loop(IOScheduler* scheduler, AsyncTcpSocket* listener_socket) {
        if (!listener_socket) co_return;
        auto& listener = *listener_socket;
        struct LoopExitGuard {
            Http2ServerBase* server;
            ~LoopExitGuard() {
                server->m_listening_loop_count.fetch_sub(1, std::memory_order_acq_rel);
            }
        } guard{this};
        m_listening_loop_count.fetch_add(1, std::memory_order_release);

        while (m_running.load()) {
            Host client_host;
            auto accept_result = co_await listener.accept(&client_host);
            if (!accept_result) {
                if (m_running.load()) {
                    HTTP_LOG_ERROR("[accept] [fail]",
                                   "transport={} error={}",
                                   Derived::kLogTag,
                                   accept_result.error().message());
                }
                continue;
            }

            HTTP_LOG_INFO("[connect]",
                          "transport={} ip={} port={}",
                          Derived::kLogTag,
                          client_host.ip(),
                          client_host.port());

            SocketType client_socket = derived().make_client_socket(*accept_result);
            auto nonblock_result = client_socket.option().handle_non_block();
            if (!nonblock_result) {
                HTTP_LOG_ERROR("[socket] [nonblock-fail] [client]",
                               "transport={} error={}",
                               Derived::kLogTag,
                               nonblock_result.error().message());
                auto close_result = co_await client_socket.close();
                if (!close_result) {
                    HTTP_LOG_WARN("[socket] [close-fail] [client]",
                                  "error={}",
                                  close_result.error().message());
                }
                continue;
            }
            if (m_config.tcp_no_delay) {
                auto nodelay_result = client_socket.option().handle_tcp_no_delay();
                if (!nodelay_result) {
                    HTTP_LOG_DEBUG("[socket] [nodelay]", "failed to set TCP_NODELAY");
                }
            }

            if (!m_accept_plugins.empty()) {
                auto continuing_result = co_await run_accept_plugins(client_socket, client_host);
                bool continuing = continuing_result.value_or(false);
                if (!continuing) {
                    if (client_socket.handle() != GHandle::invalid()) {
                        auto close_result = co_await client_socket.close();
                        if (!close_result && close_result.error().code() != kClosed) {
                            HTTP_LOG_WARN("[socket] [close-fail] [client]",
                                          "error={}",
                                          close_result.error().message());
                        }
                    }
                    continue;
                }
            }

            auto* target_scheduler = scheduler;
            if (m_listeners.size() <= 1 && !has_reactor_registration(client_socket)) {
                if (auto* worker = m_runtime.get_next_io_scheduler(); worker != nullptr) {
                    target_scheduler = worker;
                }
            }
            if (!schedule_runtime_task(target_scheduler, derived().handle_connection(std::move(client_socket)))) {
                // Rejected task frame owns the moved SocketType argument and releases its handle on destruction.
                HTTP_LOG_ERROR("[http2] [schedule-fail]", "transport={} handle-connection", Derived::kLogTag);
            }
        }

        co_return;
    }

    bool start_plugins() {
        m_started_plugin_count = 0;
        for (auto& plugin : m_accept_plugins) {
            if (!plugin->start(m_runtime)) {
                HTTP_LOG_ERROR("[accept-plugin] [start-fail]", "error=start returned false");
                stop_started_plugins();
                return false;
            }
            ++m_started_plugin_count;
        }
        return true;
    }

    void stop_started_plugins() noexcept {
        while (m_started_plugin_count > 0) {
            --m_started_plugin_count;
            m_accept_plugins[m_started_plugin_count]->stop();
        }
    }

    Task<bool> run_accept_plugins(SocketType& client_socket, const Host& client_host) {
        for (auto& plugin : m_accept_plugins) {
            auto plugin_result = co_await plugin->handle(get_runtime(), client_socket, client_host);
            if (!plugin_result) {
                HTTP_LOG_ERROR("[accept-plugin] [task-fail]",
                               "error={}",
                               plugin_result.error().message());
                co_return false;
            }
            if (!plugin_result.value()) {
                co_return false;
            }
        }
        co_return true;
    }

    Runtime m_runtime;
    ConfigType m_config;
    Http2ConnectionHandler m_stream_handler;
    Http2ActiveConnHandler m_active_conn_handler;
    std::vector<std::unique_ptr<galay::http::plugin::AcceptPlugin<SocketType>>> m_accept_plugins;
    std::size_t m_started_plugin_count = 0;
    std::atomic<bool> m_running;
    std::atomic<size_t> m_listening_loop_count{0};
    std::vector<AsyncTcpSocket> m_listeners;
    galay::http::server_detail::ServerConnections m_connections;
    std::string m_start_error;
    bool m_start_attempted = false;
    bool m_router_mode = false;
};

/**
 * @brief h2c 服务器 (HTTP/2 over cleartext)
 */
class H2cServer : public Http2ServerBase<H2cServer, AsyncTcpSocket, H2cServerConfig>
{
    using Base = Http2ServerBase<H2cServer, AsyncTcpSocket, H2cServerConfig>;
    friend Base;

public:
    static constexpr const char* kLogTag = "[h2c]";

    explicit H2cServer(const H2cServerConfig& config = H2cServerConfig())
        : Base(config)
    {
    }

    H2cServer(const H2cServerConfig& config, galay::http::HttpRouter&& router)
        : Base(config, std::move(router))
    {
    }

    ~H2cServer() {
        stop();
    }

    H2cServer(const H2cServer&) = delete;
    H2cServer& operator=(const H2cServer&) = delete;

    void set_http1_fallback(Http1FallbackHandler handler) {
        m_http1_fallback = std::move(handler);
    }

private:
    bool prepare_transport() noexcept { return true; }

    AsyncTcpSocket make_client_socket(GHandle handle) {
        return AsyncTcpSocket(handle);
    }

    /**
     * @brief 处理新连接
     * @param socket 底层 socket
     * @return 执行该操作的协程任务，完成后无结果值
     */
    Task<void> handle_connection(AsyncTcpSocket socket) {
        auto tracked = co_await m_connections.attach(socket.handle().fd);
        if (!tracked) {
            HTTP_LOG_WARN("[h2c] [connection-track-fail]", "error={}", tracked.error().message());
            auto close_result = co_await socket.close();
            if (!close_result && close_result.error().code() != kClosed) {
                HTTP_LOG_WARN("[socket] [close-fail]", "context=h2c-track-fail error={}", close_result.error().message());
            }
            co_return;
        }
        auto connection_scope = std::move(*tracked);
        Http2ConnImpl<AsyncTcpSocket> conn(std::move(socket));

        // 配置本地设置
        auto local_settings = Http2Conn::make_settings_frame_from_config(m_config);
        if (conn.apply_local_settings(local_settings) != Http2ErrorCode::kNoError) {
            if (const auto closed = co_await close_conn_with_scope(conn, connection_scope); !closed) {
                HTTP_LOG_WARN("[h2c] [close-task-fail]", "error={}", closed.error().message());
            }
            co_return;
        }
        conn.runtime_config().from(m_config);
        conn.runtime_config().stream_frame_queue_enabled = !m_router_mode;

        DetectedProtocol protocol = DetectedProtocol::Unknown;
        galay::http::HttpRequestHeader upgrade_request;
        std::string upgrade_body;
        if (const auto detected = co_await detect_protocol(conn, protocol, upgrade_request, upgrade_body); !detected) {
            HTTP_LOG_WARN("[h2c] [detect-task-fail]", "error={}", detected.error().message());
        }

        switch (protocol) {
        case DetectedProtocol::H2cPriorKnowledge:
        case DetectedProtocol::H2cUpgrade: {
            if (protocol == DetectedProtocol::H2cUpgrade) {
                auto upgrade_stream = conn.create_stream(1);
                if (!upgrade_stream) {
                    HTTP_LOG_ERROR("[h2c] [upgrade-stream-fail]", "stream_id=1");
                    if (const auto closed = co_await close_conn_with_scope(conn, connection_scope); !closed) {
                        HTTP_LOG_WARN("[h2c] [close-task-fail]", "error={}", closed.error().message());
                    }
                    co_return;
                }
                conn.set_last_peer_stream_id(1);
                upgrade_stream->on_headers_received(upgrade_body.empty());
                upgrade_stream->set_end_headers_received();

                std::vector<Http2HeaderField> h2_headers;
                h2_headers.emplace_back(
                    ":method",
                    galay::http::http_method_to_string(upgrade_request.method()));
                h2_headers.emplace_back(":scheme", "http");
                const auto& hp = upgrade_request.header_pairs();
                std::string host_val = hp.get_value("Host");
                if (!host_val.empty()) {
                    h2_headers.emplace_back(":authority", std::move(host_val));
                }
                const std::string& raw_target = upgrade_request.raw_target();
                h2_headers.emplace_back(
                    ":path",
                    raw_target.empty()
                        ? (upgrade_request.uri().empty() ? std::string("/") : upgrade_request.uri())
                        : raw_target);
                hp.for_each_header([&](std::string_view key, std::string_view val) {
                    std::string lower(key);
                    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
                        return static_cast<char>(std::tolower(c));
                    });
                    if (lower == "host" || lower == "connection" || lower == "upgrade" ||
                        lower == "http2-settings" || lower == "keep-alive" ||
                        lower == "proxy-connection" || lower == "transfer-encoding") {
                        return;
                    }
                    h2_headers.emplace_back(std::move(lower), std::string(val));
                });
                upgrade_stream->set_decoded_headers(std::move(h2_headers));
                upgrade_stream->consume_decoded_headers_as_request();
                if (!upgrade_body.empty()) {
                    upgrade_stream->on_data_received(true);
                    upgrade_stream->append_request_data(std::move(upgrade_body));
                }
                upgrade_stream->mark_request_completed();
                conn.init_stream_manager();
                if (auto* mgr = conn.stream_manager()) {
                    mgr->set_initial_upgrade_stream(std::move(upgrade_stream));
                }
            }
            if (const auto ran = co_await run_http2_stream_manager(conn, connection_scope); !ran) {
                HTTP_LOG_WARN("[h2c] [mgr-task-fail]", "error={}", ran.error().message());
            }
            break;
        }
        case DetectedProtocol::Http1:
            if (const auto fb = co_await handle_http1_fallback(std::move(conn), std::move(upgrade_request), connection_scope); !fb) {
                HTTP_LOG_WARN("[h2c] [fallback-task-fail]", "error={}", fb.error().message());
            }
            break;
        default:
            HTTP_LOG_ERROR("[protocol] [detect-fail]", "h2c unknown");
            if (const auto closed = co_await close_conn_with_scope(conn, connection_scope); !closed) {
                HTTP_LOG_WARN("[h2c] [close-task-fail]", "error={}", closed.error().message());
            }
            break;
        }

        co_return;
    }

    static Task<void> send_raw_error_response(Http2ConnImpl<AsyncTcpSocket>& conn,
                                              const char* resp,
                                              size_t len) {
        size_t sent_err = 0;
        while (sent_err < len) {
            auto send_res = co_await conn.socket().send(resp + sent_err, len - sent_err);
            if (!send_res || send_res.value() == 0) {
                break;
            }
            sent_err += send_res.value();
        }
    }

    Task<void> read_at_least(Http2ConnImpl<AsyncTcpSocket>& conn, size_t n) {
        auto& rb = conn.ring_buffer();
        while (rb.readable() < n) {
            auto write_iovecs = borrow_write_iovecs(rb);
            auto result = co_await conn.socket().readv(write_iovecs.storage(), write_iovecs.size());
            if (!result || result.value() == 0) {
                co_return;
            }
            rb.produce(result.value());
        }
        co_return;
    }

    /**
     * @brief 检测协议类型并完成初始握手
     */
    Task<void> detect_protocol(Http2ConnImpl<AsyncTcpSocket>& conn,
                              DetectedProtocol& protocol,
                              galay::http::HttpRequestHeader& upgrade_request,
                              std::string& upgrade_body) {
        protocol = DetectedProtocol::Unknown;
        upgrade_body.clear();
        auto& rb = conn.ring_buffer();

        char peek_buf[kHttp2ConnectionPrefaceLength]{};
        bool preface_possible = true;
        while (rb.readable() < kHttp2ConnectionPrefaceLength) {
            const size_t avail = rb.readable();
            if (avail > 0) {
                peek_ring_buffer(rb, peek_buf, avail);
                if (std::memcmp(peek_buf, kHttp2ConnectionPreface.data(), avail) != 0) {
                    preface_possible = false;
                    break;
                }
            }
            auto write_iovecs = borrow_write_iovecs(rb);
            auto result = co_await conn.socket().readv(write_iovecs.storage(), write_iovecs.size());
            if (!result || result.value() == 0) {
                co_return;
            }
            rb.produce(result.value());
        }

        if (rb.readable() == 0) {
            co_return;
        }

        if (!preface_possible) {
            // 若首包分段不足以判断 HTTP/1.1 方法（如仅到达 "GE"），仅在首字节符合方法特征时补读，
            // 避免非 HTTP 畸形短包无超时挂起。
            while (rb.readable() < 8) {
                const size_t avail = rb.readable();
                peek_ring_buffer(rb, peek_buf, avail);
                if (!looks_like_http_method(peek_buf)) {
                    break;
                }
                bool has_delim = false;
                for (size_t i = 0; i < avail; ++i) {
                    if (peek_buf[i] == ' ' || peek_buf[i] == '\r' || peek_buf[i] == '\n') {
                        has_delim = true;
                        break;
                    }
                }
                if (has_delim) {
                    break;
                }
                auto write_iovecs = borrow_write_iovecs(rb);
                auto result = co_await conn.socket().readv(write_iovecs.storage(), write_iovecs.size());
                if (!result || result.value() == 0) {
                    co_return;
                }
                rb.produce(result.value());
            }
        }

        const size_t peek_len = std::min<size_t>(rb.readable(), kHttp2ConnectionPrefaceLength);
        peek_ring_buffer(rb, peek_buf, peek_len);

        // ===== Prior Knowledge =====
        if (preface_possible &&
            peek_len == kHttp2ConnectionPrefaceLength &&
            std::memcmp(peek_buf, kHttp2ConnectionPreface.data(), kHttp2ConnectionPrefaceLength) == 0) {
            HTTP_LOG_DEBUG("[h2] [prior-knowledge]", "detected");
            rb.consume(kHttp2ConnectionPrefaceLength);

            auto settings_result = co_await conn.send_settings();
            if (!settings_result) {
                co_return;
            }

            protocol = DetectedProtocol::H2cPriorKnowledge;
            co_return;
        }

        // ===== HTTP/1.1 (Upgrade or fallback) =====
        if (looks_like_http_method(peek_buf)) {
            HTTP_LOG_DEBUG("[h1] [detect]", "h2c fallback or upgrade");

            std::string header_data = drain_ring_buffer(rb);
            while (header_data.find("\r\n\r\n") == std::string::npos && header_data.size() < 8192) {
                auto write_iovecs = borrow_write_iovecs(rb);
                auto result = co_await conn.socket().readv(write_iovecs.storage(), write_iovecs.size());
                if (!result || result.value() == 0) {
                    co_return;
                }
                rb.produce(result.value());
                header_data.append(drain_ring_buffer(rb));
            }

            size_t header_end = header_data.find("\r\n\r\n");
            if (header_end == std::string::npos) {
                HTTP_LOG_ERROR("[header] [invalid]", "too large");
                co_return;
            }

            static constexpr char kBadRequestResp[] =
                "HTTP/1.1 400 Bad Request\r\n"
                "Content-Length: 0\r\n"
                "Connection: close\r\n"
                "\r\n";

            auto parse_result = upgrade_request.from_string(
                std::string_view(header_data.data(), header_end + 4));
            if (parse_result.first != galay::http::kNoError || parse_result.second <= 0) {
                HTTP_LOG_ERROR("[header] [parse-fail]",
                               "code={}",
                               static_cast<int>(parse_result.first));
                if (const auto err_sent = co_await send_raw_error_response(conn, kBadRequestResp, sizeof(kBadRequestResp) - 1); !err_sent) {
                    HTTP_LOG_DEBUG("[header] [send-400-fail]", "error={}", err_sent.error().message());
                }
                co_return;
            }

            auto& headers = upgrade_request.header_pairs();
            const bool has_transfer_encoding =
                headers.has_key("Transfer-Encoding") || upgrade_request.is_chunked();
            if ((has_transfer_encoding && headers.has_key("Content-Length")) ||
                headers.get_values("Content-Length").size() > 1) {
                HTTP_LOG_ERROR("[header] [smuggling-reject]", "conflicting TE/Content-Length");
                if (const auto err_sent = co_await send_raw_error_response(conn, kBadRequestResp, sizeof(kBadRequestResp) - 1); !err_sent) {
                    HTTP_LOG_DEBUG("[header] [send-400-fail]", "error={}", err_sent.error().message());
                }
                co_return;
            }

            std::string upgrade_value = headers.get_value("Upgrade");
            std::transform(upgrade_value.begin(), upgrade_value.end(), upgrade_value.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });

            bool has_upgrade = (upgrade_value == "h2c");
            bool has_http2_settings = headers.has_key("HTTP2-Settings");

            if (has_upgrade && has_http2_settings && !has_transfer_encoding) {
                HTTP_LOG_DEBUG("[h1] [upgrade] [h2c]", "detected");

                const auto settings_values = headers.get_values("HTTP2-Settings");
                if (settings_values.size() != 1) {
                    HTTP_LOG_ERROR("[upgrade] [invalid-settings-count]",
                                   "count={}",
                                   settings_values.size());
                    co_return;
                }
                auto decoded = Http2Conn::decode_h2c_upgrade_settings_header(settings_values.front());
                if (!decoded.has_value() ||
                    conn.apply_peer_settings(*decoded) != Http2ErrorCode::kNoError) {
                    HTTP_LOG_ERROR("[upgrade] [invalid-settings]", "h2c");
                    co_return;
                }

                size_t upgrade_content_len = 0;
                const std::string cl_val = headers.get_value("Content-Length");
                if (!cl_val.empty()) {
                    const auto parsed_cl = detail::parse_strict_http2_content_length(cl_val);
                    if (!parsed_cl.has_value()) {
                        if (const auto err_sent = co_await send_raw_error_response(conn, kBadRequestResp, sizeof(kBadRequestResp) - 1); !err_sent) {
                            HTTP_LOG_DEBUG("[header] [send-400-fail]", "error={}", err_sent.error().message());
                        }
                        co_return;
                    }
                    upgrade_content_len = *parsed_cl;
                }
                static constexpr size_t kMaxH2cUpgradeBodySize = 1024 * 1024;
                const size_t max_upgrade_body = m_config.max_body_size == 0
                    ? kMaxH2cUpgradeBodySize
                    : std::min<size_t>(kMaxH2cUpgradeBodySize, m_config.max_body_size);
                if (upgrade_content_len > max_upgrade_body) {
                    static constexpr char kTooLargeResp[] =
                        "HTTP/1.1 413 Payload Too Large\r\n"
                        "Content-Length: 0\r\n"
                        "Connection: close\r\n"
                        "\r\n";
                    if (const auto err_sent = co_await send_raw_error_response(conn, kTooLargeResp, sizeof(kTooLargeResp) - 1); !err_sent) {
                        HTTP_LOG_DEBUG("[upgrade] [send-413-fail]", "error={}", err_sent.error().message());
                    }
                    co_return;
                }

                const size_t body_start = header_end + 4;
                while (header_data.size() - body_start < upgrade_content_len) {
                    auto write_iovecs = borrow_write_iovecs(rb);
                    auto result = co_await conn.socket().readv(
                        write_iovecs.storage(), write_iovecs.size());
                    if (!result || result.value() == 0) {
                        co_return;
                    }
                    rb.produce(result.value());
                    header_data.append(drain_ring_buffer(rb));
                }
                if (upgrade_content_len > 0) {
                    upgrade_body.assign(header_data.data() + body_start, upgrade_content_len);
                }

                static constexpr char kUpgradeResp[] =
                    "HTTP/1.1 101 Switching Protocols\r\n"
                    "Connection: Upgrade\r\n"
                    "Upgrade: h2c\r\n"
                    "\r\n";
                static constexpr size_t kUpgradeRespLen = sizeof(kUpgradeResp) - 1;

                size_t sent = 0;
                while (sent < kUpgradeRespLen) {
                    auto send_result = co_await conn.socket().send(
                        kUpgradeResp + sent, kUpgradeRespLen - sent);
                    if (!send_result || send_result.value() == 0) {
                        HTTP_LOG_ERROR("[upgrade] [send-fail]", "h2c");
                        co_return;
                    }
                    sent += send_result.value();
                }
                HTTP_LOG_DEBUG("[upgrade] [101-sent]", "h2c");

                // HTTP 请求与可选 body 后面可能已带部分 Connection Preface，写入 RingBuffer
                const size_t preface_start = body_start + upgrade_content_len;
                if (header_data.size() > preface_start) {
                    const size_t remaining = header_data.size() - preface_start;
                    if (rb.writable() < remaining) {
                        if (rb.readable() > std::numeric_limits<size_t>::max() - remaining) {
                            HTTP_LOG_ERROR("[upgrade] [buffer-full]", "h2c preface");
                            co_return;
                        }
                        const size_t target_cap = detail::compute_ring_buffer_growth_capacity(
                            rb.capacity(), rb.readable() + remaining);
                        detail::grow_ring_buffer_preserving_unread(rb, target_cap);
                    }
                    const size_t written = rb.try_write_batch(
                        header_data.data() + preface_start, remaining);
                    if (written != remaining) {
                        HTTP_LOG_ERROR("[upgrade] [buffer-full]", "h2c preface");
                        co_return;
                    }
                }

                if (const auto pre_read = co_await read_at_least(conn, kHttp2ConnectionPrefaceLength); !pre_read) {
                    HTTP_LOG_DEBUG("[preface] [read-task-fail]", "error={}", pre_read.error().message());
                }
                if (rb.readable() < kHttp2ConnectionPrefaceLength) {
                    HTTP_LOG_ERROR("[preface] [recv-fail]", "h2c");
                    co_return;
                }

                peek_ring_buffer(rb, peek_buf, kHttp2ConnectionPrefaceLength);
                if (std::memcmp(peek_buf, kHttp2ConnectionPreface.data(), kHttp2ConnectionPrefaceLength) != 0) {
                    HTTP_LOG_ERROR("[preface] [invalid]", "after upgrade");
                    co_return;
                }
                HTTP_LOG_DEBUG("[preface] [ok]", "h2c");

                rb.consume(kHttp2ConnectionPrefaceLength);

                auto settings_result = co_await conn.send_settings();
                if (!settings_result) {
                    co_return;
                }

                protocol = DetectedProtocol::H2cUpgrade;
                co_return;
            }

            // 回退到 HTTP/1.1 链路时，无论默认还是自定义 m_http1_fallback，
            // 均把完整首个请求头和可能连带读出的 body 回灌到 RingBuffer。
            if (!header_data.empty()) {
                const size_t needed = header_data.size();
                if (rb.writable() < needed) {
                    if (rb.readable() > std::numeric_limits<size_t>::max() - needed) {
                        HTTP_LOG_ERROR("[protocol] [buffer-full]", "http1 fallback");
                        co_return;
                    }
                    const size_t target_cap = detail::compute_ring_buffer_growth_capacity(
                        rb.capacity(), rb.readable() + needed);
                    detail::grow_ring_buffer_preserving_unread(rb, target_cap);
                }
                const size_t written =
                    rb.try_write_batch(header_data.data(), needed);
                if (written != needed) {
                    HTTP_LOG_ERROR("[protocol] [buffer-full]", "http1 fallback");
                    co_return;
                }
            }
            protocol = DetectedProtocol::Http1;
            co_return;
        }

        HTTP_LOG_WARN("[protocol] [unknown]", "h2c");
        co_return;
    }

    Task<void> handle_http1_fallback(Http2ConnImpl<AsyncTcpSocket>&& h2_conn,
                                   galay::http::HttpRequestHeader first_request_header,
                                   galay::http::server_detail::ServerConnections::Scope& connection_scope) {
        galay::http::HttpConnImpl<AsyncTcpSocket> conn(
            std::move(h2_conn.socket()), std::move(h2_conn.ring_buffer()));

        if (m_http1_fallback) {
            // Custom fallback owns connection lifetime, including protocol upgrades.
            connection_scope.finish();
            if (const auto fb = co_await m_http1_fallback(std::move(conn), std::move(first_request_header)); !fb) {
                HTTP_LOG_WARN("[h2c] [custom-fallback-fail]", "error={}", fb.error().message());
            }
            co_return;
        }

        // 默认行为：进入 HTTP/1.1 处理链路，而不是直接返回 505。
        if (const auto fb = co_await run_default_http1_fallback_loop("[h2c] [h1-fallback]", std::move(conn), connection_scope); !fb) {
            HTTP_LOG_WARN("[h2c] [default-fallback-fail]", "error={}", fb.error().message());
        }
        co_return;
    }

    Http1FallbackHandler m_http1_fallback;
};

template<bool EnableDocs>
inline api::ApiResult<std::unique_ptr<H2cServer>> H2cServerBuilder<EnableDocs>::build() {
    try {
        return this->template build_native<H2cServer>(this->build_config(), false);
    } catch (...) {
        return std::unexpected(api::ApiError{api::ApiErrorCode::kServerError, "server build failed", 500});
    }
}

#ifdef GALAY_SSL_FEATURE_ENABLED
/**
 * @brief h2 服务器配置（HTTP/2 over TLS）
 */
struct H2ServerConfig : Http2ServerConfigBase
{
    H2ServerConfig() {
        this->port = 9443;
    }

    // SSL 配置
    std::string cert_path;
    std::string key_path;
    std::string ca_path;
    bool verify_peer = false;
    int verify_depth = 4;
};

class H2Server;

/**
 * @brief TLS 上的原生 HTTP/2 server builder。
 * @tparam EnableDocs 是否在 build() 时生成并安装 OpenAPI 文档与 Swagger UI；类型化路由在两种模式下均可用。
 */
template<bool EnableDocs = false>
class H2ServerBuilder
    : public Http2ServerBuilderBase<H2ServerBuilder<EnableDocs>, H2ServerConfig, EnableDocs> {
    using Base = Http2ServerBuilderBase<H2ServerBuilder<EnableDocs>, H2ServerConfig, EnableDocs>;
public:
    H2ServerBuilder() = default;
    explicit H2ServerBuilder(H2ServerConfig config) : Base(std::move(config)) {}
    H2ServerBuilder& cert_path(std::string v)          { this->m_config.cert_path = std::move(v); return *this; }
    H2ServerBuilder& key_path(std::string v)           { this->m_config.key_path = std::move(v); return *this; }
    H2ServerBuilder& ca_path(std::string v)            { this->m_config.ca_path = std::move(v); return *this; }
    H2ServerBuilder& verify_peer(bool v)               { this->m_config.verify_peer = v; return *this; }
    H2ServerBuilder& verify_depth(int v)               { this->m_config.verify_depth = v; return *this; }
    api::ApiResult<std::unique_ptr<H2Server>> build();
};

/**
 * @brief h2 服务器 (HTTP/2 over TLS)
 */
class H2Server : public Http2ServerBase<H2Server, galay::ssl::SslSocket, H2ServerConfig>
{
    using Base = Http2ServerBase<H2Server, galay::ssl::SslSocket, H2ServerConfig>;
    friend Base;

public:
    static constexpr const char* kLogTag = "[h2]";

    explicit H2Server(const H2ServerConfig& config = H2ServerConfig())
        : Base(config)
        , m_ssl_ctx(galay::ssl::SslMethod::TLS_Server)
    {
    }

    H2Server(const H2ServerConfig& config, galay::http::HttpRouter&& router)
        : Base(config, std::move(router))
        , m_ssl_ctx(galay::ssl::SslMethod::TLS_Server)
    {
    }

    ~H2Server() {
        // 先于 m_ssl_ctx 析构停止运行中的协程和连接
        stop();
    }

    H2Server(const H2Server&) = delete;
    H2Server& operator=(const H2Server&) = delete;

    void set_http1_fallback(
        std::function<Task<void>(galay::http::HttpConnImpl<galay::ssl::SslSocket>)> handler) {
        m_http1_fallback = std::move(handler);
    }

private:
    bool prepare_transport() {
        return init_ssl_context();
    }

    galay::ssl::SslSocket make_client_socket(GHandle handle) {
        return galay::ssl::SslSocket(&m_ssl_ctx, handle);
    }

    bool init_ssl_context() {
        if (!m_ssl_ctx.is_valid()) {
            m_start_error = "TLS context: " + m_ssl_ctx.error().message();
            return false;
        }

        if (m_config.cert_path.empty() || m_config.key_path.empty()) {
            m_start_error = "TLS requires both cert_path and key_path";
            return false;
        }

        auto cert_result = m_ssl_ctx.load_certificate(m_config.cert_path);
        if (!cert_result) {
            m_start_error = "TLS certificate " + m_config.cert_path + ": " + cert_result.error().message();
            return false;
        }

        auto key_result = m_ssl_ctx.load_private_key(m_config.key_path);
        if (!key_result) {
            m_start_error = "TLS private key " + m_config.key_path + ": " + key_result.error().message();
            return false;
        }

        if (!m_config.ca_path.empty()) {
            auto ca_result = m_ssl_ctx.load_ca_certificate(m_config.ca_path);
            if (!ca_result) {
                m_start_error = "TLS CA " + m_config.ca_path + ": " + ca_result.error().message();
                return false;
            }
        }

        if (m_config.verify_peer) {
            m_ssl_ctx.set_verify_mode(galay::ssl::SslVerifyMode::Peer);
            m_ssl_ctx.set_verify_depth(m_config.verify_depth);
        } else {
            m_ssl_ctx.set_verify_mode(galay::ssl::SslVerifyMode::None);
        }

        auto alpn_result = m_ssl_ctx.set_alpn_protocols({"h2", "http/1.1"});
        if (!alpn_result) {
            m_start_error = "TLS ALPN: " + alpn_result.error().message();
            return false;
        }
        auto alpn_select_result = m_ssl_ctx.set_alpn_select_protocols({"h2", "http/1.1"});
        if (!alpn_select_result) {
            m_start_error = "TLS ALPN selection: " + alpn_select_result.error().message();
            return false;
        }

        return true;
    }

    Task<void> read_connection_preface(galay::ssl::SslSocket& socket,
                                     std::array<char, kHttp2ConnectionPrefaceLength>& preface,
                                     bool& ok) {
        ok = false;
        size_t received = 0;
        while (received < preface.size()) {
            auto recv_result = co_await socket.recv(preface.data() + received, preface.size() - received);
            if (!recv_result || recv_result.value() == 0) {
                co_return;
            }
            received += recv_result.value();
        }
        ok = true;
        co_return;
    }

    Task<void> handle_connection(galay::ssl::SslSocket socket) {
        auto tracked = co_await m_connections.attach(socket.handle().fd);
        if (!tracked) {
            HTTP_LOG_WARN("[h2] [connection-track-fail]", "error={}", tracked.error().message());
            auto close_result = co_await socket.close();
            if (!close_result && close_result.error().code() != kClosed) {
                HTTP_LOG_WARN("[socket] [close-fail]", "context=h2-track-fail error={}", close_result.error().message());
            }
            co_return;
        }
        auto connection_scope = std::move(*tracked);
        auto handshake_result = co_await socket.handshake();
        if (!handshake_result) {
            connection_scope.release_handle();
            auto close_result = co_await socket.close();
            if (!close_result) {
                HTTP_LOG_WARN("[ssl] [close-fail]",
                              "error={}",
                              close_result.error().message());
            }
            co_return;
        }

        std::string alpn = socket.get_alpn_protocol();
        if (alpn != "h2") {
            if (const auto fb = co_await handle_http1_fallback(std::move(socket), connection_scope); !fb) {
                HTTP_LOG_WARN("[h2] [fallback-task-fail]", "error={}", fb.error().message());
            }
            co_return;
        }

        std::array<char, kHttp2ConnectionPrefaceLength> preface{};
        bool preface_ok = false;
        if (const auto pre = co_await read_connection_preface(socket, preface, preface_ok); !pre) {
            HTTP_LOG_WARN("[h2] [preface-task-fail]", "error={}", pre.error().message());
        }
        if (!preface_ok ||
            std::memcmp(preface.data(), kHttp2ConnectionPreface.data(), kHttp2ConnectionPrefaceLength) != 0) {
            connection_scope.release_handle();
            auto close_result = co_await socket.close();
            if (!close_result) {
                HTTP_LOG_WARN("[ssl] [close-fail]",
                              "error={}",
                              close_result.error().message());
            }
            co_return;
        }

        Http2ConnImpl<galay::ssl::SslSocket> conn(std::move(socket));
        auto local_settings =
            Http2ConnImpl<galay::ssl::SslSocket>::make_settings_frame_from_config(m_config);
        if (conn.apply_local_settings(local_settings) != Http2ErrorCode::kNoError) {
            if (const auto closed = co_await close_conn_with_scope(conn, connection_scope); !closed) {
                HTTP_LOG_WARN("[h2] [close-task-fail]", "error={}", closed.error().message());
            }
            co_return;
        }
        conn.runtime_config().from(m_config);
        conn.runtime_config().stream_frame_queue_enabled = !m_router_mode;

        auto settings_result = co_await conn.send_settings();
        if (!settings_result) {
            if (const auto closed = co_await close_conn_with_scope(conn, connection_scope); !closed) {
                HTTP_LOG_WARN("[h2] [close-task-fail]", "error={}", closed.error().message());
            }
            co_return;
        }

        if (const auto ran = co_await run_http2_stream_manager(conn, connection_scope); !ran) {
            HTTP_LOG_WARN("[h2] [mgr-task-fail]", "error={}", ran.error().message());
        }
        co_return;
    }

    Task<void> handle_http1_fallback(galay::ssl::SslSocket socket,
                                   galay::http::server_detail::ServerConnections::Scope& connection_scope) {
        galay::http::HttpConnImpl<galay::ssl::SslSocket> conn(std::move(socket));
        if (m_http1_fallback) {
            connection_scope.finish();
            if (const auto fb = co_await m_http1_fallback(std::move(conn)); !fb) {
                HTTP_LOG_WARN("[h2] [custom-fallback-fail]", "error={}", fb.error().message());
            }
            co_return;
        }
        if (const auto fb = co_await run_default_http1_fallback_loop("[h2] [h1-fallback]", std::move(conn), connection_scope); !fb) {
            HTTP_LOG_WARN("[h2] [default-fallback-fail]", "error={}", fb.error().message());
        }
        co_return;
    }

    std::function<Task<void>(galay::http::HttpConnImpl<galay::ssl::SslSocket>)> m_http1_fallback;
    galay::ssl::SslContext m_ssl_ctx;
};

template<bool EnableDocs>
inline api::ApiResult<std::unique_ptr<H2Server>> H2ServerBuilder<EnableDocs>::build() {
    try {
        return this->template build_native<H2Server>(this->build_config(), false);
    } catch (...) {
        return std::unexpected(api::ApiError{api::ApiErrorCode::kServerError, "server build failed", 500});
    }
}
#endif

} // namespace galay::http2

#endif // GALAY_HTTP2_SERVER_H
