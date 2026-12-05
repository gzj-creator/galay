/**
 * @file async_stream.h
 * @brief DPDK 用户态 TCP 与 galay-kernel 协程 `AsyncByteStream` 零虚函数桥接
 * @author galay-dpdk
 * @version 1.1.0
 *
 * @details 提供 `DpdkStreamHub`（满足 `TcpApplication` 概念）与 `DpdkAsyncByteStream`
 *          （满足 `galay::async::AsyncByteStream` 概念），使用通道内嵌 `DeferredWaker`、
 *          五态无锁原子状态机与 `moodycamel::ConcurrentQueue` 在 DPDK 轮询线程与
 *          `galay-kernel` 协程调度器之间零悬垂、零阻塞传递字节流、背压事件和关闭命令。
 */

#ifndef GALAY_DPDK_TCP_ASYNC_STREAM_H
#define GALAY_DPDK_TCP_ASYNC_STREAM_H

#include "endpoint.h"
#include "../../galay-kernel/async/async_byte_stream.h"
#include "../../galay-kernel/common/error.h"
#include "../../galay-kernel/core/timeout.hpp"
#include <galay/thirdparty/concurrentqueue/moodycamel/concurrentqueue.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#include <rte_pause.h>

namespace galay::dpdk::tcp
{

namespace detail
{

inline galay::kernel::IOError map_tcp_error(galay::tcp::TcpErrorCode code) noexcept
{
    switch (code) {
    case galay::tcp::TcpErrorCode::kNone:
        return galay::kernel::IOError(galay::kernel::kNotReady, 0);
    case galay::tcp::TcpErrorCode::kReset:
    case galay::tcp::TcpErrorCode::kNoConnection:
        return galay::kernel::IOError(galay::kernel::kDisconnectError, ECONNRESET);
    case galay::tcp::TcpErrorCode::kTimedOut:
        return galay::kernel::IOError(galay::kernel::kTimeout, ETIMEDOUT);
    case galay::tcp::TcpErrorCode::kInvalidState:
        return galay::kernel::IOError(galay::kernel::kClosed, EPIPE);
    default:
        return galay::kernel::IOError(galay::kernel::kSendFailed, EIO);
    }
}

} // namespace detail

class DpdkStreamHub;
class DpdkAsyncByteStream;

/// @brief `DpdkStreamHub` 队列线程侧的唤醒、资源回收与异常计数。
struct DpdkStreamHubStats
{
    uint64_t immediate_wakes = 0;
    uint64_t deferred_wakes = 0;
    uint64_t connections_reset = 0;
    uint64_t consume_errors = 0;
    uint64_t reset_errors = 0;
    uint64_t unread_bytes_discarded = 0;
    uint64_t rx_enqueue_failures = 0;
    uint64_t accept_enqueue_failures = 0;
    uint64_t abandoned_reaped = 0;
};

/**
 * @brief DPDK 轮询线程与协程调度器之间的无锁 TCP 流桥接中心
 * @details 作为 `TcpEndpoint<DpdkStreamHub>` 的 `TcpApplication` 驱动连接事件，
 *          每轮轮询调用 `drive_commands(stack)` 即可把协程提交的写/关闭/窗口消费指令
 *          无锁交付给单线程 `TcpStack`。所有等待器均内嵌于 `Channel` / `DpdkStreamHub`，
 *          绝不向 DPDK 线程暴露协程栈或协程帧裸指针。
 */
class DpdkStreamHub
{
public:
    enum class WaitState : uint8_t
    {
        kIdle = 0,
        kPreparing = 1,
        kPending = 2,
        kProcessing = 3,
        kDone = 4,
    };

    struct Channel
    {
        explicit Channel(galay::tcp::ConnectionId conn_id) noexcept
            : id(conn_id)
        {
        }

        galay::tcp::ConnectionId id{};
        moodycamel::ConcurrentQueue<galay::tcp::TcpPayload> rx_queue{};
        std::atomic_flag rx_head_busy = ATOMIC_FLAG_INIT;
        std::optional<galay::tcp::TcpPayload> rx_current{};
        std::atomic<size_t> pending_consume{0};

        std::atomic<WaitState> read_state{WaitState::kIdle};
        galay::kernel::detail::DeferredWaker read_waker{};

        std::atomic<WaitState> write_state{WaitState::kIdle};
        const char* write_data = nullptr;
        size_t write_length = 0;
        size_t write_written = 0;
        std::optional<galay::kernel::IOError> write_error{};
        galay::kernel::detail::DeferredWaker write_waker{};

        std::atomic<WaitState> close_state{WaitState::kIdle};
        std::optional<galay::kernel::IOError> close_error{};
        galay::kernel::detail::DeferredWaker close_waker{};

        std::atomic<bool> peer_closed{false};
        std::atomic<bool> closed{false};
        std::atomic<bool> owner_abandoned{false};
        std::atomic<uint8_t> error_code{static_cast<uint8_t>(galay::tcp::TcpErrorCode::kNone)};

        std::optional<galay::tcp::TcpPayload> take_rx_current() noexcept
        {
            while (rx_head_busy.test_and_set(std::memory_order_acquire)) {
                rte_pause();
            }
            auto out = std::move(rx_current);
            rx_current.reset();
            rx_head_busy.clear(std::memory_order_release);
            return out;
        }

        size_t put_rx_current_if_open(galay::tcp::TcpPayload&& leftover) noexcept
        {
            while (rx_head_busy.test_and_set(std::memory_order_acquire)) {
                rte_pause();
            }
            if (closed.load(std::memory_order_acquire)) {
                const size_t dropped = leftover.size();
                rx_head_busy.clear(std::memory_order_release);
                leftover = galay::tcp::TcpPayload{};
                return dropped;
            }
            rx_current.emplace(std::move(leftover));
            rx_head_busy.clear(std::memory_order_release);
            return 0;
        }

        bool has_unread_rx() noexcept
        {
            while (rx_head_busy.test_and_set(std::memory_order_acquire)) {
                rte_pause();
            }
            const bool has_cur = rx_current.has_value() && !rx_current->empty();
            rx_head_busy.clear(std::memory_order_release);
            return has_cur || rx_queue.size_approx() > 0;
        }

