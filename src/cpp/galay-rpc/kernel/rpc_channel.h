/**
 * @file rpc_channel.h
 * @brief RPC连接级通道
 * @author galay-rpc
 * @version 1.0.0
 *
 * @details 提供单连接的socket/ring buffer拥有者、单reader响应分发、MPSC出站队列
 *          和request_id到pending waiter的分发表。该实现不阻塞OS线程；所有I/O路径
 *          都通过仓库协程awaitable挂起恢复。
 */

#ifndef GALAY_RPC_CHANNEL_H
#define GALAY_RPC_CHANNEL_H

#include "rpc_conn.h"
#include "rpc_call.h"
#include "rpc_metrics.h"
#include "../common/rpc_log.h"
#include "../protoc/rpc_error.h"
#include "../protoc/rpc_message.h"
#include "../../galay-kernel/common/sleep.hpp"
#include "../../galay-kernel/async/async_waiter.h"
#include "../../galay-kernel/async/async_mutex.h"
#include "../../galay-kernel/concurrency/mpsc/unbounded_channel.h"
#include "../../galay-kernel/core/scheduler.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#include <sys/socket.h>

namespace galay::rpc
{

using ::galay::utils::RingBufferBackendStrategy;
using ::galay::utils::RingBuffer;

using RpcCallResult = std::expected<std::optional<RpcResponse>, RpcError>;

/**
 * @brief RPC通道配置
 */
struct RpcChannelOptions {
    size_t max_in_flight = 1024;       ///< 单连接最大未完成请求数
    size_t max_outbound_queue = 1024;  ///< 最大待发送队列长度，0表示不允许排队
    size_t max_outbound_bytes = 16 * 1024 * 1024;  ///< 最大待发送字节数，0表示不允许写入payload
    RpcMetricCallback metrics_callback;  ///< 可选指标回调
};

/**
 * @brief 单个pending调用
 *
 * @details waiter由调用方协程等待，分发表在响应到达、timeout或close时只通知一次。
 *          对象由shared_ptr持有，保证从入队到通知期间生命周期稳定。
 */
struct RpcChannelPendingCall {
    AsyncWaiter<RpcCallResult> waiter;   ///< 调用完成等待器
    std::string service;                 ///< 指标使用的服务名
    std::string method;                  ///< 指标使用的方法名
    std::chrono::steady_clock::time_point started_at{};  ///< 调用开始时间
    uint32_t request_id = 0;             ///< 请求ID
    std::atomic<bool> completed{false};  ///< 是否已被通知
};

using RpcHeartbeatResult = std::expected<void, RpcError>;

struct RpcChannelPendingHeartbeat {
    AsyncWaiter<RpcHeartbeatResult> waiter;  ///< 心跳完成等待器
    uint32_t request_id = 0;                 ///< 心跳ID
    std::atomic<bool> completed{false};      ///< 是否已通知
};

/**
 * @brief RPC通道pending分发表
 *
 * @details 只负责request_id到pending waiter的生命周期和响应分发，不执行网络I/O。
 *          该类型不做内部锁同步；生产实现只在通道owner调度器的reader/writer loop中访问。
 */
class RpcChannelState {
public:
    explicit RpcChannelState(RpcChannelOptions options = {})
        : m_options(options)
    {
        const size_t desired = m_options.max_in_flight > 2048
            ? 4096
            : std::max<size_t>(16, m_options.max_in_flight * 2);
        init_table(next_power_of_two(desired));
    }

    /**
     * @brief 注册pending请求
     * @param request_id 请求ID
     * @return 成功时返回pending waiter；失败时返回错误
     */
    std::expected<std::shared_ptr<RpcChannelPendingCall>, RpcError> register_pending(uint32_t request_id) {
        auto pending = std::make_shared<RpcChannelPendingCall>();
        pending->request_id = request_id;
        return register_pending(std::move(pending));
    }

    /**
     * @brief 注册调用方已持有的pending waiter
     * @param pending 调用方等待的pending对象
     * @return 成功时返回同一pending对象；失败时返回错误
     */
    std::expected<std::shared_ptr<RpcChannelPendingCall>, RpcError> register_pending(
        std::shared_ptr<RpcChannelPendingCall> pending) {
        if (!pending) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                            "RPC pending call is null"));
        }
        const uint32_t request_id = pending->request_id;
        if (m_size >= m_options.max_in_flight) {
            return std::unexpected(RpcError(RpcErrorCode::kResourceExhausted,
                                            "RPC channel max in-flight exceeded"));
        }
        if (find_slot_index(request_id) != kNpos) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                            "Duplicate RPC request id"));
        }

        maybe_grow();
        insert_unchecked(request_id, pending);
        return pending;
    }

    /**
     * @brief 根据响应request_id通知对应pending waiter
     * @param response 收到的响应
     * @return 成功或INVALID_RESPONSE
     */
    std::expected<std::shared_ptr<RpcChannelPendingCall>, RpcError> dispatch_response(RpcResponse response) {
        const size_t idx = find_slot_index(response.request_id());
        if (idx == kNpos) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidResponse,
                                            "Response request id has no pending call"));
        }

        auto pending = std::move(m_slots[idx].value);
        erase_at(idx);
        if (pending->completed.exchange(true, std::memory_order_acq_rel)) {
            return pending;
        }
        const bool notified = pending->waiter.notify(
            RpcCallResult(std::optional<RpcResponse>(std::move(response))));
        if (!notified) {
            RPC_LOG_WARN("[channel] [recv] [notify-duplicate]",
                         "request_id={}",
                         pending->request_id);
        }
        return pending;
    }

    /**
     * @brief 失败并移除指定pending请求
     * @param request_id 请求ID
     * @param error 要返回给调用方的错误
     * @return 请求存在时返回true
     */
    bool fail_pending(uint32_t request_id, const RpcError& error) {
        const size_t idx = find_slot_index(request_id);
        if (idx == kNpos) {
            return false;
        }

        auto pending = std::move(m_slots[idx].value);
        erase_at(idx);
        if (pending->completed.exchange(true, std::memory_order_acq_rel)) {
            return false;
        }
        const bool notified = pending->waiter.notify(RpcCallResult(std::unexpected(error)));
        if (!notified) {
            RPC_LOG_WARN("[channel] [fail] [notify-duplicate]",
                         "request_id={}",
                         pending->request_id);
        }
        return notified;
    }

    /**
     * @brief 失败并清空所有pending请求
     * @param error 要返回给每个pending调用的错误
     * @return 被通知的pending数量
     */
    size_t fail_all_pending(const RpcError& error) {
        if (m_size == 0) {
            return 0;
        }
        std::vector<std::shared_ptr<RpcChannelPendingCall>> pending_calls;
        pending_calls.reserve(m_size);
        for (auto& slot : m_slots) {
            if (slot.occupied) {
                pending_calls.push_back(std::move(slot.value));
                slot.occupied = false;
                slot.key = 0;
            }
        }
        m_size = 0;

        size_t notified_count = 0;
        for (auto& pending : pending_calls) {
            if (pending->completed.exchange(true, std::memory_order_acq_rel)) {
                continue;
            }
            const bool notified = pending->waiter.notify(RpcCallResult(std::unexpected(error)));
            if (notified) {
                ++notified_count;
            } else {
                RPC_LOG_WARN("[channel] [fail-all] [notify-duplicate]",
                             "request_id={}",
                             pending->request_id);
            }
        }
        return notified_count;
    }

    /// @brief 当前pending请求数量
    /// @return 对应的大小或数量
    size_t pending_count() const { return m_size; }
    /// @brief 指定request_id是否仍在pending表中
    /// @param request_id 请求标识符
    /// @return 指定请求仍待响应时返回 true，否则返回 false
    bool contains_pending(uint32_t request_id) const { return find_slot_index(request_id) != kNpos; }
    /// @brief 通道配置
    /// @return const RpcChannelOptions& 只读引用
    const RpcChannelOptions& options() const { return m_options; }

