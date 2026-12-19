/**
 * @file streamsvc.h
 * @brief 真实流式 RPC 服务器
 * @author galay-rpc
 * @version 1.0.0
 *
 * @details 基于 STREAM_INIT/STREAM_DATA/STREAM_END 协议，
 *          按 service/method 路由到 RpcService::register_stream_method 注册的回调。
 */

#ifndef GALAY_RPC_STREAMSVC_H
#define GALAY_RPC_STREAMSVC_H

#include "../common/rpc_log.h"
#include "../details/kqueue_listener.h"
#include "rpc_service.h"
#include "rpc_stream.h"
#include "../utils/runtime_compat.h"
#include "../../galay-kernel/async/async_dns.h"
#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-kernel/common/sleep.hpp"
#include "../../galay-kernel/core/runtime.h"
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <sys/socket.h>

#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif

namespace galay::rpc
{

using namespace galay::kernel;
using namespace galay::async;

/**
 * @brief 流式 RPC 服务器配置
 */
struct RpcStreamServerConfig {
    std::string host = "0.0.0.0";              ///< 监听地址
    uint16_t port = 9100;                      ///< 监听端口
    int backlog = 1024;                        ///< 监听队列长度
    bool tcp_no_delay = true;                  ///< 是否为已接受连接启用 TCP_NODELAY
    size_t io_scheduler_count = 0;             ///< IO调度器数量，0表示自动
    size_t parallel_scheduler_count = 0;        ///< 计算调度器数量，0表示自动
    RuntimeAffinityConfig affinity;            ///< 绑核配置
    size_t ring_buffer_size = 128 * 1024;      ///< RingBuffer大小
    RpcStreamLimits stream_limits;             ///< 流帧大小限制
};

class RpcStreamServer;

/**
 * @brief 流式RPC服务器构建器
 *
 * @details 使用Builder模式配置并创建RpcStreamServer实例。
 */
class RpcStreamServerBuilder {
public:
    /// @brief 设置监听地址
    /// @param value 待设置或处理的值
    /// @return 当前对象引用
    RpcStreamServerBuilder& host(std::string value)                         { m_config.host = std::move(value); return *this; }
    /// @brief 设置监听端口
    /// @param value 待设置或处理的值
    /// @return 当前对象引用
    RpcStreamServerBuilder& port(uint16_t value)                            { m_config.port = value; return *this; }
    /// @brief 设置监听队列长度
    /// @param value 待设置或处理的值
    /// @return 当前对象引用
    RpcStreamServerBuilder& backlog(int value)                              { m_config.backlog = value; return *this; }
    /// @brief 设置已接受连接是否启用 TCP_NODELAY
    /// @param value 是否启用该选项
    /// @return 当前对象引用
    RpcStreamServerBuilder& tcp_no_delay(bool value)                          { m_config.tcp_no_delay = value; return *this; }
    /// @brief 设置IO调度器数量
    /// @param value 待设置或处理的值
    /// @return 当前对象引用
    RpcStreamServerBuilder& io_scheduler_count(size_t value)                  { m_config.io_scheduler_count = value; return *this; }
    /// @brief 设置计算调度器数量
    /// @param value 待设置或处理的值
    /// @return 当前对象引用
    RpcStreamServerBuilder& parallel_scheduler_count(size_t value)             { m_config.parallel_scheduler_count = value; return *this; }
    /**
     * @brief 设置顺序绑核策略
     * @param io_count IO调度器绑核数
     * @param parallel_count 计算调度器绑核数
     * @return 构建器引用
     */
    RpcStreamServerBuilder& sequential_affinity(size_t io_count, size_t parallel_count) {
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
    RpcStreamServerBuilder& ring_buffer_size(size_t value)                    { m_config.ring_buffer_size = value; return *this; }
    /// @brief 设置流帧大小上限
    /// @param value 待设置或处理的值
    /// @return 当前对象引用
    RpcStreamServerBuilder& max_frame_bytes(size_t value)                     { m_config.stream_limits.max_frame_bytes = value; return *this; }
    /// @brief 构建RpcStreamServer实例
    /// @return 按当前配置创建的 RpcStreamServer 对象
    RpcStreamServer build() const;
    /// @brief 仅导出配置
    /// @return 当前构建器的配置快照
    RpcStreamServerConfig build_config() const                               { return m_config; }

private:
    RpcStreamServerConfig m_config;  ///< 服务器配置
};

/**
 * @brief 真实流式 RPC 服务器
 *
 * @note 当前每条连接同一时刻只处理一个活跃流会话（顺序处理）。
 */
class RpcStreamServer {
public:
    static constexpr size_t kMaxRegisteredServices = 64;  ///< 单个流服务器最多注册的服务数

