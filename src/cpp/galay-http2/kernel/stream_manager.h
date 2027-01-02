/**
 * @file stream_manager.h
 * @brief HTTP/2 流管理器，管理多路复用流的生命周期
 * @author galay-http
 * @version 1.0.0
 *
 * @details 提供 Http2StreamManagerImpl 模板类，管理 HTTP/2 连接上的所有流，
 *          包括流的创建、销毁、优先级调度和流 ID 分配。
 */

#ifndef GALAY_HTTP2_STREAM_MANAGER_H
#define GALAY_HTTP2_STREAM_MANAGER_H

#include "http2_conn.h"
#include "http2_stream.h"
#include "../protoc/http2_base.h"
#include "../protoc/http2_frame.h"
#include "../../galay-http/common/iovec_utils.h"
#include "../../galay-kernel/async/async_waiter.h"
#include "../../galay-kernel/concurrency/mpsc/unbounded_channel.h"
#include "../../galay-kernel/common/sleep.hpp"
#include "../../galay-kernel/core/runtime.h"
#include <cerrno>
#include <expected>
#include <memory>
#include <queue>
#include <string>
#include <vector>
#include <optional>
#include <coroutine>
#include <functional>
#include <type_traits>
#include <atomic>
#include <chrono>
#include <array>
#include <cstring>
#include <algorithm>
#include <deque>
#include <limits>
#include <fcntl.h>
#include <sys/uio.h>
#include <unistd.h>

namespace galay::http2
{

using namespace galay::kernel;

/**
 * @brief 按优先级排序的流比较器
 * weight 越大优先级越高（大顶堆）
 */
struct StreamPriorityCompare {
    bool operator()(const Http2Stream::ptr& a, const Http2Stream::ptr& b) const {
        return a->weight() < b->weight();
    }
};

/**
 * @brief 待处理的连接级动作（由非协程函数标记，由主循环执行）
 */
struct PendingAction {
    enum class Type {
        SendGoaway,
        SendRstStream,
        SendWindowUpdate
    };
    Type type;
    uint32_t stream_id = 0;
    Http2ErrorCode error_code = Http2ErrorCode::kNoError;
    uint32_t increment = 0;
};

/**
 * @brief 用户流处理器类型
 */
using Http2StreamHandler = std::function<Task<void>(Http2Stream::ptr)>;

class StartDetachedTaskAwaitable {
public:
    explicit StartDetachedTaskAwaitable(Task<void>&& task) noexcept
        : m_task(std::move(task))
    {
    }

    bool await_ready() const noexcept {
        return !m_task.is_valid();
    }

    template<typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) {
        auto* scheduler = handle.promise().task_ref_view().belong_scheduler();
        if (scheduler == nullptr) {
            m_scheduled = false;
            return false;
        }
        if (!schedule_task(scheduler, std::move(m_task))) {
            m_scheduled = false;
            return false;
        }
        m_scheduled = true;
        return false;
    }

    bool await_resume() const noexcept { return m_scheduled; }

private:
    Task<void> m_task;
    bool m_scheduled = true;
};

inline StartDetachedTaskAwaitable start_detached_task(Task<void> task) {
    return StartDetachedTaskAwaitable(std::move(task));
}

class Http2ActiveStreamBatch {
public:
    Http2ActiveStreamBatch() {
        m_ready.reserve(16);
    }

    void mark(const Http2Stream::ptr& stream, Http2StreamEvent events) {
        if (!stream || events == Http2StreamEvent::None) {
            return;
        }
        stream->m_pending_events |= events;
        if (stream->m_active_queued) {
            return;
        }
        stream->m_active_queued = true;
        m_ready.push_back(stream);
    }

    std::vector<Http2Stream::ptr> take_ready() {
        std::vector<Http2Stream::ptr> ready;
        ready.swap(m_ready);
        return ready;
    }

    void take_ready_into(std::vector<Http2Stream::ptr>& dst) {
        if (dst.empty()) {
            dst.swap(m_ready);
            return;
        }
        dst.reserve(dst.size() + m_ready.size());
        for (auto& stream : m_ready) {
            dst.push_back(std::move(stream));
        }
        m_ready.clear();
    }

    bool empty() const {
        return m_ready.empty();
    }

private:
    std::vector<Http2Stream::ptr> m_ready;
};

class Http2ActiveStreamMailbox {
public:
    using Batch = std::vector<Http2Stream::ptr>;
    using BatchResult = std::optional<Batch>;

    class RecvBatchAwaitable {
    public:
        RecvBatchAwaitable(Http2ActiveStreamMailbox* mailbox, size_t max_count)
            : m_mailbox(mailbox)
            , m_max_count(std::max<size_t>(max_count, 1))
        {
        }

        bool await_ready() const noexcept {
            return m_mailbox->m_closed || m_mailbox->has_pending();
        }

        template<typename Handle>
        bool await_suspend(Handle handle) noexcept {
            if (m_mailbox->m_closed || m_mailbox->has_pending()) {
                return false;
            }
            m_mailbox->m_waiter = Waker(handle);
            m_mailbox->m_has_waiter = true;
            return true;
        }

        BatchResult await_resume() {
            return m_mailbox->pop_batch(m_max_count);
        }

    private:
        Http2ActiveStreamMailbox* m_mailbox;
        size_t m_max_count;
    };

    void send_batch(Batch&& batch) {
        if (m_closed || batch.empty()) {
            return;
        }
        if (!has_pending()) {
            m_pending.clear();
            m_head = 0;
            m_pending.swap(batch);
        } else {
            compact_if_needed();
            m_pending.reserve(m_pending.size() + batch.size());
            for (auto& stream : batch) {
                m_pending.push_back(std::move(stream));
            }
            batch.clear();
        }
        wake_waiter();
    }

    void send_from(Http2ActiveStreamBatch& batch) {
        if (m_closed || batch.empty()) {
            return;
        }
        if (!has_pending()) {
            m_pending.clear();
            m_head = 0;
            batch.take_ready_into(m_pending);
        } else {
            compact_if_needed();
            batch.take_ready_into(m_pending);
        }
        wake_waiter();
    }

    RecvBatchAwaitable recv_batch(
        size_t max_count = galay::spsc::UnboundedChannel<Http2Stream::ptr>::DEFAULT_BATCH_SIZE) {
        return RecvBatchAwaitable(this, max_count);
    }

    void close() {
        if (m_closed) {
            return;
        }
        m_closed = true;
        wake_waiter();
    }

    void reset() {
        m_pending.clear();
        m_head = 0;
        m_closed = false;
        m_has_waiter = false;
        m_waiter = {};
    }

private:
    friend class RecvBatchAwaitable;

    bool has_pending() const noexcept {
        return m_head < m_pending.size();
    }

    void compact_if_needed() {
        if (m_head == 0) {
            return;
        }
        if (m_head >= m_pending.size()) {
            m_pending.clear();
            m_head = 0;
            return;
        }
        const size_t remaining = m_pending.size() - m_head;
        for (size_t i = 0; i < remaining; ++i) {
            m_pending[i] = std::move(m_pending[m_head + i]);
        }
        m_pending.resize(remaining);
        m_head = 0;
    }

    BatchResult pop_batch(size_t max_count) {
        if (!has_pending()) {
            if (m_closed) {
                return std::nullopt;
            }
            return Batch{};
        }

        const size_t available = m_pending.size() - m_head;
        if (m_head == 0 && available <= max_count) {
            Batch batch = std::move(m_pending);
            m_pending.clear();
            m_head = 0;
            return batch;
        }

        const size_t take = std::min(available, max_count);
        Batch batch;
        batch.reserve(take);
        for (size_t i = 0; i < take; ++i) {
            batch.push_back(std::move(m_pending[m_head + i]));
        }
        m_head += take;
        if (m_head >= m_pending.size()) {
            m_pending.clear();
            m_head = 0;
        }
        return batch;
    }

    void wake_waiter() {
        if (!m_has_waiter) {
            return;
        }
        m_has_waiter = false;
        auto waiter = std::move(m_waiter);
        m_waiter = {};
        waiter.wake_up();
    }

    Batch m_pending;
    size_t m_head = 0;
    bool m_closed = false;
    bool m_has_waiter = false;
    Waker m_waiter;
};

class Http2ConnContext {
public:
    using ActiveStreamBatch = std::optional<std::vector<Http2Stream::ptr>>;

    class GetActiveStreamsAwaitable {
    public:
        GetActiveStreamsAwaitable(Http2ConnContext* ctx, size_t max_count)
            : m_ctx(ctx)
            , m_recv_awaitable(ctx->m_mailbox->recv_batch(max_count))
        {
        }

        bool await_ready() const noexcept {
            return m_ctx->m_closed || m_recv_awaitable.await_ready();
        }

        template<typename Handle>
        bool await_suspend(Handle handle) {
            if (m_ctx->m_closed) {
                return false;
            }
            return m_recv_awaitable.await_suspend(handle);
        }

        ActiveStreamBatch await_resume() {
            if (m_ctx->m_closed) {
                return std::nullopt;
            }

            auto result = m_recv_awaitable.await_resume();
            if (!result) {
                m_ctx->m_closed = true;
                return std::nullopt;
            }
            return std::move(result.value());
        }

    private:
        Http2ConnContext* m_ctx;
        Http2ActiveStreamMailbox::RecvBatchAwaitable m_recv_awaitable;
    };

    explicit Http2ConnContext(Http2ActiveStreamMailbox& mailbox)
        : m_mailbox(&mailbox)
    {
    }

    Http2ConnContext(const Http2ConnContext&) = delete;
    Http2ConnContext& operator=(const Http2ConnContext&) = delete;
    Http2ConnContext(Http2ConnContext&&) = delete;
    Http2ConnContext& operator=(Http2ConnContext&&) = delete;

    auto get_active_streams(
        size_t max_count = galay::spsc::UnboundedChannel<Http2Stream::ptr>::DEFAULT_BATCH_SIZE) {
        return GetActiveStreamsAwaitable(this, max_count);
    }

    bool is_closed() const {
        return m_closed;
    }

private:
    friend class GetActiveStreamsAwaitable;

    Http2ActiveStreamMailbox* m_mailbox;
    bool m_closed = false;
};

using Http2ActiveConnHandler = std::function<Task<void>(Http2ConnContext&)>;

namespace detail {

class SharedSendChannel {
public:
    using ChannelType = galay::mpsc::UnboundedChannel<Http2OutgoingFrame>;

    SharedSendChannel()
        : m_channel(std::make_shared<ChannelType>()) {}

    bool send(Http2OutgoingFrame&& item) {
        return m_channel->send(std::move(item));
    }

    bool send_batch(std::vector<Http2OutgoingFrame>&& items) {
        return m_channel->send_batch(std::move(items));
    }

    auto try_recv() {
        return m_channel->try_recv();
    }

    auto try_recv_batch(size_t max_count) {
        return m_channel->try_recv_batch(max_count);
    }

    auto recv() {
        return m_channel->recv();
    }

    auto recv_batch(size_t max_count = ChannelType::DEFAULT_BATCH_SIZE) {
        return m_channel->recv_batch(max_count);
    }

    bool empty() const {
        return m_channel->empty();
    }

    void close() {
        // False means shutdown has already cut off admission.
        [[maybe_unused]] const bool closed = m_channel->close();
    }

    bool is_closed() const {
        return m_channel->is_closed();
    }

    ChannelType* raw() noexcept {
        return m_channel.get();
    }

    const std::shared_ptr<ChannelType>& shared() const noexcept {
        return m_channel;
    }

private:
    std::shared_ptr<ChannelType> m_channel;
};

class SslLoopWakeGate {
public:
    SslLoopWakeGate() = default;
    ~SslLoopWakeGate() {
        disarm(nullptr);
    }

    SslLoopWakeGate(const SslLoopWakeGate&) = delete;
    SslLoopWakeGate& operator=(const SslLoopWakeGate&) = delete;

    void arm(const TimeoutTimer::ptr& timer) noexcept {
        if (!timer) {
            disarm(nullptr);
            return;
        }
        State state = m_state.load(std::memory_order_acquire);
        for (;;) {
            if (state == State::kIdle || state == State::kArmed) {
                if (m_state.compare_exchange_weak(
                        state, State::kArming,
                        std::memory_order_acq_rel, std::memory_order_acquire)) {
                    break;
                }
                continue;
            }
            galay::kernel::detail::waiter_spin_pause();
            state = m_state.load(std::memory_order_acquire);
        }

        TimeoutTimer::ptr old = std::move(m_timer);
        m_timer = timer;
        State expected = State::kArming;
        if (m_state.compare_exchange_strong(
                expected, State::kArmed,
                std::memory_order_acq_rel, std::memory_order_acquire)) {
            old.reset();
            return;
        }

        // 并发 trigger() 在 kArming 期间置位 kTriggerPending，立即在临界态外触发唤醒。
        TimeoutTimer::ptr local = std::move(m_timer);
        m_state.store(State::kIdle, std::memory_order_release);
        old.reset();
        if (local) {
            local->timeout_now();
        }
    }

    void disarm(const TimeoutTimer::ptr& expected) noexcept {
        State state = m_state.load(std::memory_order_acquire);
        for (;;) {
            if (state == State::kIdle) {
                return;
            }
            if (state == State::kArmed) {
                if (m_state.compare_exchange_weak(
                        state, State::kTaking,
                        std::memory_order_acq_rel, std::memory_order_acquire)) {
                    TimeoutTimer::ptr local;
                    if (!expected || m_timer == expected) {
                        local = std::move(m_timer);
                        m_state.store(State::kIdle, std::memory_order_release);
                    } else {
                        m_state.store(State::kArmed, std::memory_order_release);
                    }
                    local.reset();
                    return;
                }
                continue;
            }
            // 等待瞬态 kArming / kTriggerPending / kTaking 收敛，避免并发访问 m_timer 或析构 UAF。
            galay::kernel::detail::waiter_spin_pause();
            state = m_state.load(std::memory_order_acquire);
        }
    }

    void trigger() noexcept {
        State state = m_state.load(std::memory_order_acquire);
        for (;;) {
            if (state == State::kIdle ||
                state == State::kTriggerPending ||
                state == State::kTaking) {
                return;
            }
            if (state == State::kArming) {
                if (m_state.compare_exchange_weak(
                        state, State::kTriggerPending,
                        std::memory_order_acq_rel, std::memory_order_acquire)) {
                    return;
                }
                continue;
            }
            if (state == State::kArmed) {
                if (m_state.compare_exchange_weak(
                        state, State::kTaking,
                        std::memory_order_acq_rel, std::memory_order_acquire)) {
                    TimeoutTimer::ptr local = std::move(m_timer);
                    m_state.store(State::kIdle, std::memory_order_release);
                    if (local) {
                        local->timeout_now();
                    }
                    return;
                }
                continue;
            }
        }
    }

private:
    enum class State : uint8_t {
        kIdle,
        kArming,
        kTriggerPending,
        kArmed,
        kTaking,
    };

    std::atomic<State> m_state{State::kIdle};
    TimeoutTimer::ptr m_timer;
};

template<typename RecvAwaitable, typename ConnType>
class InterruptibleSslRecvAwaitable {
public:
    InterruptibleSslRecvAwaitable(RecvAwaitable&& inner,
                                  const std::shared_ptr<SslLoopWakeGate>& gate,
                                  const SharedSendChannel& send_channel,
                                  ConnType* const* conn_ptr)
        : m_inner(std::move(inner))
        , m_gate(gate)
        , m_send_channel(&send_channel)
        , m_conn_ptr(conn_ptr) {}

    bool await_ready() {
        if (!m_send_channel->empty() || is_closing()) {
            m_interrupted_early = true;
            return true;
        }
        return m_inner.await_ready();
    }

    template<typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) {
        m_timer = TimeoutTimer::create(std::chrono::hours(24));
        auto waker = Waker(handle);
        m_scheduler = waker.get_scheduler();
        m_timer->set_waker(std::move(waker));
        if (m_scheduler == nullptr) {
            m_timer->mark_timeout_without_wake();
            if constexpr (requires { m_inner.mark_timeout(); }) {
                m_inner.mark_timeout();
            } else {
                m_interrupted_early = true;
            }
            return false;
        }
        if constexpr (requires { m_inner.bind_timeout_timer(m_timer.get()); }) {
            m_inner.bind_timeout_timer(m_timer.get());
        }
        const bool suspended = m_inner.await_suspend(handle);
        if (!suspended) {
            m_timer->cancel();
            return false;
        }
        m_gate->arm(m_timer);
        if (!m_send_channel->empty() || is_closing()) {
            m_gate->trigger();
        }
        return m_timer->arm_waker();
    }

    auto await_resume() -> decltype(std::declval<RecvAwaitable&>().await_resume()) {
        using ResultType = decltype(std::declval<RecvAwaitable&>().await_resume());
        if (m_interrupted_early) {
            if constexpr (requires { m_inner.mark_timeout(); }) {
                m_inner.mark_timeout();
                return m_inner.await_resume();
            }
#ifdef GALAY_SSL_FEATURE_ENABLED
            if constexpr (std::is_constructible_v<ResultType, std::unexpected<galay::ssl::SslError>>) {
                return std::unexpected(galay::ssl::SslError(galay::ssl::SslErrorCode::kTimeout));
            }
#endif
            return m_inner.await_resume();
        }
        auto timer = std::move(m_timer);
        if (!timer) {
            return m_inner.await_resume();
        }
        m_gate->disarm(timer);
        const bool interrupted = timer->timeouted();
        timer->clear_waker();
        if (interrupted) {
            if constexpr (requires {
                              galay::kernel::detail::io_registration_controller(m_inner);
                              galay::kernel::detail::owned_io_slot_mask(m_inner);
                          }) {
                auto* controller = galay::kernel::detail::io_registration_controller(m_inner);
                const uint8_t mask = galay::kernel::detail::owned_io_slot_mask(m_inner);
                if (controller != nullptr && mask != 0) {
                    // Best-effort cancellation of timed-out IO registration before marking inner timeout.
                    const auto removed =
                        galay::kernel::detail::remove_timed_out_io_registration(
                            m_scheduler, controller, mask);
                    (void)removed;
                }
            }
            if constexpr (requires { m_inner.mark_timeout(); }) {
                m_inner.mark_timeout();
            } else {
                timer->cancel();
#ifdef GALAY_SSL_FEATURE_ENABLED
                if constexpr (std::is_constructible_v<ResultType, std::unexpected<galay::ssl::SslError>>) {
                    return std::unexpected(galay::ssl::SslError(galay::ssl::SslErrorCode::kTimeout));
                }
#endif
            }
        }
        timer->cancel();
        return m_inner.await_resume();
    }

private:
    bool is_closing() const noexcept {
        return m_conn_ptr != nullptr && *m_conn_ptr != nullptr && (*m_conn_ptr)->is_closing();
    }

    RecvAwaitable m_inner;
    std::shared_ptr<SslLoopWakeGate> m_gate;
    const SharedSendChannel* m_send_channel = nullptr;
    ConnType* const* m_conn_ptr = nullptr;
    TimeoutTimer::ptr m_timer;
    Scheduler* m_scheduler = nullptr;
    bool m_interrupted_early = false;
};

} // namespace detail

