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
#include "rpc_service.h"
#include "rpc_conn.h"
#include "rpc_interceptor.h"
#include "../utils/runtime_compat.h"
#include "../../galay-kernel/core/runtime.h"
#include "../../galay-kernel/async/async_tcp.h"
#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <string_view>
#include <atomic>

#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif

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
    static constexpr size_t kMaxRegisteredServices = 64;  ///< 单个服务器最多注册的服务数

    /**
     * @brief 构造函数
     * @param config 服务器配置
     */
    explicit RpcServer(const RpcServerConfig& config)
        : m_config(config)
        , m_runtime(RuntimeBuilder()
                        .io_scheduler_count(resolve_io_scheduler_count(config.io_scheduler_count))
                        .parallel_scheduler_count(config.parallel_scheduler_count)
                        .apply_affinity(config.affinity)
                        .build()) {}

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
        if (m_running.load(std::memory_order_acquire)) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                            "Cannot register RPC service after server start"));
        }
        if (service.name().empty()) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                            "RPC service name is empty"));
        }
        const size_t initial_index = service_bucket_index(service.name());
        for (size_t probe = 0; probe < m_services.size(); ++probe) {
            RpcService*& slot = m_services[(initial_index + probe) % m_services.size()];
            if (slot == nullptr) {
                slot = &service;
                return {};
            }
            if (slot->name() == service.name()) {
                return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                                "Duplicate RPC service name"));
            }
        }
        return std::unexpected(RpcError(RpcErrorCode::kResourceExhausted,
                                        "RPC service registry capacity exceeded"));
    }

    /**
     * @brief 启动服务器
     * @return 成功返回void；runtime、socket、bind、listen或任务调度失败时返回RpcError
     * @note 返回成功时监听socket已经完成bind/listen；该函数不阻塞等待accept循环结束
     */
    std::expected<void, RpcError> start() {
        if (m_running.load(std::memory_order_acquire)) {
            return {};
        }
        RPC_LOG_INFO("[server] [start]",
                     "host={} port={} backlog={}",
                     m_config.host,
                     m_config.port,
                     m_config.backlog);
        m_last_error.reset();

        auto runtime_started = m_runtime.start();
        if (!runtime_started.has_value()) {
            RpcError error(RpcErrorCode::kInternalError,
                           runtime_started.error().message());
            RPC_LOG_ERROR("[server] [runtime] [start-fail]",
                          "error={}", error.message());
            return std::unexpected(std::move(error));
        }

        auto create_listener = [&](bool reuse_port) -> std::expected<AsyncTcpSocket, RpcError> {
            auto listener_result = AsyncTcpSocket::create(IPType::IPV4);
            if (!listener_result.has_value()) {
                return std::unexpected(RpcError::from(listener_result.error()));
            }
            AsyncTcpSocket sock = std::move(*listener_result);

            auto reuse_addr_result = sock.option().handle_reuse_addr();
            if (!reuse_addr_result.has_value()) {
                return std::unexpected(RpcError::from(reuse_addr_result.error()));
            }
            if (reuse_port) {
                auto reuse_port_result = sock.option().handle_reuse_port();
                if (!reuse_port_result.has_value()) {
                    return std::unexpected(RpcError::from(reuse_port_result.error()));
                }
            }
            auto non_block_result = sock.option().handle_non_block();
            if (!non_block_result.has_value()) {
                return std::unexpected(RpcError::from(non_block_result.error()));
            }

            Host host(IPType::IPV4, m_config.host, m_config.port);
            auto bind_result = sock.bind(host);
            if (!bind_result.has_value()) {
                return std::unexpected(RpcError::from(bind_result.error()));
            }
            auto listen_result = sock.listen(m_config.backlog);
            if (!listen_result.has_value()) {
                return std::unexpected(RpcError::from(listen_result.error()));
            }
            return sock;
        };

        m_listener_fds.clear();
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
                m_listener_fds.reserve(io_count);
                for (const auto& listener : listeners) {
                    m_listener_fds.push_back(listener.handle().fd);
                }
                m_running.store(true, std::memory_order_release);
                for (size_t i = 0; i < io_count; ++i) {
                    auto* scheduler = m_runtime.get_io_scheduler(i);
                    if (scheduler == nullptr ||
                        !schedule_task(scheduler, accept_loop(std::move(listeners[i]), scheduler))) {
                        RpcError error(RpcErrorCode::kInternalError,
                                       "Failed to schedule accept loop");
                        RPC_LOG_ERROR("[server] [schedule] [fail]", "accept-loop");
                        m_running.store(false, std::memory_order_release);
                        shutdown_listeners();
                        m_runtime.stop();
                        return std::unexpected(std::move(error));
                    }
                }
                return {};
            }
        }
