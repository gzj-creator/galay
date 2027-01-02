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
#include "../details/rpc_spin_guard.h"
#include "../protoc/rpc_error.h"
#include "../protoc/rpc_message.h"
#include "../../galay-kernel/common/sleep.hpp"
#include "../../galay-kernel/async/async_dns.h"
#include "../../galay-kernel/async/async_waiter.h"
#include "../../galay-kernel/async/async_mutex.h"
#include "../../galay-kernel/concurrency/mpsc/unbounded_channel.h"
#include "../../galay-kernel/core/scheduler.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <expected>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>
#include <sys/socket.h>

namespace galay::rpc
{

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
    void* pool_node = nullptr;           ///< 关联池化节点（外部直接构造时为空）
    std::atomic<uint32_t> request_id{0}; ///< 请求ID（支持 writer_loop 冲突重分配跨线程原子同步）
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
    using RawReleaseFn = void (*)(void* ctx, RpcChannelPendingCall* pending) noexcept;

    struct DispatchedMetricInfo {
        std::string service;
        std::string method;
        std::chrono::steady_clock::time_point started_at{};
    };

    explicit RpcChannelState(RpcChannelOptions options = {})
        : m_options(options)
    {
        const size_t desired = m_options.max_in_flight > 2048
            ? 4096
            : std::max<size_t>(16, m_options.max_in_flight * 2);
        init_table(next_power_of_two(desired));
    }

    ~RpcChannelState() {
        for (auto& slot : m_slots) {
            if (slot.occupied) {
                release_slot_payload(slot);
            }
        }
    }

    /**
     * @brief 分配一个当前不在 pending 表中的非零 request_id（防止 32 位回绕冲突）
     */
    uint32_t allocate_free_request_id(std::atomic<uint32_t>& generator) const noexcept {
        const size_t max_probes = m_slots.size() + 2;
        for (size_t probe = 0; probe < max_probes; ++probe) {
            const uint32_t candidate = generator.fetch_add(1, std::memory_order_relaxed) + 1u;
            if (candidate != 0 && find_slot_index(candidate) == kNpos) {
                return candidate;
            }
        }
        return generator.fetch_add(1, std::memory_order_relaxed) + 1u;
    }