private:
    static constexpr size_t kNpos = std::numeric_limits<size_t>::max();

    struct Slot {
        uint32_t key = 0;
        bool occupied = false;
        std::shared_ptr<RpcChannelPendingCall> value;
    };

    static size_t next_power_of_two(size_t value) noexcept {
        size_t cap = 16;
        while (cap < value && cap <= (std::numeric_limits<size_t>::max() >> 1)) {
            cap <<= 1;
        }
        return cap;
    }

    size_t hash_slot(uint32_t key) const noexcept {
        uint32_t h = key;
        h ^= h >> 16;
        h *= 0x45d9f3bu;
        h ^= h >> 16;
        return static_cast<size_t>(h) & m_mask;
    }

    void init_table(size_t capacity) {
        m_slots.clear();
        m_slots.resize(capacity);
        m_mask = capacity - 1;
        m_size = 0;
    }

    void maybe_grow() {
        // 保持负载因子 <= 0.65，保证开放寻址探测长度接近 O(1)。
        if ((m_size + 1) * 10 <= m_slots.size() * 6) {
            return;
        }
        std::vector<Slot> old_slots = std::move(m_slots);
        init_table(old_slots.size() * 2);
        for (auto& slot : old_slots) {
            if (slot.occupied) {
                insert_unchecked(slot.key, std::move(slot.value));
            }
        }
    }

    size_t find_slot_index(uint32_t key) const noexcept {
        if (m_size == 0) {
            return kNpos;
        }
        size_t idx = hash_slot(key);
        while (m_slots[idx].occupied) {
            if (m_slots[idx].key == key) {
                return idx;
            }
            idx = (idx + 1) & m_mask;
        }
        return kNpos;
    }

    void insert_unchecked(uint32_t key, std::shared_ptr<RpcChannelPendingCall> value) {
        size_t idx = hash_slot(key);
        while (m_slots[idx].occupied) {
            idx = (idx + 1) & m_mask;
        }
        m_slots[idx].key = key;
        m_slots[idx].occupied = true;
        m_slots[idx].value = std::move(value);
        ++m_size;
    }

    void erase_at(size_t idx) noexcept {
        size_t cur = idx;
        size_t next = (cur + 1) & m_mask;
        while (m_slots[next].occupied) {
            const size_t home = hash_slot(m_slots[next].key);
            if (((cur - home) & m_mask) < ((next - home) & m_mask)) {
                m_slots[cur] = std::move(m_slots[next]);
                cur = next;
            }
            next = (next + 1) & m_mask;
        }
        m_slots[cur].occupied = false;
        m_slots[cur].key = 0;
        m_slots[cur].value.reset();
        --m_size;
    }

    RpcChannelOptions m_options;  ///< 通道配置
    std::vector<Slot> m_slots;    ///< 扁平开放寻址槽位表（0 节点堆分配）
    size_t m_mask = 0;            ///< 容量掩码（power-of-two - 1）
    size_t m_size = 0;            ///< 当前有效元素数量
};

/**
 * @brief 出站队列背压计数器
 *
 * @details 只使用原子计数，不阻塞调用线程。reserve成功后调用方必须在出队发送或
 *          拒绝时调用release归还容量；reserve失败不会改变内部计数。
 */
class RpcOutboundBackpressure {
public:
    explicit RpcOutboundBackpressure(RpcChannelOptions options = {})
        : m_options(options)
    {
    }

    /**
     * @brief 预约一个出站元素及其估算字节数
     * @param bytes 出站帧估算字节数
     * @return 成功或RESOURCE_EXHAUSTED
     */
    std::expected<void, RpcError> reserve(size_t bytes) {
        if (!reserve_count()) {
            return std::unexpected(RpcError(RpcErrorCode::kResourceExhausted,
                                            "RPC outbound queue limit exceeded"));
        }
        if (!reserve_bytes(bytes)) {
            release_count();
            return std::unexpected(RpcError(RpcErrorCode::kResourceExhausted,
                                            "RPC outbound byte limit exceeded"));
        }
        return {};
    }

    /// @brief 释放一次成功预约
    /// @param bytes 字节数据
    /// @return 无返回值
    void release(size_t bytes) {
        release_bytes(bytes);
        release_count(1);
    }

    /// @brief 批量释放多次成功预约
    void release_batch(size_t count, size_t bytes) {
        if (bytes > 0) {
            release_bytes(bytes);
        }
        if (count > 0) {
            release_count(count);
        }
    }