    /**
     * @brief 构造流式RPC服务器
     * @param config 服务器配置
     */
    explicit RpcStreamServer(const RpcStreamServerConfig& config)
        : m_config(config)
        , m_runtime(RuntimeBuilder()
                        .io_scheduler_count(resolve_io_scheduler_count(config.io_scheduler_count))
                        .parallel_scheduler_count(config.parallel_scheduler_count)
                        .apply_affinity(config.affinity)
                        .build()) {}

    ~RpcStreamServer() {
        stop();
    }

    /**
     * @brief 注册服务
     * @param service 服务实例；服务器不取得所有权，实例必须存活到服务器停止之后
     * @return 成功返回void；服务名为空或重复时返回INVALID_REQUEST，容量耗尽时返回RESOURCE_EXHAUSTED
     * @note 注册表使用固定内联存储，调用过程不执行堆分配；仅可在start()之前调用
     */
    std::expected<void, RpcError> register_service(RpcService& service) {
        if (is_running()) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                            "Cannot register RPC stream service after server start"));
        }
        if (service.name().empty()) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                            "RPC stream service name is empty"));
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
                                                "Duplicate RPC stream service name"));
            }
        }
        return std::unexpected(RpcError(RpcErrorCode::kResourceExhausted,
                                        "RPC stream service registry capacity exceeded"));
    }

    /**
     * @brief 启动服务器
     * @return 成功返回void；runtime、socket、bind、listen或任务调度失败时返回RpcError
     * @note 返回成功时监听socket已经完成bind/listen；该函数不阻塞等待accept循环结束
     */
    std::expected<void, RpcError> start() {
        if (is_running()) {
            return {};
        }
        RPC_LOG_INFO("[stream-server] [start]",
                     "host={} port={} backlog={}",
                     m_config.host,
                     m_config.port,
                     m_config.backlog);
        clear_last_error();

        auto runtime_started = m_runtime.start();
        if (!runtime_started.has_value()) {
            RpcError error(RpcErrorCode::kInternalError,
                           runtime_started.error().message());
            RPC_LOG_ERROR("[stream-server] [runtime] [start-fail]",
                          "error={}", error.message());
            return std::unexpected(std::move(error));
        }

        auto resolved_host = galay::kernel::resolve_host_sync(
            m_config.host, m_config.port, IPType::AUTO);
        if (!resolved_host.has_value()) {
            RpcError error = RpcError::from(resolved_host.error(), RpcErrorCode::kInvalidRequest);
            RPC_LOG_ERROR("[stream-server] [resolve] [fail]",
                          "host={} port={} error={}",
                          m_config.host,
                          m_config.port,
                          error.message());
            m_runtime.stop();
            return std::unexpected(std::move(error));
        }

        auto listener_result = AsyncTcpSocket::create(
            resolved_host->is_ipv6() ? IPType::IPV6 : IPType::IPV4);
        if (!listener_result.has_value()) {
            RpcError error = RpcError::from(listener_result.error());
            RPC_LOG_ERROR("[stream-server] [socket] [create-fail]",
                          "error={}", error.message());
            m_runtime.stop();
            return std::unexpected(std::move(error));
        }
        AsyncTcpSocket listener = std::move(*listener_result);

        auto reuse_addr_result = listener.option().handle_reuse_addr();
        if (!reuse_addr_result.has_value()) {
            RpcError error = RpcError::from(reuse_addr_result.error());
            RPC_LOG_ERROR("[stream-server] [socket] [reuseaddr-fail]",
                          "error={}", error.message());
            m_runtime.stop();
            return std::unexpected(std::move(error));
        }
        auto non_block_result = listener.option().handle_non_block();
        if (!non_block_result.has_value()) {
            RpcError error = RpcError::from(non_block_result.error());
            RPC_LOG_ERROR("[stream-server] [socket] [nonblock-fail]",
                          "error={}", error.message());
            m_runtime.stop();
            return std::unexpected(std::move(error));
        }

        auto bind_result = listener.bind(*resolved_host);
        if (!bind_result.has_value()) {
            RpcError error = RpcError::from(bind_result.error());
            RPC_LOG_ERROR("[stream-server] [bind] [fail]",
                          "host={} port={} error={}",
                          m_config.host,
                          m_config.port,
                          error.message());
            m_runtime.stop();
            return std::unexpected(std::move(error));
        }
        auto listen_result = listener.listen(m_config.backlog);
        if (!listen_result.has_value()) {
            RpcError error = RpcError::from(listen_result.error());
            RPC_LOG_ERROR("[stream-server] [listen] [fail]",
                          "port={} backlog={} error={}",
                          m_config.port,
                          m_config.backlog,
                          error.message());
            m_runtime.stop();
            return std::unexpected(std::move(error));
        }

        auto address = listener.local_addr();
        if (!address) {
            m_runtime.stop();
            return std::unexpected(RpcError::from(address.error()));
        }
#ifdef USE_KQUEUE
        auto prepared = m_listener_stop.prepare_accept(m_runtime, listener, m_active_tasks);
        if (!prepared) {
            m_runtime.stop();
            return std::unexpected(std::move(prepared.error()));
        }
        auto* scheduler = *prepared;
#endif
        {
            FdSpinGuard lock(m_fd_lock);
#ifndef USE_KQUEUE
            m_listener_fd = listener.handle().fd;
#endif
            m_client_fds.clear();
            m_bound_port.store(address->port(), std::memory_order_release);
        }
#ifndef USE_KQUEUE
        auto* scheduler = m_runtime.get_next_io_scheduler();
        m_active_tasks.fetch_add(1, std::memory_order_acq_rel);
#endif
        if (scheduler == nullptr || !schedule_task(scheduler, accept_loop(std::move(listener), true))) {
            release_active_task();
            RpcError error(RpcErrorCode::kInternalError,
                           "Failed to schedule stream accept loop");
            RPC_LOG_ERROR("[stream-server] [schedule] [fail]", "accept-loop");
            request_stop();
            m_runtime.stop();
            return std::unexpected(std::move(error));
        }
        return {};
    }

    /**
     * @brief 请求非阻塞停止流服务器（可在 m_runtime 内部协程安全调用）
     */
    bool request_stop() noexcept {
        bool should_stop = false;
        {
            FdSpinGuard lock(m_fd_lock);
            should_stop = m_bound_port.exchange(0, std::memory_order_acq_rel) != 0;
            if (should_stop) {
                shutdown_tracked_fds_locked();
            }
        }
        if (should_stop) {
            m_active_tasks.notify_all();
        }
        return should_stop;
    }

    /**
     * @brief 停止服务器
     * @return 无返回值
     */
    void stop() {
        const bool should_stop = request_stop();
        if (is_on_server_runtime_thread()) {
            if (should_stop) {
                RPC_LOG_INFO("[stream-server] [stop-inline]", "port={}", m_config.port);
            }
            return;
        }
        if (should_stop) {
            RPC_LOG_INFO("[stream-server] [stop]", "port={}", m_config.port);
        }
        if (!is_running()) {
            drain_active_tasks();
            m_runtime.stop();
        }
    }

    /// @brief 检查是否运行中
    /// @return 正在运行时返回 true，否则返回 false
    bool is_running() const {
        return bound_port() != 0;
    }

    [[nodiscard]] uint16_t bound_port() const noexcept {
        return m_bound_port.load(std::memory_order_acquire);
    }

    /// @brief 获取Runtime
    /// @return Runtime& 引用
    Runtime& runtime() { return m_runtime; }

    /// @brief 获取最近一次异步运行错误；启动失败必须读取start()返回值
    /// @return 最近一次异步运行错误；无错误时为 std::nullopt
    std::optional<RpcError> last_error() const {
        const uint32_t raw = m_last_error_code.load(std::memory_order_acquire);
        if (raw == kNoErrorSentinel) {
            return std::nullopt;
        }
        const auto code = static_cast<RpcErrorCode>(raw);
        return RpcError(code, rpc_error_code_to_string(code));
    }