        galay::kernel::IOError closed_write_error() const noexcept
        {
            const auto err = static_cast<galay::tcp::TcpErrorCode>(
                error_code.load(std::memory_order_acquire));
            if (err != galay::tcp::TcpErrorCode::kNone) {
                return detail::map_tcp_error(err);
            }
            return galay::kernel::IOError(galay::kernel::kDisconnectError, EPIPE);
        }
    };

    enum class CommandType : uint8_t
    {
        kWrite,
        kConsume,
        kClose,
        kReset,
    };

    struct Command
    {
        CommandType type = CommandType::kWrite;
        galay::tcp::ConnectionId id{};
        size_t length = 0;
    };

    explicit DpdkStreamHub(size_t slot_capacity)
        : m_slots(slot_capacity)
    {
    }

    DpdkStreamHub(const DpdkStreamHub&) = delete;
    DpdkStreamHub& operator=(const DpdkStreamHub&) = delete;

    [[nodiscard]] const DpdkStreamHubStats& stats() const noexcept
    {
        return m_stats;
    }

    /// @brief 满足 `TcpApplication` 概念：在 DPDK 队列线程接收 `TcpStack` 事件并唤醒等待协程。
    void on_tcp_event(galay::tcp::TcpStack& stack, galay::tcp::TcpEvent event)
    {
        const uint32_t slot = event.connection.slot;
        if (slot >= m_slots.size()) {
            return;
        }
        switch (event.type) {
        case galay::tcp::TcpEventType::kConnected: {
            std::shared_ptr<Channel> channel(new (std::nothrow) Channel(event.connection));
            if (!channel) {
                ++m_stats.accept_enqueue_failures;
                reset_if_active(stack, event.connection);
                return;
            }
            m_slots[slot] = channel;
            if (!m_accepted.enqueue(std::move(channel))) {
                ++m_stats.accept_enqueue_failures;
                m_slots[slot].reset();
                reset_if_active(stack, event.connection);
                return;
            }
            std::atomic_thread_fence(std::memory_order_seq_cst);
            wake_accepter();
            break;
        }
        case galay::tcp::TcpEventType::kData: {
            auto& channel = m_slots[slot];
            if (!channel || channel->id != event.connection) {
                const size_t len = event.data.size();
                event.data = galay::tcp::TcpPayload{};
                m_stats.unread_bytes_discarded += len;
                consume_if_active(stack, event.connection, len);
                reset_if_active(stack, event.connection);
                return;
            }
            if (channel->closed.load(std::memory_order_acquire) ||
                channel->owner_abandoned.load(std::memory_order_acquire)) {
                const size_t len = event.data.size();
                event.data = galay::tcp::TcpPayload{};
                m_stats.unread_bytes_discarded += len;
                purge_channel_rx(stack, *channel);
                consume_if_active(stack, event.connection, len);
                reset_if_active(stack, event.connection);
                m_slots[slot].reset();
                return;
            }
            if (!event.data.empty()) {
                if (!channel->rx_queue.enqueue(std::move(event.data))) {
                    ++m_stats.rx_enqueue_failures;
                    event.data = galay::tcp::TcpPayload{};
                    complete_closed_channel(*channel, galay::tcp::TcpErrorCode::kReset);
                    m_slots[slot].reset();
                    reset_if_active(stack, event.connection);
                    return;
                }
                std::atomic_thread_fence(std::memory_order_seq_cst);
                wake_reader(*channel);
            }
            break;
        }
        case galay::tcp::TcpEventType::kWritable: {
            auto& channel = m_slots[slot];
            if (channel && channel->id == event.connection) {
                if (channel->owner_abandoned.load(std::memory_order_acquire)) {
                    ++m_stats.abandoned_reaped;
                    abort_channel_as_reset(stack, slot);
                    return;
                }
                flush_pending_consume(stack, *channel);
                flush_channel_write(stack, *channel);
            }
            break;
        }
        case galay::tcp::TcpEventType::kPeerClosed: {
            auto& channel = m_slots[slot];
            if (channel && channel->id == event.connection) {
                if (channel->owner_abandoned.load(std::memory_order_acquire)) {
                    ++m_stats.abandoned_reaped;
                    abort_channel_as_reset(stack, slot);
                    return;
                }
                channel->peer_closed.store(true, std::memory_order_release);
                std::atomic_thread_fence(std::memory_order_seq_cst);
                wake_reader(*channel);
            }
            break;
        }
        case galay::tcp::TcpEventType::kClosed: {
            auto& channel = m_slots[slot];
            if (channel && channel->id == event.connection) {
                complete_closed_channel(*channel, galay::tcp::TcpErrorCode::kNone);
                m_slots[slot].reset();
            }
            break;
        }
        case galay::tcp::TcpEventType::kError: {
            auto& channel = m_slots[slot];
            if (channel && channel->id == event.connection) {
                complete_closed_channel(*channel, event.error);
                m_slots[slot].reset();
            }
            break;
        }
        }
    }