    /// @brief 当前预约元素数
    /// @return 对应的大小或数量
    size_t queued_count() const { return m_queued_count.load(std::memory_order_acquire); }
    /// @brief 当前预约字节数
    /// @return 当前已预约的发送字节数
    size_t queued_bytes() const { return m_queued_bytes.load(std::memory_order_acquire); }

private:
    bool reserve_count() {
        size_t current = m_queued_count.load(std::memory_order_acquire);
        while (current < m_options.max_outbound_queue) {
            if (m_queued_count.compare_exchange_weak(current,
                    current + 1,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                return true;
            }
        }
        return false;
    }

    bool reserve_bytes(size_t bytes) {
        size_t current = m_queued_bytes.load(std::memory_order_acquire);
        while (bytes <= m_options.max_outbound_bytes &&
               current <= m_options.max_outbound_bytes - bytes) {
            if (m_queued_bytes.compare_exchange_weak(current,
                    current + bytes,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                return true;
            }
        }
        return false;
    }

    void release_count(size_t count = 1) {
        auto current = m_queued_count.load(std::memory_order_relaxed);
        while (current >= count) {
            if (m_queued_count.compare_exchange_weak(current,
                    current - count,
                    std::memory_order_relaxed,
                    std::memory_order_relaxed)) {
                return;
            }
        }
        m_queued_count.store(0, std::memory_order_relaxed);
    }

    void release_bytes(size_t bytes) {
        auto current = m_queued_bytes.load(std::memory_order_relaxed);
        while (current >= bytes) {
            if (m_queued_bytes.compare_exchange_weak(current,
                    current - bytes,
                    std::memory_order_relaxed,
                    std::memory_order_relaxed)) {
                return;
            }
        }
        m_queued_bytes.store(0, std::memory_order_relaxed);
    }

    RpcChannelOptions m_options;
    std::atomic<size_t> m_queued_count{0};
    std::atomic<size_t> m_queued_bytes{0};
};

namespace detail {

/**
 * @brief 捕获当前协程所属调度器
 *
 * @details 该awaitable不挂起，只从promise的taskRefView读取scheduler，用于把channel
 *          reader/writer loop提交回同一个runtime-owned调度器。
 */
class CurrentSchedulerAwaitable {
public:
    bool await_ready() const noexcept { return false; }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) noexcept {
        m_scheduler = handle.promise().task_ref_view().belong_scheduler();
        return false;
    }

    Scheduler* await_resume() const noexcept { return m_scheduler; }

private:
    Scheduler* m_scheduler = nullptr;
};

}  // namespace detail

/**
 * @brief RPC连接级通道实现
 *
 * @details RpcChannelImpl拥有一个socket和一个ring buffer。所有调用通过线程安全MPSC
 *          出站队列进入单writer loop；所有响应由单reader loop读取，并按request_id
 *          分发给pending waiter。Task路径不使用阻塞锁、条件变量或sleep。
 * @tparam SocketType 底层socket类型
 */
template<typename SocketType, RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class RpcChannelImpl {
public:
    explicit RpcChannelImpl(const RpcReaderSetting& reader_setting = {},
                            const RpcWriterSetting& writer_setting = {},
                            size_t ring_buffer_size = kDefaultRpcRingBufferSize,
                            RpcChannelOptions options = {},
                            bool tcp_no_delay = true)
        : m_reader_setting(reader_setting)
        , m_writer_setting(writer_setting)
        , m_state(options)
        , m_outbound_backpressure(options)
        , m_metrics(options.metrics_callback)
        , m_ring_buffer_size(ring_buffer_size == 0 ? kDefaultRpcRingBufferSize : ring_buffer_size)
        , m_tcp_no_delay(tcp_no_delay)
    {
    }

    RpcChannelImpl(const RpcChannelImpl&) = delete;
    RpcChannelImpl& operator=(const RpcChannelImpl&) = delete;
    RpcChannelImpl(RpcChannelImpl&&) = delete;
    RpcChannelImpl& operator=(RpcChannelImpl&&) = delete;

    /**
     * @brief 连接到远端
     * @param host 目标主机地址
     * @param port 端口号
     * @return 连接任务；socket 选项配置或连接失败通过 IOError 返回
     * @note 创建非阻塞socket和ring buffer；不会阻塞OS线程。
     */
    Task<std::expected<void, IOError>> connect(const std::string& host, uint16_t port) {
        auto* connect_scheduler = co_await detail::CurrentSchedulerAwaitable{};
        if (connect_scheduler == nullptr) {
            connect_scheduler = galay::kernel::detail::current_scheduler();
        }
        m_io_scheduler.store(nullptr, std::memory_order_release);
        m_socket = std::make_unique<SocketType>(IPType::IPV4);
        m_ring_buffer = std::make_unique<RingBuffer<Strategy, std::dynamic_extent>>(m_ring_buffer_size);
        auto nonblock_result = m_socket->option().handle_non_block();
        if (!nonblock_result) {
            m_socket.reset();
            m_ring_buffer.reset();
            co_return std::unexpected(nonblock_result.error());
        }
        if (m_tcp_no_delay) {
            auto nodelay_result = m_socket->option().handle_tcp_no_delay();
            if (!nodelay_result) {
                m_socket.reset();
                m_ring_buffer.reset();
                co_return std::unexpected(nodelay_result.error());
            }
        }
        Host server_host(IPType::IPV4, host, port);
        auto connect_result = co_await m_socket->connect(server_host);
        if (!connect_result) {
            m_socket.reset();
            m_ring_buffer.reset();
            co_return std::unexpected(connect_result.error());
        }
        m_io_scheduler.store(connect_scheduler, std::memory_order_release);
        co_return std::expected<void, IOError>{};
    }

    /**
     * @brief 发起一元或兼容模式调用
     * @param service 服务名称
     * @param method 方法名称
     * @param mode 操作模式
     * @param end_of_stream 是否结束当前流
     * @param payload 消息负载
     * @param payload_len 消息负载字节数
     * @param options 操作选项
     * @return 调用结果；错误通过RpcError返回
     *
     * @details 调用方协程只把请求发送到MPSC队列并等待pending waiter，实际socket写入
     *          和响应读取由通道单writer/single-reader loop完成。
     * @note 取消 source 属于调用方 owner，必须活到调用返回；外部线程应向该 owner
     *       投递取消。writer 只访问 pending 的完成标志，不借用取消域。
     */
    Task<RpcCallResult> call_with_mode(const std::string& service,
                                     const std::string& method,
                                     RpcCallMode mode,
                                     bool end_of_stream,
                                     const char* payload,
                                     size_t payload_len,
                                     const RpcCallOptions& options = {}) {
        std::vector<char> owned_payload;
        if (payload != nullptr && payload_len > 0) {
            owned_payload.assign(payload, payload + payload_len);
        }
        return call_with_mode_owned(service,
                                    method,
                                    mode,
                                    end_of_stream,
                                    std::move(owned_payload),
                                    options);
    }

    /**
     * @brief 发起一元或兼容模式调用（移动拥有参数，避免二次拷贝）
     */
    Task<RpcCallResult> call_with_mode_owned(std::string service,
                                             std::string method,
                                             RpcCallMode mode,
                                             bool end_of_stream,
                                             std::vector<char> payload,
                                             RpcCallOptions options = {}) {
        if (!m_socket || !m_ring_buffer) {
            co_return RpcCallResult(std::unexpected(
                RpcError(RpcErrorCode::kConnectionClosed, "RPC channel is not connected")));
        }

        auto cancellation_token = options.cancellation_token();
        if (cancellation_token.has_value() && cancellation_token->cancelled()) {
            co_return RpcCallResult(std::unexpected(
                RpcError(RpcErrorCode::kCancelled, "RPC call cancelled before send")));
        }

        if (!m_loops_ready.load(std::memory_order_acquire)) {
            auto* scheduler = m_io_scheduler.load(std::memory_order_acquire);
            if (scheduler == nullptr) {
                scheduler = co_await detail::CurrentSchedulerAwaitable{};
            }
            if (scheduler == nullptr) {
                co_return RpcCallResult(std::unexpected(
                    RpcError(RpcErrorCode::kInternalError, "RPC channel has no scheduler")));
            }
            auto loops_started = co_await ensure_loops_started(scheduler);
            if (!loops_started.has_value() || !loops_started.value()) {
                if (m_shutdown_requested.load(std::memory_order_acquire) ||
                    m_writer_closed.load(std::memory_order_acquire)) {
                    co_return RpcCallResult(std::unexpected(
                        RpcError(RpcErrorCode::kConnectionClosed, "RPC channel is shutting down")));
                }
                co_return RpcCallResult(std::unexpected(
                    RpcError(RpcErrorCode::kInternalError, "Failed to start RPC channel loops")));
            }
        }
        if (m_shutdown_requested.load(std::memory_order_acquire) ||
            m_writer_closed.load(std::memory_order_acquire)) {
            co_return RpcCallResult(std::unexpected(
                RpcError(RpcErrorCode::kConnectionClosed, "RPC channel is shutting down")));
        }

        const uint32_t request_id = m_request_id.fetch_add(1, std::memory_order_relaxed);
        OutboundCall outbound;
        outbound.request.request_id(request_id);
        outbound.request.call_mode(mode);
        outbound.request.end_of_stream(end_of_stream);
        outbound.request.metadata() = options.metadata();
        if (!payload.empty()) {
            outbound.request.payload(std::move(payload));
        }
        const bool metrics_enabled = m_metrics.enabled();
        outbound.pending_hint = std::make_shared<RpcChannelPendingCall>();
        outbound.pending_hint->request_id = request_id;
        if (metrics_enabled) {
            outbound.started_at = std::chrono::steady_clock::now();
            outbound.pending_hint->service = service;
            outbound.pending_hint->method = method;
            outbound.pending_hint->started_at = outbound.started_at;
        }
        outbound.request.service_name(std::move(service));
        outbound.request.method_name(std::move(method));
        outbound.reserved_bytes = estimate_request_bytes(outbound.request);
        auto reserve_result = m_outbound_backpressure.reserve(outbound.reserved_bytes);
        if (!reserve_result.has_value()) {
            co_return RpcCallResult(std::unexpected(reserve_result.error()));
        }
        if (m_shutdown_requested.load(std::memory_order_acquire) ||
            m_writer_closed.load(std::memory_order_acquire)) {
            m_outbound_backpressure.release(outbound.reserved_bytes);
            co_return RpcCallResult(std::unexpected(
                RpcError(RpcErrorCode::kConnectionClosed, "RPC channel is shutting down")));
        }
        auto pending = outbound.pending_hint;
        // 注册在调用协程中析构；pending 的最后一个引用可能在 reader/writer 线程释放。
        RpcCancellationRegistration cancellation_registration;
        if (cancellation_token.has_value()) {
            cancellation_registration = cancellation_token->register_callback([pending = pending.get()] {
                if (pending->completed.exchange(true, std::memory_order_acq_rel)) {
                    return;
                }
                const bool notified = pending->waiter.notify(
                    RpcCallResult(std::unexpected(
                        RpcError(RpcErrorCode::kCancelled, "RPC call cancelled"))));
                if (!notified) {
                    RPC_LOG_WARN("[channel] [cancel] [notify-duplicate]",
                                 "request_id={}",
                                 pending->request_id);
                }
            });
        }

        const size_t reserved_bytes = outbound.reserved_bytes;
        if (!m_outbound.send(std::move(outbound))) {
            m_outbound_backpressure.release(reserved_bytes);
            co_return RpcCallResult(std::unexpected(
                RpcError(RpcErrorCode::kResourceExhausted, "RPC outbound queue rejected call")));
        }
        if (m_writer_closed.load(std::memory_order_seq_cst)) {
            drain_outbound_after_writer_exit();
            if (!pending->completed.exchange(true, std::memory_order_acq_rel)) {
                co_return RpcCallResult(std::unexpected(
                    RpcError(RpcErrorCode::kConnectionClosed, "RPC channel closed")));
            }
        }

        auto deadline = options.effective_deadline(RpcClock::now());
        std::expected<RpcCallResult, IOError> wait_result;
        if (deadline.has_value()) {
            auto now = RpcClock::now();
            if (*deadline <= now) {
                pending->completed.store(true, std::memory_order_release);
                request_pending_cleanup(request_id,
                                      RpcError(RpcErrorCode::kDeadlineExceeded,
                                               "RPC deadline exceeded"));
                co_return RpcCallResult(std::unexpected(
                    RpcError(RpcErrorCode::kDeadlineExceeded, "RPC deadline exceeded")));
            }
            auto timeout = std::chrono::duration_cast<std::chrono::milliseconds>(*deadline - now);
            if (timeout.count() <= 0) {
                timeout = std::chrono::milliseconds(1);
            }
            wait_result = co_await pending->waiter.wait().timeout(timeout);
        } else {
            wait_result = co_await pending->waiter.wait();
        }
        if (!wait_result.has_value()) {
            if (IOError::contains(wait_result.error().code(), kTimeout)) {
                pending->completed.store(true, std::memory_order_release);
                request_pending_cleanup(request_id,
                                      RpcError(RpcErrorCode::kDeadlineExceeded,
                                               "RPC deadline exceeded"));
                co_return RpcCallResult(std::unexpected(
                    RpcError(RpcErrorCode::kDeadlineExceeded, "RPC deadline exceeded")));
            }
            co_return RpcCallResult(std::unexpected(
                RpcError::from(wait_result.error(), RpcErrorCode::kInternalError)));
        }
        if (!wait_result.value().has_value() &&
            wait_result.value().error().code() == RpcErrorCode::kCancelled) {
            request_pending_cleanup(request_id,
                                  RpcError(RpcErrorCode::kCancelled, "RPC call cancelled"));
        }
        co_return std::move(wait_result.value());
    }

    /**
     * @brief 发送一次HEARTBEAT ping并等待pong
     * @return pong到达时成功；发送/连接错误通过RpcError返回
     *
     * @note 使用通道单writer和单reader loop，不会与一元调用竞争socket读取。
     */
    Task<RpcHeartbeatResult> send_heartbeat() {
        if (!m_socket || !m_ring_buffer) {
            co_return RpcHeartbeatResult(std::unexpected(
                RpcError(RpcErrorCode::kConnectionClosed, "RPC channel is not connected")));
        }

        if (!m_loops_ready.load(std::memory_order_acquire)) {
            auto* scheduler = m_io_scheduler.load(std::memory_order_acquire);
            if (scheduler == nullptr) {
                scheduler = co_await detail::CurrentSchedulerAwaitable{};
            }
            if (scheduler == nullptr) {
                co_return RpcHeartbeatResult(std::unexpected(
                    RpcError(RpcErrorCode::kInternalError, "Failed to start RPC channel loops")));
            }
            auto loops_started = co_await ensure_loops_started(scheduler);
            if (!loops_started.has_value() || !loops_started.value()) {
                if (m_shutdown_requested.load(std::memory_order_acquire) ||
                    m_writer_closed.load(std::memory_order_acquire)) {
                    co_return RpcHeartbeatResult(std::unexpected(
                        RpcError(RpcErrorCode::kConnectionClosed, "RPC channel is shutting down")));
                }
                co_return RpcHeartbeatResult(std::unexpected(
                    RpcError(RpcErrorCode::kInternalError, "Failed to start RPC channel loops")));
            }
        }
        if (m_shutdown_requested.load(std::memory_order_acquire) ||
            m_writer_closed.load(std::memory_order_acquire)) {
            co_return RpcHeartbeatResult(std::unexpected(
                RpcError(RpcErrorCode::kConnectionClosed, "RPC channel is shutting down")));
        }

        OutboundCall outbound;
        outbound.heartbeat = true;
        outbound.heartbeat_id = m_request_id.fetch_add(1, std::memory_order_relaxed);
        outbound.heartbeat_pending = std::make_shared<RpcChannelPendingHeartbeat>();
        outbound.heartbeat_pending->request_id = outbound.heartbeat_id;
        outbound.reserved_bytes = RPC_HEADER_SIZE;
        auto pending = outbound.heartbeat_pending;

        auto reserve_result = m_outbound_backpressure.reserve(outbound.reserved_bytes);
        if (!reserve_result.has_value()) {
            co_return RpcHeartbeatResult(std::unexpected(reserve_result.error()));
        }
        if (m_shutdown_requested.load(std::memory_order_acquire) ||
            m_writer_closed.load(std::memory_order_acquire)) {
            m_outbound_backpressure.release(outbound.reserved_bytes);
            co_return RpcHeartbeatResult(std::unexpected(
                RpcError(RpcErrorCode::kConnectionClosed, "RPC channel is shutting down")));
        }
        const size_t reserved_bytes = outbound.reserved_bytes;
        if (!m_outbound.send(std::move(outbound))) {
            m_outbound_backpressure.release(reserved_bytes);
            co_return RpcHeartbeatResult(std::unexpected(
                RpcError(RpcErrorCode::kResourceExhausted, "RPC outbound queue rejected heartbeat")));
        }
        if (m_writer_closed.load(std::memory_order_seq_cst)) {
            drain_outbound_after_writer_exit();
            if (!pending->completed.exchange(true, std::memory_order_acq_rel)) {
                co_return RpcHeartbeatResult(std::unexpected(
                    RpcError(RpcErrorCode::kConnectionClosed, "RPC channel closed")));
            }
        }

        auto wait_result = co_await pending->waiter.wait();
        if (!wait_result.has_value()) {
            co_return RpcHeartbeatResult(std::unexpected(
                RpcError::from(wait_result.error(), RpcErrorCode::kInternalError)));
        }
        co_return std::move(wait_result.value());
    }

    /// @brief 请求通道关闭并唤醒writer loop
    /// @return 无返回值
    void request_shutdown() {
        bool expected = false;
        if (m_shutdown_requested.compare_exchange_strong(expected, true,
                                                         std::memory_order_acq_rel,
                                                         std::memory_order_acquire)) {
            if (m_socket && m_socket->handle().fd >= 0) {
                int rc = 0;
                do {
                    rc = ::shutdown(m_socket->handle().fd, SHUT_RD);
                } while (rc < 0 && errno == EINTR);
                if (rc < 0 && errno != ENOTCONN && errno != EBADF) {
                    RPC_LOG_DEBUG("[channel] [shutdown] [shutdown-rd-failed]", "errno={}", errno);
                }
            }
            OutboundCall shutdown;
            shutdown.shutdown = true;
            if (!m_outbound.send(std::move(shutdown))) {
                RPC_LOG_WARN("[channel] [shutdown] [enqueue-failed]", "state={}", 1);
            }
        }
    }

    /**
     * @brief 关闭底层socket并等待通道循环退出
     * @return close结果；后台循环未退出时返回超时并保留socket
     *
     * @details reader/writer loop捕获this，close必须在RpcClient析构前给它们退出机会，
     *          否则局部客户端销毁后后台loop可能继续访问通道状态。等待通过sleep挂起，
     *          不阻塞OS线程。
     */
    Task<std::expected<void, IOError>> close() {
        request_shutdown();
        std::optional<IOError> shutdown_error;
        if (m_socket && m_socket->handle().fd >= 0) {
            int shutdown_result;
            do {
                shutdown_result = ::shutdown(m_socket->handle().fd, SHUT_RDWR);
            } while (shutdown_result < 0 && errno == EINTR);
            if (shutdown_result < 0 && errno != ENOTCONN) {
                shutdown_error.emplace(kDisconnectError, errno);
            }
        }
        // Serialize with any in-flight ensure_loops_started() so close() cannot
        // observe m_active_loops == 0 while m_loops_drained_waiter and loop tasks
        // are mid-publication. ensure_loops_started() checks m_shutdown_requested
        // under this lock, and writer_loop/reader_loop never acquire it.
        auto lock_res = co_await m_loops_start_mutex.lock();
        if (!lock_res.has_value()) {
            co_return std::unexpected(lock_res.error());
        }
        m_loops_start_mutex.unlock();

        // The reader owns awaitables that reference the socket's IOController.
        // Drain both background loops before destroying that controller; closing
        // the socket first lets a pending timeout resume into freed state.
        auto drain_result = co_await wait_for_background_tasks(std::chrono::milliseconds(1000));
        if (!drain_result.has_value() || !drain_result.value().has_value()) {
            co_return std::unexpected(IOError(kTimeout, 0));
        }
        std::expected<void, IOError> close_result = {};
        if (m_socket) {
            Scheduler* owner = m_io_scheduler.load(std::memory_order_acquire);
            Scheduler* current_sched = co_await detail::CurrentSchedulerAwaitable{};
            if (current_sched == nullptr) {
                current_sched = galay::kernel::detail::current_scheduler();
            }
            bool closed_on_owner = false;
            if (owner != nullptr && owner != current_sched) {
                auto waiter = std::make_shared<AsyncWaiter<OwnerCloseSignal>>();
                if (schedule_task(owner, close_socket_on_owner(m_socket.get(), OwnerCloseGuard(waiter)))) {
                    auto wait_res = co_await waiter->wait();
                    if (wait_res.has_value() && wait_res->executed && wait_res->close_result.has_value()) {
                        close_result = std::move(*wait_res->close_result);
                        closed_on_owner = true;
                    }
                }
            }
            if (!closed_on_owner) {
                close_result = co_await m_socket->close();
            }
        }
        if (close_result && shutdown_error) {
            co_return std::unexpected(*shutdown_error);
        }
        co_return close_result;
    }

    /// @brief 获取读取器
    /// @return 绑定当前连接的读取器
    RpcReaderImpl<SocketType, Strategy> get_reader() {
        return RpcReaderImpl<SocketType, Strategy>(*m_ring_buffer, m_reader_setting, *m_socket);
    }

    /// @brief 获取写入器
    /// @return 绑定当前连接的写入器
    RpcWriterImpl<SocketType> get_writer() {
        return RpcWriterImpl<SocketType>(m_writer_setting, *m_socket);
    }

    /// @brief 获取底层socket
    /// @return SocketType& 引用
    SocketType& socket() { return *m_socket; }
    /// @brief 获取RingBuffer
    /// @return RingBuffer<Strategy, std::dynamic_extent>& 引用
    RingBuffer<Strategy, std::dynamic_extent>& ring_buffer() { return *m_ring_buffer; }
    /// @brief 获取读取配置
    /// @return const RpcReaderSetting& 只读引用
    const RpcReaderSetting& reader_setting() const { return m_reader_setting; }
    /// @brief 当前pending数量
    /// @return 对应的大小或数量
    size_t pending_count() const { return m_pending_count.load(std::memory_order_acquire); }
    /// @brief 底层socket和RingBuffer是否已创建，可用于拒绝未连接的上层会话创建。
    /// @return socket 与环形缓冲区均已创建时返回 true，否则返回 false
    bool ready() const { return m_socket != nullptr && m_ring_buffer != nullptr; }
    /// @brief 一元通道后台读写循环是否已启动或已完成初始化
    bool loops_started() const noexcept {
        return m_loops_started.load(std::memory_order_acquire) ||
               m_loops_ready.load(std::memory_order_acquire);
    }
    /// @brief 通道是否已请求关闭或因对端关闭退出
    bool is_closed() const noexcept {
        return m_shutdown_requested.load(std::memory_order_acquire) ||
               m_writer_closed.load(std::memory_order_acquire) ||
               m_peer_closed.load(std::memory_order_acquire);
    }

private:
    struct OutboundCall {
        RpcRequest request;
        std::optional<RpcError> cleanup_error;
        std::shared_ptr<RpcChannelPendingCall> pending_hint;
        std::shared_ptr<RpcChannelPendingHeartbeat> heartbeat_pending;
        std::chrono::steady_clock::time_point started_at{};
        size_t reserved_bytes = 0;
        uint32_t heartbeat_id = 0;
        uint32_t cleanup_request_id = 0;
        bool heartbeat = false;
        bool cleanup_pending = false;
        bool shutdown = false;
    };

    static size_t estimate_request_bytes(const RpcRequest& request) {
        return RPC_HEADER_SIZE + request.serialized_body_size();
    }

    struct OwnerCloseSignal {
        std::optional<std::expected<void, IOError>> close_result;
        bool executed = false;
    };

    class OwnerCloseGuard {
    public:
        explicit OwnerCloseGuard(std::shared_ptr<AsyncWaiter<OwnerCloseSignal>> waiter) noexcept
            : m_waiter(std::move(waiter))
        {
        }

        OwnerCloseGuard(const OwnerCloseGuard&) = delete;
        OwnerCloseGuard& operator=(const OwnerCloseGuard&) = delete;

        OwnerCloseGuard(OwnerCloseGuard&& other) noexcept
            : m_waiter(std::move(other.m_waiter))
            , m_signal(std::move(other.m_signal))
        {
        }

        OwnerCloseGuard& operator=(OwnerCloseGuard&&) = delete;

        ~OwnerCloseGuard() {
            if (m_waiter != nullptr) {
                if (!m_waiter->notify(std::move(m_signal))) {
                    RPC_LOG_DEBUG("[channel] [close] [owner-waiter-already-done]", "state={}", 1);
                }
            }
        }

        void complete(std::expected<void, IOError> result) noexcept {
            m_signal.executed = true;
            m_signal.close_result = std::move(result);
        }

    private:
        std::shared_ptr<AsyncWaiter<OwnerCloseSignal>> m_waiter;
        OwnerCloseSignal m_signal{};
    };

    static Task<void> close_socket_on_owner(SocketType* socket, OwnerCloseGuard guard) {
        auto res = co_await socket->close();
        guard.complete(std::move(res));
        co_return;
    }

    Task<bool> ensure_loops_started(Scheduler* fallback_scheduler) {
        if (m_shutdown_requested.load(std::memory_order_acquire)) {
            co_return false;
        }
        if (m_loops_ready.load(std::memory_order_acquire)) {
            co_return !m_shutdown_requested.load(std::memory_order_acquire);
        }

        auto lock_res = co_await m_loops_start_mutex.lock();
        if (!lock_res.has_value()) {
            co_return false;
        }
        struct UnlockGuard {
            AsyncMutex* mutex;
            ~UnlockGuard() {
                if (mutex != nullptr) {
                    mutex->unlock();
                }
            }
        } guard{&m_loops_start_mutex};

        if (m_shutdown_requested.load(std::memory_order_acquire)) {
            co_return false;
        }
        if (m_loops_ready.load(std::memory_order_acquire)) {
            co_return true;
        }

        Scheduler* scheduler = m_io_scheduler.load(std::memory_order_acquire);
        if (scheduler == nullptr) {
            scheduler = fallback_scheduler;
        }
        if (scheduler == nullptr) {
            co_return false;
        }
        m_io_scheduler.store(scheduler, std::memory_order_release);

        m_loops_started.store(true, std::memory_order_release);
        m_loops_drained_waiter = std::make_shared<AsyncWaiter<void>>();
        const size_t loops_before_start = m_active_loops.fetch_add(2, std::memory_order_acq_rel);
        if (loops_before_start > std::numeric_limits<size_t>::max() - 2) {
            RPC_LOG_WARN("[channel] [loops] [count-overflow-risk]",
                         "previous={}",
                         loops_before_start);
        }
        if (!schedule_task(scheduler, writer_loop())) {
            const size_t loops_before_sub = m_active_loops.fetch_sub(2, std::memory_order_acq_rel);
            if (loops_before_sub < 2) {
                RPC_LOG_WARN("[channel] [loops] [count-underflow]",
                             "previous={}",
                             loops_before_sub);
            }
            m_loops_drained_waiter.reset();
            m_loops_started.store(false, std::memory_order_release);
            co_return false;
        }
        if (!schedule_task(scheduler, reader_loop())) {
            const size_t loops_before_sub = m_active_loops.fetch_sub(1, std::memory_order_acq_rel);
            if (loops_before_sub == 0) {
                RPC_LOG_WARN("[channel] [loops] [count-underflow]",
                             "previous={}",
                             loops_before_sub);
            }
            request_shutdown();
            auto drain_result = co_await wait_for_background_tasks(std::chrono::milliseconds(1000));
            if (!drain_result.has_value() || !drain_result.value().has_value()) {
                RPC_LOG_WARN("[channel] [loops] [drain-failed-after-reader-schedule-failure]",
                             "state={}",
                             1);
            }
            m_loops_drained_waiter.reset();
            m_loops_started.store(false, std::memory_order_release);
            co_return false;
        }
        m_loops_ready.store(true, std::memory_order_release);
        co_return true;
    }

    Task<std::expected<void, IOError>> wait_for_background_tasks(std::chrono::milliseconds timeout) {
        if (m_active_loops.load(std::memory_order_acquire) == 0) {
            co_return std::expected<void, IOError>{};
        }
        if (auto waiter = m_loops_drained_waiter; waiter != nullptr) {
            if (m_active_loops.load(std::memory_order_acquire) == 0) {
                co_return std::expected<void, IOError>{};
            }
            auto wait_res = co_await waiter->wait().timeout(timeout);
            if (!wait_res.has_value() && m_active_loops.load(std::memory_order_acquire) != 0) {
                co_return std::unexpected(IOError(kTimeout, 0));
            }
            co_return std::expected<void, IOError>{};
        }
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (m_active_loops.load(std::memory_order_acquire) != 0) {
            if (std::chrono::steady_clock::now() >= deadline) {
                co_return std::unexpected(IOError(kTimeout, 0));
            }
            co_await sleep(std::chrono::milliseconds(1));
        }
        co_return std::expected<void, IOError>{};
    }

    Task<void> writer_loop() {
        LoopGuard guard(*this);
        static constexpr size_t kMaxWriteBatch = 64;
        std::vector<OutboundCall> batch;
        batch.reserve(kMaxWriteBatch);
        std::vector<char> write_buf;
        write_buf.reserve(4096);

        struct InFlightWrite {
            uint32_t id = 0;
            bool is_heartbeat = false;
        };
        std::vector<InFlightWrite> in_flight_writes;
        in_flight_writes.reserve(kMaxWriteBatch);

        struct ImmediateReject {
            std::shared_ptr<RpcChannelPendingCall> call;
            std::shared_ptr<RpcChannelPendingHeartbeat> heartbeat;
            RpcError error;
        };
        std::vector<ImmediateReject> rejects;
        rejects.reserve(8);

        while (!m_shutdown_requested.load(std::memory_order_acquire)) {
            batch.clear();
            auto recv_result = co_await m_outbound.recv_batch_to(batch, kMaxWriteBatch);
            if (!recv_result.has_value() || batch.empty()) {
                continue;
            }

            write_buf.clear();
            in_flight_writes.clear();
            rejects.clear();
            size_t batch_release_count = 0;
            size_t batch_release_bytes = 0;
            bool should_shutdown = m_shutdown_requested.load(std::memory_order_acquire);
            if (!should_shutdown) {
                for (const auto& item : batch) {
                    if (item.shutdown) {
                        should_shutdown = true;
                        break;
                    }
                }
            }

            // writer_loop 和 reader_loop 始终调度在同一个单线程 IOScheduler 上，
            // 且此处无 co_await 挂起点，直接访问 m_state / m_pending_heartbeats 无需 AsyncMutex。
            if (should_shutdown) {
                const RpcError closed_err(RpcErrorCode::kConnectionClosed, "RPC channel closed");
                for (auto& outbound : batch) {
                    if (outbound.shutdown) {
                        continue;
                    }
                    if (outbound.cleanup_pending) {
                        if (outbound.cleanup_error.has_value()) {
                            if (!m_state.fail_pending(
                                    outbound.cleanup_request_id, *outbound.cleanup_error)) {
                                RPC_LOG_DEBUG("[channel] [cleanup] [pending-missing]",
                                              "request_id={}",
                                              outbound.cleanup_request_id);
                            }
                        }
                        continue;
                    }
                    ++batch_release_count;
                    batch_release_bytes += outbound.reserved_bytes;
                    if (outbound.heartbeat) {
                        rejects.push_back(ImmediateReject{
                            nullptr,
                            std::move(outbound.heartbeat_pending),
                            closed_err
                        });
                    } else if (outbound.pending_hint &&
                               !outbound.pending_hint->completed.load(std::memory_order_acquire)) {
                        rejects.push_back(ImmediateReject{
                            std::move(outbound.pending_hint),
                            nullptr,
                            closed_err
                        });
                    }
                }
            } else {
                for (size_t i = 0; i < batch.size(); ++i) {
                    auto& outbound = batch[i];
                    if (outbound.cleanup_pending) {
                        if (outbound.cleanup_error.has_value()) {
                            const bool failed = m_state.fail_pending(outbound.cleanup_request_id,
                                                                     *outbound.cleanup_error);
                            if (!failed) {
                                RPC_LOG_DEBUG("[channel] [cleanup] [pending-missing]",
                                              "request_id={}",
                                              outbound.cleanup_request_id);
                            }
                        }
                        continue;
                    }
                    if (outbound.heartbeat) {
                        ++batch_release_count;
                        batch_release_bytes += outbound.reserved_bytes;
                        const bool inserted = register_heartbeat_locked(outbound.heartbeat_id,
                                                                        outbound.heartbeat_pending);
                        if (!inserted) {
                            rejects.push_back(ImmediateReject{
                                nullptr,
                                std::move(outbound.heartbeat_pending),
                                RpcError(RpcErrorCode::kInvalidRequest, "Duplicate RPC heartbeat id")
                            });
                            continue;
                        }
                        const size_t base = write_buf.size();
                        write_buf.resize(base + RPC_HEADER_SIZE);
                        RpcHeader hb_header;
                        hb_header.m_type = static_cast<uint8_t>(RpcMessageType::HEARTBEAT);
                        hb_header.m_request_id = outbound.heartbeat_id;
                        hb_header.m_body_length = 0;
                        hb_header.serialize(write_buf.data() + base);
                        in_flight_writes.push_back(InFlightWrite{outbound.heartbeat_id, true});
                        continue;
                    }

                    ++batch_release_count;
                    batch_release_bytes += outbound.reserved_bytes;
                    if (outbound.pending_hint->completed.load(std::memory_order_acquire)) {
                        continue;
                    }

                    auto valid = outbound.request.validate_for_write();
                    if (!valid.has_value()) {
                        rejects.push_back(ImmediateReject{
                            std::move(outbound.pending_hint),
                            nullptr,
                            valid.error()
                        });
                        continue;
                    }

                    auto registered = m_state.register_pending(outbound.pending_hint);
                    if (!registered.has_value()) {
                        rejects.push_back(ImmediateReject{
                            std::move(outbound.pending_hint),
                            nullptr,
                            registered.error()
                        });
                        continue;
                    }

                    auto appended = outbound.request.append_serialized(write_buf);
                    if (!appended.has_value()) {
                        if (!m_state.fail_pending(
                                outbound.request.request_id(), appended.error())) {
                            RPC_LOG_DEBUG("[channel] [encode] [pending-already-completed]",
                                          "request_id={}",
                                          outbound.request.request_id());
                        }
                        continue;
                    }
                    in_flight_writes.push_back(InFlightWrite{outbound.request.request_id(), false});
                }
            }

            m_pending_count.store(m_state.pending_count(), std::memory_order_release);

            for (auto& reject : rejects) {
                if (reject.call) {
                    if (!reject.call->completed.exchange(true, std::memory_order_acq_rel)) {
                        const bool notified = reject.call->waiter.notify(
                            RpcCallResult(std::unexpected(reject.error)));
                        if (!notified) {
                            RPC_LOG_WARN("[channel] [register] [notify-duplicate]",
                                         "request_id={}",
                                         reject.call->request_id);
                        }
                    }
                } else if (reject.heartbeat) {
                    if (!reject.heartbeat->completed.exchange(true, std::memory_order_acq_rel)) {
                        const bool notified = reject.heartbeat->waiter.notify(
                            RpcHeartbeatResult(std::unexpected(reject.error)));
                        if (!notified) {
                            RPC_LOG_WARN("[channel] [heartbeat] [notify-duplicate]",
                                         "request_id={}",
                                         reject.heartbeat->request_id);
                        }
                    }
                }
            }

            if (!write_buf.empty()) {
                std::optional<RpcError> send_error;
                size_t sent = 0;
                while (sent < write_buf.size()) {
                    auto sr = co_await m_socket->send(write_buf.data() + sent, write_buf.size() - sent);
                    if (!sr.has_value()) {
                        send_error = RpcError::from(sr.error(), RpcErrorCode::kInternalError);
                        break;
                    }
                    if (sr.value() == 0) {
                        send_error = RpcError::from(IOError(kSendFailed, 0), RpcErrorCode::kInternalError);
                        break;
                    }
                    sent += sr.value();
                }

                m_outbound_backpressure.release_batch(batch_release_count, batch_release_bytes);

                if (send_error.has_value()) {
                    for (const auto& entry : in_flight_writes) {
                        if (entry.is_heartbeat) {
                            if (!fail_heartbeat(entry.id, *send_error)) {
                                RPC_LOG_DEBUG("[channel] [heartbeat] [fail-missing]",
                                              "request_id={}",
                                              entry.id);
                            }
                        } else {
                            if (!m_state.fail_pending(entry.id, *send_error)) {
                                RPC_LOG_DEBUG("[channel] [send] [fail-pending-missing]",
                                              "request_id={}",
                                              entry.id);
                            }
                        }
                    }
                    m_pending_count.store(m_state.pending_count(), std::memory_order_release);
                    m_peer_closed.store(true, std::memory_order_release);
                    request_shutdown();
                    break;
                }
            } else if (batch_release_count > 0) {
                m_outbound_backpressure.release_batch(batch_release_count, batch_release_bytes);
            }

            if (should_shutdown) {
                break;
            }
        }

        m_writer_closed.store(true, std::memory_order_seq_cst);
        drain_outbound_after_writer_exit();
        const RpcError exit_error = m_peer_closed.load(std::memory_order_acquire)
            ? RpcError(RpcErrorCode::kConnectionClosed, "Connection closed")
            : RpcError(RpcErrorCode::kUnavailable, "RPC channel closed");
        fail_all_waiters_locked(exit_error);
        co_return;
    }

    Task<void> reader_loop() {
        LoopGuard guard(*this);
        std::vector<char> body_scratch;
        std::vector<RpcResponse> ready_responses;
        ready_responses.reserve(32);
        std::vector<uint32_t> ready_heartbeats;
        ready_heartbeats.reserve(8);
        struct MetricRecord {
            std::shared_ptr<RpcChannelPendingCall> pending;
            RpcErrorCode status = RpcErrorCode::kOk;
            size_t pending_count = 0;
        };
        std::vector<MetricRecord> metrics_batch;
        const bool metrics_enabled = m_metrics.enabled();
        if (metrics_enabled) {
            metrics_batch.reserve(32);
        }

        // 持锁态同步分发批次（零子协程分配）。
        auto dispatch_ready_batch_locked = [&]() {
            for (uint32_t hb_id : ready_heartbeats) {
                const bool completed = complete_heartbeat(hb_id);
                if (!completed) {
                    RPC_LOG_DEBUG("[channel] [heartbeat] [late-or-unknown]",
                                  "request_id={}",
                                  hb_id);
                }
            }
            ready_heartbeats.clear();

            if (metrics_enabled) {
                metrics_batch.clear();
            }
            for (auto& response : ready_responses) {
                const auto metric_status = response.error_code();
                auto dispatch_result = m_state.dispatch_response(std::move(response));
                if (!dispatch_result.has_value()) {
                    RPC_LOG_WARN("[channel] [recv] [late-or-unknown-response]",
                                 "code={} error={}",
                                 static_cast<int>(dispatch_result.error().code()),
                                 dispatch_result.error().message());
                    continue;
                }
                if (metrics_enabled) {
                    metrics_batch.push_back(MetricRecord{
                        std::move(dispatch_result.value()),
                        metric_status,
                        m_state.pending_count()
                    });
                }
            }
            ready_responses.clear();
            m_pending_count.store(m_state.pending_count(), std::memory_order_release);
        };

        auto emit_metrics_batch = [&]() {
            if (!metrics_enabled) {
                return;
            }
            for (const auto& rec : metrics_batch) {
                emit_metric(*rec.pending, rec.status, rec.pending_count);
            }
            metrics_batch.clear();
        };

        std::optional<RpcError> fatal_error;
        while (!m_shutdown_requested.load(std::memory_order_acquire) &&
               !fatal_error.has_value()) {
            // 排空 RingBuffer 中所有已就绪完整帧（零 awaitable 构造、连续段零拷贝）。
            while (!m_shutdown_requested.load(std::memory_order_acquire)) {
                const size_t readable = m_ring_buffer->readable();
                if (readable < RPC_HEADER_SIZE) {
                    break;
                }

                std::array<struct iovec, 2> read_iovecs{};
                const size_t iov_count = m_ring_buffer->get_read_iovecs(read_iovecs);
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
                    fatal_error = RpcError(RpcErrorCode::kInvalidResponse, "Invalid header");
                    break;
                }

                if (header.m_type == static_cast<uint8_t>(RpcMessageType::HEARTBEAT)) {
                    m_ring_buffer->consume(RPC_HEADER_SIZE);
                    ready_heartbeats.push_back(header.m_request_id);
                    continue;
                }

                if (header.m_type != static_cast<uint8_t>(RpcMessageType::RESPONSE)) {
                    fatal_error = RpcError(RpcErrorCode::kInvalidResponse, "Unexpected RPC message type");
                    break;
                }

                if (header.m_body_length > m_reader_setting.max_message_size) {
                    fatal_error = RpcError(RpcErrorCode::kInvalidResponse, "Message too large");
                    break;
                }

                const size_t frame_size = RPC_HEADER_SIZE + header.m_body_length;
                if (readable >= frame_size) {
                    RpcResponse response;
                    response.request_id(header.m_request_id);
                    response.call_mode(rpc_decode_call_mode(header.m_flags));
                    response.end_of_stream(rpc_is_end_stream(header.m_flags));

                    bool parsed = false;
                    if (iov_count > 0 && read_iovecs[0].iov_len >= frame_size) {
                        const auto* base = static_cast<const char*>(read_iovecs[0].iov_base);
                        parsed = response.deserialize_body(base + RPC_HEADER_SIZE, header.m_body_length);
                    } else {
                        body_scratch.resize(header.m_body_length);
                        if (header.m_body_length > 0) {
                            detail::copy_from_iovecs(read_span, RPC_HEADER_SIZE, body_scratch.data(), header.m_body_length);
                        }
                        parsed = response.deserialize_body(body_scratch.data(), header.m_body_length);
                    }
                    m_ring_buffer->consume(frame_size);

                    if (!parsed) {
                        fatal_error = RpcError(RpcErrorCode::kDeserializationError, "Failed to parse response body");
                        break;
                    }
                    ready_responses.push_back(std::move(response));
                    continue;
                }

                // 超出 RingBuffer 容量的超大响应帧：先分发已就绪批次，再流式读入 body_scratch。
                if (frame_size > m_ring_buffer->capacity()) {
                    if (!ready_heartbeats.empty() || !ready_responses.empty()) {
                        dispatch_ready_batch_locked();
                        emit_metrics_batch();
                    }
                    m_ring_buffer->consume(RPC_HEADER_SIZE);
                    body_scratch.resize(header.m_body_length);
                    size_t filled = 0;
                    const size_t avail = std::min(static_cast<size_t>(header.m_body_length),
                                                  m_ring_buffer->readable());
                    if (avail > 0) {
                        std::array<struct iovec, 2> rem_iovs{};
                        const size_t rem_cnt = m_ring_buffer->get_read_iovecs(rem_iovs);
                        detail::copy_from_iovecs(
                            std::span<const struct iovec>(rem_iovs.data(), rem_cnt),
                            0,
                            body_scratch.data(),
                            avail);
                        m_ring_buffer->consume(avail);
                        filled = avail;
                    }
                    while (filled < header.m_body_length &&
                           !m_shutdown_requested.load(std::memory_order_acquire)) {
                        auto r = co_await m_socket->recv(
                                     body_scratch.data() + filled,
                                     header.m_body_length - filled);
                        if (!r.has_value()) {
                            if (m_shutdown_requested.load(std::memory_order_acquire)) {
                                break;
                            }
                            fatal_error = detail::map_rpc_read_error(r.error());
                            break;
                        }
                        if (r.value() == 0) {
                            if (!m_shutdown_requested.load(std::memory_order_acquire)) {
                                fatal_error = RpcError(RpcErrorCode::kConnectionClosed, "Connection closed");
                            }
                            break;
                        }
                        filled += r.value();
                    }
                    if (fatal_error.has_value() || m_shutdown_requested.load(std::memory_order_acquire)) {
                        break;
                    }
                    RpcResponse response;
                    response.request_id(header.m_request_id);
                    response.call_mode(rpc_decode_call_mode(header.m_flags));
                    response.end_of_stream(rpc_is_end_stream(header.m_flags));
                    if (!response.deserialize_body(body_scratch.data(), header.m_body_length)) {
                        fatal_error = RpcError(RpcErrorCode::kDeserializationError, "Failed to parse response body");
                        break;
                    }
                    ready_responses.push_back(std::move(response));
                    continue;
                }

                // RingBuffer 中帧尚未收齐，跳出等待下一次 readv。
                break;
            }

            if (!ready_heartbeats.empty() || !ready_responses.empty()) {
                dispatch_ready_batch_locked();
                emit_metrics_batch();
            }

            if (fatal_error.has_value()) {
                m_peer_closed.store(true, std::memory_order_release);
                fail_all_waiters_locked(*fatal_error);
                request_shutdown();
                break;
            }
            if (m_shutdown_requested.load(std::memory_order_acquire)) {
                break;
            }

            std::array<struct iovec, 2> write_iovecs{};
            const size_t write_iov_count = m_ring_buffer->get_write_iovecs(write_iovecs);
            if (write_iov_count == 0) {
                m_peer_closed.store(true, std::memory_order_release);
                fail_all_waiters_locked(RpcError(RpcErrorCode::kInternalError, "No writable ring buffer space"));
                request_shutdown();
                break;
            }

            auto read_result = co_await m_socket->readv(
                                   std::span<const struct iovec>(write_iovecs.data(), write_iov_count));
            if (!read_result.has_value()) {
                if (m_shutdown_requested.load(std::memory_order_acquire)) {
                    break;
                }
                m_peer_closed.store(true, std::memory_order_release);
                fail_all_waiters_locked(detail::map_rpc_read_error(read_result.error()));
                request_shutdown();
                break;
            }

            if (read_result.value() == 0) {
                if (m_shutdown_requested.load(std::memory_order_acquire)) {
                    break;
                }
                m_peer_closed.store(true, std::memory_order_release);
                fail_all_waiters_locked(RpcError(RpcErrorCode::kConnectionClosed, "Connection closed"));
                request_shutdown();
                break;
            }

            m_ring_buffer->produce(read_result.value());
        }

        fail_all_waiters_locked(RpcError(RpcErrorCode::kUnavailable, "RPC channel closed"));
        co_return;
    }