private:
    static constexpr uint32_t kNoErrorSentinel = std::numeric_limits<uint32_t>::max();
    static constexpr size_t kInvalidSlot = std::numeric_limits<size_t>::max();
    static constexpr uint64_t kServiceHashOffset = 1469598103934665603ull;
    static constexpr uint64_t kServiceHashPrime = 1099511628211ull;

    static void spin_pause() noexcept {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        __asm__ __volatile__("yield" ::: "memory");
#endif
    }

    struct FdSpinGuard {
        std::atomic_flag& flag;
        explicit FdSpinGuard(std::atomic_flag& f) noexcept : flag(f) {
            while (flag.test_and_set(std::memory_order_acquire)) {
                spin_pause();
            }
        }
        ~FdSpinGuard() { flag.clear(std::memory_order_release); }
        FdSpinGuard(const FdSpinGuard&) = delete;
        FdSpinGuard& operator=(const FdSpinGuard&) = delete;
    };

    class ClientFdGuard {
    public:
        ClientFdGuard(RpcStreamServer& server, int fd) noexcept : m_server(&server) {
            if (fd < 0) {
                return;
            }
            FdSpinGuard lock(server.m_fd_lock);
            if (!server.is_running()) {
                return;
            }
            for (size_t i = 0; i < server.m_client_fds.size(); ++i) {
                if (server.m_client_fds[i] < 0) {
                    server.m_client_fds[i] = fd;
                    m_slot = i;
                    return;
                }
            }
            m_slot = server.m_client_fds.size();
            server.m_client_fds.push_back(fd);
        }
        ClientFdGuard(const ClientFdGuard&) = delete;
        ClientFdGuard& operator=(const ClientFdGuard&) = delete;
        ~ClientFdGuard() { release(); }

        [[nodiscard]] bool active() const noexcept { return m_slot != kInvalidSlot; }

        void release() noexcept {
            const size_t slot = std::exchange(m_slot, kInvalidSlot);
            if (slot != kInvalidSlot && m_server != nullptr) {
                FdSpinGuard lock(m_server->m_fd_lock);
                if (slot < m_server->m_client_fds.size()) {
                    m_server->m_client_fds[slot] = -1;
                }
            }
        }

    private:
        RpcStreamServer* m_server = nullptr;
        size_t m_slot = kInvalidSlot;
    };

    static size_t service_bucket_index(std::string_view service_name) {
        uint64_t hash = kServiceHashOffset;
        for (unsigned char ch : service_name) {
            hash ^= static_cast<uint64_t>(ch);
            hash *= kServiceHashPrime;
        }
        return static_cast<size_t>(hash % kMaxRegisteredServices);
    }

    std::expected<RpcStreamHandler*, RpcErrorCode> resolve_stream_handler(const StreamInitRequest& init_req) {
        const size_t initial_index = service_bucket_index(init_req.service_name());
        for (size_t probe = 0; probe < m_services.size(); ++probe) {
            RpcService* service = m_services[(initial_index + probe) % m_services.size()];
            if (service == nullptr) {
                break;
            }
            if (service->name() == init_req.service_name()) {
                auto* handler = service->find_stream_method(init_req.method_name());
                if (handler == nullptr) {
                    return std::unexpected(RpcErrorCode::kMethodNotFound);
                }
                return handler;
            }
        }
        return std::unexpected(RpcErrorCode::kServiceNotFound);
    }

    struct ActiveTaskGuard {
        std::atomic<size_t>& counter;
        ActiveTaskGuard(std::atomic<size_t>& c, bool pre_counted) noexcept
            : counter(c)
        {
            if (!pre_counted) {
                counter.fetch_add(1, std::memory_order_acq_rel);
            }
        }
        ~ActiveTaskGuard() {
            if (counter.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                counter.notify_all();
            }
        }
    };

    bool is_on_server_runtime_thread() noexcept {
        if (galay::kernel::detail::current_runtime() == &m_runtime) {
            return true;
        }
        auto* cur = galay::kernel::detail::current_scheduler();
        if (cur == nullptr) {
            return false;
        }
        const size_t io_count = m_runtime.get_io_scheduler_count();
        for (size_t i = 0; i < io_count; ++i) {
            if (m_runtime.get_io_scheduler(i) == cur) {
                return true;
            }
        }
        const size_t parallel_count = m_runtime.get_parallel_scheduler_count();
        for (size_t i = 0; i < parallel_count; ++i) {
            if (m_runtime.get_parallel_scheduler(i) == cur) {
                return true;
            }
        }
        return false;
    }

    void release_active_task() noexcept {
        if (m_active_tasks.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            m_active_tasks.notify_all();
        }
    }

    void drain_active_tasks() noexcept {
        size_t active = m_active_tasks.load(std::memory_order_acquire);
        while (active > 0) {
            m_active_tasks.wait(active, std::memory_order_acquire);
            active = m_active_tasks.load(std::memory_order_acquire);
        }
    }

    Task<void> accept_loop(AsyncTcpSocket listener, bool pre_counted = false) {
        ActiveTaskGuard task_guard{m_active_tasks, pre_counted};
        while (is_running()) {
            Host client_host;
            auto accept_result = co_await listener.accept(&client_host);
            if (!accept_result) {
                if (!is_running()) {
                    break;
                }
                const uint32_t sys_err = static_cast<uint32_t>(accept_result.error().code() >> 32);
                const RpcError accept_err = RpcError::from(accept_result.error());
                record_last_error(accept_err);
                RPC_LOG_WARN("[stream-server] [accept] [fail]",
                             "error={}",
                             accept_err.message());
                if (sys_err == EBADF || sys_err == EINVAL || sys_err == ENOTSOCK) {
                    break;
                }
                if (sys_err == EMFILE || sys_err == ENFILE || sys_err == ENOMEM || sys_err == ENOBUFS) {
                    co_await galay::kernel::sleep(std::chrono::milliseconds(10));
                }
                continue;
            }
            if (!is_running()) {
                AsyncTcpSocket rejected(accept_result.value());
                auto close_result = co_await rejected.close();
                if (!close_result) {
                    record_last_error(RpcError::from(close_result.error()));
                }
                break;
            }

            auto* scheduler = m_runtime.get_next_io_scheduler();
            m_active_tasks.fetch_add(1, std::memory_order_acq_rel);
            if (scheduler == nullptr ||
                !schedule_task(scheduler, handle_connection(accept_result.value(), true))) {
                release_active_task();
                record_last_error(RpcErrorCode::kInternalError);
                RPC_LOG_ERROR("[stream-server] [schedule] [fail]", "connection-handler");
                AsyncTcpSocket socket(accept_result.value());
                auto close_result = co_await socket.close();
                if (!close_result) {
                    const RpcError close_err = RpcError::from(close_result.error());
                    record_last_error(close_err);
                    RPC_LOG_WARN("[stream-server] [close] [fail]",
                                 "error={}",
                                 close_err.message());
                }
            }
        }

#ifdef USE_KQUEUE
        if (listener.handle() == GHandle::invalid()) {
            co_return;
        }
        auto close_result = co_await CloseAwaitable(listener.controller());
#else
        auto close_result = co_await listener.close();
#endif
        if (!close_result) {
            const RpcError close_err = RpcError::from(close_result.error());
            record_last_error(close_err);
            RPC_LOG_WARN("[stream-server] [listener] [close-fail]",
                         "error={}",
                         close_err.message());
        }
        co_return;
    }

    Task<void> handle_connection(GHandle handle, bool pre_counted = false) {
        ActiveTaskGuard task_guard{m_active_tasks, pre_counted};
        AsyncTcpSocket socket(handle);
        auto non_block_result = socket.option().handle_non_block();
        if (!non_block_result) {
            const RpcError nb_err = RpcError::from(non_block_result.error());
            record_last_error(nb_err);
            RPC_LOG_ERROR("[stream-server] [socket] [client-nonblock-fail]",
                          "error={}",
                          nb_err.message());
            auto close_result = co_await socket.close();
            if (!close_result) {
                const RpcError close_err = RpcError::from(close_result.error());
                record_last_error(close_err);
                RPC_LOG_WARN("[stream-server] [close] [fail]",
                             "error={}",
                             close_err.message());
            }
            co_return;
        }
        if (m_config.tcp_no_delay) {
            auto nodelay_result = socket.option().handle_tcp_no_delay();
            if (!nodelay_result) {
                const RpcError nd_err = RpcError::from(nodelay_result.error());
                record_last_error(nd_err);
                RPC_LOG_WARN("[stream-server] [socket] [nodelay-fail]",
                             "error={}",
                             nd_err.message());
            }
        }

        ClientFdGuard fd_guard(*this, socket.handle().fd);
        if (!fd_guard.active()) {
            auto close_result = co_await socket.close();
            if (!close_result) {
                record_last_error(RpcError::from(close_result.error()));
            }
            co_return;
        }

        RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> ring_buffer(m_config.ring_buffer_size == 0 ? 128 * 1024 : m_config.ring_buffer_size);
        StreamReader reader(ring_buffer, socket, m_config.stream_limits);

        while (is_running()) {
            StreamMessage init_frame;
            auto recv_result = co_await reader.get_message(init_frame);
            if (!recv_result.has_value()) {
                const RpcError& recv_err = recv_result.error();
                record_last_error(recv_err);
                RPC_LOG_WARN("[stream-server] [recv] [fail]",
                             "code={} error={}",
                             static_cast<int>(recv_err.code()),
                             recv_err.message());
                break;
            }

            const uint32_t stream_id = init_frame.stream_id();
            RpcStream stream(socket, ring_buffer, stream_id, m_config.stream_limits);

            if (init_frame.message_type() != RpcMessageType::STREAM_INIT) {
                record_last_error(RpcErrorCode::kInvalidRequest);
                RPC_LOG_WARN("[stream-server] [protocol] [invalid-first-frame]",
                             "stream_id={} type={}",
                             stream_id,
                             static_cast<int>(init_frame.message_type()));
                auto cancel_result = co_await stream.send_cancel();
                if (!cancel_result.has_value()) {
                    const RpcError& cancel_err = cancel_result.error();
                    record_last_error(cancel_err);
                    RPC_LOG_WARN("[stream-server] [cancel] [fail]",
                                 "stream_id={} error={}",
                                 stream_id,
                                 cancel_err.message());
                    break;
                }
                continue;
            }

            StreamInitRequest init_req;
            if (!init_req.deserialize_body(init_frame.payload().data(), init_frame.payload().size())) {
                record_last_error(RpcErrorCode::kInvalidRequest);
                RPC_LOG_WARN("[stream-server] [protocol] [parse-init-fail]",
                             "stream_id={} payload_size={}",
                             stream_id,
                             init_frame.payload().size());
                auto cancel_result = co_await stream.send_cancel();
                if (!cancel_result.has_value()) {
                    const RpcError& cancel_err = cancel_result.error();
                    record_last_error(cancel_err);
                    RPC_LOG_WARN("[stream-server] [cancel] [fail]",
                                 "stream_id={} error={}",
                                 stream_id,
                                 cancel_err.message());
                    break;
                }
                continue;
            }

            auto handler_result = resolve_stream_handler(init_req);
            if (!handler_result.has_value()) {
                record_last_error(handler_result.error());
                RPC_LOG_WARN("[stream-server] [route] [not-found]",
                             "stream_id={} service={} method={} code={}",
                             stream_id,
                             init_req.service_name(),
                             init_req.method_name(),
                             static_cast<int>(handler_result.error()));
                auto cancel_result = co_await stream.send_cancel();
                if (!cancel_result.has_value()) {
                    const RpcError& cancel_err = cancel_result.error();
                    record_last_error(cancel_err);
                    RPC_LOG_WARN("[stream-server] [cancel] [fail]",
                                 "stream_id={} error={}",
                                 stream_id,
                                 cancel_err.message());
                    break;
                }
                continue;
            }

            stream.set_route(init_req.service_name(), init_req.method_name());

            auto send_result = co_await stream.send_init_ack();
            if (!send_result.has_value()) {
                const RpcError& send_err = send_result.error();
                record_last_error(send_err);
                RPC_LOG_WARN("[stream-server] [send-init-ack] [fail]",
                             "stream_id={} error={}",
                             stream_id,
                             send_err.message());
                break;
            }

            auto* handler = handler_result.value();
            co_await (*handler)(stream);
        }

        fd_guard.release();
        auto close_result = co_await socket.close();
        if (!close_result) {
            const RpcError close_err = RpcError::from(close_result.error());
            record_last_error(close_err);
            RPC_LOG_WARN("[stream-server] [close] [fail]",
                         "error={}",
                         close_err.message());
        }
        co_return;
    }