/**
 * @brief HTTP/2 流管理器
 *
 * 职责：
 * 1. 运行帧读取协程（Reader），处理连接级帧，分发流级帧到对应 Http2Stream
 * 2. 运行帧写入协程（Writer），从连接内 send_queue 批量发送到 socket
 * 3. 新流创建后自动 spawn 用户 handler
 */
template<typename SocketType>
class Http2StreamManagerImpl
{
public:
    Http2StreamManagerImpl(Http2ConnImpl<SocketType>& conn)
        : m_conn_ptr(&conn)
        , m_io_owner(galay::kernel::detail::current_scheduler())
        , m_running(false)
        , m_ssl_wake_gate(std::make_shared<detail::SslLoopWakeGate>())
    {
    }

    ~Http2StreamManagerImpl() {
        m_send_channel.close();
        drain_pending_send_waiters();
        conn().for_each_stream([this](uint32_t, const Http2Stream::ptr& stream) {
            if (stream && stream->m_send_channel == m_send_channel.raw()) {
                stream->detach_io();
            }
        });
    }

    void rebind_connection(Http2ConnImpl<SocketType>& conn) noexcept {
        m_conn_ptr = &conn;
        if (m_hot_stream && m_hot_stream->m_io_attached) {
            m_hot_stream->m_encoder = &conn.encoder();
            m_hot_stream->m_decoder = &conn.decoder();
            m_hot_stream->m_conn_send_window = &conn.m_conn_send_window;
        }
        if (m_initial_upgrade_stream && m_initial_upgrade_stream->m_io_attached) {
            m_initial_upgrade_stream->m_encoder = &conn.encoder();
            m_initial_upgrade_stream->m_decoder = &conn.decoder();
            m_initial_upgrade_stream->m_conn_send_window = &conn.m_conn_send_window;
        }
    }

    void request_retire_stream(uint32_t stream_id) {
        enqueue_retire_stream(stream_id);
    }

    void set_next_local_stream_id(uint32_t stream_id) noexcept {
        m_next_local_stream_id = stream_id;
    }

    uint32_t next_local_stream_id_value() const noexcept {
        return m_next_local_stream_id;
    }

    void set_initial_upgrade_stream(Http2Stream::ptr stream) {
        m_initial_upgrade_stream = std::move(stream);
    }

    /**
     * @brief 启动流管理器（协程）
     * @param handler 用户流处理回调，每个新流创建后 spawn handler(stream)
     *
     * 内部启动两个协程：
     * - Reader: 读取帧、处理连接级帧、分发流级帧、spawn handler
     * - Writer: 从 send channel 接收数据并写入 socket
     * @return 执行该操作的协程任务，完成后无结果值
     */
    Task<void> start(Http2StreamHandler handler) {
        prepare_for_start(false);
        if (!start_background_loops()) {
            if (const auto done = co_await finish_foreground_run(); !done) {
                HTTP_LOG_DEBUG("[h2] [finish]", "error={}", done.error().message());
            }
            co_return;
        }
        if constexpr (is_ssl_socket_v<SocketType>) {
            if (const auto loop = co_await ssl_service_loop(std::move(handler)); !loop) {
                HTTP_LOG_DEBUG("[h2] [ssl-loop]", "error={}", loop.error().message());
            }
        } else {
            if (const auto loop = co_await reader_loop(std::move(handler)); !loop) {
                HTTP_LOG_DEBUG("[h2] [reader-loop]", "error={}", loop.error().message());
            }
        }
        if (const auto done = co_await finish_foreground_run(); !done) {
            HTTP_LOG_DEBUG("[h2] [finish]", "error={}", done.error().message());
        }
    }

    Task<void> start(Http2ActiveConnHandler handler) {
        prepare_for_start(true);
        if (!start_background_loops()) {
            if (const auto done = co_await finish_foreground_run(); !done) {
                HTTP_LOG_DEBUG("[h2] [finish]", "error={}", done.error().message());
            }
            co_return;
        }

        Http2ConnContext ctx(m_active_stream_mailbox);
        m_active_conn_handler_scheduled = true;
        if (!schedule_task(galay::kernel::detail::current_scheduler(), run_active_handler(std::move(handler), &ctx))) {
            m_active_conn_handler_scheduled = false;
            close_active_stream_queue();
            conn().initiate_close();
            finish_io_owner_queues();
            if (const auto done = co_await finish_foreground_run(); !done) {
                HTTP_LOG_DEBUG("[h2] [finish]", "error={}", done.error().message());
            }
            co_return;
        }

        if constexpr (is_ssl_socket_v<SocketType>) {
            if (const auto loop = co_await ssl_service_loop(nullptr); !loop) {
                HTTP_LOG_DEBUG("[h2] [ssl-loop]", "error={}", loop.error().message());
            }
        } else {
            if (const auto loop = co_await reader_loop(nullptr); !loop) {
                HTTP_LOG_DEBUG("[h2] [reader-loop]", "error={}", loop.error().message());
            }
        }
        if (const auto done = co_await finish_foreground_run(); !done) {
            HTTP_LOG_DEBUG("[h2] [finish]", "error={}", done.error().message());
        }
    }

    /**
     * @brief 将帧入队发送
     * @param frame 帧对象
     * @param waiter 等待节点
     * @return 无返回值
     */
    void enqueue_send_frame(Http2Frame::uptr frame,
                          const Http2OutgoingFrame::WaiterPtr& waiter = nullptr) {
        enqueue_outgoing_item(Http2OutgoingFrame{std::move(frame), waiter});
    }

    void enqueue_send_bytes(std::string bytes,
                          const Http2OutgoingFrame::WaiterPtr& waiter = nullptr) {
        enqueue_outgoing_item(Http2OutgoingFrame{std::move(bytes), waiter});
    }

    template<typename FrameType>
    void enqueue_send_frame(FrameType&& frame,
                          const Http2OutgoingFrame::WaiterPtr& waiter = nullptr) {
        using FrameT = std::decay_t<FrameType>;
        static_assert(std::is_base_of_v<Http2Frame, FrameT>, "FrameType must derive from Http2Frame");
        enqueue_outgoing_item(
            Http2OutgoingFrame{std::make_unique<FrameT>(std::forward<FrameType>(frame)), waiter});
    }

    bool is_running() const { return m_running; }

    /**
     * @brief 获取连接引用（供用户 handler 使用）
     * @return Http2ConnImpl<SocketType>& 引用
     */
    Http2ConnImpl<SocketType>& conn() const noexcept { return *m_conn_ptr; }

    /**
     * @brief 从非协程上下文启动 StreamManager
     * @param scheduler 当前 IO 调度器
     * @param handler 用户流处理回调
     * @return 成功启动时返回 true，否则返回 false
     * @details 由一个协程启动并等待 reader、writer 和 monitor。
     *          可从目标 I/O 调度器上的普通函数调用。
     */
    bool start_with_scheduler(galay::kernel::Scheduler* scheduler, Http2StreamHandler handler = {}) {
        try {
            if (scheduler == nullptr) {
                mark_detached_startup_failed(true, true);
                return false;
            }
            if (scheduler != galay::kernel::detail::current_scheduler()) {
                return false;
            }
            m_io_owner = scheduler;
            prepare_for_start(false);

            if (!schedule_task(scheduler, run_detached(std::move(handler)))) {
                mark_detached_startup_failed(true, true);
                return false;
            }
            return true;
        } catch (...) {
            mark_detached_startup_failed(true, true);
            return false;
        }
    }

    /**
     * @brief 自动分配 stream ID 并创建流
     * @return 分配了本地流 ID 的流对象
     * @details 客户端自动分配奇数 ID（3, 5, 7, ...），服务端自动分配偶数 ID（2, 4, 6, ...）
     */
    Http2Stream::ptr allocate_stream() {
        try {
            if (m_reject_new_streams ||
                conn().is_closing() ||
                conn().is_peer_closed() ||
                conn().is_draining() ||
                conn().is_goaway_sent() ||
                conn().is_goaway_received()) {
                return nullptr;
            }
            if (m_next_local_stream_id == 0) {
                m_next_local_stream_id = conn().is_client() ? 1u : 2u;
            }
            if (m_next_local_stream_id > kMaxStreamId) {
                return nullptr;
            }
            const uint32_t max_streams = conn().peer_settings().max_concurrent_streams;
            if (max_streams == 0) {
                return nullptr;
            }
            drain_retired_streams();
            if (conn().stream_count() >= max_streams &&
                count_open_local_streams() >= max_streams) {
                return nullptr;
            }
            const uint32_t id = m_next_local_stream_id;
            m_next_local_stream_id =
                (id >= kMaxStreamId - 1u) ? (kMaxStreamId + 1u) : (id + 2u);
            conn().m_last_local_stream_id = std::max(conn().m_last_local_stream_id, id);
            return new_stream(id);
        } catch (...) {
            return nullptr;
        }
    }

    /**
     * @brief 优雅关闭：发送 GOAWAY、关闭连接、等待 StreamManager 停止
     * @param error 错误信息
     * @return 关闭结果或 I/O 错误
     * @note 在连接所属 I/O 调度器上调用
     */
    Task<std::expected<void, galay::kernel::IOError>> shutdown(
            Http2ErrorCode error = Http2ErrorCode::kNoError) {
        if (m_io_owner && m_io_owner != galay::kernel::detail::current_scheduler()) {
            co_return std::unexpected(galay::kernel::IOError(galay::kernel::kNotRunningOnIOScheduler, 0));
        }
        if (m_shutdown_close_done) {
            if (m_shutdown_close_error.has_value()) {
                co_return std::unexpected(*m_shutdown_close_error);
            }
            co_return std::expected<void, galay::kernel::IOError>{};
        }
        if (m_shutting_down) {
            auto extra_waiter = std::make_shared<galay::kernel::AsyncWaiter<void>>();
            m_extra_shutdown_waiters.push_back(extra_waiter);
            if (auto waited = co_await extra_waiter->wait(); !waited) {
                co_return std::unexpected(waited.error());
            }
            if (m_shutdown_close_error.has_value()) {
                co_return std::unexpected(*m_shutdown_close_error);
            }
            co_return std::expected<void, galay::kernel::IOError>{};
        }

        m_shutting_down = true;
        m_shutdown_close_error.reset();
        struct ShutdownFinishGuard {
            Http2StreamManagerImpl* self;
            bool finished = false;
            ~ShutdownFinishGuard() {
                if (!self) {
                    return;
                }
                if (!finished) {
                    self->m_shutdown_close_error =
                        galay::kernel::IOError(galay::kernel::kNotReady, ECANCELED);
                    self->m_shutting_down = false;
                }
                auto waiters = std::move(self->m_extra_shutdown_waiters);
                self->m_extra_shutdown_waiters.clear();
                for (auto& w : waiters) {
                    if (w) {
                        [[maybe_unused]] const bool woken = w->notify();
                    }
                }
            }
        } finish_guard{this, false};

        if (!m_started) {
            auto close_res = co_await conn().close();
            if (!close_res) {
                m_shutdown_close_error = close_res.error();
            } else {
                m_shutdown_close_error.reset();
            }
            m_shutdown_close_done = true;
            m_shutting_down = false;
            finish_guard.finished = true;
            co_return close_res;
        }

        if (m_running) {
            conn().set_draining(true);

            if (conn().is_client()) {
                m_reject_new_streams = true;
                auto waiter = send_goaway(error);
                if (auto sent = co_await waiter->wait(); !sent) {
                    HTTP_LOG_DEBUG("[h2] [goaway]", "send failed {}", sent.error().message());
                }
            } else {
                // RFC 推荐的 graceful shutdown：先发 MAX_INT，再发真实 last_stream_id。
                auto first = send_goaway(error, "draining", kMaxStreamId);
                if (auto sent = co_await first->wait(); sent) {
                    auto rtt = conn().runtime_config().graceful_shutdown_rtt;
                    if (rtt.count() > 0) {
                        co_await galay::kernel::sleep(rtt);
                    }

                    m_reject_new_streams = true;
                    auto last_accepted = conn().last_peer_stream_id();
                    auto second = send_goaway(error, "", last_accepted);
                    if (auto sent_final = co_await second->wait(); !sent_final) {
                        HTTP_LOG_DEBUG("[h2] [goaway]", "send failed {}", sent_final.error().message());
                    }
                } else {
                    m_reject_new_streams = true;
                    HTTP_LOG_DEBUG("[h2] [goaway]", "send failed {}", sent.error().message());
                }
            }

            // 服务端等待活跃流处理完成，避免直接断开造成业务中断。
            auto deadline = std::chrono::steady_clock::now();
            deadline += conn().runtime_config().graceful_shutdown_timeout;
            while (std::chrono::steady_clock::now() < deadline) {
                drain_retired_streams();
                if (m_active_handlers.load(std::memory_order_acquire) == 0 &&
                    (!m_active_conn_mode || conn().stream_count() == 0)) {
                    break;
                }
                co_await galay::kernel::sleep(std::chrono::milliseconds(5));
            }

            // 批量发送 RST_STREAM 给所有未完成的流
            std::vector<Http2OutgoingFrame> rst_frames;
            conn().for_each_stream([&](uint32_t stream_id, Http2Stream::ptr& stream) {
                if (stream && stream->state() != Http2StreamState::Closed) {
                    stream->on_rst_stream_sent();
                    rst_frames.push_back(Http2OutgoingFrame::rst_stream(stream_id, Http2ErrorCode::kNoError));
                }
            });

            // 批量入队 RST_STREAM 帧并等待发送完成
            if (!rst_frames.empty()) {
                auto rst_waiter = std::make_shared<Http2OutgoingFrame::Waiter>();
                rst_frames.back().waiter = rst_waiter;
                enqueue_outgoing_batch(std::move(rst_frames));
                const auto rst_sent = co_await rst_waiter->wait();
                if (!rst_sent) {
                    HTTP_LOG_DEBUG("[h2] [rst-stream]", "shutdown send failed {}", rst_sent.error().message());
                }
            }

            // 关闭所有流的帧队列与 active_conn 队列
            close_all_stream_queues();

            // 先只触发 transport shutdown，保留现有 awaitable，
            // 让 reader_loop 从 read_frames_batch() 正常收到 closing/peer-closed 并退出。
            conn().initiate_close();
            m_ssl_wake_gate->trigger();
        }
        if (auto stopped = co_await m_shutdown_waiter.wait(); !stopped) {
            m_shutdown_close_error = stopped.error();
            m_shutting_down = false;
            finish_guard.finished = true;
            co_return std::unexpected(stopped.error());
        }
        // The reader, writer and monitor no longer use the descriptor.
        auto close_res = co_await conn().close();
        if (!close_res) {
            m_shutdown_close_error = close_res.error();
        } else {
            m_shutdown_close_error.reset();
        }
        m_shutdown_close_done = true;
        m_shutting_down = false;
        finish_guard.finished = true;
        co_return close_res;
    }

private:
    void prepare_for_start(bool active_conn_mode) {
        if (m_io_owner == nullptr) {
            m_io_owner = galay::kernel::detail::current_scheduler();
        }
        m_started = true;
        m_running = true;
        m_shutting_down = false;
        m_shutdown_close_done = false;
        m_shutdown_close_error.reset();
        m_extra_shutdown_waiters.clear();
        m_active_conn_mode = active_conn_mode;
        m_active_conn_handler_scheduled = false;
        auto reset_waiter = [](galay::kernel::AsyncWaiter<void>& waiter) noexcept {
            std::destroy_at(&waiter);
            std::construct_at(&waiter);
        };
        reset_waiter(m_stop_waiter);
        reset_waiter(m_shutdown_waiter);
        reset_waiter(m_writer_done);
        reset_waiter(m_monitor_done);
        reset_waiter(m_monitor_wake);
        reset_waiter(m_handler_waiter);
        reset_waiter(m_active_conn_handler_done);
        if (m_send_channel.is_closed()) {
            m_send_channel = detail::SharedSendChannel();
        }
        m_active_stream_queue_closed = false;
        m_active_stream_mailbox.reset();
        m_draining_handlers.store(false, std::memory_order_release);
        m_reject_new_streams = false;
        m_fatal_connection_error = false;
        m_fatal_goaway_waiter.reset();
        m_continuation_promised_id = 0;
        m_discard_continuation_stream_id = 0;
        m_discard_continuation_rst_code = Http2ErrorCode::kNoError;
        m_discard_header_block.clear();
        // Starting the manager is not peer activity after the initial SETTINGS.
        m_last_frame_recv_at = conn().is_settings_ack_pending()
            ? conn().settings_sent_at()
            : std::chrono::steady_clock::now();
        m_waiting_ping_ack = false;
        m_static_response_batch.clear();
        conn().ensure_ring_buffer_capacity_for_local_settings();
        if (m_static_response_batch.capacity() < 64) {
            m_static_response_batch.reserve(64);
        }

        if (m_next_local_stream_id == 0) {
            m_next_local_stream_id = conn().is_client() ? 1 : 2;
        }
        // 接收窗口按 int32 记账，上限必须夹到 INT32_MAX，否则 increment 转回 int32 会溢出成负数。
        const uint32_t target_window = std::min<uint32_t>(
            conn().runtime_config().flow_control_target_window, 2147483647u);
        const int32_t current_window = conn().conn_recv_window();
        if (target_window > 0 && static_cast<int32_t>(target_window) > current_window) {
            const auto increment = static_cast<uint32_t>(
                static_cast<int64_t>(target_window) - current_window);
            enqueue_outgoing_item(Http2OutgoingFrame::window_update(0, increment));
            conn().adjust_conn_recv_window(static_cast<int32_t>(increment));
        }
        conn().reserve_streams(
            static_cast<size_t>(std::max<uint32_t>(conn().local_settings().max_concurrent_streams, 64u)) + 8);
        // 绑定启动前已预创建的流（例如 H2cClient 升级得到的 Stream 1）。
        conn().for_each_stream([this](uint32_t, Http2Stream::ptr& stream) {
            if (stream) {
                attach_stream_io(stream);
            }
        });
    }

    bool start_background_loops() {
        auto* owner = galay::kernel::detail::current_scheduler();
        m_io_owner = owner;
        conn().for_each_stream([owner](uint32_t, Http2Stream::ptr& stream) {
            if (stream && stream->m_io_attached) {
                stream->m_io_owner = owner;
            }
        });
        if constexpr (is_ssl_socket_v<SocketType>) {
            if (!schedule_task(owner, monitor_loop_then_notify(&m_monitor_done))) {
                mark_detached_startup_failed(true, false);
                return false;
            }
            return true;
        } else {
            bool writer_started = schedule_task(owner, writer_loop_then_notify(&m_writer_done));
            if (!writer_started) {
                mark_detached_startup_failed(true, true);
                return false;
            }

            bool monitor_started = schedule_task(owner, monitor_loop_then_notify(&m_monitor_done));
            if (!monitor_started) {
                m_running = false;
                m_monitor_wake.notify();
                m_send_channel.close();
                m_monitor_done.notify();
                close_active_stream_queue();
                return false;
            }

            return true;
        }
    }

