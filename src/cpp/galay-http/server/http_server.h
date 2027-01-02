/**
 * @file http_server.h
 * @brief HTTP/HTTPS 服务器，支持自定义连接处理器和路由模式
 * @author galay-http
 * @version 1.0.0
 *
 * @details 提供 HttpServerImpl 模板类，支持两种运行模式：
 *          1. 自定义连接处理器模式：用户完全控制连接处理逻辑
 *          2. 路由模式：框架驱动请求读取、Keep-Alive 循环与路由分发
 *          内部使用 Runtime 管理多线程 IO 调度，支持 SO_REUSEPORT 多线程 accept。
 */

#ifndef GALAY_HTTP_SERVER_H
#define GALAY_HTTP_SERVER_H

#include "../kernel/http_conn.h"
#include "http_router.h"
#include "server_routes.h"
#include "http_policy.h"
#include "server_listener.h"
#include "../common/http_log.h"
#include "../protoc/http_fast.h"
#include "../builder/http_builder.h"
#include "../utils/http_helper.h"
#include "../plugin/common/defn.h"
#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-kernel/core/runtime.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <expected>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#include <vector>
#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif

#ifdef GALAY_SSL_FEATURE_ENABLED
#include "../../galay-ssl/async/ssl_socket.h"
#include "../../galay-ssl/ssl/ssl_context.h"
#endif

namespace galay::http
{

using namespace galay::async;
using namespace galay::kernel;

// 前向声明
template<typename SocketType>
class HttpServerImpl;

/**
 * @brief HTTP连接处理器类型
 */
template<typename SocketType>
using HttpConnHandlerImpl = std::function<Task<void>(HttpConnImpl<SocketType>)>;

namespace server_detail {

struct ConnectionBuffers {
    static constexpr size_t kInitialReadCapacity = 8192;
    static constexpr size_t kMaxRetainedReadCapacity = 16384;
    static constexpr size_t kInitialWriteCapacity = 4096;
    static constexpr size_t kMaxRetainedWriteCapacity = 16384;

    std::vector<char> read_buf;
    std::string write_buf;
    std::string uri_decode_scratch;
    std::string chunk_body_scratch;

    ConnectionBuffers() {
        read_buf.resize(kInitialReadCapacity);
        write_buf.reserve(kInitialWriteCapacity);
    }

    void reset_for_pool() noexcept {
        try {
            if (read_buf.size() != kInitialReadCapacity) {
                if (read_buf.capacity() > kMaxRetainedReadCapacity) {
                    std::vector<char>(kInitialReadCapacity).swap(read_buf);
                } else {
                    read_buf.resize(kInitialReadCapacity);
                }
            }
            write_buf.clear();
            if (write_buf.capacity() > kMaxRetainedWriteCapacity) {
                std::string().swap(write_buf);
                write_buf.reserve(kInitialWriteCapacity);
            }
            uri_decode_scratch.clear();
            if (uri_decode_scratch.capacity() > 4096) {
                std::string().swap(uri_decode_scratch);
            }
            chunk_body_scratch.clear();
            if (chunk_body_scratch.capacity() > 8192) {
                std::string().swap(chunk_body_scratch);
            }
        } catch (...) {
            read_buf.clear();
            write_buf.clear();
            uri_decode_scratch.clear();
            chunk_body_scratch.clear();
        }
    }
};

class PooledConnectionBuffers {
public:
    static constexpr size_t kMaxPoolSize = 128;

    PooledConnectionBuffers() {
        auto& pool = thread_pool();
        if (!pool.empty()) {
            m_buffers = std::move(pool.back());
            pool.pop_back();
        } else {
            m_buffers = std::make_unique<ConnectionBuffers>();
        }
    }

    ~PooledConnectionBuffers() {
        if (!m_buffers) {
            return;
        }
        m_buffers->reset_for_pool();
        if (m_buffers->read_buf.size() != ConnectionBuffers::kInitialReadCapacity) {
            return;
        }
        try {
            auto& pool = thread_pool();
            if (pool.size() < kMaxPoolSize) {
                pool.push_back(std::move(m_buffers));
            }
        } catch (...) {
        }
    }

    PooledConnectionBuffers(const PooledConnectionBuffers&) = delete;
    PooledConnectionBuffers& operator=(const PooledConnectionBuffers&) = delete;
    PooledConnectionBuffers(PooledConnectionBuffers&&) noexcept = default;
    PooledConnectionBuffers& operator=(PooledConnectionBuffers&&) noexcept = default;

    ConnectionBuffers& get() noexcept { return *m_buffers; }

private:
    static std::vector<std::unique_ptr<ConnectionBuffers>>& thread_pool() noexcept {
        thread_local std::vector<std::unique_ptr<ConnectionBuffers>> pool;
        return pool;
    }

    std::unique_ptr<ConnectionBuffers> m_buffers;
};

} // namespace server_detail

/**
 * @brief HTTP服务器配置
 * @details
 * - `host` / `port` / `backlog` 控制监听 socket
 * - `tcp_no_delay` 控制 accept 后的连接 socket 是否启用 TCP_NODELAY
 * - `io_scheduler_count` 与 `parallel_scheduler_count` 交由 `RuntimeBuilder` 创建调度器
 * - `affinity` 只描述调度器绑核策略，不会改变业务 handler 的语义
 * - `policy` 保存 route-mode 后续生产级加固所需的默认策略
 */
struct HttpServerConfig
{
    std::string host = "0.0.0.0";              ///< 监听地址
    size_t io_scheduler_count = GALAY_RUNTIME_SCHEDULER_COUNT_AUTO; ///< IO 调度器数量
    size_t parallel_scheduler_count = 0; ///< 计算调度器数量（默认 0，按需开启）
    RuntimeAffinityConfig affinity;             ///< 调度器绑核策略
    HttpServerPolicy policy;                     ///< HTTP/1.1 route-mode 生产策略
    int backlog = 4096;                         ///< listen backlog 队列长度
    uint16_t port = 8080;                       ///< 监听端口
    bool tcp_no_delay = true;                   ///< 是否为已接受连接启用 TCP_NODELAY
};

/**
 * @brief HTTP 服务器 builder
 * @details builder 不持有线程或监听 socket；真正的 runtime 和监听资源在 `build()` 后的服务器实例中创建。
 * @tparam EnableDocs 是否在 build() 时生成并安装 OpenAPI 文档与 Swagger UI；类型化路由在两种模式下均可用。
 */
template<bool EnableDocs = false>
class HttpServerBuilder : public server_detail::ServerRoutes<EnableDocs> {
public:
    HttpServerBuilder() = default;
    explicit HttpServerBuilder(HttpServerConfig config) : m_config(std::move(config)) {}
    /**
     * @brief 设置监听地址
     * @param v 值
     * @return HttpServerBuilder& 引用
     */
    HttpServerBuilder& host(std::string v)              { m_config.host = std::move(v); return *this; }
    /**
     * @brief 设置监听端口
     * @param v 值
     * @return HttpServerBuilder& 引用
     */
    HttpServerBuilder& port(uint16_t v)                 { m_config.port = v; return *this; }
    /**
     * @brief 设置 listen backlog
     * @param v 值
     * @return HttpServerBuilder& 引用
     */
    HttpServerBuilder& backlog(int v)                   { m_config.backlog = v; return *this; }
    /**
     * @brief 设置已接受连接是否启用 TCP_NODELAY
     * @param v 值
     * @return HttpServerBuilder& 引用
     */
    HttpServerBuilder& tcp_no_delay(bool v)               { m_config.tcp_no_delay = v; return *this; }
    /**
     * @brief 设置 IO 调度器数量
     * @param v IO 调度器数量
     * @return 当前构建器引用，供链式调用
     */
    HttpServerBuilder& io_scheduler_count(size_t v)       { m_config.io_scheduler_count = v; return *this; }
    /**
     * @brief 设置计算调度器数量
     * @param v 计算调度器数量
     * @return 当前构建器引用，供链式调用
     */
    HttpServerBuilder& parallel_scheduler_count(size_t v)  { m_config.parallel_scheduler_count = v; return *this; }
    /**
     * @brief 设置 route-mode 生产策略
     * @param v 值
     * @return HttpServerBuilder& 引用
     */
    HttpServerBuilder& policy(HttpServerPolicy v)        { m_config.policy = std::move(v); return *this; }
    /**
     * @brief 设置顺序 CPU 亲和性
     * @param io_count IO 调度器绑定的 CPU 核心数
     * @param parallel_count 计算调度器绑定的 CPU 核心数
     * @return Builder 引用
     */
    HttpServerBuilder& sequential_affinity(size_t io_count, size_t parallel_count) {
        m_config.affinity.mode = RuntimeAffinityConfig::Mode::Sequential;
        m_config.affinity.seq_io_count = io_count;
        m_config.affinity.seq_parallel_count = parallel_count;
        return *this;
    }
    /**
     * @brief 设置自定义 CPU 亲和性
     * @param io_cpus IO 调度器绑定的 CPU 核心列表
     * @param parallel_cpus 计算调度器绑定的 CPU 核心列表
     * @return 成功返回 true，CPU 核心数与调度器数不匹配返回 false
     */
    bool custom_affinity(std::vector<uint32_t> io_cpus, std::vector<uint32_t> parallel_cpus) {
        if (io_cpus.size() != m_config.io_scheduler_count ||
            parallel_cpus.size() != m_config.parallel_scheduler_count) {
            return false;
        }
        m_config.affinity.mode = RuntimeAffinityConfig::Mode::Custom;
        m_config.affinity.custom_io_cpus = std::move(io_cpus);
        m_config.affinity.custom_parallel_cpus = std::move(parallel_cpus);
        return true;
    }
    api::ApiResult<std::unique_ptr<HttpServerImpl<AsyncTcpSocket>>> build();
    /**
     * @brief 导出配置
     * @return 当前构建器的配置快照
     */
    HttpServerConfig build_config() const                { return m_config; }
private:
    HttpServerConfig m_config;
};

/**
 * @brief HTTP服务器模板类
 * @details
 * 典型调用方式有两种：
 * - `start(ConnHandler)`：调用方完全接管单连接处理逻辑
 * - `start(HttpRouter&&)`：由框架驱动请求读取、Keep-Alive 循环与路由分发
 *
 * 生命周期与线程说明：
 * - 服务器独占持有内部 `Runtime`
 * - `start()` 成功后会启动 runtime，并在每个 IO 调度器上创建监听/accept 循环
 * - `stop()` 可重复调用；第一次调用会关闭 listener 并停止 runtime
 *
 * 处理器约束：
 * - 传入的 `ConnHandler` / 路由 handler 必须在协程结束前完成连接相关资源的合法使用
 * - 对 `start(HttpRouter&&)` 路径，框架会在循环结束后统一关闭 `HttpConn`
 */
template<typename SocketType>
class HttpServerImpl
{
public:

    using HttpConnHandler = HttpConnHandlerImpl<SocketType>;

    explicit HttpServerImpl(const HttpServerConfig& config = HttpServerConfig())
        : m_runtime(RuntimeBuilder().io_scheduler_count(config.io_scheduler_count)
                                   .parallel_scheduler_count(config.parallel_scheduler_count)
                                   .apply_affinity(config.affinity)
                                   .build())
        , m_config(config)
        , m_handler(nullptr)
        , m_running(false)
    {
    }

    virtual ~HttpServerImpl() {
        stop();
    }

    HttpServerImpl(const HttpServerImpl&) = delete;
    HttpServerImpl& operator=(const HttpServerImpl&) = delete;

    HttpServerImpl(const HttpServerConfig& config, HttpRouter&& router) : HttpServerImpl(config)
    {
        m_router = std::move(router);
    }

    /**
     * @brief 在启动前更新 HTTP 服务器运行策略
     * @param policy 新的运行策略
     * @return 无返回值
     */
    void set_policy(HttpServerPolicy policy)
    {
        if (!m_running.load(std::memory_order_acquire)) {
            m_config.policy = std::move(policy);
        }
    }

    api::ApiResult<void> start()
    {
        if (m_running.load()) return std::unexpected(api::ApiError{api::ApiErrorCode::kServerError,
            "server is already running", 409});
        if (m_start_attempted) return std::unexpected(api::ApiError{api::ApiErrorCode::kServerError,
            "server has already attempted to start", 409});
        if (!m_router) return std::unexpected(api::ApiError{api::ApiErrorCode::kInvalidBinding,
            "server has no registered routes", 500});
        m_start_attempted = true;
        auto router = std::move(*m_router);
        m_router.reset();
        start(std::move(router));
        if (!is_running()) {
            stop();
            return std::unexpected(api::ApiError{api::ApiErrorCode::kTransportError, m_start_error, 500});
        }
        return {};
    }

    /**
     * @brief 以自定义连接处理器启动服务器
     * @param handler 每个新连接都会被包装成 `Task<void>` 并交给该处理器
     * @return 无返回值
     * @note handler 必须可安全复制或移动到服务器内部，且不应捕获悬空引用
     */
    void start(HttpConnHandler handler) {
        if (m_running.load()) return;
        m_use_fast_route_loop = false;
        m_handler = std::move(handler);
        if (!start_internal()) HTTP_LOG_ERROR("[server] [start-fail]", "error={}", m_start_error);
    }

    /**
     * @brief 以路由模式启动服务器
     * @param router 将被移动到服务器内部保存的路由表
     * @return 无返回值
     * @details 框架会负责：
     * - 持续读取 HTTP 请求（支持 pipelining 批量解析与直写响应）
     * - 处理 Keep-Alive / Connection: close
     * - 进行路由匹配和缺省 404 响应
     * - 在循环结束后关闭连接
     *
     * 连接 handler 使用明文 HttpConn；request/fast handler 同时支持 HTTP 和 HTTPS，
     * 且 HTTP 与 HTTPS 共用零拷贝 `parse_http1_request_fast` 与连接级复用缓冲池。
     */
    void start(HttpRouter&& router) {
        if (m_running.load()) return;
        m_router = std::move(router);
        m_router->apply_server_policy_if_unset(m_config.policy);
        m_use_fast_route_loop = true;
        m_handler = [this](HttpConnImpl<SocketType> conn) -> Task<void> {
            return handle_route_connection(std::move(conn.m_socket), std::nullopt);
        };

        if (!start_internal()) HTTP_LOG_ERROR("[server] [start-fail]", "error={}", m_start_error);
    }

    /**
     * @brief 注册 accept 后、HTTP 连接包装前执行的插件
     * @param plugin 由 server 接管生命周期的插件实例
     * @return 注册成功返回 true；服务器已启动或 plugin 为空时返回 false
     * @details
     * - 必须在 `start(...)` 前调用，启动后不允许修改插件列表
     * - `start()` 在 runtime 启动后、accept loop 投递前按注册顺序调用
     * - `stop()` 在 runtime 停止前按注册反序调用
     * - `handle()` 返回 `false` 时停止后续插件，并跳过当前连接的业务处理
     */
    bool add_accept_plugin(std::unique_ptr<plugin::AcceptPlugin<SocketType>> plugin) {
        if (m_running.load() || !plugin) {
            return false;
        }

        m_accept_plugins.push_back(std::move(plugin));
        return true;
    }

    /**
     * @brief 停止服务器并关闭内部 runtime
     * @return 无返回值
     * @details 该函数幂等；当服务器未运行但已有插件启动时仍会尝试清理插件。
     */
    void stop() {
        if (!m_running.load()) {
            stop_started_plugins();
            m_listeners.clear();
            return;
        }

        m_running.store(false);

        server_detail::close_listeners(m_runtime, m_listeners);
        m_connections.stop(m_runtime);
        if (m_router) {
            m_router->close_proxy_pools(m_runtime);
        }
        m_runtime.stop();
        stop_started_plugins();
        m_listeners.clear();

    }

    /**
     * @brief 检查服务器是否正在运行
     * @return 运行中返回 true
     */
    bool is_running() const {
        return m_running.load();
    }

    const std::string& start_error() const noexcept { return m_start_error; }

