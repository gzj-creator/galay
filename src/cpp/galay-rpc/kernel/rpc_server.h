/**
 * @file rpc_server.h
 * @brief RPC服务器
 * @author galay-rpc
 * @version 1.0.0
 *
 * @details 提供RPC服务器功能，支持服务注册和请求分发。
 *
 * @example
 * @code
 * // 创建服务
 * EchoService echoService;
 *
 * // 启动服务器
 * auto server = RpcServerBuilder()
 *     .host("0.0.0.0")
 *     .port(9000)
 *     .build();
 * auto registered = server.register_service(echoService);
 * if (!registered) {
 *     return;
 * }
 * auto started = server.start();
 * @endcode
 */

#ifndef GALAY_RPC_SERVER_H
#define GALAY_RPC_SERVER_H

#include "../common/rpc_log.h"
#include "../details/rpc_server_core.h"
#include "rpc_service.h"
#include "rpc_conn.h"
#include "rpc_stream.h"
#include "rpc_interceptor.h"
#include "../../galay-kernel/core/runtime.h"
#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-kernel/async/async_waiter.h"
#include <cerrno>
#include <sys/socket.h>
#include <array>
#include <cstdint>
#include <deque>
#include <expected>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace galay::rpc
{

using namespace galay::kernel;
using namespace galay::async;

/**
 * @brief RPC服务器配置
 */
struct RpcServerConfig {
    std::string host = "0.0.0.0";       ///< 监听地址
    uint16_t port = 9000;               ///< 监听端口
    int backlog = 4096;                 ///< 监听队列长度
    bool tcp_no_delay = true;           ///< 是否为已接受连接启用 TCP_NODELAY
    size_t io_scheduler_count = 0;      ///< IO调度器数量，0表示自动
    size_t parallel_scheduler_count = 0; ///< 计算调度器数量，0表示自动
    RuntimeAffinityConfig affinity;     ///< 绑核配置
    size_t ring_buffer_size = kDefaultRpcRingBufferSize;  ///< RingBuffer大小
    size_t max_in_flight_per_connection = 64;             ///< 单连接最大并发在途请求数（>=1）
    RpcStreamLimits stream_limits;                        ///< 流式RPC帧大小限制
    RpcServerInterceptor interceptor = allow_all_rpc_interceptor();  ///< 请求前置拦截器
};

class RpcServer;

/**
 * @brief RPC服务器构建器
 *
 * @details 使用Builder模式配置并创建RpcServer实例。
 */
class RpcServerBuilder {
public:
    /// @brief 设置监听地址
    /// @param value 待设置或处理的值
    /// @return 当前对象引用
    RpcServerBuilder& host(std::string value)                            { m_config.host = std::move(value); return *this; }
    /// @brief 设置监听端口
    /// @param value 待设置或处理的值
    /// @return 当前对象引用
    RpcServerBuilder& port(uint16_t value)                               { m_config.port = value; return *this; }
    /// @brief 设置监听队列长度
    /// @param value 待设置或处理的值
    /// @return 当前对象引用
    RpcServerBuilder& backlog(int value)                                 { m_config.backlog = value; return *this; }
    /// @brief 设置已接受连接是否启用 TCP_NODELAY
    /// @param value 是否启用该选项
    /// @return 当前对象引用
    RpcServerBuilder& tcp_no_delay(bool value)                             { m_config.tcp_no_delay = value; return *this; }
    /// @brief 设置IO调度器数量
    /// @param value 待设置或处理的值
    /// @return 当前对象引用
    RpcServerBuilder& io_scheduler_count(size_t value)                     { m_config.io_scheduler_count = value; return *this; }
    /// @brief 设置计算调度器数量
    /// @param value 待设置或处理的值
    /// @return 当前对象引用
    RpcServerBuilder& parallel_scheduler_count(size_t value)                { m_config.parallel_scheduler_count = value; return *this; }
    /**
     * @brief 设置顺序绑核策略
     * @param io_count IO调度器绑核数
     * @param parallel_count 计算调度器绑核数
     * @return 构建器引用
     */
    RpcServerBuilder& sequential_affinity(size_t io_count, size_t parallel_count) {
        m_config.affinity.mode = RuntimeAffinityConfig::Mode::Sequential;
        m_config.affinity.seq_io_count = io_count;
        m_config.affinity.seq_parallel_count = parallel_count;
        return *this;
    }
    /**
     * @brief 设置自定义绑核策略
     * @param io_cpus IO调度器绑定的CPU列表
     * @param parallel_cpus 计算调度器绑定的CPU列表
     * @return 是否设置成功（数量必须匹配调度器数量）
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
    /// @brief 设置环形缓冲区大小
    /// @param value 待设置或处理的值
    /// @return 当前对象引用
    RpcServerBuilder& ring_buffer_size(size_t value)                       { m_config.ring_buffer_size = value; return *this; }
    /// @brief 设置单连接最大并发在途请求数
    /// @param value 最大并发数（传 0 自动归一为 1）
    /// @return 当前对象引用
    RpcServerBuilder& max_in_flight_per_connection(size_t value)           { m_config.max_in_flight_per_connection = value > 0 ? value : 1; return *this; }
    /// @brief 设置流式RPC帧大小上限
    /// @param value 最大帧字节数
    /// @return 当前对象引用
    RpcServerBuilder& max_stream_frame_bytes(size_t value)                 { m_config.stream_limits.max_frame_bytes = value; return *this; }
    /// @brief 设置请求前置拦截器
    /// @param value 待设置或处理的值
    /// @return 当前对象引用
    RpcServerBuilder& interceptor(RpcServerInterceptor value)             { m_config.interceptor = std::move(value); return *this; }
    /// @brief 构建RpcServer实例
    /// @return 按当前配置创建的 RpcServer 对象
    RpcServer build() const;
    /// @brief 仅导出配置
    /// @return 当前构建器的配置快照
    RpcServerConfig build_config() const                                  { return m_config; }

private:
    RpcServerConfig m_config;  ///< 服务器配置
};

/**
 * @brief RPC服务器
 *
 * @details 提供一元RPC服务器功能，支持服务注册、路由缓存和请求分发。
 *          每个连接由协程驱动，使用RingBuffer配合readv/writev进行高效IO。
 */
class RpcServer {
public:
    static constexpr size_t kMaxRegisteredServices =
        detail::RpcServiceRegistry::kMaxRegisteredServices;  ///< 单个服务器最多注册的服务数

    /**
     * @brief 构造函数
     * @param config 服务器配置
     */
    explicit RpcServer(const RpcServerConfig& config)
        : m_config(config)
        , m_core(config.io_scheduler_count,
                 config.parallel_scheduler_count,
                 config.affinity) {}

    ~RpcServer() {
        stop();
    }

    /**
     * @brief 注册服务
     * @param service 服务实例；服务器不取得所有权，实例必须存活到服务器停止之后
     * @return 成功返回void；服务名为空或重复时返回INVALID_REQUEST，容量耗尽时返回RESOURCE_EXHAUSTED
     * @note 注册表使用固定内联存储，调用过程不执行堆分配；仅可在start()之前调用
     */
    std::expected<void, RpcError> register_service(RpcService& service) {
        return m_services.register_service(service, is_running());
    }

    /**
     * @brief 启动服务器
     * @return 成功返回void；runtime、socket、bind、listen或任务调度失败时返回RpcError
     * @note 返回成功时监听socket已经完成bind/listen；该函数不阻塞等待accept循环结束
     */
    std::expected<void, RpcError> start() {
        return m_core.start(
            m_config.host,
            m_config.port,
            m_config.backlog,
            "server",
            [this](GHandle handle, Scheduler* scheduler, bool pre_counted) {
                return handle_connection(handle, scheduler, pre_counted);
            });
    }

    /**
     * @brief 请求非阻塞停止服务器（可在 m_runtime 内部协程安全调用）
     * @return 本次调用是否首次从运行态切换到停止态
     */
    bool request_stop() noexcept {
        return m_core.request_stop();
    }

    /**
     * @brief 停止服务器
     * @return 无返回值
     */
    void stop() {
        m_core.stop("server", m_config.port);
    }

    /**
     * @brief 检查是否运行中
     * @return 正在运行时返回 true，否则返回 false
     */
    bool is_running() const noexcept {
        return m_core.is_running();
    }

    [[nodiscard]] uint16_t bound_port() const noexcept {
        return m_core.bound_port();
    }

    /**
     * @brief 获取Runtime
     * @return Runtime& 引用
     */
    Runtime& runtime() noexcept { return m_core.runtime(); }

    /**
     * @brief 获取最近一次异步运行错误（若有）
     * @return 最近一次异步运行错误；无错误时为 std::nullopt
     * @note 线程安全诊断快照；启动失败必须读取start()返回值。
     */
    std::optional<RpcError> last_error() const noexcept {
        return m_core.last_error();
    }

private:
    static constexpr size_t kRouteCacheSize = 8;
    static constexpr size_t kRouteStringReserve = 32;
    static constexpr uint64_t kFnvOffset = detail::RpcServiceRegistry::kFnvOffset;
    static constexpr uint64_t kFnvPrime = detail::RpcServiceRegistry::kFnvPrime;

    struct RouteCacheEntry {
        uint64_t route_hash = 0;
        std::string service_name;
        std::string method_name;
        RpcCallMode call_mode = RpcCallMode::UNARY;
        RpcMethodHandler* handler = nullptr;
    };

    static uint64_t hash_append(uint64_t hash, std::string_view str) {
        return detail::RpcServiceRegistry::hash_append(hash, str);
    }

    static uint64_t build_route_hash(std::string_view service_name,
                                   std::string_view method_name,
                                   RpcCallMode call_mode) {
        uint64_t hash = kFnvOffset;
        hash = hash_append(hash, service_name);
        hash ^= 0xffu;
        hash *= kFnvPrime;
        hash = hash_append(hash, method_name);
        hash ^= static_cast<uint64_t>(call_mode);
        hash *= kFnvPrime;
        return hash;
    }

    static bool route_cache_hit(const RouteCacheEntry& entry,
                              const RpcRequest& request,
                              uint64_t route_hash) {
        return entry.handler != nullptr &&
               entry.route_hash == route_hash &&
               entry.call_mode == request.call_mode() &&
               entry.service_name == request.service_name() &&
               entry.method_name == request.method_name();
    }

    static bool route_cache_key_match(const RouteCacheEntry& entry,
                                   const RpcRequest& request,
                                   uint64_t route_hash) {
        return entry.route_hash == route_hash &&
               entry.call_mode == request.call_mode() &&
               entry.service_name == request.service_name() &&
               entry.method_name == request.method_name();
    }

    static void assign_cached_string(std::string& cache_value, std::string_view incoming) {
        if (std::string_view(cache_value) == incoming) {
            return;
        }

        if (cache_value.capacity() < incoming.size()) {
            size_t target_capacity = cache_value.capacity() == 0 ? kRouteStringReserve : cache_value.capacity();
            while (target_capacity < incoming.size()) {
                target_capacity <<= 1;
            }
            cache_value.reserve(target_capacity);
        }

        cache_value.assign(incoming.data(), incoming.size());
    }

    RpcMethodHandler* find_cached_handler(const RpcRequest& request,
                                        uint64_t route_hash,
                                        std::array<RouteCacheEntry, kRouteCacheSize>& route_cache,
                                        RouteCacheEntry*& last_hit) const {
        if (last_hit != nullptr && route_cache_hit(*last_hit, request, route_hash)) {
            return last_hit->handler;
        }

        for (auto& entry : route_cache) {
            if (route_cache_hit(entry, request, route_hash)) {
                last_hit = &entry;
                return entry.handler;
            }
        }

        return nullptr;
    }

    void update_route_cache(const RpcRequest& request,
                          uint64_t route_hash,
                          RpcMethodHandler* handler,
                          std::array<RouteCacheEntry, kRouteCacheSize>& route_cache,
                          size_t& route_cache_cursor,
                          RouteCacheEntry*& last_hit) const {
        for (auto& entry : route_cache) {
            if (route_cache_key_match(entry, request, route_hash)) {
                entry.handler = handler;
                last_hit = &entry;
                return;
            }
        }

        auto& slot = route_cache[route_cache_cursor];
        route_cache_cursor = (route_cache_cursor + 1) % kRouteCacheSize;
        slot.route_hash = route_hash;
        assign_cached_string(slot.service_name, request.service_name());
        assign_cached_string(slot.method_name, request.method_name());
        slot.call_mode = request.call_mode();
        slot.handler = handler;
        last_hit = &slot;
    }

    std::expected<RpcMethodHandler*, RpcErrorCode> resolve_method_handler(const RpcRequest& request) const noexcept {
        return m_services.resolve_method_handler(request);
    }

    std::expected<RpcStreamHandler*, RpcErrorCode> resolve_stream_handler(const StreamInitRequest& init_req) const noexcept {
        return m_services.resolve_stream_handler(init_req);
    }

    Task<void> handle_stream_connection(RpcConn& conn) {
        auto& socket = conn.socket();
        auto& ring_buffer = conn.ring_buffer();
        StreamReader reader(ring_buffer, socket, m_config.stream_limits);

        while (is_running()) {
            StreamMessage init_frame;
            auto recv_result = co_await reader.get_message(init_frame);
            if (!recv_result.has_value()) {
                const RpcError& recv_err = recv_result.error();
                record_last_error(recv_err);
                RPC_LOG_WARN("[server] [stream] [recv-fail]",
                             "code={} error={}",
                             static_cast<int>(recv_err.code()),
                             recv_err.message());
                co_return;
            }

            const uint32_t stream_id = init_frame.stream_id();
            RpcStream stream(socket, ring_buffer, stream_id, m_config.stream_limits);

            if (init_frame.message_type() != RpcMessageType::STREAM_INIT) {
                record_last_error(RpcErrorCode::kInvalidRequest);
                auto cancel_result = co_await stream.send_cancel();
                if (!cancel_result.has_value()) {
                    record_last_error(cancel_result.error());
                    co_return;
                }
                continue;
            }

            StreamInitRequest init_req;
            if (!init_req.deserialize_body(init_frame.payload().data(), init_frame.payload().size())) {
                record_last_error(RpcErrorCode::kInvalidRequest);
                auto cancel_result = co_await stream.send_cancel();
                if (!cancel_result.has_value()) {
                    record_last_error(cancel_result.error());
                    co_return;
                }
                continue;
            }

            if (m_config.interceptor) {
                RpcRequest intercept_req(stream_id, init_req.service_name(), init_req.method_name());
                intercept_req.call_mode(RpcCallMode::BIDI_STREAMING);
                auto intercept_decision = m_config.interceptor(intercept_req);
                if (!intercept_decision.has_value()) {
                    record_last_error(intercept_decision.error());
                    RPC_LOG_WARN("[server] [stream] [intercept-rejected]",
                                 "stream_id={} service={} method={} code={}",
                                 stream_id,
                                 init_req.service_name(),
                                 init_req.method_name(),
                                 static_cast<int>(intercept_decision.error().code()));
                    auto cancel_result = co_await stream.send_cancel();
                    if (!cancel_result.has_value()) {
                        record_last_error(cancel_result.error());
                        co_return;
                    }
                    continue;
                }
            }

            auto handler_result = resolve_stream_handler(init_req);
            if (!handler_result.has_value()) {
                record_last_error(handler_result.error());
                RPC_LOG_WARN("[server] [stream] [route-not-found]",
                             "stream_id={} service={} method={} code={}",
                             stream_id,
                             init_req.service_name(),
                             init_req.method_name(),
                             static_cast<int>(handler_result.error()));
                auto cancel_result = co_await stream.send_cancel();
                if (!cancel_result.has_value()) {
                    record_last_error(cancel_result.error());
                    co_return;
                }
                continue;
            }

            stream.set_route(init_req.service_name(), init_req.method_name());

            auto send_result = co_await stream.send_init_ack();
            if (!send_result.has_value()) {
                record_last_error(send_result.error());
                co_return;
            }

            auto* handler = handler_result.value();
            auto handler_res = co_await (*handler)(stream);
            if (!handler_res.has_value()) {
                const RpcError err(RpcErrorCode::kInternalError, handler_res.error().message());
                record_last_error(err);
                RPC_LOG_WARN("[server] [stream] [handler-fail]",
                             "stream_id={} service={} method={} error={}",
                             stream_id,
                             init_req.service_name(),
                             init_req.method_name(),
                             err.message());
                co_return;
            }
        }
        co_return;
    }

    struct InFlightSlot {
        std::vector<char> body_storage;
        RpcRequest request;
        RpcResponse response;
        std::optional<RpcContext> ctx;
    };

    struct PendingInFlightHandoff {
        std::unique_ptr<InFlightSlot> slot;
        JoinHandle<void> handle;
    };

    struct ConnPipelineState {
        static constexpr size_t kMaxRetainedSlotBufferCapacity = 64 * 1024;

        RpcConn* conn = nullptr;
        Scheduler* scheduler = nullptr;
        std::vector<char> write_buf;
        std::vector<char> sending_buf;
        size_t write_offset = 0;
        std::vector<std::unique_ptr<InFlightSlot>> free_slots;
        std::deque<PendingInFlightHandoff> pending_handoffs;
        AsyncWaiter<void>* capacity_waiter = nullptr;
        AsyncWaiter<void>* drained_waiter = nullptr;
        size_t in_flight = 0;
        bool reading_batch = false;
        bool write_in_progress = false;
        bool conn_failed = false;

        bool busy() const noexcept {
            return in_flight != 0 || write_in_progress;
        }

        void notify_if_drained() {
            if (!busy() && drained_waiter != nullptr) {
                auto* waiter = std::exchange(drained_waiter, nullptr);
                if (!waiter->notify()) {
                    RPC_LOG_DEBUG("[server] [pipeline] [drained-already-notified]",
                                  "fd={}", conn->socket().handle().fd);
                }
            }
        }

        bool has_pending_writes() const noexcept {
            return write_offset < write_buf.size();
        }

        size_t pending_write_bytes() const noexcept {
            return write_offset < write_buf.size() ? (write_buf.size() - write_offset) : 0;
        }

        void clear_write_buf() noexcept {
            write_buf.clear();
            write_offset = 0;
        }

        std::unique_ptr<InFlightSlot> acquire_slot() {
            if (!free_slots.empty()) {
                auto slot = std::move(free_slots.back());
                free_slots.pop_back();
                return slot;
            }
            return std::make_unique<InFlightSlot>();
        }

        void recycle_slot(std::unique_ptr<InFlightSlot> slot) {
            if (!slot) {
                return;
            }
            slot->ctx.reset();
            if (slot->body_storage.capacity() > kMaxRetainedSlotBufferCapacity) {
                std::vector<char>().swap(slot->body_storage);
            } else {
                slot->body_storage.clear();
            }
            slot->request.shrink_payload_if_oversized(kMaxRetainedSlotBufferCapacity);
            slot->response.shrink_payload_if_oversized(kMaxRetainedSlotBufferCapacity);
            if (free_slots.size() < 64) {
                free_slots.push_back(std::move(slot));
            }
        }
    };

    void abort_connection_socket(ConnPipelineState& state) noexcept {
        detail::RpcServerCore::shutdown_raw_fd(state.conn->socket().handle().fd);
    }

    void handle_pipeline_flush_failure(ConnPipelineState& state,
                                       const galay::kernel::detail::TaskResultError& err) {
        const RpcError flush_err(RpcErrorCode::kInternalError, err.message());
        record_last_error(flush_err);
        RPC_LOG_WARN("[server] [send] [flush-task-fail]",
                     "code={} error={}",
                     static_cast<int>(flush_err.code()),
                     flush_err.message());
        state.sending_buf.clear();
        state.clear_write_buf();
        state.write_in_progress = false;
        state.conn_failed = true;
        abort_connection_socket(state);
    }

    bool try_flush_write_buf_inline(ConnPipelineState& state) noexcept {
        if (state.write_in_progress || state.conn_failed || !state.has_pending_writes()) {
            if (!state.has_pending_writes() && !state.write_buf.empty()) {
                state.clear_write_buf();
            }
            return !state.has_pending_writes();
        }
        const int fd = state.conn->socket().handle().fd;
        if (fd < 0) {
            return false;
        }
        size_t sent = state.write_offset;
        const size_t total = state.write_buf.size();
        while (sent < total) {
            const ssize_t n = ::send(
                fd,
                state.write_buf.data() + sent,
                total - sent,
                MSG_DONTWAIT | MSG_NOSIGNAL);
            if (n > 0) {
                sent += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                state.write_offset = sent;
                return false;
            }
            const int send_errno = n == 0 ? 0 : errno;
            const RpcError send_err = RpcError::from(
                IOError(kSendFailed, static_cast<uint32_t>(send_errno)),
                RpcErrorCode::kInternalError);
            record_last_error(send_err);
            state.clear_write_buf();
            state.conn_failed = true;
            abort_connection_socket(state);
            return true;
        }
        state.clear_write_buf();
        return true;
    }

    Task<void> flush_pipeline_writes(ConnPipelineState* state) {
        if (state->write_in_progress || state->conn_failed || !state->has_pending_writes()) {
            if (!state->has_pending_writes() && !state->write_buf.empty()) {
                state->clear_write_buf();
            }
            co_return;
        }
        state->write_in_progress = true;

        while (state->has_pending_writes() && !state->conn_failed) {
            state->sending_buf.clear();
            size_t sent = std::exchange(state->write_offset, 0);
            std::swap(state->write_buf, state->sending_buf);

            while (sent < state->sending_buf.size()) {
                auto sr = co_await state->conn->socket().send(
                    state->sending_buf.data() + sent,
                    state->sending_buf.size() - sent);
                if (!sr.has_value() || sr.value() == 0) {
                    const RpcError send_err = sr.has_value()
                        ? RpcError::from(IOError(kSendFailed, 0), RpcErrorCode::kInternalError)
                        : RpcError::from(sr.error(), RpcErrorCode::kInternalError);
                    record_last_error(send_err);
                    RPC_LOG_WARN("[server] [send] [fail]",
                                 "code={} error={}",
                                 static_cast<int>(send_err.code()),
                                 send_err.message());
                    state->sending_buf.clear();
                    state->clear_write_buf();
                    state->conn_failed = true;
                    abort_connection_socket(*state);
                    break;
                }
                sent += sr.value();
            }
            state->sending_buf.clear();
        }

        state->write_in_progress = false;
        state->notify_if_drained();
        co_return;
    }

    Task<void> complete_inflight_request(ConnPipelineState* state) {
        if (state == nullptr || state->pending_handoffs.empty()) {
            co_return;
        }
        PendingInFlightHandoff handoff = std::move(state->pending_handoffs.front());
        state->pending_handoffs.pop_front();
        std::unique_ptr<InFlightSlot> slot = std::move(handoff.slot);
        JoinHandle<void> handle = std::move(handoff.handle);

        auto join_res = co_await std::move(handle);
        if (!join_res.has_value()) {
            record_last_error(RpcError(RpcErrorCode::kInternalError, join_res.error().message()));
            slot->response.error_code(RpcErrorCode::kInternalError);
        }
        slot->ctx.reset();

        if (!state->conn_failed) {
            auto appended = slot->response.append_serialized(state->write_buf);
            if (!appended.has_value()) {
                record_last_error(appended.error());
                state->conn_failed = true;
                abort_connection_socket(*state);
            }
        }

        state->recycle_slot(std::move(slot));
        --state->in_flight;

        if (state->capacity_waiter != nullptr) {
            auto* waiter = state->capacity_waiter;
            state->capacity_waiter = nullptr;
            if (!waiter->notify()) {
                RPC_LOG_DEBUG("[server] [pipeline] [capacity-already-notified]",
                              "fd={}",
                              state->conn->socket().handle().fd);
            }
        }
        if (!state->reading_batch &&
            !state->conn_failed &&
            !state->write_in_progress &&
            state->has_pending_writes() &&
            state->scheduler != nullptr) {
            if (!try_flush_write_buf_inline(*state) && !state->conn_failed) {
                if (!schedule_task_immediately(state->scheduler, flush_pipeline_writes(state))) {
                    state->conn_failed = true;
                    abort_connection_socket(*state);
                }
            }
        }
        state->notify_if_drained();
        co_return;
    }

    /**
     * @brief 处理连接
     * @param handle 句柄
     * @param scheduler 连接所属 IO 调度器
     * @return 执行该操作的协程任务，完成后无结果值
     */
    Task<void> handle_connection(GHandle handle,
                                 Scheduler* scheduler = nullptr,
                                 bool pre_counted = false) {
        detail::RpcServerCore::ActiveTaskGuard task_guard{m_core.active_tasks(), pre_counted};
        if (scheduler == nullptr) {
            scheduler = galay::kernel::detail::current_scheduler();
        }
        RpcConn conn(handle, RpcReaderSetting{}, m_config.ring_buffer_size);
        if (m_config.tcp_no_delay) {
            auto nodelay_result = conn.socket().option().handle_tcp_no_delay();
            if (!nodelay_result) {
                RPC_LOG_WARN("[server] [socket] [nodelay-fail]",
                             "error={}",
                             nodelay_result.error().message());
            }
        }

        detail::RpcServerCore::TrackedFd fd_guard(m_core.find_running_fd_lane(), conn.socket().handle().fd);
        if (!fd_guard.active()) {
            auto close_result = co_await conn.close();
            if (!close_result) {
                record_last_error(RpcError::from(close_result.error()));
            }
            co_return;
        }

        std::array<RouteCacheEntry, kRouteCacheSize> route_cache{};
        for (auto& entry : route_cache) {
            entry.service_name.reserve(kRouteStringReserve);
            entry.method_name.reserve(kRouteStringReserve);
        }
        size_t route_cache_cursor = 0;
        RouteCacheEntry* last_hit = nullptr;

        ConnPipelineState state;
        state.conn = &conn;
        state.scheduler = scheduler;
        state.write_buf.reserve(4096);
        state.sending_buf.reserve(4096);

        static constexpr size_t kWriteFlushThreshold = 64 * 1024;
        const size_t max_in_flight = std::max<size_t>(1, m_config.max_in_flight_per_connection);

        auto& rb = conn.ring_buffer();
        bool switch_to_stream = false;

        while (is_running() && !state.conn_failed && !switch_to_stream) {
            state.reading_batch = true;
            // 批量排空 RingBuffer 中所有已就绪的完整帧，支持单连接并发挂起与乱序回包。
            while (is_running() && !state.conn_failed) {
                while (state.in_flight >= max_in_flight &&
                       !state.conn_failed &&
                       is_running()) {
                    state.reading_batch = false;
                    if (state.has_pending_writes() && !state.write_in_progress) {
                        auto flush_res = co_await flush_pipeline_writes(&state);
                        if (!flush_res.has_value()) {
                            handle_pipeline_flush_failure(state, flush_res.error());
                        }
                        if (state.conn_failed || state.in_flight < max_in_flight) {
                            state.reading_batch = true;
                            break;
                        }
                    }
                    AsyncWaiter<void> waiter;
                    state.capacity_waiter = &waiter;
                    auto wait_res = co_await waiter.wait();
                    state.capacity_waiter = nullptr;
                    state.reading_batch = true;
                    if (!wait_res.has_value()) {
                        record_last_error(
                            RpcError::from(wait_res.error(), RpcErrorCode::kInternalError));
                        state.conn_failed = true;
                        break;
                    }
                }
                if (state.conn_failed || !is_running()) {
                    break;
                }

                const size_t readable = rb.readable();
                if (readable < RPC_HEADER_SIZE) {
                    break;
                }

                std::array<struct iovec, 2> read_iovecs{};
                const size_t iov_count = rb.get_read_iovecs(read_iovecs);
                const std::span<const struct iovec> read_span(read_iovecs.data(), iov_count);

                char header_buf[RPC_HEADER_SIZE];
                const char* header_ptr = nullptr;
                if (iov_count > 0 && read_iovecs[0].iov_len >= RPC_HEADER_SIZE) {
                    header_ptr = static_cast<const char*>(read_iovecs[0].iov_base);
                } else {
                    detail::copy_from_iovecs(read_span, 0, header_buf, RPC_HEADER_SIZE);
                    header_ptr = header_buf;
                }

                RpcHeader header;
                if (!header.deserialize(header_ptr)) {
                    record_last_error(RpcErrorCode::kInvalidRequest);
                    state.conn_failed = true;
                    break;
                }

                if (header.m_type == static_cast<uint8_t>(RpcMessageType::HEARTBEAT)) {
                    rb.consume(RPC_HEADER_SIZE);
                    const size_t base = state.write_buf.size();
                    state.write_buf.resize(base + RPC_HEADER_SIZE);
                    RpcHeader hb_reply;
                    hb_reply.m_type = static_cast<uint8_t>(RpcMessageType::HEARTBEAT);
                    hb_reply.m_request_id = header.m_request_id;
                    hb_reply.m_body_length = 0;
                    hb_reply.serialize(state.write_buf.data() + base);
                    if (state.pending_write_bytes() >= kWriteFlushThreshold && !state.write_in_progress) {
                        state.reading_batch = false;
                        auto flush_res = co_await flush_pipeline_writes(&state);
                        state.reading_batch = true;
                        if (!flush_res.has_value()) {
                            handle_pipeline_flush_failure(state, flush_res.error());
                            break;
                        }
                        if (state.conn_failed) {
                            break;
                        }
                    }
                    continue;
                }

                if (header.m_type >= static_cast<uint8_t>(RpcMessageType::STREAM_INIT) &&
                    header.m_type <= static_cast<uint8_t>(RpcMessageType::STREAM_CANCEL)) {
                    switch_to_stream = true;
                    break;
                }

                if (header.m_type != static_cast<uint8_t>(RpcMessageType::REQUEST)) {
                    record_last_error(RpcErrorCode::kInvalidRequest);
                    state.conn_failed = true;
                    break;
                }

                if (header.m_body_length > RPC_MAX_BODY_SIZE) {
                    record_last_error(RpcErrorCode::kInvalidRequest);
                    state.conn_failed = true;
                    break;
                }
                if ((header.m_reserved & static_cast<uint8_t>(~RPC_RESERVED_KNOWN_MASK)) != 0) {
                    record_last_error(RpcErrorCode::kInvalidRequest);
                    state.conn_failed = true;
                    break;
                }

                const size_t frame_size = RPC_HEADER_SIZE + header.m_body_length;
                const bool has_metadata = (header.m_reserved & RPC_RESERVED_METADATA) != 0;

                if (readable < frame_size && frame_size <= rb.capacity()) {
                    // 帧不完整，等待下一次 readv。
                    break;
                }

                auto slot = state.acquire_slot();
                slot->request.request_id(header.m_request_id);
                slot->request.call_mode(rpc_decode_call_mode(header.m_flags));
                slot->request.end_of_stream(rpc_is_end_stream(header.m_flags));

                bool parsed = false;
                if (readable >= frame_size) {
                    if (iov_count > 0 && read_iovecs[0].iov_len >= frame_size) {
                        const auto* body = static_cast<const char*>(read_iovecs[0].iov_base) + RPC_HEADER_SIZE;
                        parsed = slot->request.deserialize_body(body, header.m_body_length, has_metadata);
                    } else {
                        slot->body_storage.resize(header.m_body_length);
                        detail::copy_from_iovecs(read_span, RPC_HEADER_SIZE, slot->body_storage.data(), header.m_body_length);
                        parsed = slot->request.deserialize_body_view(
                            slot->body_storage.data(), header.m_body_length, has_metadata);
                    }
                    rb.consume(frame_size);
                } else {
                    // 超出 RingBuffer 容量的超大请求：先刷出已有响应，再流式读满 slot->body_storage。
                    if (state.has_pending_writes() && !state.write_in_progress) {
                        state.reading_batch = false;
                        auto flush_res = co_await flush_pipeline_writes(&state);
                        state.reading_batch = true;
                        if (!flush_res.has_value()) {
                            handle_pipeline_flush_failure(state, flush_res.error());
                        }
                        if (state.conn_failed) {
                            state.recycle_slot(std::move(slot));
                            break;
                        }
                    }
                    rb.consume(RPC_HEADER_SIZE);
                    const size_t body_len = static_cast<size_t>(header.m_body_length);
                    const size_t avail = std::min(body_len, rb.readable());
                    detail::prepare_progressive_oversized_buffer(slot->body_storage, body_len, avail);
                    size_t filled = 0;
                    if (avail > 0) {
                        std::array<struct iovec, 2> rem_iovs{};
                        const size_t rem_cnt = rb.get_read_iovecs(rem_iovs);
                        detail::copy_from_iovecs(
                            std::span<const struct iovec>(rem_iovs.data(), rem_cnt),
                            0,
                            slot->body_storage.data(),
                            avail);
                        rb.consume(avail);
                        filled = avail;
                    }
                    state.reading_batch = false;
                    while (filled < body_len && is_running()) {
                        if (filled == slot->body_storage.size()) {
                            const size_t next_cap = std::min(
                                body_len,
                                std::max(detail::kRpcOversizedInitialAlloc, slot->body_storage.size() * 2));
                            slot->body_storage.resize(next_cap);
                        }
                        auto r = co_await conn.socket().recv(
                            slot->body_storage.data() + filled,
                            slot->body_storage.size() - filled);
                        if (!r.has_value()) {
                            record_last_error(detail::map_rpc_read_error(r.error()));
                            state.conn_failed = true;
                            break;
                        }
                        if (r.value() == 0) {
                            record_last_error(RpcErrorCode::kConnectionClosed);
                            state.conn_failed = true;
                            break;
                        }
                        filled += r.value();
                    }
                    state.reading_batch = true;
                    if (state.conn_failed || !is_running()) {
                        state.recycle_slot(std::move(slot));
                        break;
                    }
                    parsed = slot->request.deserialize_body_view(
                        slot->body_storage.data(), header.m_body_length, has_metadata);
                }

                if (!parsed) {
                    state.recycle_slot(std::move(slot));
                    record_last_error(RpcErrorCode::kDeserializationError);
                    state.conn_failed = true;
                    break;
                }

                slot->response.reset(
                    slot->request.request_id(), slot->request.call_mode(), true, RpcErrorCode::kOk);

                RpcMethodHandler* handler = nullptr;
                std::expected<void, RpcError> intercept_result{};
                if (m_config.interceptor) {
                    intercept_result = m_config.interceptor(slot->request);
                }
                if (!intercept_result.has_value()) {
                    slot->response.error_code(intercept_result.error().code());
                    if (!intercept_result.error().message().empty()) {
                        slot->response.payload(
                            intercept_result.error().message().data(),
                            intercept_result.error().message().size());
                    }
                } else {
                    const uint64_t route_hash = build_route_hash(slot->request.service_name(),
                                                                 slot->request.method_name(),
                                                                 slot->request.call_mode());
                    handler = find_cached_handler(slot->request,
                                                  route_hash,
                                                  route_cache,
                                                  last_hit);
                    if (handler == nullptr) {
                        auto resolve_result = resolve_method_handler(slot->request);
                        if (!resolve_result.has_value()) {
                            slot->response.error_code(resolve_result.error());
                            RPC_LOG_WARN("[server] [route] [not-found]",
                                         "service={} method={} mode={} code={}",
                                         slot->request.service_name(),
                                         slot->request.method_name(),
                                         static_cast<int>(slot->request.call_mode()),
                                         static_cast<int>(resolve_result.error()));
                        } else {
                            handler = resolve_result.value();
                            update_route_cache(slot->request,
                                               route_hash,
                                               handler,
                                               route_cache,
                                               route_cache_cursor,
                                               last_hit);
                        }
                    }
                }

                if (handler == nullptr) {
                    auto appended = slot->response.append_serialized(state.write_buf);
                    state.recycle_slot(std::move(slot));
                    if (!appended.has_value()) {
                        record_last_error(appended.error());
                        state.conn_failed = true;
                        break;
                    }
                } else {
                    slot->ctx.emplace(slot->request, slot->response);
                    Task<void> handler_task = (*handler)(*slot->ctx);
                    TaskRef raw_ref = galay::kernel::detail::TaskAccess::detach_task(std::move(handler_task));
                    JoinHandle<void> handle(raw_ref);
                    if (scheduler == nullptr || !scheduler->schedule_immediately(std::move(raw_ref))) {
                        slot->ctx.reset();
                        state.recycle_slot(std::move(slot));
                        record_last_error(
                            RpcError(RpcErrorCode::kInternalError, "Failed to dispatch RPC handler"));
                        state.conn_failed = true;
                        break;
                    }
                    if (handle.done()) {
                        auto join_res = handle.join();
                        if (!join_res.has_value()) {
                            record_last_error(
                                RpcError(RpcErrorCode::kInternalError, join_res.error().message()));
                            slot->response.error_code(RpcErrorCode::kInternalError);
                        }
                        slot->ctx.reset();
                        auto appended = slot->response.append_serialized(state.write_buf);
                        state.recycle_slot(std::move(slot));
                        if (!appended.has_value()) {
                            record_last_error(appended.error());
                            state.conn_failed = true;
                            break;
                        }
                    } else {
                        ++state.in_flight;
                        Task<void> completion_task = complete_inflight_request(&state);
                        state.pending_handoffs.push_back(
                            PendingInFlightHandoff{std::move(slot), std::move(handle)});
                        if (!schedule_task_immediately(scheduler, std::move(completion_task))) {
                            PendingInFlightHandoff failed_handoff =
                                std::move(state.pending_handoffs.back());
                            state.pending_handoffs.pop_back();
                            state.reading_batch = false;
                            // handler_task 已被调度并持有 *slot->ctx 引用；必须等待其结束后再释放 slot，杜绝 UAF。
                            auto join_res = co_await std::move(failed_handoff.handle);
                            (void)join_res;
                            failed_handoff.slot->ctx.reset();
                            state.recycle_slot(std::move(failed_handoff.slot));
                            --state.in_flight;
                            record_last_error(
                                RpcError(RpcErrorCode::kInternalError, "Failed to dispatch RPC handler"));
                            state.conn_failed = true;
                            break;
                        }
                    }
                }

                if (state.pending_write_bytes() >= kWriteFlushThreshold && !state.write_in_progress) {
                    if (!try_flush_write_buf_inline(state) && !state.conn_failed) {
                        state.reading_batch = false;
                        auto flush_res = co_await flush_pipeline_writes(&state);
                        state.reading_batch = true;
                        if (!flush_res.has_value()) {
                            handle_pipeline_flush_failure(state, flush_res.error());
                        }
                    }
                    if (state.conn_failed) {
                        break;
                    }
                }
            }
            state.reading_batch = false;

            if (state.has_pending_writes() && !state.write_in_progress && !state.conn_failed) {
                if (!try_flush_write_buf_inline(state) && !state.conn_failed) {
                    auto flush_res = co_await flush_pipeline_writes(&state);
                    if (!flush_res.has_value()) {
                        handle_pipeline_flush_failure(state, flush_res.error());
                    }
                }
            }
            if (switch_to_stream || state.conn_failed || !is_running()) {
                break;
            }

            std::array<struct iovec, 2> write_iovecs{};
            const size_t write_iov_count = rb.get_write_iovecs(write_iovecs);
            if (write_iov_count == 0) {
                record_last_error(
                    RpcError(RpcErrorCode::kInternalError, "No writable ring buffer space"));
                break;
            }

            auto read_result = co_await conn.socket().readv(
                std::span<const struct iovec>(write_iovecs.data(), write_iov_count));
            if (!read_result.has_value()) {
                if (!state.conn_failed) {
                    RpcError read_err = detail::map_rpc_read_error(read_result.error());
                    record_last_error(read_err);
                    RPC_LOG_WARN("[server] [recv] [fail]",
                                 "code={} error={}",
                                 static_cast<int>(read_err.code()),
                                 read_err.message());
                }
                break;
            }
            if (read_result.value() == 0) {
                record_last_error(RpcError(RpcErrorCode::kConnectionClosed, "Connection closed"));
                break;
            }
            rb.produce(read_result.value());
        }

        // 等待连接上所有已派发的在途协程与写出缓冲排空后再关闭连接，杜绝悬垂引用。
        while (state.busy()) {
            AsyncWaiter<void> waiter;
            state.drained_waiter = &waiter;
            auto wait_res = co_await waiter.wait();
            state.drained_waiter = nullptr;
            if (!wait_res.has_value()) {
                record_last_error(
                    RpcError::from(wait_res.error(), RpcErrorCode::kInternalError));
                state.conn_failed = true;
                abort_connection_socket(state);
            }
        }
        if (!state.conn_failed && state.has_pending_writes()) {
            auto flush_res = co_await flush_pipeline_writes(&state);
            if (!flush_res.has_value()) {
                handle_pipeline_flush_failure(state, flush_res.error());
            }
        }

        if (switch_to_stream && !state.conn_failed && is_running()) {
            auto stream_res = co_await handle_stream_connection(conn);
            if (!stream_res.has_value()) {
                const RpcError stream_err(RpcErrorCode::kInternalError, stream_res.error().message());
                record_last_error(stream_err);
                RPC_LOG_WARN("[server] [stream] [fail]",
                             "code={} error={}",
                             static_cast<int>(stream_err.code()),
                             stream_err.message());
            }
        }

        fd_guard.release();
        auto close_result = co_await conn.close();
        if (!close_result) {
            RpcError close_err = RpcError::from(close_result.error());
            record_last_error(close_err);
            RPC_LOG_WARN("[server] [close] [fail]",
                         "error={}",
                         close_err.message());
        }
        co_return;
    }

    void record_last_error(RpcErrorCode code) noexcept {
        m_core.record_last_error(code);
    }

    void record_last_error(const RpcError& err) noexcept {
        m_core.record_last_error(err);
    }

    RpcServerConfig m_config;          ///< 服务器配置
    detail::RpcServiceRegistry m_services; ///< 无所有权、无分配服务注册表
    detail::RpcServerCore m_core;      ///< 共享服务端生命周期与运行时（最后声明，确保先销毁挂起协程）
};

inline RpcServer RpcServerBuilder::build() const { return RpcServer(m_config); }

} // namespace galay::rpc

#endif // GALAY_RPC_SERVER_H