#endif

        auto listener_result = create_listener(false);
        if (!listener_result.has_value()) {
            RpcError error = listener_result.error();
            RPC_LOG_ERROR("[server] [listen] [fail]",
                          "host={} port={} backlog={} error={}",
                          m_config.host,
                          m_config.port,
                          m_config.backlog,
                          error.message());
            m_runtime.stop();
            return std::unexpected(std::move(error));
        }

        m_listener_fds.push_back(listener_result->handle().fd);
        m_running.store(true, std::memory_order_release);
        auto* scheduler = m_runtime.get_next_io_scheduler();
        if (!schedule_task(scheduler, accept_loop(std::move(*listener_result), nullptr))) {
            RpcError error(RpcErrorCode::kInternalError,
                           "Failed to schedule accept loop");
            RPC_LOG_ERROR("[server] [schedule] [fail]", "accept-loop");
            m_running.store(false, std::memory_order_release);
            shutdown_listeners();
            m_runtime.stop();
            return std::unexpected(std::move(error));
        }
        return {};
    }

    /**
     * @brief 停止服务器
     * @return 无返回值
     */
    void stop() {
        if (m_running.exchange(false, std::memory_order_acq_rel)) {
            RPC_LOG_INFO("[server] [stop]", "port={}", m_config.port);
            shutdown_listeners();
            m_runtime.stop();
        }
    }

    /**
     * @brief 检查是否运行中
     * @return 正在运行时返回 true，否则返回 false
     */
    bool is_running() const {
        return m_running.load(std::memory_order_acquire);
    }

    /**
     * @brief 获取Runtime
     * @return Runtime& 引用
     */
    Runtime& runtime() { return m_runtime; }

    /**
     * @brief 获取最近一次异步运行错误（若有）
     * @return 最近一次异步运行错误；无错误时为 std::nullopt
     * @note 非线程安全，仅保留兼容诊断用途；启动失败必须读取start()返回值。
     */
    std::optional<RpcError> last_error() const {
        return m_last_error;
    }