    /// @brief 在 DPDK 轮询线程每轮调用，执行协程提交的发送、窗口消费、关闭命令及失联通道回收。
    void drive_commands(galay::tcp::TcpStack& stack)
    {
        Command cmd;
        while (m_commands.try_dequeue(cmd)) {
            if (cmd.id.slot >= m_slots.size()) {
                continue;
            }
            auto& channel = m_slots[cmd.id.slot];
            if (!channel || channel->id != cmd.id) {
                continue;
            }
            switch (cmd.type) {
            case CommandType::kWrite:
                flush_pending_consume(stack, *channel);
                flush_channel_write(stack, *channel);
                break;
            case CommandType::kConsume:
                flush_pending_consume(stack, *channel);
                break;
            case CommandType::kClose: {
                auto pinned = channel;
                pinned->closed.store(true, std::memory_order_release);
                std::atomic_thread_fence(std::memory_order_seq_cst);
                const size_t discarded_rx = drain_and_consume_rx(stack, *pinned);
                std::optional<galay::kernel::IOError> close_err;
                if (discarded_rx > 0) {
                    reset_if_active(stack, cmd.id);
                    m_slots[cmd.id.slot].reset();
                } else {
                    const auto shutdown_res = stack.shutdown_write(cmd.id);
                    if (!shutdown_res &&
                        shutdown_res.error() != galay::tcp::TcpErrorCode::kInvalidState &&
                        shutdown_res.error() != galay::tcp::TcpErrorCode::kNoConnection) {
                        close_err = detail::map_tcp_error(shutdown_res.error());
                    }
                }
                wake_reader(*pinned);
                fail_pending_write(*pinned, pinned->closed_write_error());
                complete_pending_close(*pinned, close_err);
                break;
            }
            case CommandType::kReset: {
                abort_channel_as_reset(stack, cmd.id.slot);
                break;
            }
            }
        }

        if (m_has_deferred_consume.load(std::memory_order_acquire) &&
            m_has_deferred_consume.exchange(false, std::memory_order_acq_rel)) {
            for (const auto& channel : m_slots) {
                if (channel) {
                    flush_pending_consume(stack, *channel);
                }
            }
        }

        if (m_has_abandoned.load(std::memory_order_acquire) &&
            m_has_abandoned.exchange(false, std::memory_order_acq_rel)) {
            for (uint32_t slot = 0; slot < m_slots.size(); ++slot) {
                if (m_slots[slot] && m_slots[slot]->owner_abandoned.load(std::memory_order_acquire)) {
                    ++m_stats.abandoned_reaped;
                    abort_channel_as_reset(stack, slot);
                }
            }
        }
    }

    /// @brief 非阻塞取出一条已建立连接的流（供客户端主动 connect 或服务端 accept 使用）。
    [[nodiscard]] std::optional<DpdkAsyncByteStream> try_take_stream();

    /// @brief 协程等待下一条就绪的 DPDK TCP 流（客户端 connect 完成或服务端 accept 完成）。
    class AcceptAwaitable;
    [[nodiscard]] AcceptAwaitable accept_stream() noexcept;

    [[nodiscard]] bool submit_command(Command cmd) noexcept
    {
        return m_commands.enqueue(cmd);
    }

    void notify_abandoned() noexcept
    {
        m_has_abandoned.store(true, std::memory_order_release);
    }

    void notify_deferred_consume() noexcept
    {
        m_has_deferred_consume.store(true, std::memory_order_release);
    }

private:
    friend class AcceptAwaitable;

    void notify_waker(galay::kernel::detail::DeferredWaker& waker) noexcept
    {
        if (waker.request_wake()) {
            ++m_stats.immediate_wakes;
        } else {
            ++m_stats.deferred_wakes;
        }
    }

    void wake_reader(Channel& channel) noexcept
    {
        auto expected = WaitState::kPending;
        if (channel.read_state.compare_exchange_strong(
                expected, WaitState::kProcessing,
                std::memory_order_acquire, std::memory_order_relaxed)) {
            notify_waker(channel.read_waker);
            channel.read_state.store(WaitState::kDone, std::memory_order_release);
        }
    }

    void wake_accepter() noexcept
    {
        auto expected = WaitState::kPending;
        if (m_accept_state.compare_exchange_strong(
                expected, WaitState::kProcessing,
                std::memory_order_acquire, std::memory_order_relaxed)) {
            notify_waker(m_accept_waker);
            m_accept_state.store(WaitState::kDone, std::memory_order_release);
        }
    }

    void consume_if_active(galay::tcp::TcpStack& stack,
                           galay::tcp::ConnectionId id,
                           size_t bytes) noexcept
    {
        if (bytes == 0) {
            return;
        }
        const auto res = stack.consume(id, bytes);
        if (!res && res.error() != galay::tcp::TcpErrorCode::kNoConnection) {
            ++m_stats.consume_errors;
        }
    }

    void reset_if_active(galay::tcp::TcpStack& stack,
                         galay::tcp::ConnectionId id) noexcept
    {
        const auto res = stack.reset(id);
        if (res) {
            ++m_stats.connections_reset;
        } else if (res.error() != galay::tcp::TcpErrorCode::kNoConnection &&
                   res.error() != galay::tcp::TcpErrorCode::kInvalidState) {
            ++m_stats.reset_errors;
        }
    }

    void flush_pending_consume(galay::tcp::TcpStack& stack, Channel& channel) noexcept
    {
        const size_t bytes = channel.pending_consume.exchange(0, std::memory_order_acq_rel);
        consume_if_active(stack, channel.id, bytes);
    }

    size_t drain_and_consume_rx(galay::tcp::TcpStack& stack, Channel& channel) noexcept
    {
        const size_t already_read = channel.pending_consume.exchange(0, std::memory_order_acq_rel);
        size_t unread_drained = 0;
        if (auto cur = channel.take_rx_current(); cur.has_value()) {
            unread_drained += cur->size();
        }
        galay::tcp::TcpPayload queued;
        while (channel.rx_queue.try_dequeue(queued)) {
            unread_drained += queued.size();
            queued = galay::tcp::TcpPayload{};
        }
        m_stats.unread_bytes_discarded += unread_drained;
        consume_if_active(stack, channel.id, already_read + unread_drained);
        return unread_drained;
    }

    void purge_channel_rx(galay::tcp::TcpStack& stack, Channel& channel) noexcept
    {
        const size_t already_read = channel.pending_consume.exchange(0, std::memory_order_acq_rel);
        size_t unread_drained = 0;
        if (auto cur = channel.take_rx_current(); cur.has_value()) {
            unread_drained += cur->size();
        }
        galay::tcp::TcpPayload queued;
        while (channel.rx_queue.try_dequeue(queued)) {
            unread_drained += queued.size();
            queued = galay::tcp::TcpPayload{};
        }
        m_stats.unread_bytes_discarded += unread_drained;
        consume_if_active(stack, channel.id, already_read + unread_drained);
    }

    void release_closed_channel_rx(Channel& channel) noexcept
    {
        channel.pending_consume.store(0, std::memory_order_release);
        size_t unread_drained = 0;
        if (auto cur = channel.take_rx_current(); cur.has_value()) {
            unread_drained += cur->size();
        }
        galay::tcp::TcpPayload queued;
        while (channel.rx_queue.try_dequeue(queued)) {
            unread_drained += queued.size();
            queued = galay::tcp::TcpPayload{};
        }
        m_stats.unread_bytes_discarded += unread_drained;
    }