    Task<void> finish_foreground_run() {
        close_active_stream_queue();
        if (m_active_conn_handler_scheduled) {
            if (const auto active_done = co_await m_active_conn_handler_done.wait(); !active_done) {
                HTTP_LOG_DEBUG("[h2] [active-done-wait]", "error={}", active_done.error().message());
            }
            m_active_conn_handler_scheduled = false;
        }
        m_draining_handlers.store(true, std::memory_order_release);
        if (m_active_handlers.load(std::memory_order_acquire) > 0) {
            if (const auto handlers_done = co_await m_handler_waiter.wait(); !handlers_done) {
                HTTP_LOG_DEBUG("[h2] [handler-wait]", "error={}", handlers_done.error().message());
            }
        }

        m_running = false;
        m_monitor_wake.notify();
        m_ssl_wake_gate->trigger();
        if constexpr (!is_ssl_socket_v<SocketType>) {
            m_send_channel.close();
            if (const auto writer_done = co_await m_writer_done.wait(); !writer_done) {
                HTTP_LOG_DEBUG("[h2] [writer-wait]", "error={}", writer_done.error().message());
            }
        }
        if (const auto monitor_done = co_await m_monitor_done.wait(); !monitor_done) {
            HTTP_LOG_DEBUG("[h2] [monitor-wait]", "error={}", monitor_done.error().message());
        }
        // The public stop observer and shutdown may wait independently.
        [[maybe_unused]] const bool observed = m_stop_waiter.notify();
        [[maybe_unused]] const bool shutdown_ready = m_shutdown_waiter.notify();
    }

    Task<void> run_detached(Http2StreamHandler handler) {
        if (start_background_loops()) {
            if constexpr (is_ssl_socket_v<SocketType>) {
                if (const auto loop = co_await ssl_service_loop(std::move(handler)); !loop) {
                    HTTP_LOG_DEBUG("[h2] [ssl-loop]", "error={}", loop.error().message());
                }
            } else {
                if (const auto loop = co_await reader_loop(std::move(handler)); !loop) {
                    HTTP_LOG_DEBUG("[h2] [reader-loop]", "error={}", loop.error().message());
                }
            }
        }
        if (const auto done = co_await finish_foreground_run(); !done) {
            HTTP_LOG_DEBUG("[h2] [finish]", "error={}", done.error().message());
        }
    }

    void mark_detached_startup_failed(bool monitor_done, bool writer_done) {
        m_running = false;
        m_send_channel.close();
        drain_pending_send_waiters(); // No consumer was started.
        if (monitor_done) {
            m_monitor_done.notify();
        }
        if (writer_done) {
            m_writer_done.notify();
        }
        close_active_stream_queue();
        // The public stop observer and shutdown may wait independently.
        [[maybe_unused]] const bool observed = m_stop_waiter.notify();
        [[maybe_unused]] const bool shutdown_ready = m_shutdown_waiter.notify();
    }

    void finish_active_handler_slot() {
        int remaining = m_active_handlers.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (remaining == 0 && m_draining_handlers.load(std::memory_order_acquire)) {
            m_handler_waiter.notify();
        }
    }

public:
    /**
     * @brief 发送 GOAWAY 帧
     * @param error 错误信息
     * @param debug 调试数据
     * @param last_stream_id 最后处理的流标识符
     * @return waiter，co_await waiter->wait() 等待发送完成
     */
    Http2OutgoingFrame::WaiterPtr send_goaway(Http2ErrorCode error = Http2ErrorCode::kNoError,
                                             const std::string& debug = "",
                                             std::optional<uint32_t> last_stream_id = std::nullopt) {
        Http2OutgoingFrame::WaiterPtr waiter;
        try {
            waiter = std::make_shared<Http2OutgoingFrame::Waiter>();
            if (m_io_owner && m_io_owner != galay::kernel::detail::current_scheduler()) {
                waiter->fail(galay::kernel::kNotRunningOnIOScheduler);
                return waiter;
            }
            enqueue_goaway(error, debug, waiter, last_stream_id);
            return waiter;
        } catch (...) {
            if (waiter) {
                waiter->fail();
            }
            return waiter;
        }
    }

    /**
     * @brief 等待 StreamManager 停止（start() 完成）
     * @return galay::kernel::AsyncWaiterAwaitable<void> 等待体，通过 co_await 执行并取得操作结果
     */
    galay::kernel::AsyncWaiterAwaitable<void> wait_stopped() {
        return m_stop_waiter.wait();
    }

private:
    static constexpr size_t kMaxWritevIovecs = 1024;
    static constexpr size_t kTlsCoalesceChunkSize = 65536;

    void drain_pending_send_waiters() {
        while (auto residual = m_send_channel.try_recv()) {
            if (residual->waiter) {
                residual->waiter->fail();
            }
        }
    }

    void handle_send_transport_failure(std::vector<Http2OutgoingFrame::WaiterPtr>& waiters,
                                       bool initiate_conn_close = true) {
        m_send_channel.close();
        for (auto& waiter : waiters) {
            waiter->fail(galay::kernel::kSendFailed);
        }
        drain_pending_send_waiters();
        if (initiate_conn_close) {
            conn().initiate_close();
        }
        m_ssl_wake_gate->trigger();
    }

    void enqueue_outgoing_item(Http2OutgoingFrame&& item) {
        if (m_send_channel.send(std::move(item))) {
            if constexpr (is_ssl_socket_v<SocketType>) {
                m_ssl_wake_gate->trigger();
            }
            return;
        }
        if (item.waiter) {
            item.waiter->fail();
        }
        if (!m_send_channel.is_closed()) {
            conn().initiate_close();
            m_ssl_wake_gate->trigger();
        }
    }

    void enqueue_outgoing_batch(std::vector<Http2OutgoingFrame>&& items) {
        if (m_send_channel.send_batch(std::move(items))) {
            if constexpr (is_ssl_socket_v<SocketType>) {
                m_ssl_wake_gate->trigger();
            }
            return;
        }
        for (auto& item : items) {
            if (item.waiter) {
                item.waiter->fail();
            }
        }
        if (!m_send_channel.is_closed()) {
            conn().initiate_close();
            m_ssl_wake_gate->trigger();
        }
    }

    void collect_outgoing_frame(Http2OutgoingFrame&& item,
                              std::vector<Http2OutgoingFrame>& outgoing_batch,
                              std::vector<Http2OutgoingFrame::WaiterPtr>& waiters) {
        if (item.waiter) {
            waiters.push_back(std::move(item.waiter));
        }
        if (!item.is_empty()) {
            outgoing_batch.push_back(std::move(item));
        }
    }

    void drain_outgoing_channel(std::vector<Http2OutgoingFrame>& outgoing_batch,
                              std::vector<Http2OutgoingFrame::WaiterPtr>& waiters) {
        while (auto item = m_send_channel.try_recv()) {
            collect_outgoing_frame(std::move(*item), outgoing_batch, waiters);
        }
    }

    void complete_outgoing_batch(std::vector<Http2OutgoingFrame>& outgoing_batch,
                                 std::vector<Http2OutgoingFrame::WaiterPtr>& waiters) {
        // Release payloads before waking senders or suspending on an idle connection.
        outgoing_batch.clear();
        for (auto& waiter : waiters) {
            if (waiter) {
                waiter->notify();
            }
        }
        waiters.clear();
    }

    void close_all_stream_queues() {
        conn().for_each_stream([](uint32_t, Http2Stream::ptr& stream) {
            stream->close_frame_queue();
        });
        close_active_stream_queue();
    }

    void finish_io_owner_queues() {
        m_send_channel.close();
        // The TLS loop owns both directions. With TCP the writer consumes the tail.
        if constexpr (is_ssl_socket_v<SocketType>) {
            drain_pending_send_waiters();
        }
        close_all_stream_queues();
        drain_retired_streams();
    }

    bool should_enforce_settings_ack_timeout(std::chrono::steady_clock::time_point now) const {
        const auto settings_timeout = conn().runtime_config().settings_ack_timeout;
        if (settings_timeout.count() <= 0 || !conn().is_settings_ack_pending()) {
            return false;
        }
        if (now - conn().settings_sent_at() <= settings_timeout) {
            return false;
        }

        // Once the peer is actively sending frames after our SETTINGS, prefer to
        // keep the connection alive and validate behavior via actual frame-level
        // protocol checks instead of timing out a missing ACK.
        return m_last_frame_recv_at <= conn().settings_sent_at();
    }

    Task<bool> flush_ssl_buffer(std::string& coalesced_buffer) {
        size_t offset = 0;
        while (offset < coalesced_buffer.size()) {
            auto send_result = co_await conn().socket().send(
                coalesced_buffer.data() + offset,
                coalesced_buffer.size() - offset);
            if (!send_result || send_result.value() == 0) {
                co_return false;
            }
            offset += send_result.value();
        }
        coalesced_buffer.clear();
        co_return true;
    }

    Task<bool> send_ssl_outgoing_batch(const std::vector<Http2OutgoingFrame>& outgoing_batch,
                                    std::string& coalesced_buffer) {
        if (outgoing_batch.empty()) {
            co_return true;
        }

        coalesced_buffer.clear();
        if (coalesced_buffer.capacity() < kTlsCoalesceChunkSize) {
            coalesced_buffer.reserve(kTlsCoalesceChunkSize);
        }

        for (const auto& item : outgoing_batch) {
            const size_t item_size = item.serialized_size();
            if (!coalesced_buffer.empty() &&
                coalesced_buffer.size() + item_size > kTlsCoalesceChunkSize) {
                const auto flushed = co_await flush_ssl_buffer(coalesced_buffer);
                if (!flushed || !flushed.value()) {
                    co_return false;
                }
            }
            item.append_to(coalesced_buffer);
            if (coalesced_buffer.size() >= kTlsCoalesceChunkSize) {
                const auto flushed = co_await flush_ssl_buffer(coalesced_buffer);
                if (!flushed || !flushed.value()) {
                    co_return false;
                }
            }
        }

        if (!coalesced_buffer.empty()) {
            const auto flushed = co_await flush_ssl_buffer(coalesced_buffer);
            if (!flushed || !flushed.value()) {
                co_return false;
            }
        }

        co_return true;
    }

    Task<void> flush_ssl_fatal_goaway_and_close(
        std::string error_message,
        std::vector<Http2OutgoingFrame>& outgoing_batch,
        std::vector<Http2OutgoingFrame::WaiterPtr>& waiters,
        std::string& coalesced_buffer) {
        conn().set_last_read_error(std::move(error_message));
        m_fatal_connection_error = true;
        m_reject_new_streams = true;
        enqueue_goaway(Http2ErrorCode::kProtocolError);
        m_send_channel.close();
        drain_outgoing_channel(outgoing_batch, waiters);
        if (!outgoing_batch.empty()) {
            const auto sent =
                co_await send_ssl_outgoing_batch(outgoing_batch, coalesced_buffer);
            if (!sent || !*sent) {
                handle_send_transport_failure(waiters);
            } else {
                complete_outgoing_batch(outgoing_batch, waiters);
            }
        } else {
            complete_outgoing_batch(outgoing_batch, waiters);
        }
        conn().initiate_close();
        co_return;
    }

    template<typename S = SocketType>
    requires (!is_ssl_socket_v<S>)
    Task<void> writer_loop_then_notify(AsyncWaiter<void>* done) {
        if (const auto loop = co_await writer_loop(); !loop) {
            HTTP_LOG_DEBUG("[h2] [writer-loop]", "error={}", loop.error().message());
        }
        if (done) {
            done->notify();
        }
        co_return;
    }

    Task<void> monitor_loop_then_notify(AsyncWaiter<void>* done) {
        if (const auto loop = co_await monitor_loop(); !loop) {
            HTTP_LOG_DEBUG("[h2] [monitor-loop]", "error={}", loop.error().message());
        }
        if (done) {
            done->notify();
        }
        co_return;
    }

    Http2Stream::ptr new_stream(uint32_t stream_id) {
        auto stream = conn().get_stream(stream_id);
        if (stream) {
            attach_stream_io(stream);
            return stream;
        }
        return create_stream_internal(stream_id);
    }

    bool should_continue_after_parse_error(Http2ErrorCode error) {
        if (conn().is_closing() || conn().is_peer_closed()) {
            return false;
        }
        if (error == Http2ErrorCode::kNoError) {
            return true;
        }
        m_fatal_connection_error = true;
        m_reject_new_streams = true;
        if (!m_fatal_goaway_waiter) {
            m_fatal_goaway_waiter = std::make_shared<Http2OutgoingFrame::Waiter>();
        }
        enqueue_goaway(error, "", m_fatal_goaway_waiter);
        return false;
    }

    bool process_server_frame_view_batch(std::vector<Http2RawFrameView>& frame_views) {
        if (!frame_views.empty()) {
            m_last_frame_recv_at = std::chrono::steady_clock::now();
        }
        for (auto& frame_view : frame_views) {
            const uint32_t stream_id = frame_view.stream_id();

            if (conn().is_expecting_continuation()) {
                if (!frame_view.is_continuation() ||
                    stream_id != conn().continuation_stream_id()) {
                    enqueue_goaway_action(Http2ErrorCode::kProtocolError);
                    return false;
                }
            } else if (frame_view.is_continuation()) {
                enqueue_goaway_action(Http2ErrorCode::kProtocolError);
                return false;
            }

            const auto ftype = frame_view.header.type;
            if (ftype == Http2FrameType::Settings ||
                ftype == Http2FrameType::Ping ||
                ftype == Http2FrameType::GoAway ||
                (ftype == Http2FrameType::WindowUpdate && stream_id == 0)) {
                auto frame = materialize_frame_view(frame_view);
                if (!frame) {
                    enqueue_goaway_action(frame.error());
                    return false;
                }
                flush_static_response_batch();
                handle_connection_frame(std::move(*frame));
                if (m_fatal_connection_error) {
                    return false;
                }
                continue;
            }

            if (stream_id == 0) {
                enqueue_goaway_action(Http2ErrorCode::kProtocolError);
                return false;
            }

            if (try_dispatch_server_active_frame_view(std::move(frame_view))) {
                if (m_fatal_connection_error) {
                    return false;
                }
                continue;
            }

            auto frame = materialize_frame_view(frame_view);
            if (!frame) {
                enqueue_goaway_action(frame.error());
                return false;
            }
            if (!*frame) {
                continue;
            }
            dispatch_stream_frame(std::move(*frame));
            if (m_fatal_connection_error) {
                return false;
            }
        }
        return true;
    }

    bool process_parsed_frame_batch(std::vector<Http2Frame::uptr>& frames) {
        if (!frames.empty()) {
            m_last_frame_recv_at = std::chrono::steady_clock::now();
        }
        for (auto& frame : frames) {
            const uint32_t stream_id = frame->stream_id();

            if (conn().is_expecting_continuation()) {
                if (!frame->is_continuation() || stream_id != conn().continuation_stream_id()) {
                    enqueue_goaway_action(Http2ErrorCode::kProtocolError);
                    return false;
                }
            } else if (frame->is_continuation()) {
                enqueue_goaway_action(Http2ErrorCode::kProtocolError);
                return false;
            }

            if (frame->is_settings() || frame->is_ping() || frame->is_go_away() ||
                (frame->is_window_update() && stream_id == 0)) {
                flush_static_response_batch();
                handle_connection_frame(std::move(frame));
                if (m_fatal_connection_error) {
                    return false;
                }
                continue;
            }

            dispatch_stream_frame(std::move(frame));
            if (m_fatal_connection_error) {
                return false;
            }
        }
        return true;
    }

    Task<void> deliver_initial_upgrade_stream_if_any(const Http2StreamHandler& handler) {
        if (!m_initial_upgrade_stream) {
            co_return;
        }
        auto stream = std::move(m_initial_upgrade_stream);
        attach_stream_io(stream);
        remember_hot_stream(stream);
        if (try_send_static_response(stream) || try_send_static_file(stream)) {
            flush_static_response_batch();
            if (stream->state() == Http2StreamState::Closed) {
                stream->close_frame_queue();
                retire_stream_now(stream->stream_id());
            }
            co_return;
        }
        if (m_active_conn_mode) {
            mark_stream_active(
                stream,
                Http2StreamEvent::HeadersReady | Http2StreamEvent::RequestComplete);
            flush_active_streams();
        } else {
            queue_stream_handler(std::move(stream));
            spawn_pending_handlers(handler);
        }
    }

    void spawn_pending_handlers(const Http2StreamHandler& handler) {
        if (!handler) {
            while (!m_pending_spawns.empty()) {
                m_pending_spawns.pop();
            }
            return;
        }
        while (!m_pending_spawns.empty()) {
            auto stream = m_pending_spawns.top();
            m_pending_spawns.pop();
            m_active_handlers.fetch_add(1, std::memory_order_acq_rel);
            if (!schedule_task(galay::kernel::detail::current_scheduler(), run_handler(handler, stream))) {
                if (stream) {
                    stream->close_frame_queue();
                    enqueue_retire_stream(stream->stream_id());
                }
                finish_active_handler_slot();
            }
        }
    }

    /**
     * @brief Reader 协程：读取帧、处理连接级帧、分发流级帧
     * @param handler 处理回调
     * @return 执行该操作的协程任务，完成后无结果值
     */
    Task<void> reader_loop(Http2StreamHandler handler) {
        if (const auto init = co_await deliver_initial_upgrade_stream_if_any(handler); !init) {
            HTTP_LOG_DEBUG("[h2] [initial-upgrade]", "error={}", init.error().message());
        }
        // reader_loop 只在 IO 错误（peer closed / connection error）或连接关闭时退出。
        // GOAWAY（无论收到还是发出）不退出：GOAWAY 只表示不再有新流，
        // 已有流的帧仍需继续读取直到连接关闭（RFC 9113 §6.8）。
        while (true) {
            if constexpr (!is_ssl_socket_v<SocketType>) {
                if (m_active_conn_mode && !conn().is_client()) {
                    auto frame_views_result = co_await conn().read_frame_views_batch();
                    if (!frame_views_result) {
                        if (should_continue_after_parse_error(frame_views_result.error())) {
                            continue;
                        }
                        break;
                    }

                    const bool keep_running =
                        process_server_frame_view_batch(*frame_views_result);
                    flush_static_response_batch();
                    process_pending_actions();
                    drain_retired_streams();
                    flush_active_streams();
                    if (!m_pending_spawns.empty()) {
                        spawn_pending_handlers(handler);
                    }
                    if (!keep_running) {
                        break;
                    }
                    continue;
                }
            }

            auto frames_result = co_await conn().read_frames_batch();
            if (!frames_result) {
                if (should_continue_after_parse_error(frames_result.error())) {
                    continue;
                }
                break;
            }

            const bool keep_running = process_parsed_frame_batch(*frames_result);
            flush_static_response_batch();
            process_pending_actions();
            drain_retired_streams();
            flush_active_streams();
            if (!m_pending_spawns.empty()) {
                spawn_pending_handlers(handler);
            }
            if (!keep_running) {
                break;
            }
        }
        if (m_fatal_connection_error) {
            if (m_fatal_goaway_waiter &&
                !m_send_channel.is_closed()) {
                // Best-effort bounded flush of fatal GOAWAY before closing socket.
                if (const auto flushed =
                        co_await m_fatal_goaway_waiter->wait().timeout(std::chrono::milliseconds(100));
                    !flushed) {
                    HTTP_LOG_DEBUG("[h2] [fatal-goaway]", "error={}", flushed.error().message());
                }
            }
            conn().initiate_close();
        }
        finish_io_owner_queues();
    }