private:
    static constexpr size_t kRouteCacheSize = 8;
    static constexpr size_t kRouteStringReserve = 32;
    static constexpr uint64_t kFnvOffset = 1469598103934665603ull;
    static constexpr uint64_t kFnvPrime = 1099511628211ull;

    struct RouteCacheEntry {
        uint64_t route_hash = 0;
        std::string service_name;
        std::string method_name;
        RpcCallMode call_mode = RpcCallMode::UNARY;
        RpcMethodHandler* handler = nullptr;
    };

    static uint64_t hash_append(uint64_t hash, std::string_view str) {
        for (unsigned char ch : str) {
            hash ^= static_cast<uint64_t>(ch);
            hash *= kFnvPrime;
        }
        return hash;
    }

    static size_t service_bucket_index(std::string_view service_name) {
        return static_cast<size_t>(hash_append(kFnvOffset, service_name) %
                                   kMaxRegisteredServices);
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

    std::expected<RpcMethodHandler*, RpcErrorCode> resolve_method_handler(const RpcRequest& request) {
        const size_t initial_index = service_bucket_index(request.service_name());
        for (size_t probe = 0; probe < m_services.size(); ++probe) {
            RpcService* service = m_services[(initial_index + probe) % m_services.size()];
            if (service == nullptr) {
                break;
            }
            if (service->name() == request.service_name()) {
                auto* handler = service->find_method(request.method_name(), request.call_mode());
                if (handler == nullptr) {
                    return std::unexpected(RpcErrorCode::kMethodNotFound);
                }
                return handler;
            }
        }
        return std::unexpected(RpcErrorCode::kServiceNotFound);
    }

    /**
     * @brief 接受连接循环
     * @param listener 监听 socket
     * @return 执行该操作的协程任务，完成后无结果值
     */
    Task<void> accept_loop(AsyncTcpSocket listener, Scheduler* pinned_scheduler) {
        while (m_running.load(std::memory_order_acquire)) {
            Host client_host;
            auto accept_result = co_await listener.accept(&client_host);
            if (!accept_result) {
                m_last_error = RpcError::from(accept_result.error());
                RPC_LOG_WARN("[server] [accept] [fail]",
                             "error={}",
                             m_last_error->message());
                continue;
            }

            // SO_REUSEPORT 模式下原地绑定到当前 IO 调度器，避免跨线程迁移；否则轮询分发。
            auto* scheduler = pinned_scheduler != nullptr
                ? pinned_scheduler
                : m_runtime.get_next_io_scheduler();
            if (!schedule_task(scheduler, handle_connection(accept_result.value()))) {
                m_last_error = RpcError(RpcErrorCode::kInternalError, "Failed to schedule connection handler");
                RPC_LOG_ERROR("[server] [schedule] [fail]", "connection-handler");
                GHandle accepted = accept_result.value();
                RpcConn conn(accepted, RpcReaderSetting{}, RpcWriterSetting{}, m_config.ring_buffer_size);
                auto close_result = co_await conn.close();
                if (!close_result) {
                    m_last_error = RpcError::from(close_result.error());
                    RPC_LOG_WARN("[server] [close] [fail]",
                                 "error={}",
                                 m_last_error->message());
                }
            }
        }

        auto close_result = co_await listener.close();
        if (!close_result) {
            m_last_error = RpcError::from(close_result.error());
            RPC_LOG_WARN("[server] [listener] [close-fail]",
                         "error={}",
                         m_last_error->message());
        }
        co_return;
    }

    /**
     * @brief 处理连接
     * @param handle 句柄
     * @return 执行该操作的协程任务，完成后无结果值
     */
    Task<void> handle_connection(GHandle handle) {
        RpcConn conn(handle, RpcReaderSetting{}, RpcWriterSetting{}, m_config.ring_buffer_size);
        if (m_config.tcp_no_delay) {
            auto nodelay_result = conn.socket().option().handle_tcp_no_delay();
            if (!nodelay_result) {
                RPC_LOG_WARN("[server] [socket] [nodelay-fail]",
                             "error={}",
                             nodelay_result.error().message());
            }
        }

        std::array<RouteCacheEntry, kRouteCacheSize> route_cache{};
        for (auto& entry : route_cache) {
            entry.service_name.reserve(kRouteStringReserve);
            entry.method_name.reserve(kRouteStringReserve);
        }
        size_t route_cache_cursor = 0;
        RouteCacheEntry* last_hit = nullptr;

        RpcRequest request;
        RpcResponse response;
        std::vector<char> body_scratch;
        std::vector<char> write_buf;
        write_buf.reserve(4096);

        static constexpr size_t kWriteFlushThreshold = 64 * 1024;

        auto& rb = conn.ring_buffer();
        bool conn_failed = false;

        while (m_running.load(std::memory_order_acquire) && !conn_failed) {
            // 批量排空 RingBuffer 中所有已就绪的完整帧，并将流水线响应合并写入 write_buf。
            while (m_running.load(std::memory_order_acquire)) {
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
                    m_last_error = RpcError(RpcErrorCode::kInvalidRequest, "Invalid header");
                    conn_failed = true;
                    break;
                }

                if (header.m_type == static_cast<uint8_t>(RpcMessageType::HEARTBEAT)) {
                    rb.consume(RPC_HEADER_SIZE);
                    const size_t base = write_buf.size();
                    write_buf.resize(base + RPC_HEADER_SIZE);
                    RpcHeader hb_reply;
                    hb_reply.m_type = static_cast<uint8_t>(RpcMessageType::HEARTBEAT);
                    hb_reply.m_request_id = header.m_request_id;
                    hb_reply.m_body_length = 0;
                    hb_reply.serialize(write_buf.data() + base);
                    if (write_buf.size() >= kWriteFlushThreshold) {
                        size_t sent = 0;
                        while (sent < write_buf.size()) {
                            auto sr = co_await conn.socket().send(write_buf.data() + sent, write_buf.size() - sent);
                            if (!sr.has_value() || sr.value() == 0) {
                                m_last_error = sr.has_value()
                                    ? RpcError::from(IOError(kSendFailed, 0), RpcErrorCode::kInternalError)
                                    : RpcError::from(sr.error(), RpcErrorCode::kInternalError);
                                write_buf.clear();
                                conn_failed = true;
                                break;
                            }
                            sent += sr.value();
                        }
                        write_buf.clear();
                        if (conn_failed) {
                            break;
                        }
                    }
                    continue;
                }

                if (header.m_type != static_cast<uint8_t>(RpcMessageType::REQUEST)) {
                    m_last_error = RpcError(RpcErrorCode::kInvalidRequest, "Unexpected RPC message type");
                    conn_failed = true;
                    break;
                }

                if (header.m_body_length > RPC_MAX_BODY_SIZE) {
                    m_last_error = RpcError(RpcErrorCode::kInvalidRequest, "Message too large");
                    conn_failed = true;
                    break;
                }
                if ((header.m_reserved & static_cast<uint8_t>(~RPC_RESERVED_KNOWN_MASK)) != 0) {
                    m_last_error = RpcError(RpcErrorCode::kInvalidRequest, "Unsupported request reserved bits");
                    conn_failed = true;
                    break;
                }

                const size_t frame_size = RPC_HEADER_SIZE + header.m_body_length;
                const bool has_metadata = (header.m_reserved & RPC_RESERVED_METADATA) != 0;
                request.request_id(header.m_request_id);
                request.call_mode(rpc_decode_call_mode(header.m_flags));
                request.end_of_stream(rpc_is_end_stream(header.m_flags));

                size_t deferred_rb_consume = 0;
                if (readable >= frame_size) {
                    bool parsed = false;
                    if (iov_count > 0 && read_iovecs[0].iov_len >= frame_size) {
                        const auto* base = static_cast<const char*>(read_iovecs[0].iov_base);
                        parsed = request.deserialize_body_view(base + RPC_HEADER_SIZE, header.m_body_length, has_metadata);
                    } else {
                        body_scratch.resize(header.m_body_length);
                        if (header.m_body_length > 0) {
                            detail::copy_from_iovecs(read_span, RPC_HEADER_SIZE, body_scratch.data(), header.m_body_length);
                        }
                        parsed = request.deserialize_body_view(body_scratch.data(), header.m_body_length, has_metadata);
                    }
                    if (!parsed) {
                        rb.consume(frame_size);
                        m_last_error = RpcError(RpcErrorCode::kDeserializationError, "Failed to parse request body");
                        conn_failed = true;
                        break;
                    }
                    deferred_rb_consume = frame_size;
                } else if (frame_size > rb.capacity()) {
                    // 超出 RingBuffer 容量的超大请求：先刷出已有响应，再流式读满 body_scratch。
                    if (!write_buf.empty()) {
                        size_t sent = 0;
                        while (sent < write_buf.size()) {
                            auto sr = co_await conn.socket().send(write_buf.data() + sent, write_buf.size() - sent);
                            if (!sr.has_value() || sr.value() == 0) {
                                m_last_error = sr.has_value()
                                    ? RpcError::from(IOError(kSendFailed, 0), RpcErrorCode::kInternalError)
                                    : RpcError::from(sr.error(), RpcErrorCode::kInternalError);
                                write_buf.clear();
                                conn_failed = true;
                                break;
                            }
                            sent += sr.value();
                        }
                        write_buf.clear();
                        if (conn_failed) {
                            break;
                        }
                    }
                    rb.consume(RPC_HEADER_SIZE);
                    body_scratch.resize(header.m_body_length);
                    size_t filled = 0;
                    const size_t avail = std::min(static_cast<size_t>(header.m_body_length), rb.readable());
                    if (avail > 0) {
                        std::array<struct iovec, 2> rem_iovs{};
                        const size_t rem_cnt = rb.get_read_iovecs(rem_iovs);
                        detail::copy_from_iovecs(
                            std::span<const struct iovec>(rem_iovs.data(), rem_cnt),
                            0,
                            body_scratch.data(),
                            avail);
                        rb.consume(avail);
                        filled = avail;
                    }
                    while (filled < header.m_body_length && m_running.load(std::memory_order_acquire)) {
                        auto r = co_await conn.socket().recv(
                            body_scratch.data() + filled,
                            header.m_body_length - filled);
                        if (!r.has_value()) {
                            m_last_error = detail::map_rpc_read_error(r.error());
                            conn_failed = true;
                            break;
                        }
                        if (r.value() == 0) {
                            m_last_error = RpcError(RpcErrorCode::kConnectionClosed, "Connection closed");
                            conn_failed = true;
                            break;
                        }
                        filled += r.value();
                    }
                    if (conn_failed || !m_running.load(std::memory_order_acquire)) {
                        break;
                    }
                    if (!request.deserialize_body_view(body_scratch.data(), header.m_body_length, has_metadata)) {
                        m_last_error = RpcError(RpcErrorCode::kDeserializationError, "Failed to parse request body");
                        conn_failed = true;
                        break;
                    }
                } else {
                    // 帧不完整，等待下一次 readv。
                    break;
                }

                // 复用 response 容量处理本次请求。
                response.reset(request.request_id(), request.call_mode(), true, RpcErrorCode::kOk);

                auto intercept_result = m_config.interceptor(request);
                if (!intercept_result.has_value()) {
                    response.error_code(intercept_result.error().code());
                } else {
                    const uint64_t route_hash = build_route_hash(request.service_name(),
                                                                 request.method_name(),
                                                                 request.call_mode());
                    RpcMethodHandler* handler = find_cached_handler(request,
                                                                    route_hash,
                                                                    route_cache,
                                                                    last_hit);
                    if (handler == nullptr) {
                        auto resolve_result = resolve_method_handler(request);
                        if (!resolve_result.has_value()) {
                            response.error_code(resolve_result.error());
                            RPC_LOG_WARN("[server] [route] [not-found]",
                                         "service={} method={} mode={} code={}",
                                         request.service_name(),
                                         request.method_name(),
                                         static_cast<int>(request.call_mode()),
                                         static_cast<int>(resolve_result.error()));
                        } else {
                            handler = resolve_result.value();
                            update_route_cache(request,
                                               route_hash,
                                               handler,
                                               route_cache,
                                               route_cache_cursor,
                                               last_hit);
                        }
                    }

                    if (handler != nullptr) {
                        RpcContext ctx(request, response);
                        co_await (*handler)(ctx);
                    }
                }

                if (deferred_rb_consume > 0) {
                    rb.consume(deferred_rb_consume);
                }

                auto appended = response.append_serialized(write_buf);
                if (!appended.has_value()) {
                    m_last_error = appended.error();
                    conn_failed = true;
                    break;
                }

                if (write_buf.size() >= kWriteFlushThreshold) {
                    size_t sent = 0;
                    while (sent < write_buf.size()) {
                        auto sr = co_await conn.socket().send(write_buf.data() + sent, write_buf.size() - sent);
                        if (!sr.has_value() || sr.value() == 0) {
                            m_last_error = sr.has_value()
                                ? RpcError::from(IOError(kSendFailed, 0), RpcErrorCode::kInternalError)
                                : RpcError::from(sr.error(), RpcErrorCode::kInternalError);
                            RPC_LOG_WARN("[server] [send] [fail]",
                                         "code={} error={}",
                                         static_cast<int>(m_last_error->code()),
                                         m_last_error->message());
                            write_buf.clear();
                            conn_failed = true;
                            break;
                        }
                        sent += sr.value();
                    }
                    write_buf.clear();
                    if (conn_failed) {
                        break;
                    }
                }
            }

            if (!write_buf.empty()) {
                size_t sent = 0;
                while (sent < write_buf.size()) {
                    auto sr = co_await conn.socket().send(write_buf.data() + sent, write_buf.size() - sent);
                    if (!sr.has_value() || sr.value() == 0) {
                        m_last_error = sr.has_value()
                            ? RpcError::from(IOError(kSendFailed, 0), RpcErrorCode::kInternalError)
                            : RpcError::from(sr.error(), RpcErrorCode::kInternalError);
                        RPC_LOG_WARN("[server] [send] [fail]",
                                     "code={} error={}",
                                     static_cast<int>(m_last_error->code()),
                                     m_last_error->message());
                        write_buf.clear();
                        conn_failed = true;
                        break;
                    }
                    sent += sr.value();
                }
                write_buf.clear();
            }
            if (conn_failed || !m_running.load(std::memory_order_acquire)) {
                break;
            }

            std::array<struct iovec, 2> write_iovecs{};
            const size_t write_iov_count = rb.get_write_iovecs(write_iovecs);
            if (write_iov_count == 0) {
                m_last_error = RpcError(RpcErrorCode::kInternalError, "No writable ring buffer space");
                break;
            }

            auto read_result = co_await conn.socket().readv(
                std::span<const struct iovec>(write_iovecs.data(), write_iov_count));
            if (!read_result.has_value()) {
                m_last_error = detail::map_rpc_read_error(read_result.error());
                RPC_LOG_WARN("[server] [recv] [fail]",
                             "code={} error={}",
                             static_cast<int>(m_last_error->code()),
                             m_last_error->message());
                break;
            }
            if (read_result.value() == 0) {
                m_last_error = RpcError(RpcErrorCode::kConnectionClosed, "Connection closed");
                break;
            }
            rb.produce(read_result.value());
        }

        auto close_result = co_await conn.close();
        if (!close_result) {
            m_last_error = RpcError::from(close_result.error());
            RPC_LOG_WARN("[server] [close] [fail]",
                         "error={}",
                         m_last_error->message());
        }
        co_return;
    }

private:
    void shutdown_listeners() noexcept {
        for (int fd : m_listener_fds) {
            if (fd >= 0) {
                int rc = 0;
                do {
                    rc = ::shutdown(fd, SHUT_RDWR);
                } while (rc < 0 && errno == EINTR);
                (void)rc; // 允许已在停止流程中关闭或未连接的监听套接字忽略错误
            }
        }
        m_listener_fds.clear();
    }

    RpcServerConfig m_config;          ///< 服务器配置
    Runtime m_runtime;                 ///< 运行时
    std::array<RpcService*, kMaxRegisteredServices> m_services{};  ///< 无所有权、无分配服务注册表
    std::vector<int> m_listener_fds;   ///< 监听套接字fd列表，用于stop()主动唤醒accept
    std::optional<RpcError> m_last_error; ///< 最后一次错误
    std::atomic<bool> m_running{false}; ///< 运行标志
};

inline RpcServer RpcServerBuilder::build() const { return RpcServer(m_config); }

} // namespace galay::rpc

#endif // GALAY_RPC_SERVER_H