    bool register_heartbeat_locked(uint32_t request_id,
                                   std::shared_ptr<RpcChannelPendingHeartbeat> pending) {
        for (const auto& entry : m_pending_heartbeats) {
            if (entry.first == request_id) {
                return false;
            }
        }
        m_pending_heartbeats.emplace_back(request_id, std::move(pending));
        return true;
    }

    bool complete_heartbeat(uint32_t request_id) {
        for (size_t i = 0; i < m_pending_heartbeats.size(); ++i) {
            if (m_pending_heartbeats[i].first == request_id) {
                auto pending = std::move(m_pending_heartbeats[i].second);
                if (i + 1 < m_pending_heartbeats.size()) {
                    m_pending_heartbeats[i] = std::move(m_pending_heartbeats.back());
                }
                m_pending_heartbeats.pop_back();
                if (pending->completed.exchange(true, std::memory_order_acq_rel)) {
                    return false;
                }
                const bool notified = pending->waiter.notify(RpcHeartbeatResult{});
                if (!notified) {
                    RPC_LOG_WARN("[channel] [heartbeat] [notify-duplicate]",
                                 "request_id={}",
                                 request_id);
                }
                return notified;
            }
        }
        return false;
    }

    bool fail_heartbeat(uint32_t request_id, const RpcError& error) {
        for (size_t i = 0; i < m_pending_heartbeats.size(); ++i) {
            if (m_pending_heartbeats[i].first == request_id) {
                auto pending = std::move(m_pending_heartbeats[i].second);
                if (i + 1 < m_pending_heartbeats.size()) {
                    m_pending_heartbeats[i] = std::move(m_pending_heartbeats.back());
                }
                m_pending_heartbeats.pop_back();
                if (pending->completed.exchange(true, std::memory_order_acq_rel)) {
                    return false;
                }
                const bool notified = pending->waiter.notify(RpcHeartbeatResult(std::unexpected(error)));
                if (!notified) {
                    RPC_LOG_WARN("[channel] [heartbeat] [notify-duplicate]",
                                 "request_id={}",
                                 request_id);
                }
                return notified;
            }
        }
        return false;
    }

