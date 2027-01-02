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
#include "../details/rpc_server_core.h"
#include "rpc_service.h"
#include "rpc_stream.h"
#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-kernel/core/runtime.h"
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <utility>
#include <vector>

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
    static constexpr size_t kMaxRegisteredServices =
        detail::RpcServiceRegistry::kMaxRegisteredServices;  ///< 单个流服务器最多注册的服务数

    /**
     * @brief 构造流式RPC服务器
     * @param config 服务器配置
     */
    explicit RpcStreamServer(const RpcStreamServerConfig& config)
        : m_config(config)
        , m_core(config.io_scheduler_count,
                 config.parallel_scheduler_count,
                 config.affinity) {}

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
            "stream-server",
            [this](GHandle handle, Scheduler* scheduler, bool pre_counted) {
                return handle_connection(handle, scheduler, pre_counted);
            });
    }

    /**
     * @brief 请求非阻塞停止流服务器（可在 m_runtime 内部协程安全调用）
     */
    bool request_stop() noexcept {
        return m_core.request_stop();
    }

    /**
     * @brief 停止服务器
     * @return 无返回值
     */
    void stop() {
        m_core.stop("stream-server", m_config.port);
    }

    /// @brief 检查是否运行中
    /// @return 正在运行时返回 true，否则返回 false
    bool is_running() const noexcept {
        return m_core.is_running();
    }

    [[nodiscard]] uint16_t bound_port() const noexcept {
        return m_core.bound_port();
    }

    /// @brief 获取Runtime
    /// @return Runtime& 引用
    Runtime& runtime() noexcept { return m_core.runtime(); }

    /// @brief 获取最近一次异步运行错误；启动失败必须读取start()返回值
    /// @return 最近一次异步运行错误；无错误时为 std::nullopt
    std::optional<RpcError> last_error() const noexcept {
        return m_core.last_error();
    }

private:
    std::expected<RpcStreamHandler*, RpcErrorCode> resolve_stream_handler(const StreamInitRequest& init_req) const noexcept {
        return m_services.resolve_stream_handler(init_req);
    }

    Task<void> handle_connection(GHandle handle,
                                 Scheduler* /*scheduler*/ = nullptr,
                                 bool pre_counted = false) {
        detail::RpcServerCore::ActiveTaskGuard task_guard{m_core.active_tasks(), pre_counted};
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

        detail::RpcServerCore::TrackedFd fd_guard(m_core.find_running_fd_lane(), socket.handle().fd);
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
            auto handler_res = co_await (*handler)(stream);
            if (!handler_res.has_value()) {
                const RpcError err(RpcErrorCode::kInternalError, handler_res.error().message());
                record_last_error(err);
                RPC_LOG_WARN("[stream-server] [handler] [fail]",
                             "stream_id={} service={} method={} error={}",
                             stream_id,
                             init_req.service_name(),
                             init_req.method_name(),
                             err.message());
                break;
            }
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

    void record_last_error(RpcErrorCode code) noexcept {
        m_core.record_last_error(code);
    }

    void record_last_error(const RpcError& error) noexcept {
        m_core.record_last_error(error);
    }

    RpcStreamServerConfig m_config;         ///< 服务器配置
    detail::RpcServiceRegistry m_services;  ///< 无所有权、无分配服务注册表
    detail::RpcServerCore m_core;           ///< 共享服务端生命周期与运行时（最后声明，确保先销毁挂起协程）
};

inline RpcStreamServer RpcStreamServerBuilder::build() const { return RpcStreamServer(m_config); }

} // namespace galay::rpc

#endif // GALAY_RPC_STREAMSVC_H