    Task<void> ssl_service_loop(Http2StreamHandler handler) {
        std::vector<Http2OutgoingFrame> outgoing_batch;
        std::vector<Http2OutgoingFrame::WaiterPtr> waiters;
        std::string coalesced_buffer;
        std::vector<char> recv_scratch;
        outgoing_batch.reserve(64);
        waiters.reserve(64);
        coalesced_buffer.reserve(kTlsCoalesceChunkSize);
        recv_scratch.reserve(65536);

        if (const auto init = co_await deliver_initial_upgrade_stream_if_any(handler); !init) {
            HTTP_LOG_DEBUG("[h2] [initial-upgrade]", "error={}", init.error().message());
        }

        while (true) {
            drain_outgoing_channel(outgoing_batch, waiters);

            if (!outgoing_batch.empty()) {
                const auto sent =
                    co_await send_ssl_outgoing_batch(outgoing_batch, coalesced_buffer);
                if (!sent || !sent.value()) {
                    handle_send_transport_failure(waiters, false);
                    finish_io_owner_queues();
                    co_return;
                }
            }
            complete_outgoing_batch(outgoing_batch, waiters);

            bool exit_loop = false;
            while (!exit_loop) {
                if (m_active_conn_mode && !conn().is_client()) {
                    auto frame_views_result = conn().parse_buffered_frame_views();
                    if (!frame_views_result) {
                        if (!should_continue_after_parse_error(frame_views_result.error())) {
                            exit_loop = true;
                        }
                        break;
                    }
                    if (frame_views_result->empty()) {
                        break;
                    }

                    exit_loop = !process_server_frame_view_batch(*frame_views_result);
                    flush_static_response_batch();
                    process_pending_actions();
                    drain_retired_streams();
                    flush_active_streams();
                    if (!m_pending_spawns.empty()) {
                        spawn_pending_handlers(handler);
                    }
                    if (exit_loop) {
                        break;
                    }
                    continue;
                }

                auto frames_result = conn().parse_buffered_frames();
                if (!frames_result) {
                    if (!should_continue_after_parse_error(frames_result.error())) {
                        exit_loop = true;
                    }
                    break;
                }
                if (frames_result->empty()) {
                    break;
                }

                exit_loop = !process_parsed_frame_batch(*frames_result);
                flush_static_response_batch();
                process_pending_actions();
                drain_retired_streams();
                flush_active_streams();

                if (!m_pending_spawns.empty()) {
                    spawn_pending_handlers(handler);
                }
            }

            if (exit_loop) {
                // Finish accepting sends before taking the final batch, including GOAWAY.
                m_send_channel.close();
                drain_outgoing_channel(outgoing_batch, waiters);
                if (!outgoing_batch.empty()) {
                    const auto sent =
                        co_await send_ssl_outgoing_batch(outgoing_batch, coalesced_buffer);
                    if (!sent || !*sent) {
                        handle_send_transport_failure(waiters);
                        break;
                    }
                }
                complete_outgoing_batch(outgoing_batch, waiters);
                if (m_fatal_connection_error) {
                    conn().initiate_close();
                }
                break;
            }

            if (!m_send_channel.empty()) {
                drain_retired_streams();
                continue;
            }

            char* recv_buffer = nullptr;
            size_t recv_length = 0;
            auto write_iovecs = borrow_write_iovecs(conn().ring_buffer());
            const struct iovec* first_write_iov = IoVecWindow::first_non_empty(write_iovecs);
            if (first_write_iov == nullptr) {
                conn().ensure_ring_buffer_capacity_for_local_settings();
                write_iovecs = borrow_write_iovecs(conn().ring_buffer());
                first_write_iov = IoVecWindow::first_non_empty(write_iovecs);
            }
            if (first_write_iov == nullptr) {
                if (const auto flushed = co_await flush_ssl_fatal_goaway_and_close(
                        "RingBuffer is full", outgoing_batch, waiters, coalesced_buffer);
                    !flushed) {
                    conn().initiate_close();
                }
                break;
            }
            size_t total_writable = 0;
            for (const auto& iov : write_iovecs) {
                total_writable += iov.iov_len;
            }
            const bool staged_recv = first_write_iov->iov_len != total_writable;
            if (staged_recv) {
                recv_scratch.resize(total_writable);
                recv_buffer = recv_scratch.data();
                recv_length = recv_scratch.size();
            } else {
                recv_buffer = static_cast<char*>(first_write_iov->iov_base);
                recv_length = first_write_iov->iov_len;
            }

            bool has_ssl_pending_plaintext = false;
            if constexpr (requires(SocketType& socket) { socket.engine(); }) {
                auto* engine = conn().socket().engine();
                has_ssl_pending_plaintext = engine != nullptr && engine->pending() > 0;
            }

            auto recv_result = has_ssl_pending_plaintext
                ? (co_await conn().socket().recv(recv_buffer, recv_length))
                : (co_await detail::InterruptibleSslRecvAwaitable(
                    conn().socket().recv(recv_buffer, recv_length),
                    m_ssl_wake_gate,
                    m_send_channel,
                    &m_conn_ptr));
            if (!recv_result) {
                const auto& error = recv_result.error();
#ifdef GALAY_SSL_FEATURE_ENABLED
                if (error.code() == galay::ssl::SslErrorCode::kTimeout) {
                    if (conn().is_closing() && m_send_channel.empty()) {
                        break;
                    }
                    continue;
                }
                if (error.code() == galay::ssl::SslErrorCode::kPeerClosed) {
                    conn().mark_peer_closed(error.message());
                    break;
                }
#endif
                if (conn().is_closing()) {
                    conn().set_last_read_error(error.message());
                    break;
                }
                if (const auto flushed = co_await flush_ssl_fatal_goaway_and_close(
                        error.message(), outgoing_batch, waiters, coalesced_buffer);
                    !flushed) {
                    conn().initiate_close();
                }
                break;
            }

            const size_t bytes_read = recv_result.value();
            if (bytes_read == 0) {
                conn().mark_peer_closed();
                break;
            }

            conn().clear_last_read_error();
            if (staged_recv) {
                conn().feed_data(recv_scratch.data(), bytes_read);
            } else {
                conn().ring_buffer().produce(bytes_read);
            }
        }

        finish_io_owner_queues();
    }

    Task<void> run_handler(Http2StreamHandler handler, Http2Stream::ptr stream) {
        if (const auto handled = co_await handler(stream); !handled) {
            HTTP_LOG_WARN("[h2] [handler-fail]",
                          "stream={} error={}",
                          stream ? stream->stream_id() : 0u,
                          handled.error().message());
        }
        // Handler 可能在非 IO owner 线程恢复，流表回收统一回送给主循环串行处理。
        enqueue_retire_stream(stream ? stream->stream_id() : 0);
        finish_active_handler_slot();
    }

    Task<void> run_active_handler(Http2ActiveConnHandler handler, Http2ConnContext* ctx) {
        if (const auto handled = co_await handler(*ctx); !handled) {
            HTTP_LOG_WARN("[h2] [active-handler-fail]", "error={}", handled.error().message());
        }
        if (m_running && !conn().is_closing() && !m_active_stream_queue_closed) {
            conn().initiate_close();
        }
        [[maybe_unused]] const bool notified = m_active_conn_handler_done.notify();
    }

    std::optional<std::chrono::milliseconds> next_monitor_deadline(
        std::chrono::steady_clock::time_point now) const {
        std::optional<std::chrono::milliseconds> wait_ms;
        auto clamp_remaining = [&](std::chrono::steady_clock::duration elapsed,
                                   std::chrono::milliseconds limit) {
            const auto limit_dur =
                std::chrono::duration_cast<std::chrono::steady_clock::duration>(limit);
            if (elapsed >= limit_dur) {
                return std::chrono::milliseconds(1);
            }
            const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                limit_dur - elapsed);
            return std::max(rem, std::chrono::milliseconds(1));
        };

        const auto settings_timeout = conn().runtime_config().settings_ack_timeout;
        if (settings_timeout.count() > 0 && conn().is_settings_ack_pending() &&
            m_last_frame_recv_at <= conn().settings_sent_at()) {
            const auto rem = clamp_remaining(now - conn().settings_sent_at(), settings_timeout);
            wait_ms = wait_ms ? std::min(*wait_ms, rem) : rem;
        }