    size_t fail_all_heartbeats(const RpcError& error) {
        if (m_pending_heartbeats.empty()) {
            return 0;
        }
        auto pending = std::move(m_pending_heartbeats);
        m_pending_heartbeats.clear();
        size_t notified_count = 0;
        for (auto& entry : pending) {
            auto& heartbeat = entry.second;
            if (!heartbeat->completed.exchange(true, std::memory_order_acq_rel)) {
                const bool notified = heartbeat->waiter.notify(
                    RpcHeartbeatResult(std::unexpected(error)));
                if (notified) {
                    ++notified_count;
                } else {
                    RPC_LOG_WARN("[channel] [heartbeat] [notify-duplicate]",
                                 "request_id={}",
                                 heartbeat->request_id);
                }
            }
        }
        return notified_count;
    }

    void fail_all_waiters_locked(const RpcError& error) {
        const size_t failed_pending = m_state.fail_all_pending(error);
        m_pending_count.store(0, std::memory_order_release);
        const size_t failed_heartbeats = fail_all_heartbeats(error);
        if (failed_pending > 0 || failed_heartbeats > 0) {
            RPC_LOG_DEBUG("[channel] [waiters] [failed-all]",
                          "pending={} heartbeats={}",
                          failed_pending,
                          failed_heartbeats);
        }
    }