    /**
     * @brief 获取内部 Runtime 引用
     * @return Runtime 引用
     */
    Runtime& get_runtime() {
        return m_runtime;
    }

protected:
    /**
     * @brief 将 server 拥有的 root task 绑定到当前 Runtime 后提交到指定调度器。
     * @param scheduler 执行异步操作的 IO 调度器
     * @param task 协程任务
     * @return 任务提交成功时返回 true，否则返回 false
     * @details `RuntimeHandle::current()` 依赖 TaskState 中的 runtime 指针；server
     *          自己使用裸 scheduler 投递时必须显式绑定，否则路由 handler 内无法
     *          安全使用 RuntimeHandle 派生 blocking task。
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

    enum class SyncFlushStatus : uint8_t {
        kDone,
        kNeedAsync,
        kFailed,
    };

    static SyncFlushStatus try_flush_write_buffer_sync(SocketType& socket,
                                                       std::string& write_buf,
                                                       size_t& sent_total) noexcept
    {
        sent_total = 0;
        const size_t total = write_buf.size();
        if (total == 0) {
            return SyncFlushStatus::kDone;
        }
        if constexpr (std::is_same_v<SocketType, AsyncTcpSocket>) {
            const int fd = socket.handle().fd;
            int send_flags = MSG_DONTWAIT;
#if defined(MSG_NOSIGNAL)
            send_flags |= MSG_NOSIGNAL;
#endif
            while (sent_total < total) {
                const ssize_t n = ::send(fd, write_buf.data() + sent_total, total - sent_total, send_flags);
                if (n > 0) {
                    sent_total += static_cast<size_t>(n);
                    continue;
                }
                if (n < 0 && errno == EINTR) {
                    continue;
                }
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    return SyncFlushStatus::kNeedAsync;
                }
                write_buf.clear();
                return SyncFlushStatus::kFailed;
            }
            write_buf.clear();
            return SyncFlushStatus::kDone;
        } else {
            return SyncFlushStatus::kNeedAsync;
        }
    }

    static Task<bool> flush_write_buffer_async_tail(SocketType& socket,
                                                    std::string& write_buf,
                                                    size_t sent_total,
                                                    const HttpTimeoutPolicy& timeouts)
    {
        const size_t total = write_buf.size();
        while (sent_total < total) {
            auto send_res = timeouts.response_write_timeout > std::chrono::milliseconds::zero()
                ? co_await socket.send(write_buf.data() + sent_total, total - sent_total)
                      .timeout(timeouts.response_write_timeout)
                : co_await socket.send(write_buf.data() + sent_total, total - sent_total);
            if (!send_res || send_res.value() == 0) {
                write_buf.clear();
                co_return false;
            }
            sent_total += send_res.value();
        }
        write_buf.clear();
        co_return true;
    }

    static Task<bool> flush_write_buffer(SocketType& socket, std::string& write_buf,
                                         const HttpTimeoutPolicy& timeouts)
    {
        size_t sent_total = 0;
        const SyncFlushStatus sync_status = try_flush_write_buffer_sync(socket, write_buf, sent_total);
        if (sync_status == SyncFlushStatus::kDone) {
            co_return true;
        }
        if (sync_status == SyncFlushStatus::kFailed) {
            co_return false;
        }
        const auto flushed = co_await flush_write_buffer_async_tail(socket, write_buf, sent_total, timeouts);
        co_return flushed && *flushed;
    }

    Task<void> handle_route_connection(
        SocketType socket,
        std::optional<size_t> lane_index,
        std::optional<server_detail::ServerConnections::Scope> existing_scope = std::nullopt)
        requires galay::async::HandleBackedAsyncByteStream<SocketType>
    {
        std::optional<server_detail::ServerConnections::Scope> connection_scope = std::move(existing_scope);
        if (!connection_scope.has_value()) {
            auto tracked = lane_index.has_value()
                ? m_connections.attach_sync(*lane_index, socket.handle().fd)
                : co_await m_connections.attach(socket.handle().fd);
            if (!tracked) {
                HTTP_LOG_WARN("[server] [connection-track-fail]", "error={}", tracked.error().message());
                auto close_result = co_await socket.close();
                if (!close_result && close_result.error().code() != kClosed) {
                    HTTP_LOG_WARN("[socket] [close-fail]",
                                  "context=connection-track-fail error={}",
                                  close_result.error().message());
                }
                co_return;
            }
            connection_scope.emplace(std::move(*tracked));
        }

        server_detail::PooledConnectionBuffers pooled;
        auto& buffers = pooled.get();
        auto& read_buf = buffers.read_buf;
        auto& write_buf = buffers.write_buf;
        auto& uri_decode_scratch = buffers.uri_decode_scratch;
        auto& chunk_body_scratch = buffers.chunk_body_scratch;

        const auto& limits = m_config.policy.request_limits;
        const auto& timeouts = m_config.policy.timeouts;
        const auto& ka_policy = m_config.policy.keep_alive;
        auto saturating_add = [](size_t a, size_t b) noexcept -> size_t {
            return a > std::numeric_limits<size_t>::max() - b
                ? std::numeric_limits<size_t>::max()
                : a + b;
        };
        const size_t max_read_buf_size =
            (limits.max_header_size == 0 || limits.max_body_size == 0)
                ? std::numeric_limits<size_t>::max()
                : std::max<size_t>(
                      server_detail::ConnectionBuffers::kInitialReadCapacity,
                      saturating_add(saturating_add(limits.max_header_size, limits.max_body_size), 4096));

        HttpRequestView req_view;
        HttpRequestParseCursor parse_cursor;
        RouteParamsView route_params_view;
        HttpRequest owned_request;

        size_t read_pos = 0;
        size_t read_len = 0;
        size_t handled_requests = 0;
        bool keep_alive = true;
        bool partial_header_complete = false;
        using SteadyClock = std::chrono::steady_clock;
        std::optional<SteadyClock::time_point> active_phase_deadline;
        bool deadline_is_body = false;
        static std::atomic<uint64_t> s_next_route_conn_id{1};
        const uint64_t conn_id = s_next_route_conn_id.fetch_add(1, std::memory_order_relaxed);

        while (keep_alive) {
            bool write_failed = false;

            // Inner pipelined batch loop: parse and dispatch every complete request currently buffered.
            while (keep_alive && read_pos < read_len) {
                bool header_done = false;
                auto [err, consumed] = parse_http1_request_fast(
                    read_buf.data() + read_pos,
                    read_len - read_pos,
                    limits,
                    req_view,
                    uri_decode_scratch,
                    chunk_body_scratch,
                    header_done,
                    &parse_cursor);

                if (err == kIncomplete) {
                    partial_header_complete = header_done;
                    break;
                }

                parse_cursor.reset();
                partial_header_complete = false;
                if (err != kNoError) {
                    HTTP_LOG_ERROR("[recv] [fail]", "code={}", static_cast<int>(err));
                    auto response = HttpHelper::default_http_response(HttpError(err).to_http_status_code());
                    append_http_response_to_buffer(write_buf, response, false, false);
                    keep_alive = false;
                    break;
                }

                read_pos += consumed;
                ++handled_requests;
                active_phase_deadline.reset();
                deadline_is_body = false;
                keep_alive = ka_policy.enabled && req_view.is_keep_alive() && !req_view.is_connection_close();
                if (ka_policy.max_requests_per_connection > 0 &&
                    handled_requests >= ka_policy.max_requests_per_connection) {
                    keep_alive = false;
                }

                const bool head = (req_view.method() == HttpMethod::HEAD);
                auto* entry = m_router->find_handler_view(req_view.method(), req_view.path(), route_params_view);

                // Path 1: Zero-coroutine synchronous fast handler (pipelining batch-friendly!)
                if (entry != nullptr && entry->fast_handler) {
                    req_view.mutable_route_params() = route_params_view;
                    HttpResponseWriter writer(write_buf, keep_alive, head);
                    entry->fast_handler(req_view, writer);
                    if (!writer.is_committed()) {
                        writer.finish();
                    }
                    if (writer.wants_close()) {
                        keep_alive = false;
                    }
                    continue;
                }

                // Path 2: Async request handler
                if (entry != nullptr && entry->request_handler) {
                    if (!write_buf.empty()) {
                        size_t sent_total = 0;
                        const auto sync_status = try_flush_write_buffer_sync(socket, write_buf, sent_total);
                        if (sync_status == SyncFlushStatus::kFailed) {
                            write_failed = true;
                            break;
                        }
                        if (sync_status == SyncFlushStatus::kNeedAsync) {
                            const auto flushed = co_await flush_write_buffer_async_tail(
                                socket, write_buf, sent_total, timeouts);
                            if (!flushed || !*flushed) {
                                write_failed = true;
                                break;
                            }
                        }
                    }
                    owned_request.populate_from_view(req_view, route_params_view);
                    auto handled = co_await entry->request_handler(std::move(owned_request));
                    if (!handled || !*handled) {
                        HTTP_LOG_ERROR("[route] [handler-fail]", "error={}",
                            handled ? handled->error().message() : std::string(handled.error().message()));
                        keep_alive = false;
                        break;
                    }
                    auto response = std::move(**handled);
                    if (response.header().is_connection_close()) {
                        keep_alive = false;
                    }
                    if constexpr (std::is_same_v<SocketType, AsyncTcpSocket>) {
                        static constexpr size_t kLargeResponseWritevThreshold = 16 * 1024;
                        if (!head && response.body_str().size() > kLargeResponseWritevThreshold) {
                            bool suppress_body = false;
                            append_http_response_headers_to_buffer(
                                write_buf, response, keep_alive, head, suppress_body);
                            const std::string& large_body = response.body_str();
                            if (!suppress_body && !large_body.empty()) {
                                std::array<iovec, 2> iovs{{
                                    {const_cast<char*>(write_buf.data()), write_buf.size()},
                                    {const_cast<char*>(large_body.data()), large_body.size()},
                                }};
                                IoVecCursor cursor;
                                cursor.reset(iovs, 2);
                                while (cursor.remaining_bytes() > 0) {
                                    std::span<const struct iovec> span_iov(cursor.data(), cursor.count());
                                    auto wres = timeouts.response_write_timeout > std::chrono::milliseconds::zero()
                                        ? co_await socket.writev(span_iov).timeout(timeouts.response_write_timeout)
                                        : co_await socket.writev(span_iov);
                                    if (!wres || wres.value() == 0) {
                                        write_buf.clear();
                                        write_failed = true;
                                        break;
                                    }
                                    (void)cursor.advance(wres.value());
                                }
                                write_buf.clear();
                                if (write_failed) {
                                    break;
                                }
                            }
                            continue;
                        }
                    }
                    append_http_response_to_buffer(write_buf, response, keep_alive, head);
                    continue;
                }

                // Path 3: Legacy HttpRouteHandler(HttpConn&, HttpRequest) or fallback proxy (plain TCP only)
                if constexpr (std::is_same_v<SocketType, AsyncTcpSocket>) {
                    const bool is_fallback_proxy =
                        (entry == nullptr && m_router->has_fallback_proxy());
                    const bool is_managed_conn =
                        is_fallback_proxy || (entry != nullptr && entry->managed_conn_handler);
                    HttpRouteHandler* conn_handler = (entry != nullptr && entry->handler)
                        ? &entry->handler
                        : (is_fallback_proxy ? m_router->fallback_proxy_handler() : nullptr);
                    if (conn_handler != nullptr) {
                        if (!write_buf.empty()) {
                            size_t sent_total = 0;
                            const auto sync_status = try_flush_write_buffer_sync(socket, write_buf, sent_total);
                            if (sync_status == SyncFlushStatus::kFailed) {
                                write_failed = true;
                                break;
                            }
                            if (sync_status == SyncFlushStatus::kNeedAsync) {
                                const auto flushed = co_await flush_write_buffer_async_tail(
                                    socket, write_buf, sent_total, timeouts);
                                if (!flushed || !*flushed) {
                                    write_failed = true;
                                    break;
                                }
                            }
                        }
                        if (connection_scope && !is_managed_conn) {
                            connection_scope->finish();
                            connection_scope.reset();
                        }
                        HttpWriterSetting writer_setting;
                        const auto write_timeout_ms = timeouts.response_write_timeout.count();
                        writer_setting.set_send_timeout(
                            write_timeout_ms <= 0
                                ? 0
                                : static_cast<int>(std::min<int64_t>(
                                      write_timeout_ms, std::numeric_limits<int>::max())));
                        const size_t rem_bytes = read_pos < read_len ? (read_len - read_pos) : 0;
                        std::optional<RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>> conn_rb;
                        try {
                            owned_request.populate_from_view(req_view, route_params_view);
                            conn_rb.emplace(std::max<size_t>(65536, rem_bytes));
                        } catch (...) {
                            HTTP_LOG_ERROR("[route] [oom]",
                                           "failed to prepare route connection buffers (rem_bytes={})",
                                           rem_bytes);
                            keep_alive = false;
                            break;
                        }
                        HttpConnImpl<AsyncTcpSocket> conn(
                            std::move(socket),
                            std::move(*conn_rb));
                        conn.set_connection_id(conn_id);
                        conn.set_default_writer_setting(writer_setting);
                        if (read_pos < read_len) {
                            const size_t rem = read_len - read_pos;
                            const size_t copied = conn.ring_buffer().try_write_batch(read_buf.data() + read_pos, rem);
                            read_pos += copied;
                        }
                        const auto handled = co_await (*conn_handler)(conn, std::move(owned_request));
                        socket = std::move(conn.m_socket);
                        if (socket.handle() == GHandle::invalid()) {
                            // Socket ownership was transferred (e.g. WebSocket/h2c upgrade).
                            if (connection_scope) connection_scope->release_handle();
                            co_return;
                        }
                        if (!handled) {
                            HTTP_LOG_ERROR("[route] [handler-task-fail]", "error={}", handled.error().message());
                            keep_alive = false;
                            break;
                        }
                        if (!connection_scope.has_value() && keep_alive) {
                            auto reattached = lane_index.has_value()
                                ? m_connections.attach_sync(*lane_index, socket.handle().fd)
                                : co_await m_connections.attach(socket.handle().fd);
                            if (!reattached) {
                                keep_alive = false;
                                break;
                            }
                            connection_scope.emplace(std::move(*reattached));
                        }
                        if (conn.ring_buffer().readable() > 0) {
                            const size_t rb_avail = conn.ring_buffer().readable();
                            const size_t tail_len = read_len - read_pos;
                            if (tail_len == 0) {
                                if (read_buf.size() < rb_avail) {
                                    try {
                                        read_buf.resize(rb_avail);
                                    } catch (...) {
                                        HTTP_LOG_ERROR("[route] [oom]",
                                                       "failed to resize read buffer to {} while draining ring buffer",
                                                       rb_avail);
                                        keep_alive = false;
                                        break;
                                    }
                                }
                                read_pos = 0;
                                read_len = conn.ring_buffer().try_read_batch(read_buf.data(), rb_avail);
                            } else if (read_pos >= rb_avail) {
                                const size_t head_start = read_pos - rb_avail;
                                const size_t drained = conn.ring_buffer().try_read_batch(
                                    read_buf.data() + head_start, rb_avail);
                                if (drained < rb_avail) {
                                    std::memmove(read_buf.data() + (read_pos - drained),
                                                 read_buf.data() + head_start,
                                                 drained);
                                }
                                read_pos -= drained;
                            } else {
                                if (rb_avail > std::numeric_limits<size_t>::max() - tail_len) {
                                    HTTP_LOG_ERROR("[route] [overflow]",
                                                   "ring buffer drain size overflow (rb_avail={}, tail_len={})",
                                                   rb_avail,
                                                   tail_len);
                                    keep_alive = false;
                                    break;
                                }
                                const size_t needed = rb_avail + tail_len;
                                if (read_buf.size() < needed) {
                                    try {
                                        read_buf.resize(needed);
                                    } catch (...) {
                                        HTTP_LOG_ERROR("[route] [oom]",
                                                       "failed to resize read buffer to {} while draining ring buffer",
                                                       needed);
                                        keep_alive = false;
                                        break;
                                    }
                                }
                                std::memmove(read_buf.data() + rb_avail, read_buf.data() + read_pos, tail_len);
                                const size_t drained = conn.ring_buffer().try_read_batch(
                                    read_buf.data(), rb_avail);
                                if (drained < rb_avail) {
                                    std::memmove(read_buf.data() + drained,
                                                 read_buf.data() + rb_avail,
                                                 tail_len);
                                }
                                read_pos = 0;
                                read_len = drained + tail_len;
                            }
                        }
                        continue;
                    }
                }

                // Path 4: 404 Not Found
                HttpResponseWriter not_found_writer(write_buf, keep_alive, head);
                not_found_writer.write_body(HttpStatusCode::NotFound_404, "text/plain", "404 Not Found");
            }

            if (write_failed) {
                break;
            }

            // Flush all responses generated in this batch (1 or N pipelined responses) in one syscall/TLS record batch!
            if (!write_buf.empty()) {
                size_t sent_total = 0;
                const auto sync_status = try_flush_write_buffer_sync(socket, write_buf, sent_total);
                if (sync_status == SyncFlushStatus::kFailed) {
                    break;
                }
                if (sync_status == SyncFlushStatus::kNeedAsync) {
                    const auto flushed = co_await flush_write_buffer_async_tail(
                        socket, write_buf, sent_total, timeouts);
                    if (!flushed || !*flushed) {
                        break;
                    }
                }
            }

            if (!keep_alive) {
                break;
            }

            // Compact read buffer
            if (read_pos == read_len) {
                read_pos = 0;
                read_len = 0;
            } else if (read_pos > 0 && (read_buf.size() - read_len < 4096 || read_pos >= read_buf.size() / 2)) {
                std::memmove(read_buf.data(), read_buf.data() + read_pos, read_len - read_pos);
                read_len -= read_pos;
                read_pos = 0;
                if (parse_cursor.header_parsed) {
                    parse_cursor.views_dirty = true;
                }
            }

            if (parse_cursor.header_parsed && !req_view.is_chunked() && req_view.content_length() > 0) {
                // 限制凭 Content-Length 的首轮预分配上限，防止仅发送请求头即触发大内存 OOM DoS；
                // 后续由 read_len == read_buf.size() 按真实到达字节倍增扩容。
                static constexpr size_t kInitialBodyPreallocLimit = 64 * 1024;
                const size_t body_prealloc =
                    std::min<size_t>(req_view.content_length(), kInitialBodyPreallocLimit);
                const size_t prefix_needed = read_pos + parse_cursor.header_length;
                if (prefix_needed < max_read_buf_size) {
                    const size_t total_needed = prefix_needed +
                        std::min<size_t>(body_prealloc, max_read_buf_size - prefix_needed);
                    if (total_needed > read_buf.size()) {
                        try {
                            read_buf.resize(total_needed);
                        } catch (...) {
                            HTTP_LOG_ERROR("[recv] [oom]", "failed to resize read buffer to {}", total_needed);
                            break;
                        }
                        parse_cursor.views_dirty = true;
                    }
                }
            }

            if (read_len == read_buf.size()) {
                if (read_buf.size() >= max_read_buf_size) {
                    const auto code = partial_header_complete ? HttpStatusCode::PayloadTooLarge_413
                                                              : HttpStatusCode::RequestHeaderFieldsTooLarge_431;
                    auto response = HttpHelper::default_http_response(code);
                    append_http_response_to_buffer(write_buf, response, false, false);
                    (void)co_await flush_write_buffer(socket, write_buf, timeouts);
                    break;
                }
                const size_t doubled_size = read_buf.size() > std::numeric_limits<size_t>::max() / 2
                    ? std::numeric_limits<size_t>::max()
                    : read_buf.size() * 2;
                const size_t next_size = std::min(max_read_buf_size, doubled_size);
                try {
                    read_buf.resize(next_size);
                } catch (...) {
                    HTTP_LOG_ERROR("[recv] [oom]", "failed to grow read buffer to {}", next_size);
                    break;
                }
                if (parse_cursor.header_parsed) {
                    parse_cursor.views_dirty = true;
                }
            }

            const bool waiting_for_initial_request = (handled_requests == 0);
            const bool request_in_progress =
                waiting_for_initial_request || (read_len > read_pos) || partial_header_complete;
            std::optional<std::chrono::milliseconds> read_timeout;
            if (request_in_progress) {
                const auto phase_budget = partial_header_complete
                    ? timeouts.request_body_timeout
                    : timeouts.request_header_timeout;
                if (phase_budget > std::chrono::milliseconds::zero()) {
                    if (!active_phase_deadline.has_value() ||
                        deadline_is_body != partial_header_complete) {
                        active_phase_deadline = SteadyClock::now() + phase_budget;
                        deadline_is_body = partial_header_complete;
                    }
                    const auto now = SteadyClock::now();
                    if (now >= *active_phase_deadline) {
                        if (waiting_for_initial_request) {
                            auto response = HttpHelper::default_http_response(HttpStatusCode::RequestTimeout_408);
                            append_http_response_to_buffer(write_buf, response, false, false);
                            (void)co_await flush_write_buffer(socket, write_buf, timeouts);
                        }
                        break;
                    }
                    auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                        *active_phase_deadline - now);
                    if (remaining <= std::chrono::milliseconds::zero()) {
                        remaining = std::chrono::milliseconds(1);
                    }
                    read_timeout = remaining;
                } else {
                    active_phase_deadline.reset();
                    deadline_is_body = partial_header_complete;
                }
            } else {
                active_phase_deadline.reset();
                deadline_is_body = false;
                if (ka_policy.keep_alive_idle_timeout > std::chrono::milliseconds::zero()) {
                    read_timeout = ka_policy.keep_alive_idle_timeout;
                }
            }

            // Uses socket.recv -> hits io_uring multishot recv on TCP, direct plaintext decrypt into read_buf on SSL!
            auto recv_result = read_timeout.has_value()
                ? co_await socket.recv(read_buf.data() + read_len, read_buf.size() - read_len)
                      .timeout(*read_timeout)
                : co_await socket.recv(read_buf.data() + read_len, read_buf.size() - read_len);

            if (!recv_result) {
                const auto& err = recv_result.error();
                bool is_timeout = false;
                bool is_disconnect = false;
                if constexpr (std::is_same_v<SocketType, AsyncTcpSocket>) {
                    is_timeout = IOError::contains(err.code(), kTimeout);
                    is_disconnect = IOError::contains(err.code(), kDisconnectError);
                } else {
#ifdef GALAY_SSL_FEATURE_ENABLED
                    is_timeout = (err.code() == galay::ssl::SslErrorCode::kTimeout);
                    is_disconnect = (err.code() == galay::ssl::SslErrorCode::kPeerClosed);
#endif
                }
                if (is_timeout) {
                    if (waiting_for_initial_request) {
                        auto response = HttpHelper::default_http_response(HttpStatusCode::RequestTimeout_408);
                        append_http_response_to_buffer(write_buf, response, false, false);
                        (void)co_await flush_write_buffer(socket, write_buf, timeouts);
                    }
                } else if (!is_disconnect) {
                    HTTP_LOG_DEBUG("[recv] [fail]", "error={}", err.message());
                }
                break;
            }

            const size_t n = recv_result.value();
            if (n == 0) {
                break;
            }
            read_len += n;
        }

        if (connection_scope) connection_scope->release_handle();
        auto close_result = co_await socket.close();
        if (!close_result && close_result.error().code() != kClosed) {
            HTTP_LOG_ERROR("[socket] [close-fail]",
                          "context=route-connection error={}",
                          close_result.error().message());
        }
        co_return;
    }

    /**
     * @brief 内部启动实现
     * @return 成功返回 true
     * @details 初始化 runtime 并在 IO 调度器上启动 server_loop
     */
    virtual bool start_internal() {
        if (m_running.load()) {
            m_start_error = "server is already running";
            return false;
        }
        m_start_error.clear();
        if (!m_handler) {
            m_start_error = "missing connection handler";
            return false;
        }


        auto runtime_start = m_runtime.start();
        if (!runtime_start.has_value()) {
            m_start_error = "runtime: " + std::string(runtime_start.error().message());
            HTTP_LOG_ERROR("[runtime] [start-fail]",
                           "error={}",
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

        size_t io_scheduler_count = m_runtime.get_io_scheduler_count();
        if (io_scheduler_count == 0) {
            m_start_error = "server requires at least one IO scheduler";
            stop_started_plugins();
            m_connections.stop(m_runtime);
            m_runtime.stop();
            return false;
        }
        // macOS/BSD 的 SO_REUSEPORT 会把全部连接路由到最后 bind 的单个 socket，
        // 动态临时端口（port == 0）若创建多个 listener 则会绑定到多个不同随机端口；
        // 因此在这些场景下仅建 1 个监听 socket 并将接受的连接轮询分发到所有 IO 调度器，
        // Linux 固定端口保持每 IO 调度器独立 SO_REUSEPORT 监听以实现零跨线程交接。
#if defined(__APPLE__)
        const size_t listener_count = 1;
#else
        const size_t listener_count = (m_config.port == 0) ? 1 : io_scheduler_count;
#endif
        m_listeners.clear();
        m_listeners.reserve(listener_count);
        for (size_t i = 0; i < listener_count; i++) {
            auto listener = server_detail::create_listener(m_config.host, m_config.port, m_config.backlog);
            if (!listener) {
                m_start_error = "listen " + m_config.host + ":" + std::to_string(m_config.port) + ": " + listener.error().message();
                HTTP_LOG_ERROR("[socket] [listen-fail]",
                               "error={}",
                               listener.error().message());
                stop_started_plugins();
                m_connections.stop(m_runtime);
                if (m_router) {
                    m_router->close_proxy_pools(m_runtime);
                }
                m_runtime.stop();
                m_listeners.clear();
                return false;
            }
            m_listeners.push_back(std::move(*listener));
        }

        m_running.store(true);

        for (size_t i = 0; i < listener_count; i++) {
            auto* scheduler = m_runtime.get_io_scheduler(i);
            if (scheduler) {
                if (!schedule_runtime_task(scheduler, server_loop(scheduler, &m_listeners[i]))) {
                    HTTP_LOG_ERROR("[runtime] [schedule-fail]",
                                   "context=server-loop index={}",
                                   i);
                    m_running.store(false);
                    m_start_error = "failed to schedule server loop " + std::to_string(i);
                    server_detail::close_listeners(m_runtime, m_listeners);
                    m_connections.stop(m_runtime);
                    if (m_router) {
                        m_router->close_proxy_pools(m_runtime);
                    }
                    m_runtime.stop();
                    stop_started_plugins();
                    m_listeners.clear();
                    return false;
                }
            }
        }

        return true;
    }

    /**
     * @brief 服务器 accept 循环
     * @param scheduler 当前 IO 调度器
     * @param listener 监听 socket
     * @return 执行该操作的协程任务，完成后无结果值
     */
    virtual Task<void> server_loop(IOScheduler* scheduler, AsyncTcpSocket* listener) {
        if (listener == nullptr) {
            co_return;
        }

        size_t local_lane_index = 0;
        const size_t io_count = m_runtime.get_io_scheduler_count();
        for (size_t i = 0; i < io_count; ++i) {
            if (m_runtime.get_io_scheduler(i) == scheduler) {
                local_lane_index = i;
                break;
            }
        }

        while (m_running.load(std::memory_order_relaxed)) {
            Host client_host;
            auto accept_result = co_await listener->accept(&client_host);

            if (!accept_result) {
                if (m_running.load(std::memory_order_relaxed)) {
                    HTTP_LOG_WARN("[accept] [fail]", "error={}", accept_result.error().message());
                }
                continue;
            }

            auto client_socket_opt = create_client_socket(*accept_result);
            if (!client_socket_opt) {
                continue;
            }

            SocketType client_socket = std::move(*client_socket_opt);
            auto nonblock_result = client_socket.option().handle_non_block();
            if (!nonblock_result) {
                (void)co_await client_socket.close();
                continue;
            }
            if (m_config.tcp_no_delay) {
                auto nodelay_result = client_socket.option().handle_tcp_no_delay();
                if (!nodelay_result) {
                    HTTP_LOG_DEBUG("[socket] [nodelay]", "failed to set TCP_NODELAY");
                }
            }
#if defined(SO_NOSIGPIPE)
            if constexpr (std::is_same_v<SocketType, AsyncTcpSocket>) {
                int one = 1;
                (void)::setsockopt(client_socket.handle().fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
            }
#endif

            IOScheduler* target_scheduler = scheduler;
            size_t target_lane_index = local_lane_index;
            if (m_listeners.size() <= 1 && io_count > 1) {
                target_lane_index = m_next_worker.fetch_add(1, std::memory_order_relaxed) % io_count;
                if (auto* candidate = m_runtime.get_io_scheduler(target_lane_index); candidate != nullptr) {
                    target_scheduler = candidate;
                }
            }

            if (!m_accept_plugins.empty()) {
                if (target_scheduler != scheduler) {
                    if (!schedule_runtime_task(
                            target_scheduler,
                            handle_migrated_accepted_connection(
                                std::move(client_socket), client_host, target_lane_index))) {
                        HTTP_LOG_ERROR("[runtime] [schedule-fail]", "context=migrated-connection-handler");
                    }
                    continue;
                }
                auto continuing_result = co_await run_accept_plugins(client_socket, client_host);
                if (!continuing_result.value_or(false)) {
                    if (client_socket.handle() != GHandle::invalid()) {
                        auto close_result = co_await client_socket.close();
                        if (!close_result && close_result.error().code() != kClosed) {
                            HTTP_LOG_WARN("[socket] [close-fail]",
                                          "context=accept-plugin-stop error={}",
                                          close_result.error().message());
                        }
                    }
                    continue;
                }
            }

            if constexpr (std::is_same_v<SocketType, AsyncTcpSocket>) {
                if (m_use_fast_route_loop) {
                    if (!schedule_runtime_task(target_scheduler,
                                               handle_route_connection(std::move(client_socket), target_lane_index))) {
                        HTTP_LOG_ERROR("[runtime] [schedule-fail]", "context=route-connection-handler");
                    }
                    continue;
                }
            }

            HttpConnImpl<SocketType> conn(std::move(client_socket));
            conn.set_connection_id(next_direct_connection_id());
            if (!schedule_runtime_task(target_scheduler, m_handler(std::move(conn)))) {
                HTTP_LOG_ERROR("[runtime] [schedule-fail]", "context=connection-handler");
            }
        }

        co_return;
    }

    /**
     * @brief 根据文件描述符创建客户端 Socket
     * @param fd accept 获得的文件描述符
     * @return 成功返回 Socket 对象，失败返回 std::nullopt
     */
    virtual std::optional<SocketType> create_client_socket(GHandle fd) {
        if constexpr (std::is_same_v<SocketType, AsyncTcpSocket>) {
            return SocketType(fd);
        } else {
            // SslSocket 需要在派生类中实现；关闭未被接管的 fd 防止句柄泄漏
            if (fd.fd >= 0) {
                (void)::close(fd.fd);
            }
            return std::nullopt;
        }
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

    static uint64_t next_direct_connection_id() noexcept {
        static std::atomic<uint64_t> s_next_direct_conn_id{1ULL << 62U};
        return s_next_direct_conn_id.fetch_add(1, std::memory_order_relaxed);
    }

    Task<void> handle_migrated_accepted_connection(SocketType socket,
                                                   Host client_host,
                                                   size_t target_lane_index) {
        auto continuing_result = co_await run_accept_plugins(socket, client_host);
        if (!continuing_result.value_or(false)) {
            if (socket.handle() != GHandle::invalid()) {
                auto close_result = co_await socket.close();
                if (!close_result && close_result.error().code() != kClosed) {
                    HTTP_LOG_WARN("[socket] [close-fail]",
                                  "context=accept-plugin-stop error={}",
                                  close_result.error().message());
                }
            }
            co_return;
        }

        if constexpr (std::is_same_v<SocketType, AsyncTcpSocket>) {
            if (m_use_fast_route_loop) {
                co_await handle_route_connection(std::move(socket), target_lane_index);
                co_return;
            }
        }

        HttpConnImpl<SocketType> conn(std::move(socket));
        conn.set_connection_id(next_direct_connection_id());
        co_await m_handler(std::move(conn));
        co_return;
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

protected:
    std::string m_start_error;
    Runtime m_runtime;                      ///< 内部 Runtime 实例
    HttpServerConfig m_config;              ///< 服务器配置
    HttpConnHandler m_handler;                  ///< 连接处理器
    std::vector<std::unique_ptr<plugin::AcceptPlugin<SocketType>>> m_accept_plugins; ///< accept 后顺序执行的插件列表
    std::size_t m_started_plugin_count = 0;  ///< 已成功启动且需要反序停止的插件数量
    std::optional<HttpRouter> m_router;     ///< 路由表（路由模式下使用）
    std::vector<AsyncTcpSocket> m_listeners;     ///< 每个 IO 调度器独立 listener，stop() 同步关闭
    server_detail::ServerConnections m_connections;
    std::atomic<bool> m_running;            ///< 运行状态标志
    std::atomic<size_t> m_next_worker{0};   ///< 单监听器跨核连接分发轮询计数（macOS/BSD 或 port == 0 使用）
    bool m_start_attempted = false;
    bool m_use_fast_route_loop = false;
};

// 类型别名 - HTTP (AsyncTcpSocket)
using HttpConnHandler = HttpConnHandlerImpl<AsyncTcpSocket>;
using HttpServer = HttpServerImpl<AsyncTcpSocket>;
template<bool EnableDocs>
inline api::ApiResult<std::unique_ptr<HttpServer>> HttpServerBuilder<EnableDocs>::build()
{
    return this->template build_native<HttpServer>(m_config, true);
}

#ifdef GALAY_SSL_FEATURE_ENABLED
/**
 * @brief HTTPS 服务器配置
 * @details
 * - `cert_path` / `key_path` 是 TLS 服务端证书与私钥
 * - `ca_path`、`verify_peer`、`verify_depth` 用于双向 TLS 或客户端证书校验
 * - `tcp_no_delay` 控制 accept 后的 TLS 底层 TCP socket 是否启用 TCP_NODELAY
 */
struct HttpsServerConfig
{
    std::string host = "0.0.0.0";              ///< 监听地址
    std::string cert_path;                      ///< TLS 服务端证书路径
    std::string key_path;                       ///< TLS 服务端私钥路径
    std::string ca_path;                        ///< CA 证书路径（用于客户端证书校验）
    HttpServerPolicy policy;
    RuntimeAffinityConfig affinity;             ///< 调度器绑核策略
    size_t io_scheduler_count = GALAY_RUNTIME_SCHEDULER_COUNT_AUTO; ///< IO 调度器数量
    size_t parallel_scheduler_count = 0; ///< 计算调度器数量（默认 0，按需开启）
    int backlog = 128;                          ///< listen backlog 队列长度
    int verify_depth = 4;                       ///< 证书链校验深度
    uint16_t port = 443;                        ///< 监听端口
    bool tcp_no_delay = true;                   ///< 是否为已接受连接启用 TCP_NODELAY
    bool verify_peer = false;                   ///< 是否校验客户端证书
};

class HttpsServer;

/**
 * @brief HTTPS 服务器 builder
 * @details 除监听配置外，还负责收集 TLS 上下文初始化所需的证书与验证策略。
 * @tparam EnableDocs 是否在 build() 时生成并安装 OpenAPI 文档与 Swagger UI；类型化路由在两种模式下均可用。
 */
template<bool EnableDocs = false>
class HttpsServerBuilder : public server_detail::ServerRoutes<EnableDocs> {
public:
    HttpsServerBuilder() = default;
    explicit HttpsServerBuilder(HttpsServerConfig config) : m_config(std::move(config)) {}
    /**
     * @brief 设置监听地址
     * @param v 值
     * @return HttpsServerBuilder& 引用
     */
    HttpsServerBuilder& host(std::string v)              { m_config.host = std::move(v); return *this; }
    /**
     * @brief 设置监听端口
     * @param v 值
     * @return HttpsServerBuilder& 引用
     */
    HttpsServerBuilder& port(uint16_t v)                 { m_config.port = v; return *this; }
    /**
     * @brief 设置 listen backlog
     * @param v 值
     * @return HttpsServerBuilder& 引用
     */
    HttpsServerBuilder& backlog(int v)                   { m_config.backlog = v; return *this; }
    /**
     * @brief 设置已接受连接是否启用 TCP_NODELAY
     * @param v 值
     * @return HttpsServerBuilder& 引用
     */
    HttpsServerBuilder& tcp_no_delay(bool v)               { m_config.tcp_no_delay = v; return *this; }
    /**
     * @brief 设置 IO 调度器数量
     * @param v IO 调度器数量
     * @return 当前构建器引用，供链式调用
     */
    HttpsServerBuilder& io_scheduler_count(size_t v)       { m_config.io_scheduler_count = v; return *this; }
    /**
     * @brief 设置计算调度器数量
     * @param v 计算调度器数量
     * @return 当前构建器引用，供链式调用
     */
    HttpsServerBuilder& parallel_scheduler_count(size_t v)  { m_config.parallel_scheduler_count = v; return *this; }
    HttpsServerBuilder& policy(HttpServerPolicy v)       { m_config.policy = std::move(v); return *this; }
    HttpsServerBuilder& sequential_affinity(size_t io_count, size_t parallel_count) {
        m_config.affinity.mode = RuntimeAffinityConfig::Mode::Sequential;
        m_config.affinity.seq_io_count = io_count;
        m_config.affinity.seq_parallel_count = parallel_count;
        return *this;
    }
    bool custom_affinity(std::vector<uint32_t> io_cpus, std::vector<uint32_t> parallel_cpus) {
        if (io_cpus.size() != m_config.io_scheduler_count ||
            parallel_cpus.size() != m_config.parallel_scheduler_count) {
            return false;
        }
        m_config.affinity.mode = RuntimeAffinityConfig::Mode::Custom;
        m_config.affinity.custom_io_cpus = std::move(io_cpus);
        m_config.affinity.custom_parallel_cpus = std::move(parallel_cpus);
        return true;
    }
    /**
     * @brief 设置证书路径
     * @param v 值
     * @return HttpsServerBuilder& 引用
     */
    HttpsServerBuilder& cert_path(std::string v)          { m_config.cert_path = std::move(v); return *this; }
    /**
     * @brief 设置私钥路径
     * @param v 值
     * @return HttpsServerBuilder& 引用
     */
    HttpsServerBuilder& key_path(std::string v)           { m_config.key_path = std::move(v); return *this; }
    /**
     * @brief 设置 CA 证书路径
     * @param v 值
     * @return HttpsServerBuilder& 引用
     */
    HttpsServerBuilder& ca_path(std::string v)            { m_config.ca_path = std::move(v); return *this; }
    /**
     * @brief 设置是否校验客户端证书
     * @param v 值
     * @return HttpsServerBuilder& 引用
     */
    HttpsServerBuilder& verify_peer(bool v)               { m_config.verify_peer = v; return *this; }
    /**
     * @brief 设置证书链校验深度
     * @param v 值
     * @return HttpsServerBuilder& 引用
     */
    HttpsServerBuilder& verify_depth(int v)               { m_config.verify_depth = v; return *this; }
    api::ApiResult<std::unique_ptr<HttpsServer>> build();
    /**
     * @brief 导出配置
     * @return 当前构建器的配置快照
     */
    HttpsServerConfig build_config() const                { return m_config; }
private:
    HttpsServerConfig m_config;
};

using HttpsConnHandler = HttpConnHandlerImpl<galay::ssl::SslSocket>;

/**
 * @brief HTTPS服务器类
 * @details
 * 该类在 `start_internal()` 中初始化 TLS 上下文，然后复用 `HttpServerImpl` 的 runtime、
 * accept 循环与连接分发逻辑。证书加载失败或 TLS 上下文不可用时，启动会失败并返回 false。
 */
class HttpsServer : public HttpServerImpl<galay::ssl::SslSocket>
{
public:
    explicit HttpsServer(const HttpsServerConfig& config)
        : HttpServerImpl<galay::ssl::SslSocket>(convert_config(config))
        , m_https_config(config)
        , m_ssl_ctx(galay::ssl::SslMethod::TLS_Server)
    {
    }

    ~HttpsServer() override { stop(); }

    HttpsServer(const HttpsServerConfig& config, HttpRouter&& router) : HttpsServer(config)
    {
        m_router = std::move(router);
    }

protected:
    bool start_internal() override {
        if (m_running.load()) return false;
        m_start_error.clear();
        // Raw accept-plugin probes can omit identity; routed TLS cannot.
        if (m_router && (m_https_config.cert_path.empty() || m_https_config.key_path.empty())) {
            m_start_error = "TLS requires both cert_path and key_path";
            return false;
        }
        // 初始化 SSL 上下文
        if (!init_ssl_context()) {
            return false;
        }

        return HttpServerImpl<galay::ssl::SslSocket>::start_internal();
    }

    std::optional<galay::ssl::SslSocket> create_client_socket(GHandle fd) override {
        if (!m_ssl_ctx.is_valid()) {
            if (fd.fd >= 0) {
                (void)::close(fd.fd);
            }
            return std::nullopt;
        }

        galay::ssl::SslSocket sock(&m_ssl_ctx, fd);
        if (sock.engine() == nullptr || !sock.engine()->is_valid()) {
            // sock 已接管 fd，析构时自动关闭，避免二次 close 导致 fd Double-Close
            return std::nullopt;
        }
        return sock;
    }

    Task<void> server_loop(IOScheduler* scheduler, AsyncTcpSocket* listener) override {
        if (listener == nullptr) {
            co_return;
        }

        // 阶段 7：主 accept 循环，运行期间持续等待新连接
        while (m_running.load()) {
            Host client_host;
            auto accept_result = co_await listener->accept(&client_host);

            // 阶段 8：处理 accept 失败，服务器仍运行时记录告警并继续循环
            if (!accept_result) {
                if (m_running.load()) {
                    HTTP_LOG_WARN("[accept] [fail]", "error={}", accept_result.error().message());
                }
                continue;
            }


            // 阶段 9：根据 accept 得到的句柄构造 SSL 客户端 socket
            auto client_socket_opt = create_client_socket(*accept_result);
            if (!client_socket_opt) {
                continue;
            }

            // 阶段 10：配置客户端 socket 的非阻塞与 TCP_NODELAY 选项
            galay::ssl::SslSocket client_socket = std::move(*client_socket_opt);
            auto nonblock_result = client_socket.option().handle_non_block();
            if (!nonblock_result) {
                (void)co_await client_socket.close();
                continue;
            }
            if (m_config.tcp_no_delay) {
                auto nodelay_result = client_socket.option().handle_tcp_no_delay();
                if (!nodelay_result) {
                    HTTP_LOG_DEBUG("[socket] [nodelay]", "failed to set TCP_NODELAY");
                }
            }

            // Single-listener setups (macOS/BSD or port == 0) round-robin accepted sockets across IO schedulers.
            auto* target_scheduler = scheduler;
            if (m_listeners.size() <= 1 && m_runtime.get_io_scheduler_count() > 1) {
                if (auto* worker = m_runtime.get_next_io_scheduler(); worker != nullptr) {
                    target_scheduler = worker;
                }
            }

            // 阶段 11：执行 accept plugin，允许用户在 TLS 握手前拦截 socket
            if (!this->m_accept_plugins.empty()) {
                if (target_scheduler != scheduler) {
                    if (!this->schedule_runtime_task(
                            target_scheduler,
                            handle_migrated_ssl_connection(std::move(client_socket), client_host))) {
                        HTTP_LOG_WARN("[runtime] [schedule-fail]", "context=ssl-migrated-connection-handler");
                    }
                    continue;
                }
                auto continuing_result = co_await this->run_accept_plugins(client_socket, client_host);
                bool continuing = continuing_result.value_or(false);
                if (!continuing) {
                    if (client_socket.handle() != GHandle::invalid()) {
                        auto close_result = co_await client_socket.close();
                        if (!close_result && close_result.error().code() != kClosed) {
                            HTTP_LOG_WARN("[socket] [close-fail]",
                                          "context=ssl-accept-plugin-stop error={}",
                                          close_result.error().message());
                        }
                    }
                    continue;
                }
            }

            // 阶段 13：投递 TLS 连接处理任务，投递失败时关闭客户端 socket
            if (!this->schedule_runtime_task(target_scheduler, handle_ssl_connection(std::move(client_socket)))) {
                // The rejected task frame releases its SslSocket argument.
                HTTP_LOG_WARN("[runtime] [schedule-fail]", "context=ssl-connection-handler");
            }
        }

        co_return;
    }

private:
    Task<void> handle_ssl_connection(galay::ssl::SslSocket socket) {
        std::optional<server_detail::ServerConnections::Scope> connection_scope;
        if (m_router) {
            auto tracked = co_await m_connections.attach(socket.handle().fd);
            if (!tracked) {
                HTTP_LOG_WARN("[ssl] [connection-track-fail]", "error={}", tracked.error().message());
                auto close_result = co_await socket.close();
                if (!close_result && close_result.error().code() != kClosed) {
                    HTTP_LOG_WARN("[socket] [close-fail]",
                                  "context=ssl-track-fail error={}",
                                  close_result.error().message());
                }
                co_return;
            }
            connection_scope.emplace(std::move(*tracked));
        }
        const auto handshake_timeout = this->m_config.policy.timeouts.request_header_timeout;
        auto handshake_result = handshake_timeout > std::chrono::milliseconds(0)
            ? co_await socket.handshake().timeout(handshake_timeout)
            : co_await socket.handshake();
        if (!handshake_result) {
            if (connection_scope) connection_scope->release_handle();
            HTTP_LOG_WARN("[ssl] [handshake] [fail]", "error={}", handshake_result.error().message());
            auto close_result = co_await socket.close();
            if (!close_result) {
                HTTP_LOG_WARN("[socket] [close-fail]",
                              "context=ssl-handshake-fail error={}",
                              close_result.error().message());
            }
            co_return;
        }


        if (this->m_use_fast_route_loop) {
            // Directly enter unified zero-copy pipelined route loop, avoiding per-connection 64 KiB RingBuffer allocation
            // and reusing the already-attached connection scope without an extra attach hop.
            co_await this->handle_route_connection(std::move(socket), std::nullopt, std::move(connection_scope));
            co_return;
        }

        // 创建连接并调用自定义连接处理器
        HttpConnImpl<galay::ssl::SslSocket> conn(std::move(socket));
        if (connection_scope) connection_scope->release_handle();
        co_await m_handler(std::move(conn));
        co_return;
    }

    Task<void> handle_migrated_ssl_connection(galay::ssl::SslSocket socket, Host client_host) {
        auto continuing_result = co_await this->run_accept_plugins(socket, client_host);
        if (!continuing_result.value_or(false)) {
            if (socket.handle() != GHandle::invalid()) {
                auto close_result = co_await socket.close();
                if (!close_result && close_result.error().code() != kClosed) {
                    HTTP_LOG_WARN("[socket] [close-fail]",
                                  "context=ssl-accept-plugin-stop error={}",
                                  close_result.error().message());
                }
            }
            co_return;
        }
        co_await handle_ssl_connection(std::move(socket));
        co_return;
    }

    static HttpServerConfig convert_config(const HttpsServerConfig& config) {
        HttpServerConfig base_config;
        base_config.host = config.host;
        base_config.port = config.port;
        base_config.backlog = config.backlog;
        base_config.tcp_no_delay = config.tcp_no_delay;
        base_config.io_scheduler_count = config.io_scheduler_count;
        base_config.parallel_scheduler_count = config.parallel_scheduler_count;
        base_config.affinity = config.affinity;
        base_config.policy = config.policy;
        return base_config;
    }

    bool init_ssl_context() {
        if (!m_ssl_ctx.is_valid()) {
            m_start_error = "TLS context: " + m_ssl_ctx.error().message();
            return false;
        }

        // 加载证书
        if (!m_https_config.cert_path.empty()) {
            auto result = m_ssl_ctx.load_certificate(m_https_config.cert_path);
            if (!result) {
                m_start_error = "TLS certificate " + m_https_config.cert_path + ": " + result.error().message();
                HTTP_LOG_ERROR("[ssl] [cert] [fail]", "path={}", m_https_config.cert_path);
                return false;
            }
        }

        // 加载私钥
        if (!m_https_config.key_path.empty()) {
            auto result = m_ssl_ctx.load_private_key(m_https_config.key_path);
            if (!result) {
                m_start_error = "TLS private key " + m_https_config.key_path + ": " + result.error().message();
                HTTP_LOG_ERROR("[ssl] [key] [fail]", "path={}", m_https_config.key_path);
                return false;
            }
        }

        // 加载 CA 证书
        if (!m_https_config.ca_path.empty()) {
            auto result = m_ssl_ctx.load_ca_certificate(m_https_config.ca_path);
            if (!result) {
                m_start_error = "TLS CA " + m_https_config.ca_path + ": " + result.error().message();
                HTTP_LOG_ERROR("[ssl] [ca] [fail]", "path={}", m_https_config.ca_path);
                return false;
            }
        }

        // 设置验证模式
        if (m_https_config.verify_peer) {
            m_ssl_ctx.set_verify_mode(galay::ssl::SslVerifyMode::Peer);
            m_ssl_ctx.set_verify_depth(m_https_config.verify_depth);
        } else {
            m_ssl_ctx.set_verify_mode(galay::ssl::SslVerifyMode::None);
        }

        const auto alpn = m_ssl_ctx.set_alpn_select_protocols({"http/1.1"});
        if (!alpn) {
            m_start_error = "TLS ALPN: " + alpn.error().message();
            return false;
        }
        return true;
    }

    HttpsServerConfig m_https_config;
    galay::ssl::SslContext m_ssl_ctx;
};

template<bool EnableDocs>
inline api::ApiResult<std::unique_ptr<HttpsServer>> HttpsServerBuilder<EnableDocs>::build()
{
    return this->template build_native<HttpsServer>(m_config, false);
}
#endif

} // namespace galay::http

#endif // GALAY_HTTP_SERVER_H