    /**
     * @brief 注册pending请求
     * @param request_id 请求ID
     * @return 成功时返回pending waiter；失败时返回错误
     */
    std::expected<std::shared_ptr<RpcChannelPendingCall>, RpcError> register_pending(uint32_t request_id) {
        auto pending = std::make_shared<RpcChannelPendingCall>();
        pending->request_id.store(request_id, std::memory_order_relaxed);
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
        const uint32_t request_id = pending->request_id.load(std::memory_order_acquire);
        if (m_size >= m_options.max_in_flight) {
            return std::unexpected(RpcError(RpcErrorCode::kResourceExhausted,
                                            "RPC channel max in-flight exceeded"));
        }
        if (find_slot_index(request_id) != kNpos) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                            "Duplicate RPC request id"));
        }

        maybe_grow();
        RpcChannelPendingCall* raw = pending.get();
        insert_unchecked(request_id, raw, std::move(pending), nullptr, nullptr);
        return m_slots[find_slot_index(request_id)].value;
    }

    /**
     * @brief 注册池化/内联生命周期托管的原始 pending 指针（0 shared_ptr 分配）
     */
    std::expected<void, RpcError> register_raw_pending(
        RpcChannelPendingCall* pending,
        RawReleaseFn release_fn = nullptr,
        void* release_ctx = nullptr) {
        if (pending == nullptr) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                            "RPC pending call is null"));
        }
        const uint32_t request_id = pending->request_id.load(std::memory_order_acquire);
        if (m_size >= m_options.max_in_flight) {
            return std::unexpected(RpcError(RpcErrorCode::kResourceExhausted,
                                            "RPC channel max in-flight exceeded"));
        }
        if (find_slot_index(request_id) != kNpos) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                            "Duplicate RPC request id"));
        }
        maybe_grow();
        insert_unchecked(request_id, pending, nullptr, release_fn, release_ctx);
        return {};
    }

    /**
     * @brief 根据响应request_id通知对应pending waiter（兼容单元测试接口）
     * @param response 收到的响应
     * @return 成功或INVALID_RESPONSE
     */
    std::expected<std::shared_ptr<RpcChannelPendingCall>, RpcError> dispatch_response(RpcResponse response) {
        const size_t idx = find_slot_index(response.request_id());
        if (idx == kNpos) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidResponse,
                                            "Response request id has no pending call"));
        }

        RpcChannelPendingCall* raw = m_slots[idx].raw;
        auto owned = std::move(m_slots[idx].value);
        RawReleaseFn rel_fn = m_slots[idx].release_fn;
        void* rel_ctx = m_slots[idx].release_ctx;
        m_slots[idx].raw = nullptr;
        m_slots[idx].release_fn = nullptr;
        m_slots[idx].release_ctx = nullptr;
        erase_at(idx);

        if (!raw->completed.exchange(true, std::memory_order_acq_rel)) {
            const bool notified = raw->waiter.notify(
                RpcCallResult(std::optional<RpcResponse>(std::move(response))));
            if (!notified) {
                RPC_LOG_WARN("[channel] [recv] [notify-duplicate]",
                             "request_id={}",
                             raw->request_id.load(std::memory_order_relaxed));
            }
        }
        if (rel_fn != nullptr) {
            rel_fn(rel_ctx, raw);
        }
        return owned;
    }

    /**
     * @brief 快速分发响应并在唤醒前捕获可选指标字段（零 shared_ptr）
     */
    std::expected<bool, RpcError> dispatch_response_fast(
        RpcResponse response,
        bool capture_metrics,
        DispatchedMetricInfo* metric_out) {
        const size_t idx = find_slot_index(response.request_id());
        if (idx == kNpos) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidResponse,
                                            "Response request id has no pending call"));
        }

        RpcChannelPendingCall* raw = m_slots[idx].raw;
        auto owned = std::move(m_slots[idx].value);
        RawReleaseFn rel_fn = m_slots[idx].release_fn;
        void* rel_ctx = m_slots[idx].release_ctx;
        m_slots[idx].raw = nullptr;
        m_slots[idx].release_fn = nullptr;
        m_slots[idx].release_ctx = nullptr;
        erase_at(idx);

        bool notified = false;
        if (!raw->completed.exchange(true, std::memory_order_acq_rel)) {
            if (capture_metrics && metric_out != nullptr) {
                metric_out->service = raw->service;
                metric_out->method = raw->method;
                metric_out->started_at = raw->started_at;
            }
            notified = raw->waiter.notify(
                RpcCallResult(std::optional<RpcResponse>(std::move(response))));
            if (!notified) {
                RPC_LOG_WARN("[channel] [recv] [notify-duplicate]",
                             "request_id={}",
                             raw->request_id.load(std::memory_order_relaxed));
            }
        }
        if (rel_fn != nullptr) {
            rel_fn(rel_ctx, raw);
        }
        (void)owned; // 保活至 notify 完成后在作用域末尾释放
        return notified;
    }

    /**
     * @brief 静默移除已被调用侧取消/超时的 pending 槽位（不重复触发 waiter.notify）
     */
    bool erase_pending_silent(uint32_t request_id,
                              const RpcChannelPendingCall* expected_call = nullptr) noexcept {
        const size_t idx = find_slot_index(request_id);
        if (idx == kNpos) {
            return false;
        }
        if (expected_call != nullptr && m_slots[idx].raw != expected_call) {
            return false;
        }
        RpcChannelPendingCall* raw = m_slots[idx].raw;
        auto owned = std::move(m_slots[idx].value);
        RawReleaseFn rel_fn = m_slots[idx].release_fn;
        void* rel_ctx = m_slots[idx].release_ctx;
        m_slots[idx].raw = nullptr;
        m_slots[idx].release_fn = nullptr;
        m_slots[idx].release_ctx = nullptr;
        erase_at(idx);

        raw->completed.store(true, std::memory_order_release);
        if (rel_fn != nullptr) {
            rel_fn(rel_ctx, raw);
        }
        (void)owned; // 作用域末尾释放
        return true;
    }

    void clear_all_silent() noexcept {
        for (auto& slot : m_slots) {
            if (slot.occupied) {
                release_slot_payload(slot);
                slot.occupied = false;
                slot.key = 0;
            }
        }
        m_size = 0;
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

        RpcChannelPendingCall* raw = m_slots[idx].raw;
        auto owned = std::move(m_slots[idx].value);
        RawReleaseFn rel_fn = m_slots[idx].release_fn;
        void* rel_ctx = m_slots[idx].release_ctx;
        m_slots[idx].raw = nullptr;
        m_slots[idx].release_fn = nullptr;
        m_slots[idx].release_ctx = nullptr;
        erase_at(idx);

        bool notified = false;
        if (!raw->completed.exchange(true, std::memory_order_acq_rel)) {
            notified = raw->waiter.notify(RpcCallResult(std::unexpected(error)));
            if (!notified) {
                RPC_LOG_WARN("[channel] [fail] [notify-duplicate]",
                             "request_id={}",
                             raw->request_id.load(std::memory_order_relaxed));
            }
        }
        if (rel_fn != nullptr) {
            rel_fn(rel_ctx, raw);
        }
        (void)owned; // 保活至 notify 完成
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
        struct Extracted {
            RpcChannelPendingCall* raw = nullptr;
            std::shared_ptr<RpcChannelPendingCall> owned;
            RawReleaseFn release_fn = nullptr;
            void* release_ctx = nullptr;
        };
        std::vector<Extracted> pending_calls;
        pending_calls.reserve(m_size);
        for (auto& slot : m_slots) {
            if (slot.occupied) {
                pending_calls.push_back(Extracted{
                    slot.raw,
                    std::move(slot.value),
                    slot.release_fn,
                    slot.release_ctx
                });
                slot.occupied = false;
                slot.key = 0;
                slot.raw = nullptr;
                slot.release_fn = nullptr;
                slot.release_ctx = nullptr;
            }
        }
        m_size = 0;

        size_t notified_count = 0;
        for (auto& item : pending_calls) {
            if (!item.raw->completed.exchange(true, std::memory_order_acq_rel)) {
                const bool notified = item.raw->waiter.notify(RpcCallResult(std::unexpected(error)));
                if (notified) {
                    ++notified_count;
                } else {
                    RPC_LOG_WARN("[channel] [fail-all] [notify-duplicate]",
                                 "request_id={}",
                                 item.raw->request_id.load(std::memory_order_relaxed));
                }
            }
            if (item.release_fn != nullptr) {
                item.release_fn(item.release_ctx, item.raw);
            }
        }
        return notified_count;
    }

    /// @brief 当前pending请求数量
    /// @return 对应的大小或数量
    size_t pending_count() const { return m_size; }
    /// @brief 是否已达最大未完成上限
    bool at_capacity() const noexcept { return m_size >= m_options.max_in_flight; }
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
        RpcChannelPendingCall* raw = nullptr;
        std::shared_ptr<RpcChannelPendingCall> value;
        RawReleaseFn release_fn = nullptr;
        void* release_ctx = nullptr;
    };

    static void release_slot_payload(Slot& slot) noexcept {
        RpcChannelPendingCall* raw = std::exchange(slot.raw, nullptr);
        auto owned = std::move(slot.value);
        RawReleaseFn rel_fn = std::exchange(slot.release_fn, nullptr);
        void* rel_ctx = std::exchange(slot.release_ctx, nullptr);
        slot.occupied = false;
        slot.key = 0;
        if (rel_fn != nullptr && raw != nullptr) {
            rel_fn(rel_ctx, raw);
        }
        (void)owned;
    }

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
                insert_unchecked(
                    slot.key,
                    slot.raw,
                    std::move(slot.value),
                    slot.release_fn,
                    slot.release_ctx);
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

    void insert_unchecked(uint32_t key,
                          RpcChannelPendingCall* raw,
                          std::shared_ptr<RpcChannelPendingCall> value,
                          RawReleaseFn release_fn,
                          void* release_ctx) {
        size_t idx = hash_slot(key);
        while (m_slots[idx].occupied) {
            idx = (idx + 1) & m_mask;
        }
        m_slots[idx].key = key;
        m_slots[idx].occupied = true;
        m_slots[idx].raw = raw;
        m_slots[idx].value = std::move(value);
        m_slots[idx].release_fn = release_fn;
        m_slots[idx].release_ctx = release_ctx;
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
        m_slots[cur].raw = nullptr;
        m_slots[cur].value.reset();
        m_slots[cur].release_fn = nullptr;
        m_slots[cur].release_ctx = nullptr;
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
    /// @brief 是否允许直接发送指定大小帧（遵循 0 容量/最大字节配置）
    std::expected<void, RpcError> check_direct_allowance(size_t bytes) const {
        if (m_options.max_outbound_queue == 0) {
            return std::unexpected(RpcError(RpcErrorCode::kResourceExhausted,
                                            "RPC outbound queue limit exceeded"));
        }
        if (bytes > m_options.max_outbound_bytes) {
            return std::unexpected(RpcError(RpcErrorCode::kResourceExhausted,
                                            "RPC outbound byte limit exceeded"));
        }
        return {};
    }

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

/**
 * @brief 紧凑预编码请求帧（<= 256 B 栈内联零堆分配，> 256 B 单次紧凑缓冲）
 */
struct RpcSmallWireFrame {
    static constexpr size_t kInlineCapacity = 256;
    std::array<char, kInlineCapacity> inline_buf{};
    std::vector<char> heap_buf;
    size_t length = 0;
    uint32_t service_offset = 0;
    uint16_t service_len = 0;
    uint16_t method_len = 0;

    RpcSmallWireFrame() = default;
    RpcSmallWireFrame(RpcSmallWireFrame&& other) noexcept
        : heap_buf(std::move(other.heap_buf))
        , length(std::exchange(other.length, 0))
        , service_offset(std::exchange(other.service_offset, 0))
        , service_len(std::exchange(other.service_len, 0))
        , method_len(std::exchange(other.method_len, 0))
    {
        if (heap_buf.empty() && length > 0) {
            std::memcpy(inline_buf.data(), other.inline_buf.data(), length);
        }
    }
    RpcSmallWireFrame& operator=(RpcSmallWireFrame&& other) noexcept {
        if (this != &other) {
            heap_buf = std::move(other.heap_buf);
            length = std::exchange(other.length, 0);
            service_offset = std::exchange(other.service_offset, 0);
            service_len = std::exchange(other.service_len, 0);
            method_len = std::exchange(other.method_len, 0);
            if (heap_buf.empty() && length > 0) {
                std::memcpy(inline_buf.data(), other.inline_buf.data(), length);
            }
        }
        return *this;
    }
    RpcSmallWireFrame(const RpcSmallWireFrame&) = delete;
    RpcSmallWireFrame& operator=(const RpcSmallWireFrame&) = delete;

    RpcSmallWireFrame clone() const {
        RpcSmallWireFrame copy;
        copy.length = length;
        copy.service_offset = service_offset;
        copy.service_len = service_len;
        copy.method_len = method_len;
        if (!heap_buf.empty()) {
            copy.heap_buf = heap_buf;
        } else if (length > 0) {
            std::memcpy(copy.inline_buf.data(), inline_buf.data(), length);
        }
        return copy;
    }

    std::expected<void, RpcError> encode(uint32_t request_id,
                                         RpcCallMode call_mode,
                                         bool end_of_stream,
                                         std::string_view service,
                                         std::string_view method,
                                         const RpcMetadata& metadata,
                                         const char* payload,
                                         size_t payload_len) {
        auto prefix_res = detail::calc_request_prefix_size(service, method, metadata, payload_len);
        if (!prefix_res.has_value()) {
            return std::unexpected(prefix_res.error());
        }
        const size_t prefix_size = *prefix_res;
        const size_t total = prefix_size + payload_len;
        char* dst = nullptr;
        if (total <= kInlineCapacity) {
            heap_buf.clear();
            dst = inline_buf.data();
        } else {
            heap_buf.resize(total);
            dst = heap_buf.data();
        }
        length = total;
        service_offset = static_cast<uint32_t>(RPC_HEADER_SIZE + metadata.encoded_wire_size() + 2);
        service_len = static_cast<uint16_t>(service.size());
        method_len = static_cast<uint16_t>(method.size());
        detail::write_request_prefix_unchecked(
            dst, request_id, call_mode, end_of_stream, service, method, metadata, payload_len);
        if (payload_len > 0 && payload != nullptr) {
            std::memcpy(dst + prefix_size, payload, payload_len);
        }
        return {};
    }

    void patch_request_id(uint32_t request_id) noexcept {
        const uint32_t net_id = rpc_htonl(request_id);
        std::memcpy(mutable_data() + 8, &net_id, sizeof(net_id));
    }

    std::string_view service_view() const noexcept {
        if (service_len == 0 || static_cast<size_t>(service_offset) + service_len > length) {
            return {};
        }
        return std::string_view(data() + service_offset, service_len);
    }

    std::string_view method_view() const noexcept {
        const size_t offset = static_cast<size_t>(service_offset) + service_len + 2;
        if (method_len == 0 || offset + method_len > length) {
            return {};
        }
        return std::string_view(data() + offset, method_len);
    }

    char* mutable_data() noexcept {
        return heap_buf.empty() ? inline_buf.data() : heap_buf.data();
    }
    const char* data() const noexcept {
        return heap_buf.empty() ? inline_buf.data() : heap_buf.data();
    }
    size_t size() const noexcept { return length; }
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
template<typename SocketType>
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

    ~RpcChannelImpl() {
        release_unprocessed_call_cleanups();
        m_state.clear_all_silent();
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
        auto resolved_host = co_await galay::kernel::async_resolve_host(host, port, IPType::AUTO);
        if (!resolved_host.has_value()) {
            co_return std::unexpected(resolved_host.error());
        }
        const IPType sock_ip_type = resolved_host->is_ipv6() ? IPType::IPV6 : IPType::IPV4;
        m_socket = std::make_shared<SocketType>(sock_ip_type);
        m_ring_buffer = std::make_unique<RpcRingBuffer>(m_ring_buffer_size);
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
        auto connect_result = co_await m_socket->connect(*resolved_host);
        if (!connect_result) {
            m_socket.reset();
            m_ring_buffer.reset();
            co_return std::unexpected(connect_result.error());
        }
        m_io_scheduler.store(connect_scheduler, std::memory_order_release);
        co_return std::expected<void, IOError>{};
    }

    /**
     * @brief 零二次拷贝视图入口：在调用点直接构建内联/紧凑帧并发起 RPC 调用
     */
    Task<RpcCallResult> call_with_mode_view(std::string_view service,
                                            std::string_view method,
                                            RpcCallMode mode,
                                            bool end_of_stream,
                                            const char* payload,
                                            size_t payload_len,
                                            const RpcCallOptions& options = {},
                                            std::shared_ptr<void> owner_keepalive = nullptr) {
        SmallWireFrame frame;
        auto encode_res = frame.encode(
            0, mode, end_of_stream, service, method, options.metadata(), payload, payload_len);
        if (!encode_res.has_value()) {
            return make_immediate_error_call(std::move(encode_res.error()));
        }
        std::string metric_service;
        std::string metric_method;
        if (m_metrics.enabled()) {
            metric_service.assign(service.data(), service.size());
            metric_method.assign(method.data(), method.size());
        }
        return execute_encoded_call(
            std::move(frame),
            std::move(metric_service),
            std::move(metric_method),
            options,
            std::move(owner_keepalive));
    }

    /**
     * @brief 发起一元或兼容模式调用
     */
    Task<RpcCallResult> call_with_mode(std::string_view service,
                                       std::string_view method,
                                       RpcCallMode mode,
                                       bool end_of_stream,
                                       const char* payload,
                                       size_t payload_len,
                                       const RpcCallOptions& options = {}) {
        return call_with_mode_view(service, method, mode, end_of_stream, payload, payload_len, options);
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
        SmallWireFrame frame;
        auto encode_res = frame.encode(
            0,
            mode,
            end_of_stream,
            service,
            method,
            options.metadata(),
            payload.empty() ? nullptr : payload.data(),
            payload.size());
        if (!encode_res.has_value()) {
            return make_immediate_error_call(std::move(encode_res.error()));
        }
        std::string metric_service;
        std::string metric_method;
        if (m_metrics.enabled()) {
            metric_service = std::move(service);
            metric_method = std::move(method);
        }
        return execute_encoded_call(
            std::move(frame),
            std::move(metric_service),
            std::move(metric_method),
            std::move(options));
    }

    /**
     * @brief 发起调用侧已预编码的请求帧（零二次序列化/拷贝）
     */
    Task<RpcCallResult> call_preencoded(detail::RpcSmallWireFrame frame,
                                        RpcCallOptions options = {},
                                        std::shared_ptr<void> owner_keepalive = nullptr) {
        std::string metric_service;
        std::string metric_method;
        if (m_metrics.enabled()) {
            const auto sv = frame.service_view();
            const auto mv = frame.method_view();
            metric_service.assign(sv.data(), sv.size());
            metric_method.assign(mv.data(), mv.size());
        }
        return execute_encoded_call(
            std::move(frame),
            std::move(metric_service),
            std::move(metric_method),
            std::move(options),
            std::move(owner_keepalive));
    }

    /**
     * @brief 发送一次HEARTBEAT ping并等待pong（支持超时与取消）
     * @return pong到达时成功；发送/连接/超时错误通过RpcError返回
     */
    Task<RpcHeartbeatResult> send_heartbeat(const RpcCallOptions& options = {}) {
        if (!m_socket || !m_ring_buffer) {
            co_return RpcHeartbeatResult(std::unexpected(
                RpcError(RpcErrorCode::kConnectionClosed, "RPC channel is not connected")));
        }

        auto cancellation_token = options.cancellation_token();
        if (cancellation_token.has_value() && cancellation_token->cancelled()) {
            co_return RpcHeartbeatResult(std::unexpected(
                RpcError(RpcErrorCode::kCancelled, "RPC heartbeat cancelled before send")));
        }
        auto deadline = options.effective_deadline(RpcClock::now());
        if (deadline.has_value() && *deadline <= RpcClock::now()) {
            co_return RpcHeartbeatResult(std::unexpected(
                RpcError(RpcErrorCode::kDeadlineExceeded, "RPC heartbeat deadline exceeded")));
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

        const uint32_t hb_id = next_nonzero_id();
        auto pending = std::make_shared<RpcChannelPendingHeartbeat>();
        pending->request_id = hb_id;

        OutboundCall outbound;
        outbound.kind = OutboundKind::kHeartbeat;
        outbound.request_id = hb_id;
        outbound.heartbeat_pending = pending;
        outbound.reserved_bytes = RPC_HEADER_SIZE;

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

        bool cancelled_by_caller = false;
        RpcCancellationRegistration cancellation_registration;
        if (cancellation_token.has_value()) {
            cancellation_registration = cancellation_token->register_callback(
                [pending = pending.get(), &cancelled_by_caller] {
                    cancelled_by_caller = true;
                    if (pending->completed.exchange(true, std::memory_order_acq_rel)) {
                        return;
                    }
                    const bool notified = pending->waiter.notify(
                        RpcHeartbeatResult(std::unexpected(
                            RpcError(RpcErrorCode::kCancelled, "RPC heartbeat cancelled"))));
                    if (!notified) {
                        RPC_LOG_WARN("[channel] [heartbeat-cancel] [notify-duplicate]",
                                     "request_id={}",
                                     pending->request_id);
                    }
                });
        }

        if (cancelled_by_caller) {
            m_outbound_backpressure.release(outbound.reserved_bytes);
            co_return RpcHeartbeatResult(std::unexpected(
                RpcError(RpcErrorCode::kCancelled, "RPC heartbeat cancelled")));
        }

        const size_t reserved_bytes = outbound.reserved_bytes;
        m_outbound_inflight.fetch_add(1, std::memory_order_acq_rel);
        if (!m_outbound.send(std::move(outbound))) {
            m_outbound_inflight.fetch_sub(1, std::memory_order_acq_rel);
            m_outbound_backpressure.release(reserved_bytes);
            co_return RpcHeartbeatResult(std::unexpected(
                RpcError(RpcErrorCode::kResourceExhausted, "RPC outbound queue rejected heartbeat")));
        }
        HeartbeatWaitGuard hb_guard(this, pending, hb_id);
        if (m_writer_closed.load(std::memory_order_seq_cst)) {
            drain_outbound_after_writer_exit();
            if (!pending->completed.exchange(true, std::memory_order_acq_rel)) {
                hb_guard.disarm_cleanup();
                co_return RpcHeartbeatResult(std::unexpected(
                    RpcError(RpcErrorCode::kConnectionClosed, "RPC channel closed")));
            }
        }

        std::expected<RpcHeartbeatResult, IOError> wait_result;
        if (deadline.has_value()) {
            const auto now = RpcClock::now();
            if (*deadline <= now) {
                co_return RpcHeartbeatResult(std::unexpected(
                    RpcError(RpcErrorCode::kDeadlineExceeded, "RPC heartbeat deadline exceeded")));
            }
            auto timeout = std::chrono::duration_cast<std::chrono::milliseconds>(*deadline - now);
            if (timeout.count() <= 0) {
                timeout = std::chrono::milliseconds(1);
            }
            wait_result = co_await pending->waiter.wait().timeout(timeout);
        } else {
            wait_result = co_await pending->waiter.wait();
        }
        cancellation_registration.deactivate();
        if (!wait_result.has_value()) {
            if (IOError::contains(wait_result.error().code(), kTimeout)) {
                co_return RpcHeartbeatResult(std::unexpected(
                    RpcError(RpcErrorCode::kDeadlineExceeded, "RPC heartbeat deadline exceeded")));
            }
            co_return RpcHeartbeatResult(std::unexpected(
                RpcError::from(wait_result.error(), RpcErrorCode::kInternalError)));
        }
        if (wait_result.value().has_value() || !cancelled_by_caller) {
            hb_guard.disarm_cleanup();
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
            shutdown.kind = OutboundKind::kShutdown;
            m_outbound_inflight.fetch_add(1, std::memory_order_acq_rel);
            if (!m_outbound.send(std::move(shutdown))) {
                m_outbound_inflight.fetch_sub(1, std::memory_order_acq_rel);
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
            bool scheduled_on_owner = false;
            if (owner != nullptr && owner != current_sched) {
                auto waiter = std::make_shared<AsyncWaiter<OwnerCloseSignal>>();
                if (schedule_task(owner, close_socket_on_owner(m_socket, OwnerCloseGuard(waiter)))) {
                    scheduled_on_owner = true;
                    auto wait_res = co_await waiter->wait();
                    if (!wait_res.has_value()) {
                        close_result = std::unexpected(wait_res.error());
                    } else if (!wait_res->executed || !wait_res->close_result.has_value()) {
                        close_result = std::unexpected(IOError(kDisconnectError, 0));
                    } else {
                        close_result = std::move(*wait_res->close_result);
                    }
                }
            }
            if (!scheduled_on_owner) {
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
    RpcReaderImpl<SocketType> get_reader() {
        return RpcReaderImpl<SocketType>(*m_ring_buffer, m_reader_setting, *m_socket);
    }

    /// @brief 获取写入器
    /// @return 绑定当前连接的写入器
    RpcWriterImpl<SocketType> get_writer() {
        return RpcWriterImpl<SocketType>(*m_socket);
    }

    /// @brief 获取底层socket
    /// @return SocketType& 引用
    SocketType& socket() { return *m_socket; }
    /// @brief 获取RingBuffer
    /// @return RpcRingBuffer& 引用
    RpcRingBuffer& ring_buffer() { return *m_ring_buffer; }
    /// @brief 获取读取配置
    /// @return const RpcReaderSetting& 只读引用
    const RpcReaderSetting& reader_setting() const { return m_reader_setting; }
    /// @brief 当前pending数量
    /// @return 对应的大小或数量
    size_t pending_count() const { return m_pending_count.load(std::memory_order_acquire); }
    /// @brief 底层socket和RingBuffer是否已创建，可用于拒绝未连接的上层会话创建。
    /// @return socket 与环形缓冲区均已创建时返回 true，否则返回 false
    bool ready() const { return static_cast<bool>(m_socket) && static_cast<bool>(m_ring_buffer); }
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
    enum class OutboundKind : uint8_t {
        kCall = 0,
        kHeartbeat = 1,
        kWakeup = 2,
        kShutdown = 3,
    };

    using SmallWireFrame = detail::RpcSmallWireFrame;

    struct PendingNode {
        union {
            char uninit;
            RpcChannelPendingCall call;
        };
        std::atomic<uint8_t> refs{0};
        PendingNode* next_free = nullptr;
        uint8_t shard_idx = 0;
        bool constructed = false;

        PendingNode() noexcept : uninit(0) {}
        ~PendingNode() {
            if (constructed) {
                call.~RpcChannelPendingCall();
                constructed = false;
            }
        }
        PendingNode(const PendingNode&) = delete;
        PendingNode& operator=(const PendingNode&) = delete;

        void construct_call(uint32_t request_id) {
            if (constructed) {
                call.~RpcChannelPendingCall();
                constructed = false;
            }
            new (&call) RpcChannelPendingCall();
            call.pool_node = this;
            call.request_id.store(request_id, std::memory_order_relaxed);
            constructed = true;
        }

        void destroy_call() noexcept {
            if (constructed) {
                call.~RpcChannelPendingCall();
                constructed = false;
            }
        }
    };

    static constexpr size_t kPendingSlabChunkSize = 64;
    static constexpr size_t kPendingPoolShardCount = 8;

    struct alignas(64) PendingPoolShard {
        mutable std::atomic_flag lock = ATOMIC_FLAG_INIT;
        PendingNode* free_head = nullptr;
        std::vector<std::unique_ptr<PendingNode[]>> slabs;
    };

    static size_t current_pending_pool_shard() noexcept {
        static std::atomic<size_t> s_next_shard{0};
        thread_local const size_t tl_shard =
            s_next_shard.fetch_add(1, std::memory_order_relaxed) & (kPendingPoolShardCount - 1);
        return tl_shard;
    }

    struct OutboundCall {
        SmallWireFrame wire_frame;
        PendingNode* pending_node = nullptr;
        std::shared_ptr<RpcChannelPendingHeartbeat> heartbeat_pending;
        size_t reserved_bytes = 0;
        uint32_t request_id = 0;
        OutboundKind kind = OutboundKind::kCall;
        bool already_registered = false;
    };

    using CleanupSpinGuard = detail::SpinGuard;

    PendingNode* acquire_pending_node(uint32_t request_id) {
        const size_t shard_idx = current_pending_pool_shard();
        PendingPoolShard& shard = m_pending_pool_shards[shard_idx];
        PendingNode* node = nullptr;
        {
            CleanupSpinGuard shard_lock(shard.lock);
            if (shard.free_head == nullptr) {
                const size_t count = shard.slabs.empty()
                    ? kPendingSlabChunkSize / kPendingPoolShardCount : kPendingSlabChunkSize;
                auto& chunk = shard.slabs.emplace_back(std::make_unique<PendingNode[]>(count));
                for (size_t index = count; index > 0; --index) {
                    PendingNode* item = &chunk[index - 1];
                    item->shard_idx = static_cast<uint8_t>(shard_idx);
                    item->next_free = shard.free_head;
                    shard.free_head = item;
                }
            }
            node = shard.free_head;
            shard.free_head = node->next_free;
            node->next_free = nullptr;
        }
        node->construct_call(request_id);
        node->refs.store(2, std::memory_order_release);
        return node;
    }

    void release_pending_node(PendingNode* node) noexcept {
        if (node == nullptr) {
            return;
        }
        if (node->refs.fetch_sub(1, std::memory_order_acq_rel) != 1) {
            return;
        }
        node->destroy_call();
        PendingPoolShard& shard =
            m_pending_pool_shards[node->shard_idx & (kPendingPoolShardCount - 1)];
        CleanupSpinGuard shard_lock(shard.lock);
        node->next_free = shard.free_head;
        shard.free_head = node;
    }

    static PendingNode* node_from_call(RpcChannelPendingCall* call_ptr) noexcept {
        return call_ptr != nullptr ? static_cast<PendingNode*>(call_ptr->pool_node) : nullptr;
    }

    static void release_pending_callback(void* ctx, RpcChannelPendingCall* call_ptr) noexcept {
        if (ctx != nullptr && call_ptr != nullptr) {
            static_cast<RpcChannelImpl*>(ctx)->release_pending_node(node_from_call(call_ptr));
        }
    }

    uint32_t next_nonzero_id() noexcept {
        for (;;) {
            const uint32_t id = m_request_id.fetch_add(1, std::memory_order_relaxed) + 1u;
            if (id != 0) {
                return id;
            }
        }
    }

    static Task<RpcCallResult> make_immediate_error_call(RpcError err) {
        co_return RpcCallResult(std::unexpected(std::move(err)));
    }

    class PendingWaitGuard {
    public:
        PendingWaitGuard(RpcChannelImpl* channel, PendingNode* node, uint32_t request_id) noexcept
            : m_channel(channel)
            , m_node(node)
        {
            (void)request_id;
        }

        PendingWaitGuard(const PendingWaitGuard&) = delete;
        PendingWaitGuard& operator=(const PendingWaitGuard&) = delete;

        ~PendingWaitGuard() {
            if (m_node != nullptr) {
                if (m_needs_slot_cleanup) {
                    m_node->call.completed.store(true, std::memory_order_release);
                    if (m_channel != nullptr) {
                        m_channel->cleanup_abandoned_call(m_node);
                    }
                }
                if (m_channel != nullptr) {
                    m_channel->release_pending_node(m_node);
                }
            }
        }

        void arm_cleanup(uint32_t request_id) noexcept {
            (void)request_id;
            m_needs_slot_cleanup = true;
        }

        void disarm_cleanup() noexcept { m_needs_slot_cleanup = false; }

    private:
        RpcChannelImpl* m_channel = nullptr;
        PendingNode* m_node = nullptr;
        bool m_needs_slot_cleanup = false;
    };

    class HeartbeatWaitGuard {
    public:
        HeartbeatWaitGuard(RpcChannelImpl* channel,
                           std::shared_ptr<RpcChannelPendingHeartbeat> pending,
                           uint32_t hb_id) noexcept
            : m_channel(channel)
            , m_pending(std::move(pending))
            , m_hb_id(hb_id)
        {
        }

        HeartbeatWaitGuard(const HeartbeatWaitGuard&) = delete;
        HeartbeatWaitGuard& operator=(const HeartbeatWaitGuard&) = delete;

        ~HeartbeatWaitGuard() {
            if (m_needs_slot_cleanup && m_pending != nullptr) {
                m_pending->completed.store(true, std::memory_order_release);
                if (m_channel != nullptr) {
                    m_channel->cleanup_abandoned_heartbeat(m_hb_id);
                }
            }
        }

        void disarm_cleanup() noexcept { m_needs_slot_cleanup = false; }

    private:
        RpcChannelImpl* m_channel = nullptr;
        std::shared_ptr<RpcChannelPendingHeartbeat> m_pending;
        uint32_t m_hb_id = 0;
        bool m_needs_slot_cleanup = true;
    };

    Task<RpcCallResult> execute_encoded_call(SmallWireFrame frame,
                                             std::string metric_service,
                                             std::string metric_method,
                                             RpcCallOptions options,
                                             std::shared_ptr<void> owner_keepalive = nullptr) {
        (void)owner_keepalive; // 协程帧按值持有通道共享所有权直至调用结束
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

        auto deadline = options.effective_deadline(RpcClock::now());
        if (deadline.has_value() && *deadline <= RpcClock::now()) {
            co_return RpcCallResult(std::unexpected(
                RpcError(RpcErrorCode::kDeadlineExceeded, "RPC deadline exceeded")));
        }

        Scheduler* owner_sched = m_io_scheduler.load(std::memory_order_acquire);
        const bool on_owner_scheduler =
            (owner_sched != nullptr && galay::kernel::detail::current_scheduler() == owner_sched);

        if (on_owner_scheduler) {
            drain_pending_cleanups_on_owner();
        }

        uint32_t request_id = on_owner_scheduler
            ? m_state.allocate_free_request_id(m_request_id)
            : next_nonzero_id();
        frame.patch_request_id(request_id);

        PendingNode* node = acquire_pending_node(request_id);
        PendingWaitGuard wait_guard(this, node, request_id);
        RpcChannelPendingCall* pending = &node->call;
        if (m_metrics.enabled()) {
            pending->started_at = std::chrono::steady_clock::now();
            pending->service = std::move(metric_service);
            pending->method = std::move(metric_method);
        }

        bool cancelled_by_caller = false;
        RpcCancellationRegistration cancellation_registration;
        if (cancellation_token.has_value()) {
            cancellation_registration = cancellation_token->register_callback(
                [pending, &cancelled_by_caller] {
                    cancelled_by_caller = true;
                    if (pending->completed.exchange(true, std::memory_order_acq_rel)) {
                        return;
                    }
                    const bool notified = pending->waiter.notify(
                        RpcCallResult(std::unexpected(
                            RpcError(RpcErrorCode::kCancelled, "RPC call cancelled"))));
                    if (!notified) {
                        RPC_LOG_WARN("[channel] [cancel] [notify-duplicate]",
                                     "request_id={}",
                                     pending->request_id.load(std::memory_order_relaxed));
                    }
                });
            if (cancelled_by_caller) {
                release_pending_node(node);
                co_return RpcCallResult(std::unexpected(
                    RpcError(RpcErrorCode::kCancelled, "RPC call cancelled")));
            }
        }

        bool sent_via_fast_path = false;
        bool already_registered_on_owner = false;
        if constexpr (std::is_same_v<SocketType, AsyncTcpSocket>) {
            if (on_owner_scheduler &&
                !m_writer_sending_now &&
                m_direct_remainder.empty() &&
                m_outbound_inflight.load(std::memory_order_acquire) == 0 &&
                !m_shutdown_requested.load(std::memory_order_acquire) &&
                !m_writer_closed.load(std::memory_order_acquire)) {
                auto allow_res = m_outbound_backpressure.check_direct_allowance(frame.size());
                if (!allow_res.has_value()) {
                    cancellation_registration.deactivate();
                    release_pending_node(node);
                    co_return RpcCallResult(std::unexpected(allow_res.error()));
                }
                auto reg_res = m_state.register_raw_pending(
                    pending, &RpcChannelImpl::release_pending_callback, this);
                if (!reg_res.has_value()) {
                    cancellation_registration.deactivate();
                    release_pending_node(node);
                    co_return RpcCallResult(std::unexpected(reg_res.error()));
                }
                m_pending_count.store(m_state.pending_count(), std::memory_order_release);
                wait_guard.arm_cleanup(request_id);
                already_registered_on_owner = true;

                const int fd = m_socket->handle().fd;
                size_t direct_sent = 0;
                const size_t frame_total = frame.size();
                bool eagain_hit = false;
                while (direct_sent < frame_total) {
                    const ssize_t n = ::send(
                        fd,
                        frame.data() + direct_sent,
                        frame_total - direct_sent,
                        MSG_DONTWAIT | MSG_NOSIGNAL);
                    if (n > 0) {
                        direct_sent += static_cast<size_t>(n);
                        continue;
                    }
                    if (n < 0 && errno == EINTR) {
                        continue;
                    }
                    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                        eagain_hit = true;
                        break;
                    }
                    const int err_no = n == 0 ? 0 : errno;
                    const RpcError send_err = RpcError::from(
                        IOError(kSendFailed, static_cast<uint32_t>(err_no)),
                        RpcErrorCode::kInternalError);
                    cancellation_registration.deactivate();
                    m_state.erase_pending_silent(request_id, pending);
                    m_pending_count.store(m_state.pending_count(), std::memory_order_release);
                    wait_guard.disarm_cleanup();
                    m_peer_closed.store(true, std::memory_order_release);
                    request_shutdown();
                    co_return RpcCallResult(std::unexpected(send_err));
                }

                if (!eagain_hit) {
                    sent_via_fast_path = true;
                } else if (direct_sent > 0) {
                    // 部分字节已写入内核发送缓冲：将剩余字节放入 m_direct_remainder，
                    // writer_loop 保证在任何 m_outbound 批次前优先刷完该尾部，杜绝帧交错。
                    m_direct_remainder.insert(
                        m_direct_remainder.end(),
                        frame.data() + direct_sent,
                        frame.data() + frame_total);
                    m_direct_remainder_ids.push_back(request_id);
                    OutboundCall wakeup;
                    wakeup.kind = OutboundKind::kWakeup;
                    m_outbound_inflight.fetch_add(1, std::memory_order_acq_rel);
                    if (!m_outbound.send(std::move(wakeup))) {
                        m_outbound_inflight.fetch_sub(1, std::memory_order_acq_rel);
                    }
                    sent_via_fast_path = true;
                }
            }
        }

        if (!sent_via_fast_path) {
            const size_t reserved_bytes = frame.size();
            auto reserve_result = m_outbound_backpressure.reserve(reserved_bytes);
            if (!reserve_result.has_value()) {
                cancellation_registration.deactivate();
                if (already_registered_on_owner) {
                    m_state.erase_pending_silent(request_id, pending);
                    m_pending_count.store(m_state.pending_count(), std::memory_order_release);
                    wait_guard.disarm_cleanup();
                } else {
                    release_pending_node(node);
                }
                co_return RpcCallResult(std::unexpected(reserve_result.error()));
            }
            if (m_shutdown_requested.load(std::memory_order_acquire) ||
                m_writer_closed.load(std::memory_order_acquire)) {
                m_outbound_backpressure.release(reserved_bytes);
                cancellation_registration.deactivate();
                if (already_registered_on_owner) {
                    m_state.erase_pending_silent(request_id, pending);
                    m_pending_count.store(m_state.pending_count(), std::memory_order_release);
                    wait_guard.disarm_cleanup();
                } else {
                    release_pending_node(node);
                }
                co_return RpcCallResult(std::unexpected(
                    RpcError(RpcErrorCode::kConnectionClosed, "RPC channel is shutting down")));
            }

            OutboundCall outbound;
            outbound.kind = OutboundKind::kCall;
            outbound.wire_frame = std::move(frame);
            outbound.pending_node = already_registered_on_owner ? nullptr : node;
            outbound.request_id = request_id;
            outbound.reserved_bytes = reserved_bytes;
            outbound.already_registered = already_registered_on_owner;

            m_outbound_inflight.fetch_add(1, std::memory_order_acq_rel);
            if (!m_outbound.send(std::move(outbound))) {
                m_outbound_inflight.fetch_sub(1, std::memory_order_acq_rel);
                m_outbound_backpressure.release(reserved_bytes);
                cancellation_registration.deactivate();
                if (already_registered_on_owner) {
                    m_state.erase_pending_silent(request_id, pending);
                    m_pending_count.store(m_state.pending_count(), std::memory_order_release);
                    wait_guard.disarm_cleanup();
                } else {
                    release_pending_node(node);
                }
                co_return RpcCallResult(std::unexpected(
                    RpcError(RpcErrorCode::kResourceExhausted, "RPC outbound queue rejected call")));
            }
            wait_guard.arm_cleanup(request_id);
            if (m_writer_closed.load(std::memory_order_seq_cst)) {
                drain_outbound_after_writer_exit();
                if (!pending->completed.exchange(true, std::memory_order_acq_rel)) {
                    cancellation_registration.deactivate();
                    wait_guard.disarm_cleanup();
                    co_return RpcCallResult(std::unexpected(
                        RpcError(RpcErrorCode::kConnectionClosed, "RPC channel closed")));
                }
            }
        }

        std::expected<RpcCallResult, IOError> wait_result;
        if (deadline.has_value()) {
            auto now = RpcClock::now();
            if (*deadline <= now) {
                cancellation_registration.deactivate();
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
        cancellation_registration.deactivate();
        if (!wait_result.has_value()) {
            if (IOError::contains(wait_result.error().code(), kTimeout)) {
                co_return RpcCallResult(std::unexpected(
                    RpcError(RpcErrorCode::kDeadlineExceeded, "RPC deadline exceeded")));
            }
            co_return RpcCallResult(std::unexpected(
                RpcError::from(wait_result.error(), RpcErrorCode::kInternalError)));
        }
        if (wait_result.value().has_value() || !cancelled_by_caller) {
            // 响应已由 reader_loop 分发，或错误已由 writer_loop / close 摘除并通知
            wait_guard.disarm_cleanup();
        }
        co_return std::move(wait_result.value());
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
            if (m_waiter) {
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

    static Task<void> close_socket_on_owner(std::shared_ptr<SocketType> socket, OwnerCloseGuard guard) {
        if (!socket) {
            guard.complete(std::expected<void, IOError>{});
            co_return;
        }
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
        if (auto waiter = m_loops_drained_waiter) {
            if (m_active_loops.load(std::memory_order_acquire) == 0) {
                co_return std::expected<void, IOError>{};
            }
            auto wait_res = co_await waiter->wait().timeout(timeout);
            if (!wait_res.has_value() && m_active_loops.load(std::memory_order_acquire) != 0) {
                co_return std::unexpected(IOError(kTimeout, 0));
            }
            co_return std::expected<void, IOError>{};
        }
        const auto deadline = detail::saturating_add_time_point(
            std::chrono::steady_clock::now(), timeout);
        while (m_active_loops.load(std::memory_order_acquire) != 0) {
            if (std::chrono::steady_clock::now() >= deadline) {
                co_return std::unexpected(IOError(kTimeout, 0));
            }
            co_await sleep(std::chrono::milliseconds(1));
        }
        co_return std::expected<void, IOError>{};
    }

    Task<std::optional<RpcError>> send_buffer_with_timeout(const char* data, size_t total_len) {
        struct SendingFlagGuard {
            bool& flag;
            explicit SendingFlagGuard(bool& f) noexcept : flag(f) { flag = true; }
            ~SendingFlagGuard() { flag = false; }
        } sending_guard{m_writer_sending_now};

        size_t sent = 0;
        while (sent < total_len) {
            std::expected<size_t, IOError> sr;
            if (m_writer_setting.write_timeout_ms > 0) {
                if constexpr (requires {
                    m_socket->send(data + sent, total_len - sent)
                        .timeout(std::chrono::milliseconds(1));
                }) {
                    sr = co_await m_socket->send(data + sent, total_len - sent)
                        .timeout(std::chrono::milliseconds(m_writer_setting.write_timeout_ms));
                } else {
                    sr = co_await m_socket->send(data + sent, total_len - sent);
                }
            } else {
                sr = co_await m_socket->send(data + sent, total_len - sent);
            }
            if (!sr.has_value()) {
                if (IOError::contains(sr.error().code(), kTimeout)) {
                    co_return RpcError(RpcErrorCode::kDeadlineExceeded, "RPC channel write timeout");
                }
                co_return RpcError::from(sr.error(), RpcErrorCode::kInternalError);
            }
            if (sr.value() == 0) {
                co_return RpcError::from(IOError(kSendFailed, 0), RpcErrorCode::kInternalError);
            }
            sent += sr.value();
        }
        co_return std::optional<RpcError>{};
    }

    static constexpr bool kSocketSupportsWritev = requires(SocketType& sock, std::span<const struct iovec> iovs) {
        sock.writev(iovs);
    };

    Task<std::optional<RpcError>> send_iovecs_with_timeout(std::vector<struct iovec>& iovs) {
        if (iovs.empty()) {
            co_return std::optional<RpcError>{};
        }
        if constexpr (kSocketSupportsWritev) {
            struct SendingFlagGuard {
                bool& flag;
                explicit SendingFlagGuard(bool& f) noexcept : flag(f) { flag = true; }
                ~SendingFlagGuard() { flag = false; }
            } sending_guard{m_writer_sending_now};

            static constexpr size_t kMaxWritevBatch = 256;
            size_t idx = 0;
            while (idx < iovs.size()) {
                if (iovs[idx].iov_len == 0) {
                    ++idx;
                    continue;
                }
                const size_t chunk_cnt = std::min<size_t>(iovs.size() - idx, kMaxWritevBatch);
                const std::span<const struct iovec> span(iovs.data() + idx, chunk_cnt);
                std::expected<size_t, IOError> wr;
                if (m_writer_setting.write_timeout_ms > 0) {
                    if constexpr (requires {
                        m_socket->writev(span).timeout(std::chrono::milliseconds(1));
                    }) {
                        wr = co_await m_socket->writev(span)
                            .timeout(std::chrono::milliseconds(m_writer_setting.write_timeout_ms));
                    } else {
                        wr = co_await m_socket->writev(span);
                    }
                } else {
                    wr = co_await m_socket->writev(span);
                }
                if (!wr.has_value()) {
                    if (IOError::contains(wr.error().code(), kTimeout)) {
                        co_return RpcError(RpcErrorCode::kDeadlineExceeded, "RPC channel write timeout");
                    }
                    co_return RpcError::from(wr.error(), RpcErrorCode::kInternalError);
                }
                if (wr.value() == 0) {
                    co_return RpcError::from(IOError(kSendFailed, 0), RpcErrorCode::kInternalError);
                }
                size_t rem = wr.value();
                while (idx < iovs.size() && rem > 0) {
                    if (rem >= iovs[idx].iov_len) {
                        rem -= iovs[idx].iov_len;
                        ++idx;
                    } else {
                        iovs[idx].iov_base = static_cast<char*>(iovs[idx].iov_base) + rem;
                        iovs[idx].iov_len -= rem;
                        rem = 0;
                    }
                }
            }
            co_return std::optional<RpcError>{};
        } else {
            for (const auto& iov : iovs) {
                if (iov.iov_len == 0) {
                    continue;
                }
                auto sr = co_await send_buffer_with_timeout(
                    static_cast<const char*>(iov.iov_base), iov.iov_len);
                if (!sr.has_value()) {
                    co_return RpcError(RpcErrorCode::kInternalError, sr.error().message());
                }
                if (sr->has_value()) {
                    co_return std::move(*sr);
                }
            }
            co_return std::optional<RpcError>{};
        }
    }

    Task<void> writer_loop() {
        LoopGuard guard(*this);
        static constexpr size_t kMaxWriteBatch = 64;
        std::vector<OutboundCall> batch;
        batch.reserve(kMaxWriteBatch);
        std::vector<char> write_buf;
        write_buf.reserve(4096);

        struct WriteSegmentDesc {
            const char* external_ptr = nullptr;
            size_t buf_offset = 0;
            size_t len = 0;
        };
        std::vector<WriteSegmentDesc> segment_descs;
        segment_descs.reserve(kMaxWriteBatch * 2 + 1);
        std::vector<struct iovec> write_iovecs;
        write_iovecs.reserve(kMaxWriteBatch * 2 + 1);

        struct InFlightWrite {
            uint32_t id = 0;
            bool is_heartbeat = false;
        };
        std::vector<InFlightWrite> in_flight_writes;
        in_flight_writes.reserve(kMaxWriteBatch);

        struct ImmediateReject {
            PendingNode* call_node = nullptr;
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
            m_outbound_inflight.fetch_sub(batch.size(), std::memory_order_acq_rel);

            drain_pending_cleanups_on_owner();

            write_buf.clear();
            segment_descs.clear();
            write_iovecs.clear();
            in_flight_writes.clear();
            rejects.clear();

            size_t run_start = 0;
            auto flush_coalesced_run = [&]() {
                if (write_buf.size() > run_start) {
                    segment_descs.push_back(WriteSegmentDesc{
                        nullptr,
                        run_start,
                        write_buf.size() - run_start
                    });
                    run_start = write_buf.size();
                }
            };
            auto append_outbound_frame = [&](const SmallWireFrame& frame) {
                if constexpr (kSocketSupportsWritev) {
                    if (frame.size() > detail::kRpcBatchZeroCopyPayloadThreshold) {
                        flush_coalesced_run();
                        segment_descs.push_back(WriteSegmentDesc{
                            frame.data(),
                            0,
                            frame.size()
                        });
                        return;
                    }
                }
                const size_t base = write_buf.size();
                write_buf.resize(base + frame.size());
                std::memcpy(write_buf.data() + base, frame.data(), frame.size());
            };

            if (!m_direct_remainder.empty()) {
                write_buf.insert(
                    write_buf.end(), m_direct_remainder.begin(), m_direct_remainder.end());
                m_direct_remainder.clear();
                for (uint32_t rem_id : m_direct_remainder_ids) {
                    in_flight_writes.push_back(InFlightWrite{rem_id, false});
                }
                m_direct_remainder_ids.clear();
            }

            size_t batch_release_count = 0;
            size_t batch_release_bytes = 0;
            bool should_shutdown = m_shutdown_requested.load(std::memory_order_acquire);
            if (!should_shutdown) {
                for (const auto& item : batch) {
                    if (item.kind == OutboundKind::kShutdown) {
                        should_shutdown = true;
                        break;
                    }
                }
            }

            if (should_shutdown) {
                const RpcError closed_err(RpcErrorCode::kConnectionClosed, "RPC channel closed");
                for (auto& outbound : batch) {
                    if (outbound.kind == OutboundKind::kShutdown ||
                        outbound.kind == OutboundKind::kWakeup) {
                        continue;
                    }
                    ++batch_release_count;
                    batch_release_bytes += outbound.reserved_bytes;
                    if (outbound.kind == OutboundKind::kHeartbeat) {
                        rejects.push_back(ImmediateReject{
                            nullptr,
                            std::move(outbound.heartbeat_pending),
                            closed_err
                        });
                    } else if (outbound.already_registered) {
                        m_state.fail_pending(outbound.request_id, closed_err);
                    } else if (outbound.pending_node != nullptr) {
                        rejects.push_back(ImmediateReject{
                            std::exchange(outbound.pending_node, nullptr),
                            nullptr,
                            closed_err
                        });
                    }
                }
                write_buf.clear();
                segment_descs.clear();
                run_start = 0;
            } else {
                for (size_t i = 0; i < batch.size(); ++i) {
                    auto& outbound = batch[i];
                    if (outbound.kind == OutboundKind::kWakeup ||
                        outbound.kind == OutboundKind::kShutdown) {
                        continue;
                    }
                    if (outbound.kind == OutboundKind::kHeartbeat) {
                        ++batch_release_count;
                        batch_release_bytes += outbound.reserved_bytes;
                        if (outbound.heartbeat_pending->completed.load(std::memory_order_acquire)) {
                            continue;
                        }
                        const bool inserted = register_heartbeat_locked(
                            outbound.request_id, outbound.heartbeat_pending);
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
                        hb_header.m_request_id = outbound.request_id;
                        hb_header.m_body_length = 0;
                        hb_header.serialize(write_buf.data() + base);
                        in_flight_writes.push_back(InFlightWrite{outbound.request_id, true});
                        continue;
                    }

                    ++batch_release_count;
                    batch_release_bytes += outbound.reserved_bytes;

                    if (outbound.already_registered) {
                        if (!m_state.contains_pending(outbound.request_id)) {
                            continue;
                        }
                        append_outbound_frame(outbound.wire_frame);
                        in_flight_writes.push_back(InFlightWrite{outbound.request_id, false});
                        continue;
                    }

                    PendingNode* node = std::exchange(outbound.pending_node, nullptr);
                    if (node == nullptr) {
                        continue;
                    }
                    if (node->call.completed.load(std::memory_order_acquire)) {
                        release_pending_node(node);
                        continue;
                    }

                    if (m_state.contains_pending(outbound.request_id)) {
                        const uint32_t reassigned = m_state.allocate_free_request_id(m_request_id);
                        outbound.request_id = reassigned;
                        node->call.request_id.store(reassigned, std::memory_order_release);
                        outbound.wire_frame.patch_request_id(reassigned);
                    }

                    auto registered = m_state.register_raw_pending(
                        &node->call, &RpcChannelImpl::release_pending_callback, this);
                    if (!registered.has_value()) {
                        rejects.push_back(ImmediateReject{
                            node,
                            nullptr,
                            registered.error()
                        });
                        continue;
                    }

                    append_outbound_frame(outbound.wire_frame);
                    in_flight_writes.push_back(InFlightWrite{outbound.request_id, false});
                }
                flush_coalesced_run();
            }

            m_pending_count.store(m_state.pending_count(), std::memory_order_release);

            for (auto& reject : rejects) {
                if (reject.call_node != nullptr) {
                    PendingNode* node = reject.call_node;
                    if (!node->call.completed.exchange(true, std::memory_order_acq_rel)) {
                        const bool notified = node->call.waiter.notify(
                            RpcCallResult(std::unexpected(reject.error)));
                        if (!notified) {
                            RPC_LOG_WARN("[channel] [register] [notify-duplicate]",
                                         "request_id={}",
                                         node->call.request_id.load(std::memory_order_relaxed));
                        }
                    }
                    release_pending_node(node);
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

            if (!segment_descs.empty()) {
                for (const auto& desc : segment_descs) {
                    if (desc.len == 0) {
                        continue;
                    }
                    const char* ptr = desc.external_ptr != nullptr
                        ? desc.external_ptr
                        : (write_buf.data() + desc.buf_offset);
                    write_iovecs.push_back(
                        ::iovec{const_cast<char*>(ptr), desc.len});
                }
            }

            if (!write_iovecs.empty()) {
                auto send_res = (write_iovecs.size() == 1)
                    ? co_await send_buffer_with_timeout(
                          static_cast<const char*>(write_iovecs[0].iov_base),
                          write_iovecs[0].iov_len)
                    : co_await send_iovecs_with_timeout(write_iovecs);
                std::optional<RpcError> send_error = send_res.has_value()
                    ? std::move(*send_res)
                    : std::optional<RpcError>(
                          RpcError(RpcErrorCode::kInternalError, send_res.error().message()));

                if (batch_release_count > 0) {
                    m_outbound_backpressure.release_batch(batch_release_count, batch_release_bytes);
                }

                if (send_error.has_value()) {
                    for (const auto& entry : in_flight_writes) {
                        if (entry.is_heartbeat) {
                            (void)fail_heartbeat(entry.id, *send_error); // 缺失表示已先取消或先完成
                        } else {
                            (void)m_state.fail_pending(entry.id, *send_error); // 缺失表示已先取消或先完成
                        }
                    }
                    m_pending_count.store(m_state.pending_count(), std::memory_order_release);
                    m_peer_closed.store(true, std::memory_order_release);
                    fail_all_waiters_locked(*send_error);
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
        drain_pending_cleanups_on_owner();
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
            RpcChannelState::DispatchedMetricInfo info;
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
                RpcChannelState::DispatchedMetricInfo metric_info;
                auto dispatch_result = m_state.dispatch_response_fast(
                    std::move(response), metrics_enabled, &metric_info);
                if (!dispatch_result.has_value()) {
                    RPC_LOG_WARN("[channel] [recv] [late-or-unknown-response]",
                                 "code={} error={}",
                                 static_cast<int>(dispatch_result.error().code()),
                                 dispatch_result.error().message());
                    continue;
                }
                if (metrics_enabled && dispatch_result.value()) {
                    metrics_batch.push_back(MetricRecord{
                        std::move(metric_info),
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
                emit_metric_snapshot(rec.info, rec.status, rec.pending_count);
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
                    const size_t body_len = static_cast<size_t>(header.m_body_length);
                    const size_t avail = std::min(body_len, m_ring_buffer->readable());
                    static constexpr size_t kInitialOversizedChunk = 64 * 1024;
                    body_scratch.resize(std::min(body_len, std::max(kInitialOversizedChunk, avail)));
                    size_t filled = 0;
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
                    while (filled < body_len &&
                           !m_shutdown_requested.load(std::memory_order_acquire)) {
                        if (filled == body_scratch.size()) {
                            const size_t next_cap = std::min(
                                body_len,
                                std::max(kInitialOversizedChunk, body_scratch.size() * 2));
                            body_scratch.resize(next_cap);
                        }
                        auto r = co_await m_socket->recv(
                                     body_scratch.data() + filled,
                                     body_scratch.size() - filled);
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
                    const bool parsed = response.deserialize_body(body_scratch.data(), header.m_body_length);
                    static constexpr size_t kMaxRetainedBodyScratchCapacity = 64 * 1024;
                    if (body_scratch.capacity() > kMaxRetainedBodyScratchCapacity) {
                        std::vector<char>().swap(body_scratch);
                    } else {
                        body_scratch.clear();
                    }
                    if (!parsed) {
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

    bool erase_heartbeat_silent(uint32_t request_id) noexcept {
        for (size_t i = 0; i < m_pending_heartbeats.size(); ++i) {
            if (m_pending_heartbeats[i].first == request_id) {
                if (i + 1 < m_pending_heartbeats.size()) {
                    m_pending_heartbeats[i] = std::move(m_pending_heartbeats.back());
                }
                m_pending_heartbeats.pop_back();
                return true;
            }
        }
        return false;
    }

    void emit_metric_snapshot(const RpcChannelState::DispatchedMetricInfo& info,
                              RpcErrorCode status,
                              size_t pending_count) {
        RpcMetricEvent event;
        event.service = info.service;
        event.method = info.method;
        event.pending_calls = pending_count;
        event.latency = std::chrono::steady_clock::now() - info.started_at;
        event.status = status;
        m_metrics.emit(event);
    }

    void release_unprocessed_call_cleanups() noexcept {
        std::vector<PendingNode*> call_nodes;
        {
            CleanupSpinGuard lock(m_cleanup_lock);
            call_nodes.swap(m_pending_call_cleanups);
            m_pending_hb_cleanups.clear();
            m_cleanup_wakeup_queued.store(false, std::memory_order_release);
        }
        for (PendingNode* node : call_nodes) {
            release_pending_node(node);
        }
    }

    void drain_pending_cleanups_on_owner() noexcept {
        std::vector<PendingNode*> call_nodes;
        std::vector<uint32_t> hb_ids;
        {
            CleanupSpinGuard lock(m_cleanup_lock);
            if (m_pending_call_cleanups.empty() && m_pending_hb_cleanups.empty()) {
                m_cleanup_wakeup_queued.store(false, std::memory_order_release);
                return;
            }
            call_nodes.swap(m_pending_call_cleanups);
            hb_ids.swap(m_pending_hb_cleanups);
            m_cleanup_wakeup_queued.store(false, std::memory_order_release);
        }
        bool changed = false;
        for (PendingNode* node : call_nodes) {
            if (node != nullptr) {
                const uint32_t id = node->call.request_id.load(std::memory_order_acquire);
                if (m_state.erase_pending_silent(id, &node->call)) {
                    changed = true;
                }
                release_pending_node(node);
            }
        }
        for (uint32_t id : hb_ids) {
            (void)erase_heartbeat_silent(id); // 若未入表或已响应则静默跳过
        }
        if (changed) {
            m_pending_count.store(m_state.pending_count(), std::memory_order_release);
        }
    }

    void cleanup_abandoned_call(PendingNode* node) noexcept {
        if (node == nullptr || m_writer_closed.load(std::memory_order_acquire)) {
            return;
        }
        Scheduler* owner = m_io_scheduler.load(std::memory_order_acquire);
        if (owner != nullptr && galay::kernel::detail::current_scheduler() == owner) {
            const uint32_t request_id = node->call.request_id.load(std::memory_order_acquire);
            if (m_state.erase_pending_silent(request_id, &node->call)) {
                m_pending_count.store(m_state.pending_count(), std::memory_order_release);
            }
            return;
        }
        node->refs.fetch_add(1, std::memory_order_acq_rel);
        bool should_wake = false;
        bool release_node = false;
        {
            CleanupSpinGuard lock(m_cleanup_lock);
            if (m_writer_closed.load(std::memory_order_acquire)) {
                release_node = true;
            } else {
                try {
                    m_pending_call_cleanups.push_back(node);
                    if (!m_cleanup_wakeup_queued.exchange(true, std::memory_order_acq_rel)) {
                        should_wake = true;
                    }
                } catch (...) {
                    release_node = true;
                }
            }
        }
        if (release_node) {
            release_pending_node(node);
            return;
        }
        if (should_wake && !m_writer_closed.load(std::memory_order_acquire)) {
            OutboundCall wakeup;
            wakeup.kind = OutboundKind::kWakeup;
            m_outbound_inflight.fetch_add(1, std::memory_order_acq_rel);
            if (!m_outbound.send(std::move(wakeup))) {
                m_outbound_inflight.fetch_sub(1, std::memory_order_acq_rel);
            }
        }
    }

    void cleanup_abandoned_heartbeat(uint32_t hb_id) noexcept {
        if (m_writer_closed.load(std::memory_order_acquire)) {
            return;
        }
        Scheduler* owner = m_io_scheduler.load(std::memory_order_acquire);
        if (owner != nullptr && galay::kernel::detail::current_scheduler() == owner) {
            (void)erase_heartbeat_silent(hb_id); // 若仍在出站队列中则由 writer_loop 识别 completed 跳过
            return;
        }
        bool should_wake = false;
        {
            CleanupSpinGuard lock(m_cleanup_lock);
            if (m_writer_closed.load(std::memory_order_acquire)) {
                return;
            }
            try {
                m_pending_hb_cleanups.push_back(hb_id);
            } catch (...) {
                return;
            }
            if (!m_cleanup_wakeup_queued.exchange(true, std::memory_order_acq_rel)) {
                should_wake = true;
            }
        }
        if (should_wake && !m_writer_closed.load(std::memory_order_acquire)) {
            OutboundCall wakeup;
            wakeup.kind = OutboundKind::kWakeup;
            m_outbound_inflight.fetch_add(1, std::memory_order_acq_rel);
            if (!m_outbound.send(std::move(wakeup))) {
                m_outbound_inflight.fetch_sub(1, std::memory_order_acq_rel);
            }
        }
    }

    void reject_outbound_item(OutboundCall& item, const RpcError& error) noexcept {
        if (item.kind == OutboundKind::kShutdown || item.kind == OutboundKind::kWakeup) {
            return;
        }
        m_outbound_backpressure.release(item.reserved_bytes);
        if (item.kind == OutboundKind::kHeartbeat) {
            if (item.heartbeat_pending &&
                !item.heartbeat_pending->completed.exchange(true, std::memory_order_acq_rel)) {
                if (!item.heartbeat_pending->waiter.notify(
                        RpcHeartbeatResult(std::unexpected(error)))) {
                    RPC_LOG_DEBUG("[channel] [drain] [heartbeat-already-notified]",
                                  "heartbeat_id={}",
                                  item.request_id);
                }
            }
            return;
        }
        if (item.pending_node != nullptr) {
            PendingNode* node = std::exchange(item.pending_node, nullptr);
            if (!node->call.completed.exchange(true, std::memory_order_acq_rel)) {
                if (!node->call.waiter.notify(RpcCallResult(std::unexpected(error)))) {
                    RPC_LOG_DEBUG("[channel] [drain] [call-already-notified]",
                                  "request_id={}",
                                  node->call.request_id.load(std::memory_order_relaxed));
                }
            }
            release_pending_node(node);
        }
    }

    void drain_outbound_after_writer_exit() noexcept {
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
                m_outbound_inflight.fetch_sub(1, std::memory_order_acq_rel);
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
            } else if (loops_before_sub == 1 && m_channel.m_loops_drained_waiter) {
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

    std::array<PendingPoolShard, kPendingPoolShardCount> m_pending_pool_shards{};  ///< 分片PendingNode空闲链表
    mutable std::atomic_flag m_cleanup_lock = ATOMIC_FLAG_INIT; ///< 跨线程取消节点聚合锁
    std::vector<PendingNode*> m_pending_call_cleanups;         ///< 待摘除的跨线程取消请求节点
    std::vector<uint32_t> m_pending_hb_cleanups;               ///< 待摘除的跨线程取消心跳ID
    std::vector<char> m_direct_remainder;                      ///< owner线程直发遇到EAGAIN的尾部余量
    std::vector<uint32_t> m_direct_remainder_ids;              ///< 尾部余量关联的请求ID
    std::atomic<size_t> m_outbound_inflight{0};                ///< 已入队未由writer取出的条目数
    std::atomic<bool> m_cleanup_wakeup_queued{false};          ///< 是否已排队清理唤醒标记
    std::shared_ptr<SocketType> m_socket;       ///< 底层socket
    std::unique_ptr<RpcRingBuffer> m_ring_buffer;  ///< 读取ring buffer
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
    bool m_writer_sending_now = false;         ///< owner线程writer是否正处于send挂起窗口
    bool m_tcp_no_delay = true;                ///< 是否为连接 socket 启用 TCP_NODELAY
};

using RpcChannel = RpcChannelImpl<AsyncTcpSocket>;

}  // namespace galay::rpc

#endif  // GALAY_RPC_CHANNEL_H