    void emit_metric(const RpcChannelPendingCall& pending, RpcErrorCode status, size_t pending_count) {
        RpcMetricEvent event;
        event.service = pending.service;
        event.method = pending.method;
        event.pending_calls = pending_count;
        event.latency = std::chrono::steady_clock::now() - pending.started_at;
        event.status = status;
        m_metrics.emit(event);
    }

    void request_pending_cleanup(uint32_t request_id, RpcError error) {
        if (m_writer_closed.load(std::memory_order_acquire)) {
            return;
        }
        OutboundCall cleanup;
        cleanup.cleanup_pending = true;
        cleanup.cleanup_request_id = request_id;
        cleanup.cleanup_error = std::move(error);
        if (!m_outbound.send(std::move(cleanup))) {
            RPC_LOG_WARN("[channel] [cleanup] [enqueue-failed]",
                         "request_id={}",
                         request_id);
        }
    }

    void reject_outbound_item(OutboundCall& item, const RpcError& error) noexcept {
        if (item.shutdown || item.cleanup_pending) {
            return;
        }
        m_outbound_backpressure.release(item.reserved_bytes);
        if (item.heartbeat) {
            if (item.heartbeat_pending &&
                !item.heartbeat_pending->completed.exchange(true, std::memory_order_acq_rel)) {
                if (!item.heartbeat_pending->waiter.notify(
                        RpcHeartbeatResult(std::unexpected(error)))) {
                    RPC_LOG_DEBUG("[channel] [drain] [heartbeat-already-notified]",
                                  "heartbeat_id={}",
                                  item.heartbeat_id);
                }
            }
            return;
        }
        if (item.pending_hint &&
            !item.pending_hint->completed.exchange(true, std::memory_order_acq_rel)) {
            if (!item.pending_hint->waiter.notify(
                    RpcCallResult(std::unexpected(error)))) {
                RPC_LOG_DEBUG("[channel] [drain] [call-already-notified]",
                              "request_id={}",
                              item.pending_hint->request_id);
            }
        }
    }