        if (conn().runtime_config().ping_enabled &&
            conn().runtime_config().ping_interval.count() > 0) {
            if (!m_waiting_ping_ack) {
                const auto rem = clamp_remaining(
                    now - m_last_frame_recv_at, conn().runtime_config().ping_interval);
                wait_ms = wait_ms ? std::min(*wait_ms, rem) : rem;
            } else if (conn().runtime_config().ping_timeout.count() > 0) {
                const auto rem = clamp_remaining(
                    now - m_last_ping_sent_at, conn().runtime_config().ping_timeout);
                wait_ms = wait_ms ? std::min(*wait_ms, rem) : rem;
            }
        }
        return wait_ms;
    }

    Task<void> monitor_loop() {
        while (m_running) {
            const auto plan_now = std::chrono::steady_clock::now();
            const auto wait_ms = next_monitor_deadline(plan_now);
            if (!wait_ms.has_value()) {
                if (const auto woke = co_await m_monitor_wake.wait(); !woke && m_running) {
                    HTTP_LOG_DEBUG("[h2] [monitor-wake]", "error={}", woke.error().message());
                }
            } else {
                const auto woke = co_await m_monitor_wake.wait().timeout(*wait_ms);
                if (!woke && !galay::kernel::IOError::contains(woke.error().code(), galay::kernel::kTimeout) &&
                    m_running) {
                    HTTP_LOG_DEBUG("[h2] [monitor-wake]", "error={}", woke.error().message());
                }
            }
            if (!m_running) {
                break;
            }

            auto now = std::chrono::steady_clock::now();

            if (should_enforce_settings_ack_timeout(now)) {
                auto goaway_waiter = std::make_shared<Http2OutgoingFrame::Waiter>();
                enqueue_goaway(Http2ErrorCode::kSettingsTimeout, "SETTINGS ACK timeout", goaway_waiter);
                m_ssl_wake_gate->trigger();
                if (!m_send_channel.is_closed()) {
                    if (const auto flushed =
                            co_await goaway_waiter->wait().timeout(std::chrono::milliseconds(100));
                        !flushed) {
                        HTTP_LOG_DEBUG("[h2] [settings-timeout-goaway]", "error={}", flushed.error().message());
                    }
                }
                conn().initiate_close();
                m_ssl_wake_gate->trigger();
                break;
            }

            if (!conn().runtime_config().ping_enabled ||
                conn().runtime_config().ping_interval.count() <= 0) {
                continue;
            }

            if (!m_waiting_ping_ack) {
                if (now - m_last_frame_recv_at >= conn().runtime_config().ping_interval) {
                    m_last_ping_payload.fill(0);
                    auto nonce = static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::microseconds>(
                            now.time_since_epoch()).count());
                    for (int i = 0; i < 8; ++i) {
                        m_last_ping_payload[7 - i] = static_cast<uint8_t>((nonce >> (i * 8)) & 0xFF);
                    }
                    enqueue_outgoing_item(Http2OutgoingFrame::ping(m_last_ping_payload.data(), false));
                    m_waiting_ping_ack = true;
                    m_last_ping_sent_at = now;
                }
            } else if (conn().runtime_config().ping_timeout.count() > 0 &&
                       now - m_last_ping_sent_at > conn().runtime_config().ping_timeout) {
                auto goaway_waiter = std::make_shared<Http2OutgoingFrame::Waiter>();
                enqueue_goaway(Http2ErrorCode::kProtocolError, "PING ACK timeout", goaway_waiter);
                m_ssl_wake_gate->trigger();
                if (!m_send_channel.is_closed()) {
                    if (const auto flushed =
                            co_await goaway_waiter->wait().timeout(std::chrono::milliseconds(100));
                        !flushed) {
                        HTTP_LOG_DEBUG("[h2] [ping-timeout-goaway]", "error={}", flushed.error().message());
                    }
                }
                conn().initiate_close();
                m_ssl_wake_gate->trigger();
                break;
            }
        }
        co_return;
    }

    /**
     * @brief Writer 协程：从 send channel 接收数据并写入 socket
     * @return 执行该操作的协程任务，完成后无结果值
     * @details 使用 writev 批量发送多个帧，减少系统调用和内存拷贝
     */
    template<typename S = SocketType>
    requires (!is_ssl_socket_v<S>)
    Task<void> writer_loop() {
        // 预分配待发送包和 iovec 数组，避免每次循环分配
        std::vector<Http2OutgoingFrame> outgoing_batch;
        std::vector<std::string> flattened_buffers;
        IoVecWriteState write_state;
        std::vector<Http2OutgoingFrame::WaiterPtr> waiters;
        outgoing_batch.reserve(64);
        flattened_buffers.reserve(64);
        write_state.reserve(64);
        waiters.reserve(64);

        while (true) {
            auto item_result = co_await m_send_channel.recv();
            if (!item_result) {
                if (item_result.error().code() != galay::kernel::kClosed) {
                    handle_send_transport_failure(waiters);
                }
                break;
            }

            collect_outgoing_frame(std::move(item_result.value()), outgoing_batch, waiters);
            drain_outgoing_channel(outgoing_batch, waiters);

            if (!outgoing_batch.empty()) {
                flattened_buffers.reserve(outgoing_batch.size());
                write_state.reserve(outgoing_batch.size() * 2);
                for (auto& item : outgoing_batch) {
                    if (item.frame) {
                        flattened_buffers.push_back(item.frame->serialize());
                        auto& buffer = flattened_buffers.back();
                        write_state.append({
                            .iov_base = buffer.data(),
                            .iov_len = buffer.size()
                        });
                        continue;
                    }

                    std::array<struct iovec, 2> iovecs{};
                    const size_t count = item.export_iovecs(iovecs);
                    for (size_t i = 0; i < count; ++i) {
                        write_state.append(iovecs[i]);
                    }
                }

                while (!write_state.empty()) {
                    const auto iovec_count = std::min(write_state.count(), kMaxWritevIovecs);
                    auto result = co_await conn().socket().writev(
                        std::span<const struct iovec>(write_state.data(), iovec_count));
                    if (!result || result.value() == 0 ||
                        write_state.advance(result.value()) != result.value()) {
                        handle_send_transport_failure(waiters);
                        co_return;
                    }
                }
                write_state.clear();
                flattened_buffers.clear();
            }

            complete_outgoing_batch(outgoing_batch, waiters);
        }
    }

    void sync_stream_peer_limits_and_flush(const Http2Stream::ptr& stream) {
        stream->m_max_frame_size =
            Http2Stream::normalize_max_frame_size(conn().peer_settings().max_frame_size);
        stream->m_max_header_list_size = conn().peer_settings().max_header_list_size;
        if (!stream->flush_pending_data()) {
            return;
        }
    }

    /**
     * @brief 处理连接级帧（非协程，通过 channel 发送响应）
     * @param frame 帧对象
     * @return 无返回值
     */
    void handle_connection_frame(Http2Frame::uptr frame) {
        flush_static_response_batch();
        switch (frame->type()) {
            case Http2FrameType::Settings: {
                if (frame->stream_id() != 0) {
                    enqueue_goaway_action(Http2ErrorCode::kProtocolError);
                    return;
                }
                auto* settings = frame->as_settings();
                auto err = Http2ConnImpl<SocketType>::validate_settings_frame(*settings);
                if (err != Http2ErrorCode::kNoError) {
                    enqueue_goaway_action(err);
                    return;
                }
                if (settings->is_ack()) {
                    conn().mark_settings_ack_received();
                } else {
                    auto next_settings = conn().peer_settings();
                    const uint32_t old_initial_window =
                        conn().peer_settings().initial_window_size;
                    err = next_settings.apply_settings(*settings);
                    if (err != Http2ErrorCode::kNoError) {
                        enqueue_goaway_action(err);
                        return;
                    }
                    const int64_t initial_window_delta =
                        static_cast<int64_t>(next_settings.initial_window_size) -
                        static_cast<int64_t>(old_initial_window);
                    bool stream_window_overflow = false;
                    if (initial_window_delta != 0) {
                        conn().for_each_stream([&](uint32_t, Http2Stream::ptr& stream) {
                            if (!stream) {
                                return;
                            }
                            const int64_t next_window =
                                static_cast<int64_t>(stream->send_window()) +
                                initial_window_delta;
                            if (next_window > kMaxStreamId ||
                                next_window < std::numeric_limits<int32_t>::min()) {
                                stream_window_overflow = true;
                            }
                        });
                    }
                    if (stream_window_overflow) {
                        enqueue_goaway_action(Http2ErrorCode::kFlowControlError);
                        return;
                    }

                    err = conn().apply_peer_settings(*settings);
                    if (err != Http2ErrorCode::kNoError) {
                        enqueue_goaway_action(err);
                        return;
                    }
                    conn().for_each_stream([&](uint32_t, Http2Stream::ptr& stream) {
                        if (!stream) {
                            return;
                        }
                        if (initial_window_delta != 0) {
                            stream->adjust_send_window(static_cast<int32_t>(initial_window_delta));
                        }
                        sync_stream_peer_limits_and_flush(stream);
                    });

                    enqueue_outgoing_item(Http2OutgoingFrame::settings_ack());
                }
                break;
            }

            case Http2FrameType::Ping: {
                auto* ping = frame->as_ping();
                if (frame->stream_id() != 0) {
                    enqueue_goaway_action(Http2ErrorCode::kProtocolError);
                    return;
                }
                if (!ping->is_ack()) {
                    enqueue_outgoing_item(Http2OutgoingFrame::ping(ping->opaque_data(), true));
                } else if (m_waiting_ping_ack &&
                           std::memcmp(ping->opaque_data(), m_last_ping_payload.data(), 8) == 0) {
                    m_waiting_ping_ack = false;
                }
                break;
            }

            case Http2FrameType::GoAway: {
                if (frame->stream_id() != 0) {
                    enqueue_goaway_action(Http2ErrorCode::kProtocolError);
                    return;
                }
                auto* goaway = frame->as_go_away();
                m_reject_new_streams = true;
                conn().mark_goaway_received(
                    goaway->last_stream_id(), goaway->error_code(), goaway->debug_data());

                if (conn().is_client()) {
                    const uint32_t last = goaway->last_stream_id();
                    conn().for_each_stream([&](uint32_t stream_id, Http2Stream::ptr& stream) {
                        if (!stream || stream_id <= last) {
                            return;
                        }
                        Http2GoAwayError err;
                        err.stream_id = stream_id;
                        err.last_stream_id = last;
                        err.error_code = goaway->error_code();
                        err.retryable = true;
                        err.debug = goaway->debug_data();
                        stream->set_go_away_error(std::move(err));
                        stream->close_frame_queue();
                    });
                }
                break;
            }

            case Http2FrameType::WindowUpdate: {
                auto* wu = frame->as_window_update();
                uint32_t increment = wu->window_size_increment();
                if (increment == 0) {
                    enqueue_goaway_action(Http2ErrorCode::kProtocolError);
                    return;
                }
                if (static_cast<int64_t>(conn().conn_send_window()) + increment > kMaxStreamId) {
                    enqueue_goaway_action(Http2ErrorCode::kFlowControlError);
                    return;
                }
                conn().adjust_conn_send_window(increment);
                conn().for_each_stream([this](uint32_t, Http2Stream::ptr& stream) {
                    if (!stream) {
                        return;
                    }
                    sync_stream_peer_limits_and_flush(stream);
                });
                break;
            }

            default:
                break;
        }
    }

    /**
     * @brief 分发流级帧到对应 Http2Stream 的帧队列
     * @param error 错误信息
     * @return 无返回值
     */
    void enqueue_goaway_action(Http2ErrorCode error) {
        m_fatal_connection_error = true;
        m_reject_new_streams = true;
        m_pending_actions.push_back({PendingAction::Type::SendGoaway, 0, error});
    }

    void enqueue_rst_stream_action(uint32_t stream_id, Http2ErrorCode error) {
        m_pending_actions.push_back({PendingAction::Type::SendRstStream, stream_id, error});
    }

    void enqueue_window_update_action(uint32_t stream_id, uint32_t increment) {
        m_pending_actions.push_back({
            PendingAction::Type::SendWindowUpdate, stream_id, Http2ErrorCode::kNoError, increment});
    }

    void enqueue_retire_stream(uint32_t stream_id) {
        if (stream_id == 0) {
            return;
        }
        if (!m_retire_stream_channel.send(stream_id)) {
            conn().initiate_close();
        }
    }

    bool is_stream_expecting_continuation(uint32_t stream_id) const noexcept {
        return conn().is_expecting_continuation() &&
               (conn().continuation_stream_id() == stream_id ||
                m_continuation_promised_id == stream_id);
    }

    void retire_stream_now(uint32_t stream_id) {
        if (stream_id == 0 || is_stream_expecting_continuation(stream_id)) {
            return;
        }
        clear_hot_stream(stream_id);
        conn().remove_stream(stream_id);
    }

    void drain_retired_streams() {
        while (auto stream_id = m_retire_stream_channel.try_recv()) {
            retire_stream_now(*stream_id);
        }
    }

    Http2Stream::ptr find_attached_stream(uint32_t stream_id) {
        if (m_hot_stream && m_hot_stream->stream_id() == stream_id) {
            return m_hot_stream;
        }
        auto stream = conn().get_stream(stream_id);
        attach_stream_io(stream);
        remember_hot_stream(stream);
        return stream;
    }

    size_t max_compressed_header_block_bytes() const noexcept {
        return std::max<size_t>(
            static_cast<size_t>(conn().local_settings().max_header_list_size) * 2u,
            65536u);
    }

    bool append_bounded_header_fragment(const Http2Stream::ptr& stream, std::string_view fragment) {
        const size_t cap = max_compressed_header_block_bytes();
        const size_t cur = stream->header_block().size();
        if (fragment.size() > cap || cur > cap - fragment.size()) {
            conn().set_expecting_continuation(false);
            m_reject_new_streams = true;
            stream->on_rst_stream_received();
            mark_stream_active(stream, Http2StreamEvent::Reset);
            stream->close_frame_queue();
            retire_stream_now(stream->stream_id());
            enqueue_goaway_action(Http2ErrorCode::kProtocolError);
            return false;
        }
        stream->append_header_block(fragment);
        return true;
    }

    bool is_idle_stream_id(uint32_t stream_id) const noexcept {
        if (stream_id == 0) {
            return false;
        }
        const bool peer_parity =
            conn().is_client() ? ((stream_id & 1u) == 0) : ((stream_id & 1u) == 1u);
        if (peer_parity) {
            return stream_id > conn().last_peer_stream_id();
        }
        if (conn().is_client()) {
            const uint32_t next_local = (m_next_local_stream_id == 0) ? 1u : m_next_local_stream_id;
            const uint32_t max_from_next = next_local > 2u ? (next_local - 2u) : 0u;
            const uint32_t highest_local = std::max(conn().m_last_local_stream_id, max_from_next);
            return stream_id > highest_local;
        }
        const uint32_t last_local = conn().m_last_local_stream_id;
        return stream_id > last_local;
    }

    void reject_headers_maintaining_hpack(uint32_t stream_id,
                                          std::string_view header_fragment,
                                          bool end_headers,
                                          Http2ErrorCode rst_code) {
        if (end_headers) {
            const auto decoded = conn().decoder().decode(
                reinterpret_cast<const uint8_t*>(header_fragment.data()),
                header_fragment.size());
            if (!decoded &&
                !conn().decoder().last_decode_exceeded_header_list_size() &&
                decoded.error() == Http2ErrorCode::kCompressionError) {
                enqueue_goaway_action(Http2ErrorCode::kCompressionError);
                return;
            }
            enqueue_rst_stream_action(stream_id, rst_code);
            return;
        }

        const size_t cap = max_compressed_header_block_bytes();
        if (header_fragment.size() > cap) {
            conn().set_expecting_continuation(false);
            enqueue_goaway_action(Http2ErrorCode::kProtocolError);
            return;
        }
        m_discard_continuation_stream_id = stream_id;
        m_discard_continuation_rst_code = rst_code;
        m_discard_header_block.assign(header_fragment.data(), header_fragment.size());
        conn().set_expecting_continuation(true, stream_id);
    }

    bool consume_discarded_continuation_fragment(uint32_t stream_id,
                                                 std::string_view fragment,
                                                 bool end_headers) {
        if (m_discard_continuation_stream_id != stream_id || stream_id == 0) {
            return false;
        }
        const size_t cap = max_compressed_header_block_bytes();
        if (fragment.size() > cap || m_discard_header_block.size() > cap - fragment.size()) {
            m_discard_continuation_stream_id = 0;
            m_discard_header_block.clear();
            conn().set_expecting_continuation(false);
            enqueue_goaway_action(Http2ErrorCode::kProtocolError);
            return true;
        }
        m_discard_header_block.append(fragment.data(), fragment.size());
        if (end_headers) {
            conn().set_expecting_continuation(false);
            const auto rst_code = m_discard_continuation_rst_code;
            const auto decoded = conn().decoder().decode(m_discard_header_block);
            m_discard_continuation_stream_id = 0;
            m_discard_header_block.clear();
            if (!decoded &&
                !conn().decoder().last_decode_exceeded_header_list_size() &&
                decoded.error() == Http2ErrorCode::kCompressionError) {
                enqueue_goaway_action(Http2ErrorCode::kCompressionError);
                return true;
            }
            enqueue_rst_stream_action(stream_id, rst_code);
        }
        return true;
    }

    Http2Stream::ptr find_or_create_headers_stream(uint32_t stream_id,
                                                   std::string_view header_fragment = {},
                                                   bool end_headers = true) {
        if (stream_id == 0) {
            enqueue_goaway_action(Http2ErrorCode::kProtocolError);
            return nullptr;
        }
        auto stream = find_attached_stream(stream_id);
        if (stream) {
            return stream;
        }

        if (conn().is_client()) {
            enqueue_goaway_action(Http2ErrorCode::kProtocolError);
            return nullptr;
        }

        // RFC 9113 §5.1.1: streams initiated by a client MUST use odd-numbered stream identifiers.
        if ((stream_id & 1u) == 0) {
            enqueue_goaway_action(Http2ErrorCode::kProtocolError);
            return nullptr;
        }

        if (stream_id <= conn().last_peer_stream_id()) {
            enqueue_goaway_action(Http2ErrorCode::kProtocolError);
            return nullptr;
        }

        if (m_reject_new_streams ||
            (conn().is_goaway_sent() && conn().goaway_last_stream_id() != kMaxStreamId)) {
            reject_headers_maintaining_hpack(
                stream_id, header_fragment, end_headers, Http2ErrorCode::kRefusedStream);
            return nullptr;
        }
        drain_retired_streams();
        if (conn().stream_count() >= conn().local_settings().max_concurrent_streams) {
            conn().set_last_peer_stream_id(stream_id);
            reject_headers_maintaining_hpack(
                stream_id, header_fragment, end_headers, Http2ErrorCode::kRefusedStream);
            return nullptr;
        }

        stream = create_stream_internal(stream_id);
        if (!stream) {
            enqueue_goaway_action(Http2ErrorCode::kInternalError);
            return nullptr;
        }
        conn().set_last_peer_stream_id(stream_id);
        return stream;
    }

    bool decode_buffered_headers(const Http2Stream::ptr& stream) {
        auto fields = conn().decoder().decode(stream->header_block());
        stream->clear_header_block();
        conn().set_expecting_continuation(false);
        if (!fields) {
            if (fields.error() == Http2ErrorCode::kProtocolError ||
                conn().decoder().last_decode_exceeded_header_list_size()) {
                fail_stream_with_rst(
                    stream, Http2ErrorCode::kProtocolError, "invalid HTTP/2 HPACK header block");
                return false;
            }
            m_reject_new_streams = true;
            stream->on_rst_stream_received();
            mark_stream_active(stream, Http2StreamEvent::Reset);
            stream->close_frame_queue();
            retire_stream_now(stream->stream_id());
            enqueue_goaway_action(fields.error());
            return false;
        }
        stream->set_decoded_headers(std::move(fields.value()));
        return true;
    }

    const H2StaticRoute* find_static_route(std::string_view path) const {
        return conn().runtime_config().find_static_route(path);
    }

    const H2StaticRoute* find_static_response_route(std::string_view method,
                                                 std::string_view path) const {
        const bool is_get = method == "GET";
        const bool is_head = method == "HEAD";
        if (!is_get && !is_head) {
            return nullptr;
        }

        const auto* route = find_static_route(path);
        if (route == nullptr) {
            return nullptr;
        }
        if (is_head && !route->response.allow_head) {
            return nullptr;
        }
        return route;
    }

    bool is_static_file_method(std::string_view method) const {
        return method == "GET" || method == "HEAD";
    }

    static bool path_starts_with_mount(std::string_view path, std::string_view prefix) {
        if (prefix == "/") {
            return !path.empty() && path.front() == '/';
        }
        if (path == prefix) {
            return true;
        }
        return path.size() > prefix.size() &&
               path.compare(0, prefix.size(), prefix) == 0 &&
               path[prefix.size()] == '/';
    }

    const H2StaticFileMount* find_static_file_mount(std::string_view path) const {
        const H2StaticFileMount* best = nullptr;
        const auto& mounts = conn().runtime_config().static_file_mounts;
        for (const auto& mount : mounts) {
            if (!path_starts_with_mount(path, mount.prefix)) {
                continue;
            }
            if (best == nullptr || mount.prefix.size() > best->prefix.size()) {
                best = &mount;
            }
        }
        return best;
    }

    static std::string mounted_static_file_path(std::string_view path,
                                             const H2StaticFileMount& mount) {
        if (mount.prefix == "/") {
            return std::string(path);
        }
        std::string relative(path.substr(mount.prefix.size()));
        if (relative.empty()) {
            return "/";
        }
        return relative;
    }

    static uintmax_t static_file_content_length(const H2StaticFileLookup& lookup) {
        for (const auto& header : lookup.headers) {
            if (header.name != "content-length") {
                continue;
            }
            uintmax_t value = 0;
            const auto* begin = header.value.data();
            const auto* end = begin + header.value.size();
            auto [ptr, ec] = std::from_chars(begin, end, value);
            if (ec == std::errc{} && ptr == end) {
                return value;
            }
        }
        return 0;
    }

    enum class H2StaticFileBodyReadError {
        kInvalidRange,
        kOpen,
        kRead,
        kShortRead,
        kClose,
    };

    static std::expected<std::vector<std::string>, H2StaticFileBodyReadError>
    read_static_file_chunks_blocking(const std::string& path,
                                 uintmax_t offset,
                                 uintmax_t length,
                                 uint32_t max_frame_size) {
        if (max_frame_size == 0 ||
            offset > static_cast<uintmax_t>(std::numeric_limits<off_t>::max())) {
            return std::unexpected(H2StaticFileBodyReadError::kInvalidRange);
        }

        std::vector<std::string> chunks;
        const auto frame_size = std::max<uint32_t>(max_frame_size, 1);
        chunks.reserve(static_cast<size_t>((length + frame_size - 1) / frame_size));

        const int fd = ::open(path.c_str(), O_RDONLY);
        if (fd < 0) {
            return std::unexpected(H2StaticFileBodyReadError::kOpen);
        }

        uintmax_t remaining = length;
        uintmax_t current_offset = offset;
        while (remaining > 0) {
            const auto chunk_size = static_cast<size_t>(
                std::min<uintmax_t>(remaining, frame_size));
            std::string chunk(chunk_size, '\0');

            size_t chunk_offset = 0;
            while (chunk_offset < chunk_size) {
                if (current_offset > static_cast<uintmax_t>(std::numeric_limits<off_t>::max())) {
                    const int close_result = ::close(fd);
                    if (close_result != 0) {
                        return std::unexpected(H2StaticFileBodyReadError::kClose);
                    }
                    return std::unexpected(H2StaticFileBodyReadError::kInvalidRange);
                }
                const ssize_t read_count = ::pread(fd,
                                                   chunk.data() + chunk_offset,
                                                   chunk_size - chunk_offset,
                                                   static_cast<off_t>(current_offset));
                if (read_count < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    const int close_result = ::close(fd);
                    if (close_result != 0) {
                        return std::unexpected(H2StaticFileBodyReadError::kClose);
                    }
                    return std::unexpected(H2StaticFileBodyReadError::kRead);
                }
                if (read_count == 0) {
                    const int close_result = ::close(fd);
                    if (close_result != 0) {
                        return std::unexpected(H2StaticFileBodyReadError::kClose);
                    }
                    return std::unexpected(H2StaticFileBodyReadError::kShortRead);
                }
                const auto advanced = static_cast<size_t>(read_count);
                chunk_offset += advanced;
                current_offset += static_cast<uintmax_t>(advanced);
            }
            remaining -= static_cast<uintmax_t>(chunk_size);
            chunks.push_back(std::move(chunk));
        }
        const int close_result = ::close(fd);
        if (close_result != 0) {
            return std::unexpected(H2StaticFileBodyReadError::kClose);
        }
        return chunks;
    }

    bool can_send_static_file_body_now(uintmax_t length,
                                       const Http2Stream::ptr& stream = nullptr) {
        if (length == 0) {
            return true;
        }
        const int64_t stream_window = stream
            ? static_cast<int64_t>(stream->send_window())
            : static_cast<int64_t>(conn().peer_settings().initial_window_size);
        const auto max_body = std::min<int64_t>(conn().conn_send_window(), stream_window);
        return max_body >= 0 && length <= static_cast<uintmax_t>(max_body);
    }

    static void append_fragmented_static_headers(
        std::vector<Http2OutgoingFrame>& out,
        uint32_t stream_id,
        const std::shared_ptr<const std::string>& header_block,
        bool end_stream,
        uint32_t max_frame_size) {
        const size_t total = header_block ? header_block->size() : 0;
        const size_t frame_cap = std::max<size_t>(max_frame_size, kMinFrameSize);
        if (total == 0) {
            auto header_bytes = Http2FrameBuilder::headers_header_bytes(
                stream_id, 0, end_stream, true);
            out.push_back(Http2OutgoingFrame::segmented_shared(
                std::move(header_bytes),
                header_block ? header_block : std::make_shared<const std::string>()));
            return;
        }
        if (total <= frame_cap) {
            auto header_bytes = Http2FrameBuilder::headers_header_bytes(
                stream_id, total, end_stream, true);
            out.push_back(Http2OutgoingFrame::segmented_shared(
                std::move(header_bytes), header_block));
            return;
        }
        size_t offset = 0;
        bool first = true;
        while (offset < total) {
            const size_t chunk = std::min<size_t>(frame_cap, total - offset);
            const bool final_chunk = (offset + chunk == total);
            if (first) {
                auto header_bytes = Http2FrameBuilder::headers_header_bytes(
                    stream_id, chunk, end_stream, final_chunk);
                out.push_back(Http2OutgoingFrame::segmented_shared(
                    std::move(header_bytes), header_block, offset, chunk));
                first = false;
            } else {
                auto cont_bytes = Http2FrameBuilder::continuation_header_bytes(
                    stream_id, chunk, final_chunk);
                out.push_back(Http2OutgoingFrame::segmented_shared(
                    std::move(cont_bytes), header_block, offset, chunk));
            }
            offset += chunk;
        }
    }

    void append_static_file_shared_data_frames(uint32_t stream_id,
                                          const std::shared_ptr<const std::string>& body) {
        if (!body || body->empty()) {
            return;
        }

        uintmax_t total = 0;
        const auto frame_size = std::max<uint32_t>(conn().peer_settings().max_frame_size, 1);
        size_t offset = 0;
        while (offset < body->size()) {
            const auto chunk_size = std::min<size_t>(body->size() - offset, frame_size);
            const bool end_stream = offset + chunk_size == body->size();
            auto data_header = Http2FrameBuilder::data_header_bytes(
                stream_id, chunk_size, end_stream);
            total += chunk_size;
            m_static_response_batch.push_back(
                Http2OutgoingFrame::segmented_shared(
                    std::move(data_header), body, offset, chunk_size));
            offset += chunk_size;
        }
        conn().adjust_conn_send_window(-static_cast<int32_t>(total));
    }

    using StaticFileChunks = std::expected<std::vector<std::string>, H2StaticFileBodyReadError>;

    Http2Stream::ptr prepare_internal_static_stream(
        uint32_t stream_id,
        const Http2Stream::ptr& existing_stream = nullptr) {
        Http2Stream::ptr stream = existing_stream ? existing_stream : find_attached_stream(stream_id);
        if (!stream) {
            stream = create_stream_internal(stream_id);
            if (!stream) {
                return nullptr;
            }
            conn().set_last_peer_stream_id(std::max(conn().last_peer_stream_id(), stream_id));
            stream->on_headers_received(true);
            stream->set_end_headers_received();
            stream->mark_request_completed();
        }
        stream->m_internal_static = true;
        stream->set_frame_queue_enabled(false);
        attach_stream_io(stream);
        stream->m_max_frame_size =
            Http2Stream::normalize_max_frame_size(conn().peer_settings().max_frame_size);
        stream->m_max_header_list_size = conn().peer_settings().max_header_list_size;
        stream->set_retire_callback([this](uint32_t id) {
            enqueue_retire_stream(id);
        });
        return stream;
    }

    Task<void> finish_static_file_read(Http2Stream::ptr stream,
                                       std::shared_ptr<const std::string> header_block,
                                       std::shared_ptr<H2StaticFileBodyCacheSlot> cache_slot,
                                       uintmax_t length,
                                       JoinHandle<StaticFileChunks> pending) {
        // Only the IO owner touches the encoder. The file may finish after other streams
        // have already published HEADERS, after RST_STREAM, or after peer SETTINGS updates.
        const uint32_t stream_id = stream ? stream->stream_id() : 0;
        auto result = co_await pending;
        if (!result || !*result) {
            if (!conn().is_closing() && stream && stream->m_io_attached &&
                stream->state() != Http2StreamState::Closed &&
                conn().get_stream(stream_id) == stream) {
                stream->send_rst_stream(Http2ErrorCode::kInternalError);
                retire_stream_now(stream_id);
            }
            drain_retired_streams();
            finish_active_handler_slot();
            co_return;
        }

        auto& chunks = **result;
        std::shared_ptr<const std::string> cached_body;
        if (cache_slot && length <= static_cast<uintmax_t>(std::numeric_limits<size_t>::max())) {
            auto body = std::make_shared<std::string>();
            body->reserve(static_cast<size_t>(length));
            for (const auto& chunk : chunks) {
                body->append(chunk);
            }
            if (cache_slot->store_if_empty(body)) {
                cached_body = std::move(body);
            } else {
                cached_body = cache_slot->load();
                if (cached_body && cached_body->size() != static_cast<size_t>(length)) {
                    cached_body.reset();
                }
            }
        }

        if (conn().is_closing() || !stream || !stream->m_io_attached ||
            stream->is_frame_queue_closed() ||
            stream->state() != Http2StreamState::HalfClosedRemote ||
            conn().get_stream(stream_id) != stream) {
            drain_retired_streams();
            finish_active_handler_slot();
            co_return;
        }

        flush_static_response_batch();
        if (!header_block || header_block->size() > conn().peer_settings().max_header_list_size) {
            stream->send_rst_stream(Http2ErrorCode::kInternalError);
            retire_stream_now(stream_id);
            drain_retired_streams();
            finish_active_handler_slot();
            co_return;
        }

        header_block = with_pending_hpack_table_update(std::move(header_block));
        stream->m_max_frame_size =
            Http2Stream::normalize_max_frame_size(conn().peer_settings().max_frame_size);
        stream->m_max_header_list_size = conn().peer_settings().max_header_list_size;
        if (!stream->send_encoded_headers_internal(
                std::move(header_block), false, true, nullptr, true)) {
            retire_stream_now(stream_id);
            drain_retired_streams();
            finish_active_handler_slot();
            co_return;
        }

        bool queued_ok = true;
        if (cached_body) {
            queued_ok = stream->queue_data_for_send(std::move(cached_body), true, nullptr);
        } else {
            for (size_t i = 0; i < chunks.size(); ++i) {
                const bool is_last = (i + 1 == chunks.size());
                if (!stream->queue_data_for_send(
                        std::make_shared<const std::string>(std::move(chunks[i])),
                        is_last,
                        nullptr)) {
                    queued_ok = false;
                    break;
                }
            }
        }
        if (!queued_ok && !conn().is_closing() && stream->state() != Http2StreamState::Closed) {
            stream->send_rst_stream(Http2ErrorCode::kInternalError);
            retire_stream_now(stream_id);
        } else if (stream->state() == Http2StreamState::Closed) {
            retire_stream_now(stream_id);
        }
        drain_retired_streams();
        finish_active_handler_slot();
    }

    bool schedule_static_file_body_read(uint32_t stream_id,
                                        const Http2Stream::ptr& existing_stream,
                                        std::shared_ptr<const std::string> header_block,
                                        std::shared_ptr<H2StaticFileBodyCacheSlot> cache_slot,
                                        std::string file_path,
                                        uintmax_t offset,
                                        uintmax_t length) {
        auto runtime = RuntimeHandle::try_current();
        auto* owner = galay::kernel::detail::current_scheduler();
        if (!runtime || !owner || !header_block || length == 0 ||
            length > static_cast<uintmax_t>(std::numeric_limits<size_t>::max())) {
            return false;
        }
        const auto frame_size = std::max(conn().peer_settings().max_frame_size, kMinFrameSize);
        auto pending = runtime->spawn_blocking(
            [path = std::move(file_path), offset, length, frame_size] {
                return read_static_file_chunks_blocking(path, offset, length, frame_size);
            });
        if (!pending || !pending->is_valid()) {
            return false;
        }
        const bool created_here =
            (existing_stream == nullptr && conn().get_stream(stream_id) == nullptr);
        auto stream = prepare_internal_static_stream(stream_id, existing_stream);
        if (!stream) {
            return false;
        }
        auto completion = finish_static_file_read(
            stream,
            std::move(header_block),
            offset == 0 ? std::move(cache_slot) : nullptr,
            length,
            std::move(*pending));
        if (!completion.is_valid()) {
            if (created_here) {
                retire_stream_now(stream_id);
            }
            return false;
        }
        // finish_foreground_run waits for this slot before releasing the connection.
        m_active_handlers.fetch_add(1, std::memory_order_acq_rel);
        if (!schedule_task(owner, std::move(completion))) {
            finish_active_handler_slot();
            if (created_here) {
                retire_stream_now(stream_id);
            }
            return false;
        }
        return true;
    }

    std::shared_ptr<const std::string> with_pending_hpack_table_update(
        std::shared_ptr<const std::string> header_block) {
        if (!conn().encoder().has_pending_table_size_update()) {
            return header_block;
        }
        std::string prefix = conn().encoder().take_pending_table_size_update();
        if (header_block && !header_block->empty()) {
            prefix.append(*header_block);
        }
        return std::make_shared<const std::string>(std::move(prefix));
    }

    bool send_resolved_static_file(uint32_t stream_id,
                                   bool has_body,
                                   uintmax_t body_offset,
                                   uintmax_t length,
                                   std::shared_ptr<const std::string> header_block,
                                   const std::shared_ptr<const std::string>& body,
                                   bool body_cacheable,
                                   const std::shared_ptr<H2StaticFileBodyCacheSlot>& body_cache_slot,
                                   const std::filesystem::path& file_path,
                                   const Http2Stream::ptr& existing_stream = nullptr) {
        if (!header_block) {
            return false;
        }
        if (header_block->size() > conn().peer_settings().max_header_list_size) {
            return false;
        }
        if (has_body && !body) {
            return schedule_static_file_body_read(
                stream_id,
                existing_stream,
                std::move(header_block),
                body_cacheable ? body_cache_slot : nullptr,
                file_path.string(),
                body_offset,
                length);
        }

        if (has_body && body && !can_send_static_file_body_now(length, existing_stream)) {
            const bool created_here =
                (existing_stream == nullptr && conn().get_stream(stream_id) == nullptr);
            auto stream = prepare_internal_static_stream(stream_id, existing_stream);
            if (!stream) {
                return false;
            }
            flush_static_response_batch();
            header_block = with_pending_hpack_table_update(std::move(header_block));
            if (!stream->send_encoded_headers_internal(
                    std::move(header_block), false, true, nullptr, true)) {
                if (created_here) {
                    retire_stream_now(stream_id);
                }
                return false;
            }
            if (!stream->queue_data_for_send(body, true, nullptr)) {
                if (!conn().is_closing() && stream->state() != Http2StreamState::Closed) {
                    stream->send_rst_stream(Http2ErrorCode::kInternalError);
                }
                retire_stream_now(stream_id);
                return true;
            }
            return true;
        }

        header_block = with_pending_hpack_table_update(std::move(header_block));
        append_fragmented_static_headers(
            m_static_response_batch,
            stream_id,
            header_block,
            !has_body,
            conn().peer_settings().max_frame_size);
        if (has_body && body) {
            append_static_file_shared_data_frames(stream_id, body);
        }
        if (existing_stream) {
            existing_stream->set_state(Http2StreamState::Closed);
        }
        return true;
    }

    bool send_static_file_lookup(uint32_t stream_id,
                              std::string_view method,
                              const H2StaticFileLookup& lookup,
                              const Http2Stream::ptr& existing_stream = nullptr) {
        const uintmax_t length = static_file_content_length(lookup);
        const bool has_body = method != "HEAD" && length > 0 &&
            lookup.status != 304 && lookup.status != 416;
        auto header_block = lookup.encoded_headers
            ? lookup.encoded_headers
            : encode_h2_static_file_headers(lookup.status, lookup.headers);
        const uintmax_t body_offset = lookup.status == 206 ? lookup.range_start : 0;
        const bool can_cache_full_body = (lookup.status == 200 && body_offset == 0 && lookup.body_cacheable);
        return send_resolved_static_file(stream_id,
                                         has_body,
                                         body_offset,
                                         length,
                                         std::move(header_block),
                                         lookup.body,
                                         can_cache_full_body,
                                         can_cache_full_body ? lookup.body_cache_slot : nullptr,
                                         lookup.file_path,
                                         existing_stream);
    }

    bool send_static_file_fast_lookup(uint32_t stream_id,
                                  std::string_view method,
                                  H2StaticFileFastLookup&& lookup,
                                  const Http2Stream::ptr& existing_stream = nullptr) {
        if (!lookup.encoded_headers) {
            return false;
        }
        const uintmax_t length = lookup.content_length;
        const bool has_body = method != "HEAD" && length > 0;
        return send_resolved_static_file(stream_id,
                                         has_body,
                                         0,
                                         length,
                                         std::move(lookup.encoded_headers),
                                         lookup.body,
                                         lookup.body_cacheable,
                                         lookup.body_cache_slot,
                                         lookup.file_path,
                                         existing_stream);
    }

    static HpackDecoder::RequestTargetView extract_request_target_view(
        const std::vector<Http2HeaderField>& fields) noexcept {
        HpackDecoder::RequestTargetView view{};
        for (const auto& field : fields) {
            if (field.name == ":method") {
                view.method = field.value;
            } else if (field.name == ":path") {
                view.path = field.value;
            } else if (field.name == "if-none-match") {
                view.if_none_match = field.value;
            } else if (field.name == "range") {
                view.range = field.value;
            } else if (field.name == "if-range") {
                view.if_range = field.value;
            }
        }
        return view;
    }

    bool try_send_static_file(uint32_t stream_id,
                           std::string_view method,
                           std::string_view path,
                           std::string_view if_none_match,
                           std::string_view range,
                           std::string_view if_range = {},
                           const Http2Stream::ptr& existing_stream = nullptr) {
        if (!is_static_file_method(method)) {
            return false;
        }
        const size_t query_pos = path.find('?');
        const std::string_view clean_path =
            (query_pos == std::string_view::npos) ? path : path.substr(0, query_pos);
        const auto* mount = find_static_file_mount(clean_path);
        if (mount == nullptr || !mount->cache) {
            return false;
        }

        auto mounted_path = mounted_static_file_path(clean_path, *mount);
        if (if_none_match.empty() && range.empty()) {
            auto fast_lookup = mount->cache->lookup_fast200(mounted_path);
            if (fast_lookup.has_value()) {
                return send_static_file_fast_lookup(
                    stream_id, method, std::move(*fast_lookup), existing_stream);
            }
        }

        auto lookup = mount->cache->lookup(H2StaticFileRequest{
            .path = std::move(mounted_path),
            .if_none_match = std::string(if_none_match),
            .range = std::string(range),
            .if_range = std::string(if_range),
        });
        return send_static_file_lookup(stream_id, method, lookup, existing_stream);
    }

    bool try_send_static_file(const Http2Stream::ptr& stream) {
        if (conn().is_client() || !stream || !stream->is_request_completed()) {
            return false;
        }
        const auto& request = stream->request();
        return try_send_static_file(stream->stream_id(),
                                 request.method,
                                 request.path,
                                 request.get_header_view("if-none-match"),
                                 request.get_header_view("range"),
                                 request.get_header_view("if-range"),
                                 stream);
    }

    bool can_send_static_body_now(const H2StaticResponse& response,
                                  const Http2Stream::ptr& stream = nullptr,
                                  bool is_head = false) {
        if (is_head || response.body.empty()) {
            return true;
        }
        const int64_t stream_window = stream
            ? static_cast<int64_t>(stream->send_window())
            : static_cast<int64_t>(conn().peer_settings().initial_window_size);
        const int64_t max_body = std::min<int64_t>(conn().conn_send_window(), stream_window);
        return max_body >= 0 &&
               response.body.size() <= static_cast<size_t>(max_body);
    }

    bool try_send_static_response(uint32_t stream_id,
                               std::string_view method,
                               std::string_view path) {
        const size_t query_pos = path.find('?');
        const std::string_view clean_path =
            (query_pos == std::string_view::npos) ? path : path.substr(0, query_pos);
        const auto* route = find_static_response_route(method, clean_path);
        if (route == nullptr) {
            return false;
        }
        const bool is_head = method == "HEAD";
        auto payload = route->encoded_headers
            ? route->encoded_headers
            : encode_h2_static_response_headers(route->response);
        if (!payload || payload->size() > conn().peer_settings().max_header_list_size) {
            return false;
        }
        const bool headers_end_stream = is_head || route->response.body.empty();
        if (!can_send_static_body_now(route->response, nullptr, is_head)) {
            const bool created_here = (conn().get_stream(stream_id) == nullptr);
            auto stream = prepare_internal_static_stream(stream_id);
            if (!stream) {
                return false;
            }
            flush_static_response_batch();
            payload = with_pending_hpack_table_update(std::move(payload));
            if (!stream->send_encoded_headers_internal(
                    std::move(payload), headers_end_stream, true, nullptr, true)) {
                if (created_here) {
                    retire_stream_now(stream_id);
                }
                return false;
            }
            if (!headers_end_stream) {
                auto body = route->shared_body
                    ? route->shared_body
                    : std::make_shared<const std::string>(route->response.body);
                if (!stream->queue_data_for_send(std::move(body), true, nullptr)) {
                    if (!conn().is_closing() && stream->state() != Http2StreamState::Closed) {
                        stream->send_rst_stream(Http2ErrorCode::kInternalError);
                    }
                    retire_stream_now(stream_id);
                }
            }
            return true;
        }

        payload = with_pending_hpack_table_update(std::move(payload));
        append_fragmented_static_headers(
            m_static_response_batch,
            stream_id,
            payload,
            headers_end_stream,
            conn().peer_settings().max_frame_size);
        if (!headers_end_stream) {
            auto body = route->shared_body
                ? route->shared_body
                : std::make_shared<const std::string>(route->response.body);
            append_static_file_shared_data_frames(stream_id, body);
        }
        return true;
    }

    bool try_send_static_target(uint32_t stream_id,
                                const HpackDecoder::RequestTargetView& target) {
        if (target.method.empty() || target.path.empty()) {
            return false;
        }
        return try_send_static_response(stream_id, target.method, target.path) ||
               (!conn().runtime_config().static_file_mounts.empty() &&
                try_send_static_file(stream_id,
                                     target.method,
                                     target.path,
                                     target.if_none_match,
                                     target.range,
                                     target.if_range));
    }

    bool try_send_static_response(const Http2Stream::ptr& stream) {
        if (conn().is_client() || !stream || !stream->is_request_completed()) {
            return false;
        }

        const auto& request = stream->request();
        const size_t query_pos = request.path.find('?');
        const std::string_view clean_path =
            (query_pos == std::string::npos)
                ? std::string_view(request.path)
                : std::string_view(request.path).substr(0, query_pos);
        const auto* route = find_static_response_route(request.method, clean_path);
        if (route == nullptr) {
            return false;
        }
        const bool is_head = request.method == "HEAD";
        auto header_block = route->encoded_headers
            ? route->encoded_headers
            : encode_h2_static_response_headers(route->response);
        if (!header_block || header_block->size() > conn().peer_settings().max_header_list_size) {
            return false;
        }
        flush_static_response_batch();
        const bool headers_end_stream =
            is_head || route->response.body.empty();
        if (!can_send_static_body_now(route->response, stream, is_head)) {
            prepare_internal_static_stream(stream->stream_id(), stream);
        }
        header_block = with_pending_hpack_table_update(std::move(header_block));
        if (!stream->send_encoded_headers_internal(
                std::move(header_block), headers_end_stream, true, nullptr, true)) {
            return false;
        }
        if (!headers_end_stream) {
            auto body = route->shared_body
                ? route->shared_body
                : std::make_shared<const std::string>(route->response.body);
            if (!stream->queue_data_for_send(std::move(body), true, nullptr)) {
                if (!conn().is_closing() && stream->state() != Http2StreamState::Closed) {
                    stream->send_rst_stream(Http2ErrorCode::kInternalError);
                }
                stream->close_frame_queue();
                retire_stream_now(stream->stream_id());
                return true;
            }
        }
        return true;
    }

    static bool are_decoded_request_headers_valid(
        const std::vector<Http2HeaderField>& fields,
        bool initial_headers = true,
        std::optional<size_t>* out_content_length = nullptr) noexcept {
        bool seen_regular = false;
        bool seen_method = false;
        bool seen_scheme = false;
        bool seen_path = false;
        bool seen_authority = false;
        bool seen_protocol = false;
        bool is_connect = false;
        bool seen_host = false;
        std::string_view authority_value;
        std::string_view host_value;
        std::optional<size_t> expected_content_length;
        for (const auto& field : fields) {
            if (!field.name.empty() && field.name.front() == ':') {
                if (!initial_headers || seen_regular || !is_valid_http2_header_value(field.value)) {
                    return false;
                }
                if (field.name == ":method") {
                    if (seen_method || field.value.empty()) {
                        return false;
                    }
                    seen_method = true;
                    is_connect = (field.value == "CONNECT");
                } else if (field.name == ":scheme") {
                    if (seen_scheme || field.value.empty()) {
                        return false;
                    }
                    seen_scheme = true;
                } else if (field.name == ":path") {
                    if (seen_path || field.value.empty()) {
                        return false;
                    }
                    seen_path = true;
                } else if (field.name == ":authority") {
                    if (seen_authority) {
                        return false;
                    }
                    seen_authority = true;
                    authority_value = field.value;
                } else if (field.name == ":protocol") {
                    if (seen_protocol || field.value.empty()) {
                        return false;
                    }
                    seen_protocol = true;
                } else {
                    return false;
                }
            } else {
                seen_regular = true;
                if (!is_valid_http2_regular_request_header(field.name, field.value)) {
                    return false;
                }
                if (field.name == "content-length") {
                    if (!initial_headers) {
                        return false;
                    }
                    const auto parsed_cl = detail::parse_strict_http2_content_length(field.value);
                    if (!parsed_cl.has_value()) {
                        return false;
                    }
                    if (expected_content_length.has_value() &&
                        *expected_content_length != *parsed_cl) {
                        return false;
                    }
                    expected_content_length = *parsed_cl;
                } else if (field.name == "host") {
                    if (!initial_headers || seen_host) {
                        return false;
                    }
                    seen_host = true;
                    host_value = field.value;
                }
            }
        }
        if (seen_authority && seen_host &&
            !detail::equals_ignore_case_ascii(authority_value, host_value)) {
            return false;
        }
        if (out_content_length != nullptr) {
            *out_content_length = expected_content_length;
        }
        if (!initial_headers) {
            return true;
        }
        if (!seen_method) {
            return false;
        }
        if (is_connect && !seen_protocol) {
            return seen_authority && !seen_scheme && !seen_path;
        }
        if (seen_protocol && !is_connect) {
            return false;
        }
        return seen_scheme && seen_path;
    }

    void fail_stream_with_rst(const Http2Stream::ptr& stream,
                              Http2ErrorCode error,
                              std::string_view debug_message) {
        if (!stream) {
            return;
        }
        const uint32_t stream_id = stream->stream_id();
        if (conn().is_client() && !stream->has_go_away_error()) {
            Http2GoAwayError err;
            err.stream_id = stream_id;
            err.last_stream_id = conn().last_peer_stream_id();
            err.error_code = error;
            err.retryable = (error == Http2ErrorCode::kRefusedStream);
            err.debug.assign(debug_message.data(), debug_message.size());
            stream->set_go_away_error(std::move(err));
        }
        stream->on_rst_stream_sent();
        mark_stream_active(stream, Http2StreamEvent::Reset);
        stream->close_frame_queue();
        enqueue_rst_stream_action(stream_id, error);
        retire_stream_now(stream_id);
    }

    void complete_decoded_headers(const Http2Stream::ptr& stream, bool end_stream) {
        const bool initial_headers = !stream->is_end_headers_received();
        stream->set_end_headers_received();
        if (conn().is_client()) {
            stream->consume_decoded_headers_as_response(end_stream);
            if (stream->has_invalid_response_headers()) {
                fail_stream_with_rst(
                    stream, Http2ErrorCode::kProtocolError, "invalid HTTP/2 response headers");
                return;
            }
            auto events = Http2StreamEvent::HeadersReady;
            if (end_stream) {
                stream->mark_response_completed();
                events |= Http2StreamEvent::ResponseComplete;
            }
            mark_stream_active(stream, events);
            return;
        }

        std::optional<size_t> parsed_cl;
        const bool valid_headers =
            (initial_headers || end_stream) &&
            are_decoded_request_headers_valid(
                stream->decoded_headers(), initial_headers, &parsed_cl) &&
            !(initial_headers && end_stream && parsed_cl.has_value() && *parsed_cl != 0) &&
            !(!initial_headers && stream->expected_request_content_length().has_value() &&
              stream->received_request_data_bytes() != *stream->expected_request_content_length());
        if (!valid_headers) {
            stream->on_rst_stream_sent();
            if (!initial_headers) {
                mark_stream_active(stream, Http2StreamEvent::Reset);
            }
            stream->close_frame_queue();
            enqueue_rst_stream_action(stream->stream_id(), Http2ErrorCode::kProtocolError);
            retire_stream_now(stream->stream_id());
            return;
        }

        stream->consume_decoded_headers_as_request();
        auto events = Http2StreamEvent::HeadersReady;
        if (end_stream) {
            stream->mark_request_completed();
            events |= Http2StreamEvent::RequestComplete;
        }
        if (try_send_static_response(stream) || try_send_static_file(stream)) {
            if (stream->state() == Http2StreamState::Closed) {
                stream->close_frame_queue();
                retire_stream_now(stream->stream_id());
            }
            return;
        }
        if (m_active_conn_mode) {
            if (should_defer_headers_only_active_delivery(stream, end_stream)) {
                stream->m_pending_events |= events;
                return;
            }
            mark_stream_active(stream, events);
        } else if (initial_headers) {
            queue_stream_handler(stream);
        }
    }

    bool complete_received_headers(const Http2Stream::ptr& stream, bool end_stream) {
        if (!decode_buffered_headers(stream)) {
            return false;
        }
        complete_decoded_headers(stream, end_stream);
        return true;
    }

    void apply_recv_window_update(const Http2Stream::ptr& stream, uint32_t stream_id, size_t data_size) {
        auto update = conn().evaluate_recv_window_update(stream->recv_window(), data_size);
        if (update.conn_increment > 0) {
            enqueue_window_update_action(0, update.conn_increment);
            conn().adjust_conn_recv_window(static_cast<int32_t>(update.conn_increment));
        }
        if (update.stream_increment > 0) {
            enqueue_window_update_action(stream_id, update.stream_increment);
            stream->adjust_recv_window(static_cast<int32_t>(update.stream_increment));
        }
    }

    void mark_data_received_events(const Http2Stream::ptr& stream, bool end_stream) {
        auto events = Http2StreamEvent::DataArrived;
        if (end_stream) {
            if (conn().is_client()) {
                stream->mark_response_completed();
                events |= Http2StreamEvent::ResponseComplete;
            } else {
                stream->mark_request_completed();
                events |= Http2StreamEvent::RequestComplete;
            }
        }
        mark_stream_active(stream, events);
    }

    void append_stream_data_and_mark_events(const Http2Stream::ptr& stream, Http2DataFrame* data) {
        const bool steal_frame_data = m_active_conn_mode || !stream->is_frame_queue_enabled();
        if (conn().is_client()) {
            if (steal_frame_data) {
                stream->append_response_data(std::move(data->data()));
            } else {
                stream->append_response_data(data->data());
            }
        } else if (steal_frame_data) {
            stream->append_request_data(std::move(data->data()));
        } else {
            stream->append_request_data(data->data());
        }
        mark_data_received_events(stream, data->is_end_stream());
    }

    void append_stream_data_and_mark_events(const Http2Stream::ptr& stream,
                                       std::string_view data,
                                       bool end_stream) {
        if (conn().is_client()) {
            stream->append_response_data(std::string(data));
        } else {
            stream->append_request_data(data);
        }
        mark_data_received_events(stream, end_stream);
    }

    void apply_conn_only_recv_window_update(size_t data_size) {
        auto update = conn().evaluate_recv_window_update(
            static_cast<int32_t>(std::min<uint32_t>(
                conn().local_settings().initial_window_size, kMaxStreamId)),
            data_size);
        if (update.conn_increment > 0) {
            enqueue_window_update_action(0, update.conn_increment);
            conn().adjust_conn_recv_window(static_cast<int32_t>(update.conn_increment));
        }
    }

    Http2Stream::ptr accept_incoming_data(uint32_t stream_id,
                                          size_t flow_controlled_size,
                                          size_t data_size,
                                          bool end_stream) {
        if (stream_id == 0) {
            enqueue_goaway_action(Http2ErrorCode::kProtocolError);
            return nullptr;
        }

        auto stream = find_attached_stream(stream_id);
        if (!stream && is_idle_stream_id(stream_id)) {
            enqueue_goaway_action(Http2ErrorCode::kProtocolError);
            return nullptr;
        }

        if (flow_controlled_size > static_cast<size_t>(std::max<int32_t>(conn().conn_recv_window(), 0))) {
            enqueue_goaway_action(Http2ErrorCode::kFlowControlError);
            return nullptr;
        }

        const auto flow_controlled_delta = static_cast<int32_t>(flow_controlled_size);
        conn().adjust_conn_recv_window(-flow_controlled_delta);

        if (!stream || !stream->can_receive_data()) {
            apply_conn_only_recv_window_update(flow_controlled_size);
            enqueue_rst_stream_action(stream_id, Http2ErrorCode::kStreamClosed);
            return nullptr;
        }
        if (flow_controlled_size > static_cast<size_t>(std::max<int32_t>(stream->recv_window(), 0))) {
            apply_conn_only_recv_window_update(flow_controlled_size);
            enqueue_rst_stream_action(stream_id, Http2ErrorCode::kFlowControlError);
            return nullptr;
        }

        if (conn().is_client() && !stream->has_final_response_headers()) {
            apply_conn_only_recv_window_update(flow_controlled_size);
            fail_stream_with_rst(
                stream, Http2ErrorCode::kProtocolError, "DATA before HTTP/2 response headers");
            return nullptr;
        }

        const size_t max_body = conn().runtime_config().max_body_size;
        const size_t received_so_far = conn().is_client()
            ? stream->received_response_data_bytes()
            : stream->received_request_data_bytes();
        if (max_body > 0 && (data_size > max_body || received_so_far > max_body - data_size)) {
            apply_conn_only_recv_window_update(flow_controlled_size);
            fail_stream_with_rst(
                stream, Http2ErrorCode::kRefusedStream, "HTTP/2 body exceeds max_body_size");
            return nullptr;
        }

        if (conn().is_client()) {
            const bool bodyless = stream->is_outbound_head_request() ||
                                  stream->response().status == 204 ||
                                  stream->response().status == 304;
            if (bodyless && data_size > 0) {
                apply_conn_only_recv_window_update(flow_controlled_size);
                fail_stream_with_rst(
                    stream, Http2ErrorCode::kProtocolError, "unexpected DATA on bodyless HTTP/2 response");
                return nullptr;
            }
            if (const auto expected = stream->expected_response_content_length(); expected.has_value()) {
                if (data_size > *expected ||
                    received_so_far > *expected - data_size ||
                    (end_stream && received_so_far + data_size != *expected)) {
                    apply_conn_only_recv_window_update(flow_controlled_size);
                    fail_stream_with_rst(
                        stream, Http2ErrorCode::kProtocolError, "HTTP/2 response content-length mismatch");
                    return nullptr;
                }
            }
        } else if (const auto expected = stream->expected_request_content_length(); expected.has_value()) {
            if (data_size > *expected ||
                received_so_far > *expected - data_size ||
                (end_stream && received_so_far + data_size != *expected)) {
                apply_conn_only_recv_window_update(flow_controlled_size);
                fail_stream_with_rst(
                    stream, Http2ErrorCode::kProtocolError, "HTTP/2 request content-length mismatch");
                return nullptr;
            }
        }

        stream->on_data_received(end_stream);
        stream->adjust_recv_window(-flow_controlled_delta);
        apply_recv_window_update(stream, stream_id, flow_controlled_size);
        return stream;
    }

    Http2Stream::ptr accept_incoming_data(uint32_t stream_id, size_t data_size, bool end_stream) {
        return accept_incoming_data(stream_id, data_size, data_size, end_stream);
    }

    std::expected<Http2Frame::uptr, Http2ErrorCode> materialize_frame_view(
        const Http2RawFrameView& frame_view) {
        auto bytes = frame_view.bytes();
        return Http2FrameParser::parse_frame(
            reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
    }

    bool handle_raw_headers_frame_view(const Http2RawFrameView& frame_view, uint32_t stream_id) {
        if (stream_id == 0) {
            enqueue_goaway_action(Http2ErrorCode::kProtocolError);
            return true;
        }
        if ((frame_view.header.flags & Http2FrameFlags::kPadded) != 0 ||
            (frame_view.header.flags & Http2FrameFlags::kPriority) != 0) {
            return false;
        }

        auto stream = find_attached_stream(stream_id);
        if (!stream) {
            if ((stream_id & 1u) == 0 || stream_id <= conn().last_peer_stream_id()) {
                enqueue_goaway_action(Http2ErrorCode::kProtocolError);
                return true;
            }
            const bool end_headers = frame_view.end_headers();
            const bool end_stream = frame_view.end_stream();
            if (m_reject_new_streams ||
                (conn().is_goaway_sent() && conn().goaway_last_stream_id() != kMaxStreamId)) {
                reject_headers_maintaining_hpack(
                    stream_id, frame_view.payload(), end_headers, Http2ErrorCode::kRefusedStream);
                return true;
            }
            drain_retired_streams();
            if (conn().stream_count() >= conn().local_settings().max_concurrent_streams) {
                conn().set_last_peer_stream_id(stream_id);
                reject_headers_maintaining_hpack(
                    stream_id, frame_view.payload(), end_headers, Http2ErrorCode::kRefusedStream);
                return true;
            }
            if (end_headers) {
                auto payload = frame_view.payload();
                const bool has_static =
                    end_stream &&
                    (!conn().runtime_config().static_file_mounts.empty() ||
                     !conn().runtime_config().static_routes.empty());
                if (has_static) {
                    HpackDecoder::RequestTargetView target_view{};
                    auto indexed_target = conn().decoder().try_decode_indexed_request_target(
                        reinterpret_cast<const uint8_t*>(payload.data()),
                        payload.size(),
                        target_view);
                    if (indexed_target && *indexed_target &&
                        try_send_static_target(stream_id, target_view)) {
                        conn().set_last_peer_stream_id(stream_id);
                        return true;
                    }
                }

                auto fields = conn().decoder().decode(
                    reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
                if (!fields) {
                    if (fields.error() == Http2ErrorCode::kProtocolError ||
                        conn().decoder().last_decode_exceeded_header_list_size()) {
                        conn().set_last_peer_stream_id(stream_id);
                        enqueue_rst_stream_action(stream_id, Http2ErrorCode::kProtocolError);
                        return true;
                    }
                    m_reject_new_streams = true;
                    enqueue_goaway_action(fields.error());
                    return true;
                }

                std::optional<size_t> parsed_cl;
                if (!conn().is_client() &&
                    (!are_decoded_request_headers_valid(*fields, true, &parsed_cl) ||
                     (end_stream && parsed_cl.has_value() && *parsed_cl != 0))) {
                    conn().set_last_peer_stream_id(stream_id);
                    enqueue_rst_stream_action(stream_id, Http2ErrorCode::kProtocolError);
                    return true;
                }

                if (has_static &&
                    try_send_static_target(stream_id, extract_request_target_view(*fields))) {
                    conn().set_last_peer_stream_id(stream_id);
                    return true;
                }

                stream = create_stream_internal(stream_id);
                if (!stream) {
                    enqueue_goaway_action(Http2ErrorCode::kInternalError);
                    return true;
                }
                conn().set_last_peer_stream_id(stream_id);
                stream->on_headers_received(end_stream);
                stream->set_decoded_headers(std::move(*fields));
                complete_decoded_headers(stream, end_stream);
                try_retire_client_stream(stream);
                return true;
            }

            stream = create_stream_internal(stream_id);
            if (!stream) {
                enqueue_goaway_action(Http2ErrorCode::kInternalError);
                return true;
            }
            conn().set_last_peer_stream_id(stream_id);
        }
        if (!stream) {
            return true;
        }

        if (!stream->can_receive_headers()) {
            reject_headers_maintaining_hpack(
                stream_id,
                frame_view.payload(),
                frame_view.end_headers(),
                Http2ErrorCode::kStreamClosed);
            return true;
        }

        const bool end_headers = frame_view.end_headers();
        const bool end_stream = frame_view.end_stream();
        stream->on_headers_received(end_stream);
        if (!append_bounded_header_fragment(stream, frame_view.payload())) {
            return true;
        }

        if (end_headers) {
            if (!complete_received_headers(stream, end_stream)) {
                return true;
            }
        } else {
            conn().set_expecting_continuation(true, stream_id);
        }

        try_retire_client_stream(stream);
        return true;
    }

    bool handle_raw_continuation_frame_view(const Http2RawFrameView& frame_view, uint32_t stream_id) {
        if (!conn().is_expecting_continuation() ||
            stream_id != conn().continuation_stream_id() ||
            stream_id == 0) {
            enqueue_goaway_action(Http2ErrorCode::kProtocolError);
            return true;
        }
        if (consume_discarded_continuation_fragment(
                stream_id, frame_view.payload(), frame_view.end_headers())) {
            return true;
        }
        auto stream = find_attached_stream(stream_id);
        if (!stream) {
            enqueue_goaway_action(Http2ErrorCode::kProtocolError);
            return true;
        }

        if (!append_bounded_header_fragment(stream, frame_view.payload())) {
            return true;
        }

        if (frame_view.end_headers()) {
            if (!complete_received_headers(stream, stream->is_end_stream_received())) {
                return true;
            }
        }

        if (stream->state() == Http2StreamState::Closed &&
            (conn().is_client() || m_active_conn_mode || stream->m_internal_static)) {
            retire_stream_now(stream_id);
        }

        return true;
    }

    bool handle_raw_data_frame_view(const Http2RawFrameView& frame_view, uint32_t stream_id) {
        if ((frame_view.header.flags & Http2FrameFlags::kPadded) != 0) {
            return false;
        }

        const auto payload = frame_view.payload();
        auto stream = accept_incoming_data(stream_id, payload.size(), frame_view.end_stream());
        if (!stream) {
            return true;
        }
        append_stream_data_and_mark_events(stream, payload, frame_view.end_stream());
        try_retire_client_stream(stream);
        return true;
    }

    bool try_dispatch_server_active_frame_view(Http2RawFrameView&& frame_view) {
        if (!m_active_conn_mode || conn().is_client()) {
            return false;
        }

        const uint32_t stream_id = frame_view.stream_id();

        if (frame_view.is_headers()) {
            return handle_raw_headers_frame_view(frame_view, stream_id);
        }

        if (frame_view.is_continuation()) {
            return handle_raw_continuation_frame_view(frame_view, stream_id);
        }

        if (frame_view.is_data()) {
            return handle_raw_data_frame_view(frame_view, stream_id);
        }

        return false;
    }

    void handle_headers_frame(Http2Frame::uptr frame, uint32_t stream_id) {
        auto* hdrs = frame->as_headers();
        const bool end_headers = hdrs->is_end_headers();
        const bool end_stream = hdrs->is_end_stream();

        auto stream = find_or_create_headers_stream(stream_id, hdrs->header_block(), end_headers);
        if (!stream) {
            return;
        }

        if (!stream->can_receive_headers()) {
            reject_headers_maintaining_hpack(
                stream_id, hdrs->header_block(), end_headers, Http2ErrorCode::kStreamClosed);
            return;
        }

        if (hdrs->has_priority()) {
            if (hdrs->stream_dependency() == stream_id) {
                // RFC 9113: self-dependency is a protocol error; if END_HEADERS is set,
                // keep HPACK dynamic table in sync before resetting the stream, otherwise GOAWAY.
                if (end_headers) {
                    const auto decoded = conn().decoder().decode(hdrs->header_block());
                    if (!decoded && !conn().decoder().last_decode_exceeded_header_list_size() &&
                        decoded.error() == Http2ErrorCode::kCompressionError) {
                        m_reject_new_streams = true;
                        stream->close_frame_queue();
                        retire_stream_now(stream_id);
                        enqueue_goaway_action(Http2ErrorCode::kCompressionError);
                        return;
                    }
                    stream->on_rst_stream_sent();
                    mark_stream_active(stream, Http2StreamEvent::Reset);
                    stream->close_frame_queue();
                    enqueue_rst_stream_action(stream_id, Http2ErrorCode::kProtocolError);
                    retire_stream_now(stream_id);
                } else {
                    m_reject_new_streams = true;
                    stream->close_frame_queue();
                    retire_stream_now(stream_id);
                    enqueue_goaway_action(Http2ErrorCode::kProtocolError);
                }
                return;
            }
            stream->set_priority(hdrs->exclusive(), hdrs->stream_dependency(), hdrs->weight());
        }

        stream->on_headers_received(end_stream);
        if (!append_bounded_header_fragment(stream, hdrs->header_block())) {
            return;
        }

        if (end_headers) {
            if (!complete_received_headers(stream, end_stream)) {
                return;
            }
        } else {
            conn().set_expecting_continuation(true, stream_id);
        }

        push_stream_frame_if_needed(stream, std::move(frame));
        try_retire_client_stream(stream);
    }

    void handle_continuation_frame(Http2Frame::uptr frame, uint32_t stream_id) {
        if (!conn().is_expecting_continuation() ||
            stream_id != conn().continuation_stream_id() ||
            stream_id == 0) {
            enqueue_goaway_action(Http2ErrorCode::kProtocolError);
            return;
        }
        auto* cont = frame->as_continuation();
        if (consume_discarded_continuation_fragment(
                stream_id, cont->header_block(), cont->is_end_headers())) {
            return;
        }
        if (m_continuation_promised_id != 0) {
            auto promised = find_attached_stream(m_continuation_promised_id);
            if (!promised) {
                enqueue_goaway_action(Http2ErrorCode::kProtocolError);
                return;
            }
            receive_promise_fragment(promised, stream_id, cont->header_block(),
                                     cont->is_end_headers(), std::move(frame));
            return;
        }
        auto stream = find_attached_stream(stream_id);
        if (!stream) {
            enqueue_goaway_action(Http2ErrorCode::kProtocolError);
            return;
        }

        if (!append_bounded_header_fragment(stream, cont->header_block())) {
            return;
        }

        if (cont->is_end_headers()) {
            if (!complete_received_headers(stream, stream->is_end_stream_received())) {
                return;
            }
        }

        push_stream_frame_if_needed(stream, std::move(frame));
        if (stream->state() == Http2StreamState::Closed &&
            (conn().is_client() || m_active_conn_mode || stream->m_internal_static)) {
            retire_stream_now(stream_id);
        }
    }

    void handle_data_frame(Http2Frame::uptr frame, uint32_t stream_id) {
        auto* data = frame->as_data();
        const size_t flow_controlled_bytes =
            std::max<size_t>(frame->header().length, data->flow_controlled_length());
        auto stream = accept_incoming_data(
            stream_id, flow_controlled_bytes, data->data().size(), data->is_end_stream());
        if (!stream) {
            return;
        }
        append_stream_data_and_mark_events(stream, data);
        push_stream_frame_if_needed(stream, std::move(frame));
        try_retire_client_stream(stream);
    }

    void handle_priority_frame(Http2Frame::uptr frame, uint32_t stream_id) {
        if (stream_id == 0) {
            enqueue_goaway_action(Http2ErrorCode::kProtocolError);
            return;
        }
        auto* prio = frame->as_priority();
        auto stream = find_attached_stream(stream_id);
        if (prio->stream_dependency() == stream_id) {
            if (stream) {
                stream->on_rst_stream_sent();
                mark_stream_active(stream, Http2StreamEvent::Reset);
                stream->close_frame_queue();
                retire_stream_now(stream_id);
            }
            enqueue_rst_stream_action(stream_id, Http2ErrorCode::kProtocolError);
            return;
        }
        if (!stream) {
            return;
        }

        stream->set_priority(prio->exclusive(), prio->stream_dependency(), prio->weight());
    }

    void handle_rst_stream_frame(Http2Frame::uptr frame, uint32_t stream_id) {
        if (stream_id == 0) {
            enqueue_goaway_action(Http2ErrorCode::kProtocolError);
            return;
        }

        auto stream = find_attached_stream(stream_id);
        if (!stream) {
            if (is_idle_stream_id(stream_id)) {
                enqueue_goaway_action(Http2ErrorCode::kProtocolError);
            }
            return;
        }

        if (conn().is_client() && !stream->is_response_completed() && !stream->has_go_away_error()) {
            const auto rst_code = frame && frame->as_rst_stream()
                ? frame->as_rst_stream()->error_code()
                : Http2ErrorCode::kStreamClosed;
            Http2GoAwayError err;
            err.stream_id = stream_id;
            err.last_stream_id = conn().last_peer_stream_id();
            err.error_code = (rst_code != Http2ErrorCode::kNoError)
                ? rst_code
                : Http2ErrorCode::kStreamClosed;
            err.retryable = (rst_code == Http2ErrorCode::kRefusedStream);
            err.debug = "peer RST_STREAM";
            stream->set_go_away_error(std::move(err));
        }
        stream->on_rst_stream_received();
        mark_stream_active(stream, Http2StreamEvent::Reset);
        push_stream_frame_if_needed(stream, std::move(frame));
        stream->close_frame_queue();
        try_retire_client_stream(stream);
    }

    void handle_window_update_frame(Http2Frame::uptr frame, uint32_t stream_id) {
        if (stream_id == 0) {
            enqueue_goaway_action(Http2ErrorCode::kProtocolError);
            return;
        }
        auto* wu = frame->as_window_update();
        const uint32_t increment = wu->window_size_increment();
        auto stream = find_attached_stream(stream_id);
        if (!stream) {
            if (is_idle_stream_id(stream_id)) {
                enqueue_goaway_action(Http2ErrorCode::kProtocolError);
            } else if (increment == 0) {
                enqueue_rst_stream_action(stream_id, Http2ErrorCode::kProtocolError);
            }
            return;
        }

        if (increment == 0) {
            enqueue_rst_stream_action(stream_id, Http2ErrorCode::kProtocolError);
            return;
        }
        if (static_cast<int64_t>(stream->send_window()) + increment > kMaxStreamId) {
            enqueue_rst_stream_action(stream_id, Http2ErrorCode::kFlowControlError);
            return;
        }

        flush_static_response_batch();
        stream->adjust_send_window(increment);
        sync_stream_peer_limits_and_flush(stream);
        mark_stream_active(stream, Http2StreamEvent::WindowUpdated);
        push_stream_frame_if_needed(stream, std::move(frame));
    }

    void handle_push_promise_frame(Http2Frame::uptr frame, uint32_t stream_id) {
        if (!conn().is_client() ||
            conn().local_settings().enable_push == 0 ||
            stream_id == 0 ||
            (stream_id & 1u) == 0) {
            enqueue_goaway_action(Http2ErrorCode::kProtocolError);
            return;
        }

        auto parent_stream = find_attached_stream(stream_id);
        if (!parent_stream ||
            (parent_stream->state() != Http2StreamState::Open &&
             parent_stream->state() != Http2StreamState::HalfClosedLocal)) {
            enqueue_goaway_action(Http2ErrorCode::kProtocolError);
            return;
        }

        auto* pp = frame->as_push_promise();
        const uint32_t promised_id = pp->promised_stream_id();
        if (promised_id == 0 ||
            (promised_id & 1u) != 0 ||
            promised_id <= conn().last_peer_stream_id() ||
            find_attached_stream(promised_id) != nullptr) {
            enqueue_goaway_action(Http2ErrorCode::kProtocolError);
            return;
        }

        auto promised_stream = create_stream_internal(promised_id);
        if (!promised_stream) {
            enqueue_goaway_action(Http2ErrorCode::kInternalError);
            return;
        }
        conn().set_last_peer_stream_id(promised_id);
        promised_stream->set_state(Http2StreamState::ReservedRemote);
        receive_promise_fragment(promised_stream, stream_id, pp->header_block(),
                                 pp->is_end_headers(), std::move(frame));
    }

    void receive_promise_fragment(const Http2Stream::ptr& promised, uint32_t parent_id,
                                  std::string_view fragment, bool last, Http2Frame::uptr frame) {
        if (!append_bounded_header_fragment(promised, fragment)) {
            m_continuation_promised_id = 0;
            return;
        }
        if (!last) {
            m_continuation_promised_id = promised->stream_id();
            conn().set_expecting_continuation(true, parent_id);
            push_stream_frame_if_needed(promised, std::move(frame));
            return;
        }

        m_continuation_promised_id = 0;
        if (!decode_buffered_headers(promised)) {
            return;
        }
        promised->consume_decoded_headers_as_request();
        promised->mark_request_completed();
        push_stream_frame_if_needed(promised, std::move(frame));
        if (m_active_conn_mode) {
            mark_stream_active(promised, Http2StreamEvent::RequestComplete);
        } else {
            queue_stream_handler(promised);
        }
    }

    void dispatch_stream_frame(Http2Frame::uptr frame) {
        const uint32_t stream_id = frame->stream_id();

        if (stream_id == 0) {
            enqueue_goaway_action(Http2ErrorCode::kProtocolError);
            return;
        }

        if (frame->is_headers()) {
            handle_headers_frame(std::move(frame), stream_id);
            return;
        }

        if (frame->is_continuation()) {
            handle_continuation_frame(std::move(frame), stream_id);
            return;
        }

        if (frame->is_data()) {
            handle_data_frame(std::move(frame), stream_id);
            return;
        }

        if (frame->is_priority()) {
            handle_priority_frame(std::move(frame), stream_id);
            return;
        }

        if (frame->is_rst_stream()) {
            handle_rst_stream_frame(std::move(frame), stream_id);
            return;
        }

        if (frame->is_window_update()) {
            handle_window_update_frame(std::move(frame), stream_id);
            return;
        }

        if (frame->is_push_promise()) {
            handle_push_promise_frame(std::move(frame), stream_id);
            return;
        }

    }

    /**
     * @brief 处理 dispatch_stream_frame 中标记的待处理动作（通过 channel 发送）
     * @return 无返回值
     */
    void process_pending_actions() {
        while (!m_pending_actions.empty()) {
            auto action = m_pending_actions.front();
            m_pending_actions.pop_front();

            switch (action.type) {
                case PendingAction::Type::SendGoaway: {
                    if (!m_fatal_goaway_waiter) {
                        m_fatal_goaway_waiter = std::make_shared<Http2OutgoingFrame::Waiter>();
                    }
                    enqueue_goaway(action.error_code, "", m_fatal_goaway_waiter);
                    break;
                }
                case PendingAction::Type::SendRstStream: {
                    auto stream = conn().get_stream(action.stream_id);
                    if (stream) {
                        stream->on_rst_stream_sent();
                        mark_stream_active(stream, Http2StreamEvent::Reset);
                        stream->close_frame_queue();
                        retire_stream_now(action.stream_id);
                    }
                    enqueue_outgoing_item(
                        Http2OutgoingFrame::rst_stream(action.stream_id, action.error_code));
                    break;
                }
                case PendingAction::Type::SendWindowUpdate: {
                    enqueue_outgoing_item(
                        Http2OutgoingFrame::window_update(action.stream_id, action.increment));
                    break;
                }
            }
        }
    }

    void flush_static_response_batch() {
        if (m_static_response_batch.empty()) {
            return;
        }
        enqueue_outgoing_batch(std::move(m_static_response_batch));
        m_static_response_batch.clear();
    }

    /**
     * @brief 入队 GOAWAY 帧
     * @param error 错误信息
     * @param debug 调试数据
     * @param waiter 等待节点
     * @param last_stream_id 最后处理的流标识符
     * @return 无返回值
     */
    void enqueue_goaway(Http2ErrorCode error,
                       const std::string& debug = "",
                       const Http2OutgoingFrame::WaiterPtr& waiter = nullptr,
                       std::optional<uint32_t> last_stream_id = std::nullopt) {
        Http2GoAwayFrame frame;
        uint32_t last = last_stream_id.value_or(conn().last_peer_stream_id());
        frame.set_last_stream_id(last);
        frame.set_error_code(error);
        if (!debug.empty()) {
            frame.set_debug_data(debug);
        }
        conn().mark_goaway_sent(last, error, debug);
        enqueue_send_frame(std::move(frame), waiter);
    }

    /**
     * @brief 将新流加入待 spawn 队列
     * @param stream 流对象
     * @return 无返回值
     */
    void queue_stream_handler(Http2Stream::ptr stream) {
        m_pending_spawns.push(stream);
    }

    void mark_stream_active(const Http2Stream::ptr& stream, Http2StreamEvent events) {
        if (!m_active_conn_mode || !stream || stream->m_internal_static) {
            return;
        }
        m_active_batch.mark(stream, events);
    }

    bool should_defer_headers_only_active_delivery(const Http2Stream::ptr& stream,
                                              bool end_stream) const {
        if (!stream || !m_active_conn_mode || conn().is_client() || end_stream) {
            return false;
        }

        const auto expected = stream->expected_request_content_length();
        return expected.has_value() && *expected > 0;
    }

    void close_active_stream_queue() {
        if (!m_active_conn_mode || m_active_stream_queue_closed) {
            return;
        }
        m_active_stream_queue_closed = true;
        m_active_stream_mailbox.close();
    }

    void push_stream_frame_if_needed(const Http2Stream::ptr& stream, Http2Frame::uptr frame) {
        if (!stream || stream->is_frame_queue_closed() ||
            m_active_conn_mode || !stream->is_frame_queue_enabled()) {
            return;
        }
        stream->push_frame(std::move(frame));
    }

    void flush_active_streams() {
        if (!m_active_conn_mode || m_active_batch.empty()) {
            return;
        }

        m_active_stream_mailbox.send_from(m_active_batch);
    }

    void try_retire_client_stream(const Http2Stream::ptr& stream) {
        if (!stream || !conn().is_client()) {
            return;
        }
        if (stream->state() != Http2StreamState::Closed) {
            return;
        }
        retire_stream_now(stream->stream_id());
    }

    Http2Stream::ptr create_stream_internal(uint32_t stream_id) {
        drain_retired_streams();
        Http2Stream::ptr stream;
        if (m_active_conn_mode && !conn().is_client()) {
            stream = conn().create_stream(stream_id, m_stream_pool.acquire(stream_id));
        } else {
            stream = conn().create_stream(stream_id);
        }
        attach_stream_io(stream);
        remember_hot_stream(stream);
        return stream;
    }

    void attach_stream_io(const Http2Stream::ptr& stream) {
        if (!stream) return;
        auto* encoder = &conn().encoder();
        auto* decoder = &conn().decoder();
        if (stream->m_io_attached &&
            stream->m_send_channel == m_send_channel.raw() &&
            stream->m_encoder == encoder &&
            stream->m_decoder == decoder) {
            return;
        }
        std::function<void()> on_enqueue;
        if constexpr (is_ssl_socket_v<SocketType>) {
            auto gate = m_ssl_wake_gate;
            on_enqueue = [gate = std::move(gate)]() {
                if (gate) {
                    gate->trigger();
                }
            };
        }
        stream->attach_io(m_send_channel.shared(),
                         encoder,
                         decoder,
                         &conn().m_conn_send_window,
                         conn().peer_settings().max_frame_size,
                         conn().peer_settings().max_header_list_size,
                         std::move(on_enqueue),
                         m_io_owner);
        if ((m_active_conn_mode && !conn().is_client()) ||
            conn().is_client() ||
            stream->m_internal_static) {
            stream->set_retire_callback([this](uint32_t stream_id) {
                enqueue_retire_stream(stream_id);
            });
        } else {
            stream->set_retire_callback(nullptr);
        }
    }

    void remember_hot_stream(const Http2Stream::ptr& stream) {
        if (!stream || !m_active_conn_mode || conn().is_client()) {
            return;
        }
        m_hot_stream = stream;
    }

    size_t count_open_local_streams() {
        const uint32_t local_parity = conn().is_client() ? 1u : 0u;
        size_t open_local = 0;
        conn().for_each_stream([&](uint32_t id, const Http2Stream::ptr& s) {
            if (!s || (id & 1u) != local_parity) {
                return;
            }
            const auto st = s->state();
            if (st == Http2StreamState::Idle ||
                st == Http2StreamState::Open ||
                st == Http2StreamState::HalfClosedLocal ||
                st == Http2StreamState::HalfClosedRemote) {
                ++open_local;
            }
        });
        return open_local;
    }

    void clear_hot_stream(uint32_t stream_id) {
        if (m_hot_stream && m_hot_stream->stream_id() == stream_id) {
            m_hot_stream.reset();
        }
    }

    Http2ConnImpl<SocketType>* m_conn_ptr;
    galay::kernel::Scheduler* m_io_owner;
    bool m_started = false;
    bool m_running;
    bool m_shutting_down = false;
    bool m_shutdown_close_done = false;
    std::optional<galay::kernel::IOError> m_shutdown_close_error;
    std::vector<std::shared_ptr<galay::kernel::AsyncWaiter<void>>> m_extra_shutdown_waiters;
    galay::kernel::AsyncWaiter<void> m_stop_waiter;
    galay::kernel::AsyncWaiter<void> m_shutdown_waiter;
    galay::kernel::AsyncWaiter<void> m_writer_done;
    galay::kernel::AsyncWaiter<void> m_monitor_done;
    galay::kernel::AsyncWaiter<void> m_monitor_wake;
    uint32_t m_next_local_stream_id = 0;
    std::atomic<int> m_active_handlers{0};
    std::atomic<bool> m_draining_handlers{false};
    galay::kernel::AsyncWaiter<void> m_handler_waiter;
    bool m_active_conn_handler_scheduled = false;
    galay::kernel::AsyncWaiter<void> m_active_conn_handler_done;
    Http2Stream::ptr m_hot_stream;
    Http2Stream::ptr m_initial_upgrade_stream;
    bool m_reject_new_streams = false;
    bool m_fatal_connection_error = false;
    Http2OutgoingFrame::WaiterPtr m_fatal_goaway_waiter;
    // CONTINUATION stays on the parent stream. Only the decoded request belongs to this ID.
    uint32_t m_continuation_promised_id = 0;
    uint32_t m_discard_continuation_stream_id = 0;
    Http2ErrorCode m_discard_continuation_rst_code = Http2ErrorCode::kNoError;
    std::string m_discard_header_block;
    std::chrono::steady_clock::time_point m_last_frame_recv_at{};
    std::chrono::steady_clock::time_point m_last_ping_sent_at{};
    std::array<uint8_t, 8> m_last_ping_payload{};
    bool m_waiting_ping_ack = false;
    bool m_active_conn_mode = false;
    bool m_active_stream_queue_closed = false;
    Http2ActiveStreamBatch m_active_batch;
    Http2ActiveStreamMailbox m_active_stream_mailbox;
    Http2StreamPool m_stream_pool;

    // 流可共享发送端。读侧可关闭通道，收尾由唯一发送消费者处理。
    detail::SharedSendChannel m_send_channel;
    std::shared_ptr<detail::SslLoopWakeGate> m_ssl_wake_gate;
    std::vector<Http2OutgoingFrame> m_static_response_batch;

    // 待处理动作队列
    std::deque<PendingAction> m_pending_actions;

    // 待 spawn 的流队列（按优先级排序）
    std::priority_queue<Http2Stream::ptr, std::vector<Http2Stream::ptr>, StreamPriorityCompare> m_pending_spawns;
    galay::mpsc::UnboundedChannel<uint32_t> m_retire_stream_channel;
};

// 类型别名
using Http2StreamManager = Http2StreamManagerImpl<galay::async::AsyncTcpSocket>;

} // namespace galay::http2

#endif // GALAY_HTTP2_STREAM_MANAGER_H