private:
    void clear_last_error() noexcept {
        m_last_error_code.store(kNoErrorSentinel, std::memory_order_release);
    }

    void record_last_error(RpcErrorCode code) noexcept {
        m_last_error_code.store(static_cast<uint32_t>(code), std::memory_order_release);
    }

    void record_last_error(const RpcError& error) noexcept {
        record_last_error(error.code());
    }

    static void shutdown_raw_fd(int fd) noexcept {
        if (fd < 0) {
            return;
        }
        int rc = 0;
        do {
            rc = ::shutdown(fd, SHUT_RDWR);
        } while (rc < 0 && errno == EINTR);
        if (rc < 0 && errno != ENOTCONN && errno != EBADF) {
            RPC_LOG_DEBUG("[stream-server] [shutdown-fd] [fail]",
                          "fd={} errno={}",
                          fd,
                          errno);
        }
    }

    void shutdown_tracked_fds_locked() noexcept {
#ifdef USE_KQUEUE
        m_listener_stop.request_close();
#else
        shutdown_raw_fd(std::exchange(m_listener_fd, -1));
#endif
        for (int& fd : m_client_fds) {
            shutdown_raw_fd(std::exchange(fd, -1));
        }
    }

    RpcStreamServerConfig m_config;         ///< 服务器配置
    std::array<RpcService*, kMaxRegisteredServices> m_services{};  ///< 无所有权、无分配服务注册表
    std::atomic_flag m_fd_lock = ATOMIC_FLAG_INIT;  ///< 活跃套接字fd表无锁自旋保护
#ifdef USE_KQUEUE
    detail::KqueueListenerStop m_listener_stop;
#else
    int m_listener_fd = -1;                 ///< 监听套接字fd，用于stop()主动唤醒accept
#endif
    std::vector<int> m_client_fds;          ///< 活跃客户端fd列表，用于stop()主动唤醒空闲连接
    std::atomic<uint32_t> m_last_error_code{kNoErrorSentinel}; ///< 最近一次错误码（原子无锁）
    std::atomic<uint16_t> m_bound_port{0};
    std::atomic<size_t> m_active_tasks{0};  ///< 活跃服务端协程数
    Runtime m_runtime;                      ///< 运行时（最后声明，确保先销毁挂起协程再销毁成员）
};

inline RpcStreamServer RpcStreamServerBuilder::build() const { return RpcStreamServer(m_config); }

} // namespace galay::rpc

#endif // GALAY_RPC_STREAMSVC_H