    void drain_outbound_after_writer_exit() noexcept {
        // 仅在 m_writer_closed 发布后调用；无锁认领唯一消费者身份（0->1，重入标记 1->2），
        // 严格维持 UnboundedChannel::try_recv() 的单消费者前置条件。
        uint32_t state = m_drain_state.load(std::memory_order_acquire);
        for (;;) {
            if (state == 0) {
                if (m_drain_state.compare_exchange_weak(
                        state, 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    break;
                }
            } else if (state == 1) {
                if (m_drain_state.compare_exchange_weak(
                        state, 2, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    return;
                }
            } else {
                return;
            }
        }

        const RpcError closed_err(RpcErrorCode::kConnectionClosed, "RPC channel closed");
        for (;;) {
            while (auto item = m_outbound.try_recv()) {
                reject_outbound_item(*item, closed_err);
            }
            uint32_t expected = 1;
            if (m_drain_state.compare_exchange_strong(
                    expected, 0, std::memory_order_acq_rel, std::memory_order_acquire)) {
                break;
            }
            m_drain_state.store(1, std::memory_order_release);
        }
    }

private:
    class LoopGuard {
    public:
        explicit LoopGuard(RpcChannelImpl& channel)
            : m_channel(channel)
        {
        }

        ~LoopGuard()
        {
            const size_t loops_before_sub = m_channel.m_active_loops.fetch_sub(1,
                                                                               std::memory_order_acq_rel);
            if (loops_before_sub == 0) {
                RPC_LOG_WARN("[channel] [loops] [guard-underflow]",
                             "previous={}",
                             loops_before_sub);
            } else if (loops_before_sub == 1 && m_channel.m_loops_drained_waiter != nullptr) {
                // 全部后台循环均已退出，发布一次性完成事件唤醒 close()
                if (!m_channel.m_loops_drained_waiter->notify()) {
                    RPC_LOG_DEBUG("[channel] [loops] [drained-notify-duplicate]",
                                  "remaining={}",
                                  0);
                }
            }
        }

        LoopGuard(const LoopGuard&) = delete;
        LoopGuard& operator=(const LoopGuard&) = delete;

    private:
        RpcChannelImpl& m_channel;
    };

    std::unique_ptr<SocketType> m_socket;       ///< 底层socket
    std::unique_ptr<RingBuffer<Strategy, std::dynamic_extent>> m_ring_buffer;  ///< 读取ring buffer
    RpcReaderSetting m_reader_setting;         ///< 读取配置
    RpcWriterSetting m_writer_setting;         ///< 写入配置
    RpcChannelState m_state;                   ///< pending分发表
    RpcOutboundBackpressure m_outbound_backpressure;  ///< 出站队列背压计数
    RpcMetricsSink m_metrics;                  ///< 指标回调
    galay::mpsc::UnboundedChannel<OutboundCall> m_outbound;      ///< 线程安全出站队列
    std::vector<std::pair<uint32_t, std::shared_ptr<RpcChannelPendingHeartbeat>>> m_pending_heartbeats;  ///< heartbeat等待表
    std::shared_ptr<AsyncWaiter<void>> m_loops_drained_waiter;  ///< 后台loop排空事件等待器
    AsyncMutex m_loops_start_mutex;            ///< 串行化后台读写循环启动过程
    std::atomic<Scheduler*> m_io_scheduler{nullptr};  ///< connect() 绑定的所属 IO 调度器
    size_t m_ring_buffer_size;                 ///< ring buffer大小
    std::atomic<size_t> m_pending_count{0};    ///< 无锁诊断用pending数量快照
    std::atomic<uint32_t> m_request_id{0};     ///< 请求ID生成器
    std::atomic<uint32_t> m_drain_state{0};    ///< writer退出后单消费者排空状态机
    std::atomic<size_t> m_active_loops{0};      ///< 仍在访问通道状态的后台loop数量
    std::atomic<bool> m_loops_started{false};  ///< reader/writer loop启动认领标志
    std::atomic<bool> m_loops_ready{false};    ///< reader/writer loop已完成调度就绪标志
    std::atomic<bool> m_shutdown_requested{false};  ///< 是否请求关闭
    std::atomic<bool> m_writer_closed{false};  ///< writer_loop 是否已退出
    std::atomic<bool> m_peer_closed{false};    ///< 是否因对端关闭或传输异常退出
    bool m_tcp_no_delay = true;                ///< 是否为连接 socket 启用 TCP_NODELAY
};

using RpcChannel = RpcChannelImpl<AsyncTcpSocket>;

}  // namespace galay::rpc

#endif  // GALAY_RPC_CHANNEL_H