    void fail_pending_write(Channel& channel, galay::kernel::IOError err) noexcept
    {
        auto expected = WaitState::kPending;
        if (channel.write_state.compare_exchange_strong(
                expected, WaitState::kProcessing,
                std::memory_order_acquire, std::memory_order_relaxed)) {
            channel.write_error = err;
            notify_waker(channel.write_waker);
            channel.write_state.store(WaitState::kDone, std::memory_order_release);
        }
    }

    void complete_pending_close(Channel& channel,
                                std::optional<galay::kernel::IOError> err) noexcept
    {
        auto expected = WaitState::kPending;
        if (channel.close_state.compare_exchange_strong(
                expected, WaitState::kProcessing,
                std::memory_order_acquire, std::memory_order_relaxed)) {
            channel.close_error = err;
            notify_waker(channel.close_waker);
            channel.close_state.store(WaitState::kDone, std::memory_order_release);
        }
    }

    void abort_channel_as_reset(galay::tcp::TcpStack& stack, uint32_t slot) noexcept
    {
        auto pinned = std::move(m_slots[slot]);
        if (!pinned) {
            return;
        }
        pinned->error_code.store(
            static_cast<uint8_t>(galay::tcp::TcpErrorCode::kReset), std::memory_order_release);
        pinned->closed.store(true, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        purge_channel_rx(stack, *pinned);
        reset_if_active(stack, pinned->id);
        wake_reader(*pinned);
        fail_pending_write(*pinned, detail::map_tcp_error(galay::tcp::TcpErrorCode::kReset));
        complete_pending_close(*pinned, std::nullopt);
    }

    void flush_channel_write(galay::tcp::TcpStack& stack, Channel& channel) noexcept
    {
        auto expected = WaitState::kPending;
        if (!channel.write_state.compare_exchange_strong(
                expected, WaitState::kProcessing,
                std::memory_order_acquire, std::memory_order_relaxed)) {
            return;
        }
        if (channel.closed.load(std::memory_order_acquire)) {
            channel.write_error = channel.closed_write_error();
            notify_waker(channel.write_waker);
            channel.write_state.store(WaitState::kDone, std::memory_order_release);
            return;
        }
        const auto bytes = std::span<const std::byte>(
            reinterpret_cast<const std::byte*>(channel.write_data),
            channel.write_length);
        const auto sent = stack.send(channel.id, bytes);
        if (!sent) {
            if (sent.error() == galay::tcp::TcpErrorCode::kWouldBlock) {
                channel.write_state.store(WaitState::kPending, std::memory_order_release);
                return;
            }
            const auto ch_err = static_cast<galay::tcp::TcpErrorCode>(
                channel.error_code.load(std::memory_order_acquire));
            channel.write_error = detail::map_tcp_error(
                ch_err != galay::tcp::TcpErrorCode::kNone ? ch_err : sent.error());
            notify_waker(channel.write_waker);
            channel.write_state.store(WaitState::kDone, std::memory_order_release);
            return;
        }
        if (*sent == 0 && channel.write_length > 0) {
            channel.write_state.store(WaitState::kPending, std::memory_order_release);
            return;
        }
        channel.write_written = *sent;
        notify_waker(channel.write_waker);
        channel.write_state.store(WaitState::kDone, std::memory_order_release);
    }

    void complete_closed_channel(Channel& channel,
                                 galay::tcp::TcpErrorCode err) noexcept
    {
        if (err != galay::tcp::TcpErrorCode::kNone) {
            channel.error_code.store(static_cast<uint8_t>(err), std::memory_order_release);
        }
        channel.closed.store(true, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        release_closed_channel_rx(channel);
        wake_reader(channel);

        const auto write_err = err != galay::tcp::TcpErrorCode::kNone
            ? detail::map_tcp_error(err)
            : channel.closed_write_error();
        fail_pending_write(channel, write_err);
        complete_pending_close(channel, std::nullopt);
    }

    std::vector<std::shared_ptr<Channel>> m_slots;
    moodycamel::ConcurrentQueue<std::shared_ptr<Channel>> m_accepted{};
    moodycamel::ConcurrentQueue<Command> m_commands{};
    std::atomic<WaitState> m_accept_state{WaitState::kIdle};
    galay::kernel::detail::DeferredWaker m_accept_waker{};
    std::atomic<bool> m_has_deferred_consume{false};
    std::atomic<bool> m_has_abandoned{false};
    DpdkStreamHubStats m_stats{};
};

/**
 * @brief 满足 `galay::async::AsyncByteStream` 概念的 DPDK 用户态异步 TCP 流
 */
class DpdkAsyncByteStream
{
public:
    class RecvAwaitable
    {
    public:
        RecvAwaitable(DpdkStreamHub* hub,
                      std::shared_ptr<DpdkStreamHub::Channel> channel,
                      char* buffer,
                      size_t length) noexcept
            : m_hub(hub)
            , m_channel(std::move(channel))
            , m_buffer(buffer)
            , m_length(length)
        {
        }

        RecvAwaitable(const RecvAwaitable&) = delete;
        RecvAwaitable& operator=(const RecvAwaitable&) = delete;
        RecvAwaitable& operator=(RecvAwaitable&&) = delete;

        RecvAwaitable(RecvAwaitable&& other) noexcept
            : m_hub(std::exchange(other.m_hub, nullptr))
            , m_channel(std::move(other.m_channel))
            , m_buffer(std::exchange(other.m_buffer, nullptr))
            , m_length(std::exchange(other.m_length, 0))
            , m_result(std::move(other.m_result))
            , m_owns_slot(std::exchange(other.m_owns_slot, false))
        {
        }

        ~RecvAwaitable()
        {
            if (m_owns_slot) {
                release_slot();
            }
        }

        bool await_ready() noexcept
        {
            return try_complete();
        }

        template <typename Promise>
        bool await_suspend(std::coroutine_handle<Promise> handle) noexcept
        {
            auto expected = DpdkStreamHub::WaitState::kIdle;
            if (!m_channel->read_state.compare_exchange_strong(
                    expected, DpdkStreamHub::WaitState::kPreparing,
                    std::memory_order_acquire, std::memory_order_relaxed)) {
                m_result = std::unexpected(galay::kernel::IOError(galay::kernel::kNotReady, EBUSY));
                return false;
            }
            m_owns_slot = true;
            std::destroy_at(&m_channel->read_waker);
            std::construct_at(&m_channel->read_waker);
            m_channel->read_waker.set_waker(galay::kernel::Waker(handle));
            m_channel->read_state.store(DpdkStreamHub::WaitState::kPending, std::memory_order_release);
            std::atomic_thread_fence(std::memory_order_seq_cst);

            if (try_complete()) {
                auto pending = DpdkStreamHub::WaitState::kPending;
                if (m_channel->read_state.compare_exchange_strong(
                        pending, DpdkStreamHub::WaitState::kPreparing,
                        std::memory_order_acquire, std::memory_order_relaxed)) {
                    m_channel->read_waker.clear_waker();
                    m_channel->read_state.store(DpdkStreamHub::WaitState::kIdle, std::memory_order_release);
                    m_owns_slot = false;
                    return false;
                }
            }
            return m_channel->read_waker.arm();
        }

        std::expected<size_t, galay::kernel::IOError> await_resume() noexcept
        {
            if (m_owns_slot) {
                release_slot();
            }
            if (!m_result.has_value() && !try_complete()) {
                return std::unexpected(galay::kernel::IOError(galay::kernel::kNotReady, EAGAIN));
            }
            return std::move(*m_result);
        }

    private:
        void release_slot() noexcept
        {
            if (!m_owns_slot || !m_channel) {
                m_owns_slot = false;
                return;
            }
            for (;;) {
                auto state = m_channel->read_state.load(std::memory_order_acquire);
                if (state == DpdkStreamHub::WaitState::kProcessing) {
                    rte_pause();
                    continue;
                }
                if (state == DpdkStreamHub::WaitState::kPending) {
                    if (!m_channel->read_state.compare_exchange_weak(
                            state, DpdkStreamHub::WaitState::kPreparing,
                            std::memory_order_acquire, std::memory_order_relaxed)) {
                        continue;
                    }
                }
                break;
            }
            m_channel->read_waker.clear_waker();
            m_channel->read_state.store(DpdkStreamHub::WaitState::kIdle, std::memory_order_release);
            m_owns_slot = false;
        }

        bool try_complete() noexcept
        {
            if (!m_channel || !m_hub) {
                m_result = std::unexpected(galay::kernel::IOError(galay::kernel::kClosed, EBADF));
                return true;
            }
            if (m_length == 0) {
                m_result = size_t{0};
                return true;
            }
            auto current = m_channel->take_rx_current();
            if (!current.has_value()) {
                galay::tcp::TcpPayload next;
                if (m_channel->rx_queue.try_dequeue(next)) {
                    current.emplace(std::move(next));
                }
            }
            if (current.has_value()) {
                size_t total = 0;
                size_t extra_consumed = 0;
                while (total < m_length && current.has_value()) {
                    const auto bytes = current->bytes();
                    const size_t take = std::min(bytes.size(), m_length - total);
                    if (take > 0) {
                        std::memcpy(m_buffer + total, bytes.data(), take);
                        total += take;
                    }
                    if (take < bytes.size()) {
                        auto leftover = current->slice(take);
                        current.reset();
                        extra_consumed += m_channel->put_rx_current_if_open(std::move(leftover));
                        break;
                    }
                    current.reset();
                    if (total < m_length) {
                        galay::tcp::TcpPayload next;
                        if (m_channel->rx_queue.try_dequeue(next)) {
                            current.emplace(std::move(next));
                        }
                    }
                }
                if (current.has_value()) {
                    extra_consumed += m_channel->put_rx_current_if_open(std::move(*current));
                }
                const size_t consume_bytes = total + extra_consumed;
                if (consume_bytes > 0) {
                    m_channel->pending_consume.fetch_add(consume_bytes, std::memory_order_acq_rel);
                    if (!m_hub->submit_command({DpdkStreamHub::CommandType::kConsume, m_channel->id, 0})) {
                        m_hub->notify_deferred_consume();
                    }
                }
                m_result = total;
                return true;
            }

            // Load closed / peer_closed (acquire) BEFORE error_code (acquire) so kReset (ECONNRESET)
            // published before closed=true is never misreported as clean 0 EOF.
            const bool is_closed = m_channel->closed.load(std::memory_order_acquire);
            const bool is_peer_closed = m_channel->peer_closed.load(std::memory_order_acquire);
            const auto err = static_cast<galay::tcp::TcpErrorCode>(
                m_channel->error_code.load(std::memory_order_acquire));
            if (err != galay::tcp::TcpErrorCode::kNone) {
                m_result = std::unexpected(detail::map_tcp_error(err));
                return true;
            }
            if (is_closed || is_peer_closed) {
                m_result = size_t{0};
                return true;
            }
            return false;
        }

        DpdkStreamHub* m_hub;
        std::shared_ptr<DpdkStreamHub::Channel> m_channel;
        char* m_buffer;
        size_t m_length;
        std::optional<std::expected<size_t, galay::kernel::IOError>> m_result;
        bool m_owns_slot = false;
    };

    class SendAwaitable
    {
    public:
        SendAwaitable(DpdkStreamHub* hub,
                      std::shared_ptr<DpdkStreamHub::Channel> channel,
                      const char* buffer,
                      size_t length) noexcept
            : m_hub(hub)
            , m_channel(std::move(channel))
            , m_buffer(buffer)
            , m_length(length)
        {
        }

        SendAwaitable(const SendAwaitable&) = delete;
        SendAwaitable& operator=(const SendAwaitable&) = delete;
        SendAwaitable& operator=(SendAwaitable&&) = delete;

        SendAwaitable(SendAwaitable&& other) noexcept
            : m_hub(std::exchange(other.m_hub, nullptr))
            , m_channel(std::move(other.m_channel))
            , m_buffer(std::exchange(other.m_buffer, nullptr))
            , m_length(std::exchange(other.m_length, 0))
            , m_local_result(std::move(other.m_local_result))
            , m_owns_slot(std::exchange(other.m_owns_slot, false))
        {
        }

        ~SendAwaitable()
        {
            if (m_owns_slot) {
                release_slot();
            }
        }

        bool await_ready() noexcept
        {
            if (!m_channel || !m_hub) {
                m_local_result = std::unexpected(galay::kernel::IOError(galay::kernel::kClosed, EBADF));
                return true;
            }
            if (m_length == 0) {
                m_local_result = size_t{0};
                return true;
            }
            if (m_channel->closed.load(std::memory_order_acquire)) {
                m_local_result = std::unexpected(m_channel->closed_write_error());
                return true;
            }
            return false;
        }

        template <typename Promise>
        bool await_suspend(std::coroutine_handle<Promise> handle) noexcept
        {
            auto expected = DpdkStreamHub::WaitState::kIdle;
            if (!m_channel->write_state.compare_exchange_strong(
                    expected, DpdkStreamHub::WaitState::kPreparing,
                    std::memory_order_acquire, std::memory_order_relaxed)) {
                m_local_result = std::unexpected(galay::kernel::IOError(galay::kernel::kNotReady, EBUSY));
                return false;
            }
            m_owns_slot = true;
            std::destroy_at(&m_channel->write_waker);
            std::construct_at(&m_channel->write_waker);
            m_channel->write_waker.set_waker(galay::kernel::Waker(handle));
            m_channel->write_data = m_buffer;
            m_channel->write_length = m_length;
            m_channel->write_written = 0;
            m_channel->write_error.reset();
            m_channel->write_state.store(DpdkStreamHub::WaitState::kPending, std::memory_order_release);
            std::atomic_thread_fence(std::memory_order_seq_cst);

            if (m_channel->closed.load(std::memory_order_acquire)) {
                if (try_reclaim_pending_slot()) {
                    m_local_result = std::unexpected(m_channel->closed_write_error());
                    return false;
                }
                return m_channel->write_waker.arm();
            }
            if (!m_hub->submit_command({DpdkStreamHub::CommandType::kWrite, m_channel->id, m_length})) {
                if (try_reclaim_pending_slot()) {
                    m_local_result = std::unexpected(
                        galay::kernel::IOError(galay::kernel::kSendFailed, ENOMEM));
                    return false;
                }
            }
            return m_channel->write_waker.arm();
        }

        std::expected<size_t, galay::kernel::IOError> await_resume() noexcept
        {
            if (m_owns_slot) {
                while (m_channel->write_state.load(std::memory_order_acquire) ==
                       DpdkStreamHub::WaitState::kProcessing) {
                    rte_pause();
                }
                const auto state = m_channel->write_state.load(std::memory_order_acquire);
                if (state == DpdkStreamHub::WaitState::kDone) {
                    if (m_channel->write_error.has_value()) {
                        m_local_result = std::unexpected(*m_channel->write_error);
                    } else {
                        m_local_result = m_channel->write_written;
                    }
                    m_channel->write_waker.clear_waker();
                    m_channel->write_data = nullptr;
                    m_channel->write_length = 0;
                    m_channel->write_written = 0;
                    m_channel->write_error.reset();
                    m_channel->write_state.store(DpdkStreamHub::WaitState::kIdle, std::memory_order_release);
                    m_owns_slot = false;
                } else {
                    release_slot();
                    return std::unexpected(galay::kernel::IOError(galay::kernel::kNotReady, EAGAIN));
                }
            }
            if (m_local_result.has_value()) {
                return std::move(*m_local_result);
            }
            return std::unexpected(galay::kernel::IOError(galay::kernel::kNotReady, EAGAIN));
        }

    private:
        bool try_reclaim_pending_slot() noexcept
        {
            for (;;) {
                auto state = m_channel->write_state.load(std::memory_order_acquire);
                if (state == DpdkStreamHub::WaitState::kProcessing) {
                    rte_pause();
                    continue;
                }
                if (state == DpdkStreamHub::WaitState::kPending) {
                    if (!m_channel->write_state.compare_exchange_weak(
                            state, DpdkStreamHub::WaitState::kPreparing,
                            std::memory_order_acquire, std::memory_order_relaxed)) {
                        continue;
                    }
                    m_channel->write_waker.clear_waker();
                    m_channel->write_data = nullptr;
                    m_channel->write_length = 0;
                    m_channel->write_written = 0;
                    m_channel->write_error.reset();
                    m_channel->write_state.store(DpdkStreamHub::WaitState::kIdle, std::memory_order_release);
                    m_owns_slot = false;
                    return true;
                }
                return false;
            }
        }

        void release_slot() noexcept
        {
            if (!m_owns_slot || !m_channel) {
                m_owns_slot = false;
                return;
            }
            for (;;) {
                auto state = m_channel->write_state.load(std::memory_order_acquire);
                if (state == DpdkStreamHub::WaitState::kProcessing) {
                    rte_pause();
                    continue;
                }
                if (state == DpdkStreamHub::WaitState::kPending) {
                    if (!m_channel->write_state.compare_exchange_weak(
                            state, DpdkStreamHub::WaitState::kPreparing,
                            std::memory_order_acquire, std::memory_order_relaxed)) {
                        continue;
                    }
                }
                break;
            }
            m_channel->write_waker.clear_waker();
            m_channel->write_data = nullptr;
            m_channel->write_length = 0;
            m_channel->write_written = 0;
            m_channel->write_error.reset();
            m_channel->write_state.store(DpdkStreamHub::WaitState::kIdle, std::memory_order_release);
            m_owns_slot = false;
        }

        DpdkStreamHub* m_hub;
        std::shared_ptr<DpdkStreamHub::Channel> m_channel;
        const char* m_buffer;
        size_t m_length;
        std::optional<std::expected<size_t, galay::kernel::IOError>> m_local_result;
        bool m_owns_slot = false;
    };

    class CloseAwaitable
    {
    public:
        CloseAwaitable(DpdkStreamHub* hub,
                       std::shared_ptr<DpdkStreamHub::Channel> channel) noexcept
            : m_hub(hub)
            , m_channel(std::move(channel))
        {
        }

        CloseAwaitable(const CloseAwaitable&) = delete;
        CloseAwaitable& operator=(const CloseAwaitable&) = delete;
        CloseAwaitable& operator=(CloseAwaitable&&) = delete;

        CloseAwaitable(CloseAwaitable&& other) noexcept
            : m_hub(std::exchange(other.m_hub, nullptr))
            , m_channel(std::move(other.m_channel))
            , m_local_error(std::move(other.m_local_error))
            , m_owns_slot(std::exchange(other.m_owns_slot, false))
        {
        }

        ~CloseAwaitable()
        {
            if (m_owns_slot) {
                release_slot();
            }
        }

        bool await_ready() noexcept
        {
            return !m_channel || !m_hub || m_channel->closed.load(std::memory_order_acquire);
        }

        template <typename Promise>
        bool await_suspend(std::coroutine_handle<Promise> handle) noexcept
        {
            auto expected = DpdkStreamHub::WaitState::kIdle;
            if (!m_channel->close_state.compare_exchange_strong(
                    expected, DpdkStreamHub::WaitState::kPreparing,
                    std::memory_order_acquire, std::memory_order_relaxed)) {
                return false;
            }
            m_owns_slot = true;
            std::destroy_at(&m_channel->close_waker);
            std::construct_at(&m_channel->close_waker);
            m_channel->close_waker.set_waker(galay::kernel::Waker(handle));
            m_channel->close_error.reset();
            m_channel->close_state.store(DpdkStreamHub::WaitState::kPending, std::memory_order_release);
            std::atomic_thread_fence(std::memory_order_seq_cst);

            if (m_channel->closed.load(std::memory_order_acquire)) {
                if (try_reclaim_pending_slot()) {
                    return false;
                }
                return m_channel->close_waker.arm();
            }
            if (!m_hub->submit_command({DpdkStreamHub::CommandType::kClose, m_channel->id, 0})) {
                if (try_reclaim_pending_slot()) {
                    m_local_error = galay::kernel::IOError(galay::kernel::kSendFailed, ENOMEM);
                    return false;
                }
            }
            return m_channel->close_waker.arm();
        }

        std::expected<void, galay::kernel::IOError> await_resume() noexcept
        {
            if (m_owns_slot) {
                while (m_channel->close_state.load(std::memory_order_acquire) ==
                       DpdkStreamHub::WaitState::kProcessing) {
                    rte_pause();
                }
                if (m_channel->close_state.load(std::memory_order_acquire) ==
                    DpdkStreamHub::WaitState::kDone) {
                    m_local_error = m_channel->close_error;
                }
                release_slot();
            }
            if (m_local_error.has_value()) {
                return std::unexpected(*m_local_error);
            }
            return {};
        }

    private:
        bool try_reclaim_pending_slot() noexcept
        {
            for (;;) {
                auto state = m_channel->close_state.load(std::memory_order_acquire);
                if (state == DpdkStreamHub::WaitState::kProcessing) {
                    rte_pause();
                    continue;
                }
                if (state == DpdkStreamHub::WaitState::kPending) {
                    if (!m_channel->close_state.compare_exchange_weak(
                            state, DpdkStreamHub::WaitState::kPreparing,
                            std::memory_order_acquire, std::memory_order_relaxed)) {
                        continue;
                    }
                    m_channel->close_waker.clear_waker();
                    m_channel->close_error.reset();
                    m_channel->close_state.store(DpdkStreamHub::WaitState::kIdle, std::memory_order_release);
                    m_owns_slot = false;
                    return true;
                }
                return false;
            }
        }

        void release_slot() noexcept
        {
            if (!m_owns_slot || !m_channel) {
                m_owns_slot = false;
                return;
            }
            for (;;) {
                auto state = m_channel->close_state.load(std::memory_order_acquire);
                if (state == DpdkStreamHub::WaitState::kProcessing) {
                    rte_pause();
                    continue;
                }
                if (state == DpdkStreamHub::WaitState::kPending) {
                    if (!m_channel->close_state.compare_exchange_weak(
                            state, DpdkStreamHub::WaitState::kPreparing,
                            std::memory_order_acquire, std::memory_order_relaxed)) {
                        continue;
                    }
                }
                break;
            }
            m_channel->close_waker.clear_waker();
            m_channel->close_error.reset();
            m_channel->close_state.store(DpdkStreamHub::WaitState::kIdle, std::memory_order_release);
            m_owns_slot = false;
        }

        DpdkStreamHub* m_hub;
        std::shared_ptr<DpdkStreamHub::Channel> m_channel;
        std::optional<galay::kernel::IOError> m_local_error;
        bool m_owns_slot = false;
    };

    DpdkAsyncByteStream() noexcept = default;
    DpdkAsyncByteStream(DpdkStreamHub* hub, std::shared_ptr<DpdkStreamHub::Channel> channel) noexcept
        : m_hub(hub)
        , m_channel(std::move(channel))
        , m_owner_closed(m_hub == nullptr || m_channel == nullptr)
    {
    }

    DpdkAsyncByteStream(const DpdkAsyncByteStream&) = delete;
    DpdkAsyncByteStream& operator=(const DpdkAsyncByteStream&) = delete;

    DpdkAsyncByteStream(DpdkAsyncByteStream&& other) noexcept
        : m_hub(std::exchange(other.m_hub, nullptr))
        , m_channel(std::move(other.m_channel))
        , m_owner_closed(std::exchange(other.m_owner_closed, true))
    {
    }

    DpdkAsyncByteStream& operator=(DpdkAsyncByteStream&& other) noexcept
    {
        if (this != &other) {
            close_on_drop();
            m_hub = std::exchange(other.m_hub, nullptr);
            m_channel = std::move(other.m_channel);
            m_owner_closed = std::exchange(other.m_owner_closed, true);
        }
        return *this;
    }

    ~DpdkAsyncByteStream()
    {
        close_on_drop();
    }

    [[nodiscard]] bool is_valid() const noexcept { return m_hub != nullptr && m_channel != nullptr; }
    [[nodiscard]] galay::tcp::ConnectionId connection_id() const noexcept
    {
        return m_channel ? m_channel->id : galay::tcp::ConnectionId{};
    }

    [[nodiscard]] RecvAwaitable recv(char* buffer, size_t length) noexcept
    {
        return RecvAwaitable(m_hub, m_channel, buffer, length);
    }

    [[nodiscard]] SendAwaitable send(const char* buffer, size_t length) noexcept
    {
        return SendAwaitable(m_hub, m_channel, buffer, length);
    }

    [[nodiscard]] CloseAwaitable close() noexcept
    {
        m_owner_closed = true;
        return CloseAwaitable(m_hub, m_channel);
    }

private:
    void close_on_drop() noexcept
    {
        if (m_hub != nullptr && m_channel != nullptr && !m_owner_closed) {
            m_owner_closed = true;
            if (!m_channel->closed.load(std::memory_order_acquire)) {
                const auto cmd_type = m_channel->has_unread_rx()
                    ? DpdkStreamHub::CommandType::kReset
                    : DpdkStreamHub::CommandType::kClose;
                if (!m_hub->submit_command({cmd_type, m_channel->id, 0})) {
                    m_channel->closed.store(true, std::memory_order_release);
                    m_channel->owner_abandoned.store(true, std::memory_order_release);
                    m_hub->notify_abandoned();
                }
            }
        }
    }

    DpdkStreamHub* m_hub = nullptr;
    std::shared_ptr<DpdkStreamHub::Channel> m_channel;
    bool m_owner_closed = true;
};

static_assert(galay::async::AsyncByteStream<DpdkAsyncByteStream>,
              "DpdkAsyncByteStream must satisfy galay::async::AsyncByteStream");

class DpdkStreamHub::AcceptAwaitable
{
public:
    explicit AcceptAwaitable(DpdkStreamHub* hub) noexcept
        : m_hub(hub)
    {
    }

    AcceptAwaitable(const AcceptAwaitable&) = delete;
    AcceptAwaitable& operator=(const AcceptAwaitable&) = delete;
    AcceptAwaitable& operator=(AcceptAwaitable&&) = delete;

    AcceptAwaitable(AcceptAwaitable&& other) noexcept
        : m_hub(std::exchange(other.m_hub, nullptr))
        , m_stream(std::move(other.m_stream))
        , m_error(std::move(other.m_error))
        , m_owns_slot(std::exchange(other.m_owns_slot, false))
    {
    }

    ~AcceptAwaitable()
    {
        if (m_owns_slot) {
            release_slot();
        }
    }

    bool await_ready() noexcept
    {
        if (m_hub == nullptr) {
            m_error = galay::kernel::IOError(galay::kernel::kClosed, EBADF);
            return true;
        }
        return try_take();
    }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) noexcept
    {
        auto expected = WaitState::kIdle;
        if (!m_hub->m_accept_state.compare_exchange_strong(
                expected, WaitState::kPreparing,
                std::memory_order_acquire, std::memory_order_relaxed)) {
            m_error = galay::kernel::IOError(galay::kernel::kNotReady, EBUSY);
            return false;
        }
        m_owns_slot = true;
        std::destroy_at(&m_hub->m_accept_waker);
        std::construct_at(&m_hub->m_accept_waker);
        m_hub->m_accept_waker.set_waker(galay::kernel::Waker(handle));
        m_hub->m_accept_state.store(WaitState::kPending, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_seq_cst);

        if (try_take()) {
            auto pending = WaitState::kPending;
            if (m_hub->m_accept_state.compare_exchange_strong(
                    pending, WaitState::kPreparing,
                    std::memory_order_acquire, std::memory_order_relaxed)) {
                m_hub->m_accept_waker.clear_waker();
                m_hub->m_accept_state.store(WaitState::kIdle, std::memory_order_release);
                m_owns_slot = false;
                return false;
            }
        }
        return m_hub->m_accept_waker.arm();
    }

    std::expected<DpdkAsyncByteStream, galay::kernel::IOError> await_resume() noexcept
    {
        if (m_owns_slot) {
            release_slot();
        }
        if (m_error.has_value()) {
            return std::unexpected(*m_error);
        }
        if (!m_stream.has_value() && !try_take()) {
            return std::unexpected(galay::kernel::IOError(galay::kernel::kNotReady, EAGAIN));
        }
        return std::move(*m_stream);
    }

private:
    void release_slot() noexcept
    {
        if (!m_owns_slot || m_hub == nullptr) {
            m_owns_slot = false;
            return;
        }
        for (;;) {
            auto state = m_hub->m_accept_state.load(std::memory_order_acquire);
            if (state == WaitState::kProcessing) {
                rte_pause();
                continue;
            }
            if (state == WaitState::kPending) {
                if (!m_hub->m_accept_state.compare_exchange_weak(
                        state, WaitState::kPreparing,
                        std::memory_order_acquire, std::memory_order_relaxed)) {
                    continue;
                }
            }
            break;
        }
        m_hub->m_accept_waker.clear_waker();
        m_hub->m_accept_state.store(WaitState::kIdle, std::memory_order_release);
        m_owns_slot = false;
    }

    bool try_take() noexcept
    {
        std::shared_ptr<Channel> ch;
        if (m_hub != nullptr && m_hub->m_accepted.try_dequeue(ch)) {
            m_stream.emplace(m_hub, std::move(ch));
            return true;
        }
        return false;
    }

    DpdkStreamHub* m_hub = nullptr;
    std::optional<DpdkAsyncByteStream> m_stream;
    std::optional<galay::kernel::IOError> m_error;
    bool m_owns_slot = false;
};

inline std::optional<DpdkAsyncByteStream> DpdkStreamHub::try_take_stream()
{
    std::shared_ptr<Channel> ch;
    if (!m_accepted.try_dequeue(ch)) {
        return std::nullopt;
    }
    return DpdkAsyncByteStream(this, std::move(ch));
}

inline DpdkStreamHub::AcceptAwaitable DpdkStreamHub::accept_stream() noexcept
{
    return AcceptAwaitable(this);
}

} // namespace galay::dpdk::tcp

#endif // GALAY_DPDK_TCP_ASYNC_STREAM_H
