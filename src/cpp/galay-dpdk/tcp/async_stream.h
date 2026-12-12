/**
 * @file async_stream.h
 * @brief DPDK 用户态 TCP 与 galay-kernel 协程 `AsyncByteStream` 零虚函数桥接
 * @author galay-dpdk
 * @version 1.1.0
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

inline galay::kernel::IOError map_tcp_error(galay::tcp::TcpErrorCode code) noexcept {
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

struct DpdkStreamHubStats {
    uint64_t immediate_wakes = 0;
    uint64_t deferred_wakes = 0;
    uint64_t connections_reset = 0;
    uint64_t consume_errors = 0;
    uint64_t reset_errors = 0;
    uint64_t unread_bytes_discarded = 0;
    uint64_t rx_enqueue_failures = 0;
    uint64_t accept_enqueue_failures = 0;
    uint64_t abandoned_reaped = 0;
    uint64_t channels_reused = 0;
};

class DpdkStreamHub {
    using IOError = galay::kernel::IOError;

public:
    enum class WaitState : uint8_t {
        kIdle = 0,
        kPreparing = 1,
        kPending = 2,
        kProcessing = 3,
        kDone = 4,
    };

    struct WaitSlot {
        using ResetHook = void (*)(void*) noexcept;

        std::atomic<WaitState> state{WaitState::kIdle};
        galay::kernel::detail::DeferredWaker waker{};

        [[nodiscard]] bool try_begin_prepare(galay::kernel::Waker&& next_waker) noexcept {
            auto expected = WaitState::kIdle;
            if (!state.compare_exchange_strong(
                    expected, WaitState::kPreparing,
                    std::memory_order_acquire, std::memory_order_relaxed)) {
                return false;
            }
            std::destroy_at(&waker);
            std::construct_at(&waker);
            waker.set_waker(std::move(next_waker));
            return true;
        }

        void publish_pending() noexcept {
            state.store(WaitState::kPending, std::memory_order_release);
            std::atomic_thread_fence(std::memory_order_seq_cst);
        }

        [[nodiscard]] bool arm() noexcept { return waker.arm(); }

        [[nodiscard]] WaitState wait_while_processing() const noexcept {
            auto cur = state.load(std::memory_order_acquire);
            while (cur == WaitState::kProcessing) {
                dpdk::detail::cpu_pause();
                cur = state.load(std::memory_order_acquire);
            }
            return cur;
        }

        void clear_and_idle(ResetHook reset = nullptr, void* ctx = nullptr) noexcept {
            waker.clear_waker();
            if (reset != nullptr) {
                reset(ctx);
            }
            state.store(WaitState::kIdle, std::memory_order_release);
        }

        [[nodiscard]] bool try_reclaim_pending(ResetHook reset = nullptr, void* ctx = nullptr) noexcept {
            for (;;) {
                auto cur = wait_while_processing();
                if (cur != WaitState::kPending) {
                    return false;
                }
                if (state.compare_exchange_weak(
                        cur, WaitState::kPreparing,
                        std::memory_order_acquire, std::memory_order_relaxed)) {
                    clear_and_idle(reset, ctx);
                    return true;
                }
            }
        }

        void release_slot(ResetHook reset = nullptr, void* ctx = nullptr) noexcept {
            if (!try_reclaim_pending(reset, ctx)) {
                clear_and_idle(reset, ctx);
            }
        }

        [[nodiscard]] bool try_begin_complete() noexcept {
            auto expected = WaitState::kPending;
            return state.compare_exchange_strong(
                expected, WaitState::kProcessing,
                std::memory_order_acquire, std::memory_order_relaxed);
        }

        void restore_pending() noexcept { state.store(WaitState::kPending, std::memory_order_release); }

        void finish_complete(DpdkStreamHubStats& stats) noexcept {
            auto claimed = waker.take_wake();
            if (claimed.get_scheduler() != nullptr) {
                ++stats.immediate_wakes;
            } else {
                ++stats.deferred_wakes;
            }
            state.store(WaitState::kDone, std::memory_order_release);
            claimed.wake_up();
        }

        void try_wake(DpdkStreamHubStats& stats) noexcept {
            if (try_begin_complete()) {
                finish_complete(stats);
            }
        }
    };

private:
    struct ChannelPool;

public:
    struct alignas(64) Channel {
        struct RxHeadLock {
            std::atomic_flag& flag;
            explicit RxHeadLock(std::atomic_flag& f) noexcept : flag(f) {
                while (flag.test_and_set(std::memory_order_acquire)) {
                    dpdk::detail::cpu_pause();
                }
            }
            ~RxHeadLock() { flag.clear(std::memory_order_release); }
        };

        explicit Channel(galay::tcp::ConnectionId conn_id,
                         std::shared_ptr<ChannelPool> pool = {}) noexcept
            : id(conn_id), owner_pool(std::move(pool)) {}

        galay::tcp::ConnectionId id{};
        std::atomic<uint32_t> intrusive_refs{0};
        std::shared_ptr<ChannelPool> owner_pool{};

        alignas(64) moodycamel::ConcurrentQueue<galay::tcp::TcpPayload> rx_queue{};
        std::atomic_flag rx_head_busy = ATOMIC_FLAG_INIT;
        std::optional<galay::tcp::TcpPayload> rx_current{};
        std::atomic<size_t> pending_consume{0};
        WaitSlot read_slot{};

        alignas(64) WaitSlot write_slot{};
        const char* write_data = nullptr;
        size_t write_length = 0;
        size_t write_written = 0;
        std::optional<IOError> write_error{};

        alignas(64) WaitSlot close_slot{};
        std::optional<IOError> close_error{};
        std::atomic<bool> peer_closed{false};
        std::atomic<bool> closed{false};
        std::atomic<bool> owner_closed{false};
        std::atomic<bool> owner_abandoned{false};
        std::atomic<uint8_t> error_code{static_cast<uint8_t>(galay::tcp::TcpErrorCode::kNone)};

        static void reset_write_context(void* raw) noexcept {
            auto* self = static_cast<Channel*>(raw);
            self->write_data = nullptr;
            self->write_length = 0;
            self->write_written = 0;
            self->write_error.reset();
        }

        static void reset_close_context(void* raw) noexcept {
            static_cast<Channel*>(raw)->close_error.reset();
        }

        void reinit(galay::tcp::ConnectionId conn_id) noexcept {
            id = conn_id;
            rx_current.reset();
            galay::tcp::TcpPayload stale;
            while (rx_queue.try_dequeue(stale)) {
                stale = galay::tcp::TcpPayload{};
            }
            rx_head_busy.clear(std::memory_order_relaxed);
            pending_consume.store(0, std::memory_order_relaxed);
            read_slot.clear_and_idle();
            write_slot.clear_and_idle(&Channel::reset_write_context, this);
            close_slot.clear_and_idle(&Channel::reset_close_context, this);
            peer_closed.store(false, std::memory_order_relaxed);
            closed.store(false, std::memory_order_relaxed);
            owner_closed.store(false, std::memory_order_relaxed);
            owner_abandoned.store(false, std::memory_order_relaxed);
            error_code.store(static_cast<uint8_t>(galay::tcp::TcpErrorCode::kNone), std::memory_order_relaxed);
        }

        std::optional<galay::tcp::TcpPayload> take_next_rx() noexcept {
            RxHeadLock lock(rx_head_busy);
            if (closed.load(std::memory_order_acquire)) {
                return std::nullopt;
            }
            if (rx_current.has_value()) {
                auto out = std::move(rx_current);
                rx_current.reset();
                return out;
            }
            galay::tcp::TcpPayload next;
            return rx_queue.try_dequeue(next) ? std::optional<galay::tcp::TcpPayload>(std::move(next)) : std::nullopt;
        }

        bool try_consume_rx(char* dst, size_t max_len, size_t& out_total, bool& out_notify_consume) noexcept {
            static constexpr size_t kDetachBatch = 16;
            size_t total = 0;
            bool consumed_any = false;
            out_notify_consume = false;

            while (true) {
                std::array<galay::tcp::TcpPayload, kDetachBatch> detached{};
                std::optional<galay::tcp::TcpPayload> deferred_discard{};
                size_t detached_count = 0;
                size_t batch_bytes = 0;
                size_t extra_consumed = 0;
                bool done = false;
                {
                    RxHeadLock lock(rx_head_busy);
                    if (closed.load(std::memory_order_acquire)) {
                        if (!consumed_any) {
                            return false;
                        }
                        break;
                    }
                    std::optional<galay::tcp::TcpPayload> chunk = std::move(rx_current);
                    rx_current.reset();
                    if (!chunk.has_value()) {
                        galay::tcp::TcpPayload first;
                        if (!rx_queue.try_dequeue(first)) {
                            if (!consumed_any) {
                                return false;
                            }
                            break;
                        }
                        chunk.emplace(std::move(first));
                    }
                    consumed_any = true;
                    for (;;) {
                        const size_t chunk_sz = chunk->size();
                        const size_t rem = max_len - (total + batch_bytes);
                        const size_t take = std::min(chunk_sz, rem);
                        if (take < chunk_sz) {
                            auto leftover = chunk->slice(take);
                            if (take > 0) {
                                detached[detached_count++] = chunk->slice(0, take);
                                batch_bytes += take;
                            }
                            chunk.reset();
                            if (!closed.load(std::memory_order_acquire)) {
                                rx_current.emplace(std::move(leftover));
                            } else {
                                extra_consumed += leftover.size();
                                deferred_discard.emplace(std::move(leftover));
                            }
                            done = true;
                            break;
                        }
                        if (take > 0) {
                            detached[detached_count++] = std::move(*chunk);
                            batch_bytes += take;
                        }
                        chunk.reset();
                        if (total + batch_bytes >= max_len || closed.load(std::memory_order_acquire)) {
                            done = true;
                            break;
                        }
                        if (detached_count + 1 >= kDetachBatch) {
                            break;
                        }
                        galay::tcp::TcpPayload next;
                        if (!rx_queue.try_dequeue(next)) {
                            done = true;
                            break;
                        }
                        chunk.emplace(std::move(next));
                    }
                    if (const size_t consume_bytes = batch_bytes + extra_consumed; consume_bytes > 0) {
                        if (pending_consume.fetch_add(consume_bytes, std::memory_order_acq_rel) == 0) {
                            out_notify_consume = true;
                        }
                    }
                }

                // 锁外完成大块载荷拷贝与底层 mbuf 归还，绝不在自旋锁内长时间停留阻塞 DPDK 轮询核。
                size_t copied_in_batch = 0;
                for (size_t i = 0; i < detached_count; ++i) {
                    if (copied_in_batch < batch_bytes) {
                        const auto bytes = detached[i].bytes();
                        const size_t to_copy = std::min(bytes.size(), batch_bytes - copied_in_batch);
                        if (to_copy > 0) {
                            std::memcpy(dst + total + copied_in_batch, bytes.data(), to_copy);
                            copied_in_batch += to_copy;
                        }
                    }
                }
                total += copied_in_batch;
                if (done || total >= max_len) {
                    break;
                }
            }
            out_total = total;
            return true;
        }

        bool has_unread_rx() noexcept {
            RxHeadLock lock(rx_head_busy);
            const bool has_cur = rx_current.has_value() && !rx_current->empty();
            return has_cur || rx_queue.size_approx() > 0;
        }

        IOError closed_write_error() const noexcept {
            const auto err = static_cast<galay::tcp::TcpErrorCode>(error_code.load(std::memory_order_acquire));
            return err != galay::tcp::TcpErrorCode::kNone
                ? detail::map_tcp_error(err)
                : IOError(galay::kernel::kDisconnectError, EPIPE);
        }
    };

    class ChannelPtr {
    public:
        constexpr ChannelPtr() noexcept = default;
        constexpr ChannelPtr(std::nullptr_t) noexcept {}

        static ChannelPtr adopt(Channel* raw) noexcept {
            ChannelPtr out;
            if (raw != nullptr) {
                raw->intrusive_refs.store(1, std::memory_order_relaxed);
                out.m_ptr = raw;
            }
            return out;
        }

        ChannelPtr(const ChannelPtr& other) noexcept : m_ptr(other.m_ptr) {
            if (m_ptr != nullptr) {
                m_ptr->intrusive_refs.fetch_add(1, std::memory_order_relaxed);
            }
        }

        ChannelPtr(ChannelPtr&& other) noexcept : m_ptr(std::exchange(other.m_ptr, nullptr)) {}

        ChannelPtr& operator=(const ChannelPtr& other) noexcept {
            if (m_ptr != other.m_ptr) {
                Channel* next = other.m_ptr;
                if (next != nullptr) {
                    next->intrusive_refs.fetch_add(1, std::memory_order_relaxed);
                }
                reset();
                m_ptr = next;
            }
            return *this;
        }

        ChannelPtr& operator=(ChannelPtr&& other) noexcept {
            if (this != &other) {
                reset();
                m_ptr = std::exchange(other.m_ptr, nullptr);
            }
            return *this;
        }

        ~ChannelPtr() noexcept { reset(); }

        void reset() noexcept {
            if (Channel* old = std::exchange(m_ptr, nullptr)) {
                if (old->intrusive_refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    recycle_channel(old);
                }
            }
        }

        [[nodiscard]] Channel* get() const noexcept { return m_ptr; }
        [[nodiscard]] Channel& operator*() const noexcept { return *m_ptr; }
        [[nodiscard]] Channel* operator->() const noexcept { return m_ptr; }
        [[nodiscard]] explicit operator bool() const noexcept { return m_ptr != nullptr; }

        friend bool operator==(const ChannelPtr& a, std::nullptr_t) noexcept { return a.m_ptr == nullptr; }
        friend bool operator!=(const ChannelPtr& a, std::nullptr_t) noexcept { return a.m_ptr != nullptr; }

    private:
        Channel* m_ptr = nullptr;
    };

    enum class CommandType : uint8_t { kWrite, kConsume, kClose, kReset };

    struct Command {
        CommandType type = CommandType::kWrite;
        galay::tcp::ConnectionId id{};
        size_t length = 0;
    };

    explicit DpdkStreamHub(size_t slot_capacity)
        : m_slots(slot_capacity),
          m_channel_pool(std::make_shared<ChannelPool>(slot_capacity)) {}
    DpdkStreamHub(const DpdkStreamHub&) = delete;
    DpdkStreamHub& operator=(const DpdkStreamHub&) = delete;

    [[nodiscard]] const DpdkStreamHubStats& stats() const noexcept { return m_stats; }

    void on_tcp_event(galay::tcp::TcpStack& stack, galay::tcp::TcpEvent event) {
        const uint32_t slot = event.connection.slot;
        if (slot >= m_slots.size()) {
            return;
        }
        switch (event.type) {
        case galay::tcp::TcpEventType::kConnected: {
            auto channel = acquire_channel(event.connection);
            if (!channel || !m_accepted.enqueue(channel)) {
                ++m_stats.accept_enqueue_failures;
                reset_if_active(stack, event.connection);
                return;
            }
            m_slots[slot] = std::move(channel);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            m_accept_slot.try_wake(m_stats);
            break;
        }
        case galay::tcp::TcpEventType::kData: {
            auto& channel = m_slots[slot];
            const bool invalid = !channel || channel->id != event.connection;
            const bool is_closed = !invalid && channel->closed.load(std::memory_order_acquire);
            const bool is_abandoned = !invalid && channel->owner_abandoned.load(std::memory_order_acquire);
            if (is_abandoned) {
                const size_t len = event.data.size();
                event.data = galay::tcp::TcpPayload{};
                m_stats.unread_bytes_discarded += len;
                consume_if_active(stack, event.connection, len);
                ++m_stats.abandoned_reaped;
                abort_channel_as_reset(stack, slot);
                return;
            }
            if (invalid || is_closed) {
                const size_t len = event.data.size();
                event.data = galay::tcp::TcpPayload{};
                m_stats.unread_bytes_discarded += len;
                if (!invalid) {
                    drain_and_consume_rx(stack, *channel);
                    m_slots[slot].reset();
                }
                consume_if_active(stack, event.connection, len);
                reset_if_active(stack, event.connection);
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
                channel->read_slot.try_wake(m_stats);
            }
            break;
        }
        case galay::tcp::TcpEventType::kWritable:
            if (auto* channel = live_channel_or_reap(stack, slot, event.connection)) {
                flush_pending_consume(stack, *channel);
                flush_channel_write(stack, *channel);
            }
            break;
        case galay::tcp::TcpEventType::kPeerClosed:
            if (auto* channel = live_channel_or_reap(stack, slot, event.connection)) {
                channel->peer_closed.store(true, std::memory_order_release);
                std::atomic_thread_fence(std::memory_order_seq_cst);
                channel->read_slot.try_wake(m_stats);
            }
            break;
        case galay::tcp::TcpEventType::kClosed:
        case galay::tcp::TcpEventType::kError: {
            auto& channel = m_slots[slot];
            if (channel && channel->id == event.connection) {
                complete_closed_channel(*channel, event.type == galay::tcp::TcpEventType::kError
                    ? event.error
                    : galay::tcp::TcpErrorCode::kNone);
                m_slots[slot].reset();
            }
            break;
        }
        }
    }

    void drive_commands(galay::tcp::TcpStack& stack) {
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
                auto pinned = std::move(m_slots[cmd.id.slot]);
                pinned->closed.store(true, std::memory_order_release);
                std::atomic_thread_fence(std::memory_order_seq_cst);
                size_t discarded_rx = 0;
                drain_and_consume_rx(stack, *pinned, &discarded_rx);
                std::optional<IOError> close_err;
                if (discarded_rx > 0) {
                    reset_if_active(stack, cmd.id);
                } else if (const auto res = stack.shutdown_write(cmd.id);
                           !res && res.error() != galay::tcp::TcpErrorCode::kInvalidState &&
                           res.error() != galay::tcp::TcpErrorCode::kNoConnection) {
                    close_err = detail::map_tcp_error(res.error());
                }
                finalize_channel_waiters(*pinned, pinned->closed_write_error(), close_err);
                break;
            }
            case CommandType::kReset:
                abort_channel_as_reset(stack, cmd.id.slot);
                break;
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

    [[nodiscard]] std::optional<DpdkAsyncByteStream> try_take_stream();
    class AcceptAwaitable;
    [[nodiscard]] AcceptAwaitable accept_stream() noexcept;

    [[nodiscard]] bool submit_command(Command cmd) noexcept { return m_commands.enqueue(cmd); }
    void notify_abandoned() noexcept { m_has_abandoned.store(true, std::memory_order_release); }
    void notify_deferred_consume() noexcept { m_has_deferred_consume.store(true, std::memory_order_release); }

private:
    friend class AcceptAwaitable;

    Channel* live_channel_or_reap(galay::tcp::TcpStack& stack,
                                  uint32_t slot,
                                  galay::tcp::ConnectionId id) noexcept {
        auto& channel = m_slots[slot];
        if (!channel || channel->id != id) {
            return nullptr;
        }
        if (channel->owner_abandoned.load(std::memory_order_acquire)) {
            ++m_stats.abandoned_reaped;
            abort_channel_as_reset(stack, slot);
            return nullptr;
        }
        return channel.get();
    }

    void consume_if_active(galay::tcp::TcpStack& stack, galay::tcp::ConnectionId id, size_t bytes) noexcept {
        if (bytes > 0) {
            if (const auto res = stack.consume(id, bytes);
                !res && res.error() != galay::tcp::TcpErrorCode::kNoConnection) {
                ++m_stats.consume_errors;
            }
        }
    }

    void reset_if_active(galay::tcp::TcpStack& stack, galay::tcp::ConnectionId id) noexcept {
        const auto res = stack.reset(id);
        if (res) {
            ++m_stats.connections_reset;
        } else if (res.error() != galay::tcp::TcpErrorCode::kNoConnection &&
                   res.error() != galay::tcp::TcpErrorCode::kInvalidState) {
            ++m_stats.reset_errors;
        }
    }

    void flush_pending_consume(galay::tcp::TcpStack& stack, Channel& channel) noexcept {
        consume_if_active(stack, channel.id, channel.pending_consume.exchange(0, std::memory_order_acq_rel));
    }

    [[nodiscard]] static size_t drain_unread_rx_payloads(Channel& channel) noexcept {
        static constexpr size_t kDrainBatch = 16;
        size_t unread_drained = 0;
        for (;;) {
            std::array<galay::tcp::TcpPayload, kDrainBatch> detached{};
            size_t count = 0;
            bool more = false;
            {
                Channel::RxHeadLock lock(channel.rx_head_busy);
                if (channel.rx_current.has_value()) {
                    unread_drained += channel.rx_current->size();
                    detached[count++] = std::move(*channel.rx_current);
                    channel.rx_current.reset();
                }
                while (count < kDrainBatch && channel.rx_queue.try_dequeue(detached[count])) {
                    unread_drained += detached[count].size();
                    ++count;
                }
                more = (count == kDrainBatch);
            }
            if (!more) {
                break;
            }
        }
        return unread_drained;
    }

    void drain_and_consume_rx(galay::tcp::TcpStack& stack, Channel& channel, size_t* out_unread = nullptr) noexcept {
        const size_t unread_drained = drain_unread_rx_payloads(channel);
        const size_t already_read = channel.pending_consume.exchange(0, std::memory_order_acq_rel);
        m_stats.unread_bytes_discarded += unread_drained;
        consume_if_active(stack, channel.id, already_read + unread_drained);
        if (out_unread != nullptr) {
            *out_unread = unread_drained;
        }
    }

    void finalize_channel_waiters(Channel& channel, IOError write_err, std::optional<IOError> close_err) noexcept {
        channel.read_slot.try_wake(m_stats);
        if (channel.write_slot.try_begin_complete()) {
            channel.write_error = write_err;
            channel.write_slot.finish_complete(m_stats);
        }
        if (channel.close_slot.try_begin_complete()) {
            channel.close_error = close_err;
            channel.close_slot.finish_complete(m_stats);
        }
    }

    void abort_channel_as_reset(galay::tcp::TcpStack& stack, uint32_t slot) noexcept {
        auto pinned = std::move(m_slots[slot]);
        if (!pinned) {
            return;
        }
        pinned->error_code.store(static_cast<uint8_t>(galay::tcp::TcpErrorCode::kReset), std::memory_order_release);
        pinned->closed.store(true, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        drain_and_consume_rx(stack, *pinned);
        reset_if_active(stack, pinned->id);
        finalize_channel_waiters(*pinned, detail::map_tcp_error(galay::tcp::TcpErrorCode::kReset), std::nullopt);
    }

    void flush_channel_write(galay::tcp::TcpStack& stack, Channel& channel) noexcept {
        if (!channel.write_slot.try_begin_complete()) {
            return;
        }
        if (channel.closed.load(std::memory_order_acquire)) {
            channel.write_error = channel.closed_write_error();
            channel.write_slot.finish_complete(m_stats);
            return;
        }
        const auto bytes = std::span<const std::byte>(
            reinterpret_cast<const std::byte*>(channel.write_data), channel.write_length);
        const auto sent = stack.send(channel.id, bytes);
        if (!sent) {
            if (sent.error() == galay::tcp::TcpErrorCode::kWouldBlock) {
                channel.write_slot.restore_pending();
                return;
            }
            const auto ch_err = static_cast<galay::tcp::TcpErrorCode>(
                channel.error_code.load(std::memory_order_acquire));
            channel.write_error = detail::map_tcp_error(
                ch_err != galay::tcp::TcpErrorCode::kNone ? ch_err : sent.error());
            channel.write_slot.finish_complete(m_stats);
            return;
        }
        if (*sent == 0 && channel.write_length > 0) {
            channel.write_slot.restore_pending();
            return;
        }
        channel.write_written = *sent;
        channel.write_slot.finish_complete(m_stats);
    }

    void complete_closed_channel(Channel& channel, galay::tcp::TcpErrorCode err) noexcept {
        if (err != galay::tcp::TcpErrorCode::kNone) {
            channel.error_code.store(static_cast<uint8_t>(err), std::memory_order_release);
        }
        channel.closed.store(true, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        channel.pending_consume.store(0, std::memory_order_release);
        m_stats.unread_bytes_discarded += drain_unread_rx_payloads(channel);
        const auto write_err = err != galay::tcp::TcpErrorCode::kNone
            ? detail::map_tcp_error(err)
            : channel.closed_write_error();
        finalize_channel_waiters(channel, write_err, std::nullopt);
    }

    struct ChannelPool {
        explicit ChannelPool(size_t max_cached) noexcept : capacity(max_cached) {}
        ~ChannelPool() {
            Channel* raw = nullptr;
            while (free_list.try_dequeue(raw)) {
                if (raw != nullptr) {
                    raw->owner_pool.reset();
                    delete raw;
                }
            }
        }
        const size_t capacity;
        std::atomic<size_t> cached{0};
        moodycamel::ConcurrentQueue<Channel*> free_list{};
    };

    static void recycle_channel(Channel* ch) noexcept {
        if (!ch) {
            return;
        }
        ch->rx_current.reset();
        galay::tcp::TcpPayload stale;
        while (ch->rx_queue.try_dequeue(stale)) {
            stale = galay::tcp::TcpPayload{};
        }
        auto& pool = ch->owner_pool;
        if (pool && pool->capacity > 0) {
            size_t cur = pool->cached.load(std::memory_order_relaxed);
            while (cur < pool->capacity) {
                if (pool->cached.compare_exchange_weak(
                        cur, cur + 1, std::memory_order_relaxed, std::memory_order_relaxed)) {
                    if (pool->free_list.enqueue(ch)) {
                        return;
                    }
                    pool->cached.fetch_sub(1, std::memory_order_relaxed);
                    break;
                }
            }
        }
        ch->owner_pool.reset();
        delete ch;
    }

    ChannelPtr acquire_channel(galay::tcp::ConnectionId conn_id) noexcept {
        Channel* raw = nullptr;
        if (m_channel_pool && m_channel_pool->free_list.try_dequeue(raw)) {
            m_channel_pool->cached.fetch_sub(1, std::memory_order_relaxed);
            raw->reinit(conn_id);
            ++m_stats.channels_reused;
        } else {
            raw = new (std::nothrow) Channel(conn_id, m_channel_pool);
            if (!raw) {
                return nullptr;
            }
        }
        return ChannelPtr::adopt(raw);
    }

    std::vector<ChannelPtr> m_slots;
    std::shared_ptr<ChannelPool> m_channel_pool;
    moodycamel::ConcurrentQueue<ChannelPtr> m_accepted{};
    moodycamel::ConcurrentQueue<Command> m_commands{};
    WaitSlot m_accept_slot{};
    std::atomic<bool> m_has_deferred_consume{false};
    std::atomic<bool> m_has_abandoned{false};
    DpdkStreamHubStats m_stats{};
};

namespace detail
{

class SlotOwner {
public:
    using ResetHook = DpdkStreamHub::WaitSlot::ResetHook;

    SlotOwner() noexcept = default;
    SlotOwner(const SlotOwner&) = delete;
    SlotOwner& operator=(const SlotOwner&) = delete;
    SlotOwner& operator=(SlotOwner&&) = delete;
    SlotOwner(SlotOwner&& other) noexcept
        : m_slot(std::exchange(other.m_slot, nullptr))
        , m_ctx(std::exchange(other.m_ctx, nullptr))
        , m_reset(std::exchange(other.m_reset, nullptr)) {}
    ~SlotOwner() { release_owned_slot(); }

protected:
    [[nodiscard]] bool owns_slot() const noexcept { return m_slot != nullptr; }

    [[nodiscard]] bool try_acquire_slot(DpdkStreamHub::WaitSlot& slot,
                                        galay::kernel::Waker&& waker,
                                        void* ctx = nullptr,
                                        ResetHook reset = nullptr) noexcept {
        if (!slot.try_begin_prepare(std::move(waker))) {
            return false;
        }
        m_slot = &slot;
        m_ctx = ctx;
        m_reset = reset;
        return true;
    }

    template <typename Promise, typename ReadyFn>
    bool suspend_poll_slot(DpdkStreamHub::WaitSlot& slot,
                           std::coroutine_handle<Promise> handle,
                           ReadyFn&& ready_fn,
                           bool* out_busy) noexcept {
        if (!try_acquire_slot(slot, galay::kernel::Waker(handle))) {
            *out_busy = true;
            return false;
        }
        slot.publish_pending();
        if (ready_fn() && try_reclaim_slot()) {
            return false;
        }
        return slot.arm();
    }

    [[nodiscard]] bool try_reclaim_slot() noexcept {
        if (m_slot == nullptr || !m_slot->try_reclaim_pending(m_reset, m_ctx)) {
            return false;
        }
        m_slot = nullptr;
        m_ctx = nullptr;
        m_reset = nullptr;
        return true;
    }

    void release_owned_slot() noexcept {
        if (auto* slot = std::exchange(m_slot, nullptr)) {
            auto* ctx = std::exchange(m_ctx, nullptr);
            auto reset = std::exchange(m_reset, nullptr);
            slot->release_slot(reset, ctx);
        }
    }

private:
    DpdkStreamHub::WaitSlot* m_slot = nullptr;
    void* m_ctx = nullptr;
    ResetHook m_reset = nullptr;
};

// ChannelHolder (base #1) outlives SlotOwner (base #2), so ~SlotOwner() releases the slot while m_channel is alive.
struct ChannelHolder {
    DpdkStreamHub* m_hub = nullptr;
    DpdkStreamHub::ChannelPtr m_channel;

    ChannelHolder(DpdkStreamHub* hub, DpdkStreamHub::ChannelPtr ch) noexcept
        : m_hub(hub), m_channel(std::move(ch)) {}
    ChannelHolder(ChannelHolder&& other) noexcept
        : m_hub(std::exchange(other.m_hub, nullptr)), m_channel(std::move(other.m_channel)) {}
};

class ChannelAwaitableBase : protected ChannelHolder, public SlotOwner {
public:
    ChannelAwaitableBase(DpdkStreamHub* hub, DpdkStreamHub::ChannelPtr channel) noexcept
        : ChannelHolder(hub, std::move(channel)) {}
    ChannelAwaitableBase(ChannelAwaitableBase&&) noexcept = default;
    ~ChannelAwaitableBase() = default;

protected:
    bool publish_and_submit(DpdkStreamHub::WaitSlot& slot,
                            DpdkStreamHub::Command cmd,
                            std::optional<galay::kernel::IOError>* closed_err,
                            std::optional<galay::kernel::IOError>* submit_err) noexcept {
        slot.publish_pending();
        if (m_channel->closed.load(std::memory_order_acquire)) {
            if (try_reclaim_slot()) {
                if (closed_err != nullptr) {
                    *closed_err = m_channel->closed_write_error();
                }
                return false;
            }
            return slot.arm();
        }
        if (!m_hub->submit_command(cmd) && try_reclaim_slot()) {
            if (submit_err != nullptr) {
                *submit_err = galay::kernel::IOError(galay::kernel::kSendFailed, ENOMEM);
            }
            return false;
        }
        return slot.arm();
    }
};

} // namespace detail

class DpdkAsyncByteStream {
    using IOError = galay::kernel::IOError;

public:
    class RecvAwaitable : public detail::ChannelAwaitableBase {
    public:
        RecvAwaitable(DpdkStreamHub* hub,
                      DpdkStreamHub::ChannelPtr channel,
                      char* buffer,
                      size_t length) noexcept
            : ChannelAwaitableBase(hub, std::move(channel)), m_buffer(buffer), m_length(length) {}
        RecvAwaitable(RecvAwaitable&&) noexcept = default;
        ~RecvAwaitable() = default;

        bool await_ready() noexcept { return try_complete(); }

        template <typename Promise>
        bool await_suspend(std::coroutine_handle<Promise> handle) noexcept {
            bool busy = false;
            const bool suspended = suspend_poll_slot(
                m_channel->read_slot, handle, [this]() noexcept { return try_complete(); }, &busy);
            if (busy) {
                m_result = std::unexpected(IOError(galay::kernel::kNotReady, EBUSY));
            }
            return suspended;
        }

        std::expected<size_t, IOError> await_resume() noexcept {
            release_owned_slot();
            if (!m_result.has_value() && !try_complete()) {
                return std::unexpected(IOError(galay::kernel::kNotReady, EAGAIN));
            }
            return std::move(*m_result);
        }

    private:
        bool try_dequeue_into_buffer() noexcept {
            size_t total = 0;
            bool notify_consume = false;
            if (!m_channel->try_consume_rx(m_buffer, m_length, total, notify_consume)) {
                return false;
            }
            if (notify_consume && !m_channel->closed.load(std::memory_order_acquire)) {
                if (!m_hub->submit_command({DpdkStreamHub::CommandType::kConsume, m_channel->id, 0})) {
                    m_hub->notify_deferred_consume();
                }
            }
            m_result = total;
            return true;
        }

        bool try_complete() noexcept {
            if (!m_channel || !m_hub) {
                m_result = std::unexpected(IOError(galay::kernel::kClosed, EBADF));
                return true;
            }
            if (m_length == 0) {
                m_result = size_t{0};
                return true;
            }
            if (try_dequeue_into_buffer()) {
                return true;
            }
            // Load closed / peer_closed (acquire) BEFORE error_code (acquire) so kReset is never reported as 0 EOF.
            const bool is_closed = m_channel->closed.load(std::memory_order_acquire);
            const bool is_peer_closed = m_channel->peer_closed.load(std::memory_order_acquire);
            const auto err = static_cast<galay::tcp::TcpErrorCode>(
                m_channel->error_code.load(std::memory_order_acquire));
            if (err != galay::tcp::TcpErrorCode::kNone) {
                m_result = std::unexpected(detail::map_tcp_error(err));
                return true;
            }
            if (is_closed || is_peer_closed) {
                if (!is_closed && try_dequeue_into_buffer()) {
                    return true;
                }
                const auto final_err = static_cast<galay::tcp::TcpErrorCode>(
                    m_channel->error_code.load(std::memory_order_acquire));
                if (final_err != galay::tcp::TcpErrorCode::kNone) {
                    m_result = std::unexpected(detail::map_tcp_error(final_err));
                    return true;
                }
                m_result = size_t{0};
                return true;
            }
            return false;
        }

        char* m_buffer = nullptr;
        size_t m_length = 0;
        std::optional<std::expected<size_t, IOError>> m_result;
    };

    class SendAwaitable : public detail::ChannelAwaitableBase {
    public:
        SendAwaitable(DpdkStreamHub* hub,
                      DpdkStreamHub::ChannelPtr channel,
                      const char* buffer,
                      size_t length) noexcept
            : ChannelAwaitableBase(hub, std::move(channel)), m_buffer(buffer), m_length(length) {}
        SendAwaitable(SendAwaitable&&) noexcept = default;
        ~SendAwaitable() = default;

        bool await_ready() noexcept {
            if (!m_channel || !m_hub) {
                m_local_result = std::unexpected(IOError(galay::kernel::kClosed, EBADF));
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
        bool await_suspend(std::coroutine_handle<Promise> handle) noexcept {
            if (!try_acquire_slot(m_channel->write_slot, galay::kernel::Waker(handle),
                                  m_channel.get(), &DpdkStreamHub::Channel::reset_write_context)) {
                m_local_result = std::unexpected(IOError(galay::kernel::kNotReady, EBUSY));
                return false;
            }
            m_channel->write_data = m_buffer;
            m_channel->write_length = m_length;
            m_channel->write_written = 0;
            m_channel->write_error.reset();

            std::optional<IOError> err;
            const bool suspended = publish_and_submit(
                m_channel->write_slot, {DpdkStreamHub::CommandType::kWrite, m_channel->id, m_length}, &err, &err);
            if (err.has_value()) {
                m_local_result = std::unexpected(*err);
            }
            return suspended;
        }

        std::expected<size_t, IOError> await_resume() noexcept {
            if (owns_slot()) {
                if (try_reclaim_slot()) {
                    return std::unexpected(IOError(galay::kernel::kNotReady, EAGAIN));
                }
                if (m_channel->write_slot.wait_while_processing() == DpdkStreamHub::WaitState::kDone) {
                    m_local_result = m_channel->write_error.has_value()
                        ? std::expected<size_t, IOError>(std::unexpect, *m_channel->write_error)
                        : std::expected<size_t, IOError>(m_channel->write_written);
                }
                release_owned_slot();
            }
            return m_local_result.has_value()
                ? std::move(*m_local_result)
                : std::unexpected(IOError(galay::kernel::kNotReady, EAGAIN));
        }

    private:
        const char* m_buffer = nullptr;
        size_t m_length = 0;
        std::optional<std::expected<size_t, IOError>> m_local_result;
    };

    class CloseAwaitable : public detail::ChannelAwaitableBase {
    public:
        CloseAwaitable(DpdkStreamHub* hub, DpdkStreamHub::ChannelPtr channel) noexcept
            : ChannelAwaitableBase(hub, std::move(channel)) {}
        CloseAwaitable(CloseAwaitable&&) noexcept = default;
        ~CloseAwaitable() = default;

        bool await_ready() noexcept {
            if (!m_channel || !m_hub) {
                return true;
            }
            if (m_channel->closed.load(std::memory_order_acquire)) {
                m_channel->owner_closed.store(true, std::memory_order_release);
                return true;
            }
            return false;
        }

        template <typename Promise>
        bool await_suspend(std::coroutine_handle<Promise> handle) noexcept {
            if (!try_acquire_slot(m_channel->close_slot, galay::kernel::Waker(handle),
                                  m_channel.get(), &DpdkStreamHub::Channel::reset_close_context)) {
                return false;
            }
            m_channel->close_error.reset();
            auto& slot = m_channel->close_slot;
            slot.publish_pending();
            if (m_channel->closed.load(std::memory_order_acquire)) {
                m_channel->owner_closed.store(true, std::memory_order_release);
                if (try_reclaim_slot()) {
                    return false;
                }
                return slot.arm();
            }
            if (!m_hub->submit_command({DpdkStreamHub::CommandType::kClose, m_channel->id, 0})) {
                if (try_reclaim_slot()) {
                    m_local_error = IOError(galay::kernel::kSendFailed, ENOMEM);
                    m_channel->owner_abandoned.store(true, std::memory_order_release);
                    m_channel->closed.store(true, std::memory_order_release);
                    m_channel->owner_closed.store(true, std::memory_order_release);
                    m_hub->notify_abandoned();
                    return false;
                }
                m_channel->owner_closed.store(true, std::memory_order_release);
                return slot.arm();
            }
            m_channel->owner_closed.store(true, std::memory_order_release);
            return slot.arm();
        }

        std::expected<void, IOError> await_resume() noexcept {
            if (owns_slot()) {
                if (try_reclaim_slot()) {
                    return m_local_error.has_value()
                        ? std::unexpected(*m_local_error)
                        : std::expected<void, IOError>{};
                }
                if (m_channel->close_slot.wait_while_processing() == DpdkStreamHub::WaitState::kDone) {
                    m_local_error = m_channel->close_error;
                }
                release_owned_slot();
            }
            return m_local_error.has_value() ? std::unexpected(*m_local_error) : std::expected<void, IOError>{};
        }

    private:
        std::optional<IOError> m_local_error;
    };

    DpdkAsyncByteStream() noexcept = default;
    DpdkAsyncByteStream(DpdkStreamHub* hub, DpdkStreamHub::ChannelPtr channel) noexcept
        : m_hub(hub), m_channel(std::move(channel)), m_owner_closed(m_hub == nullptr || m_channel == nullptr) {}

    DpdkAsyncByteStream(const DpdkAsyncByteStream&) = delete;
    DpdkAsyncByteStream& operator=(const DpdkAsyncByteStream&) = delete;

    DpdkAsyncByteStream(DpdkAsyncByteStream&& other) noexcept
        : m_hub(std::exchange(other.m_hub, nullptr))
        , m_channel(std::move(other.m_channel))
        , m_owner_closed(std::exchange(other.m_owner_closed, true)) {}

    DpdkAsyncByteStream& operator=(DpdkAsyncByteStream&& other) noexcept {
        if (this != &other) {
            close_on_drop();
            m_hub = std::exchange(other.m_hub, nullptr);
            m_channel = std::move(other.m_channel);
            m_owner_closed = std::exchange(other.m_owner_closed, true);
        }
        return *this;
    }

    ~DpdkAsyncByteStream() { close_on_drop(); }

    [[nodiscard]] bool is_valid() const noexcept { return m_hub != nullptr && m_channel != nullptr; }
    [[nodiscard]] galay::tcp::ConnectionId connection_id() const noexcept {
        return m_channel ? m_channel->id : galay::tcp::ConnectionId{};
    }

    [[nodiscard]] RecvAwaitable recv(char* buffer, size_t length) noexcept {
        return RecvAwaitable(m_hub, m_channel, buffer, length);
    }
    [[nodiscard]] SendAwaitable send(const char* buffer, size_t length) noexcept {
        return SendAwaitable(m_hub, m_channel, buffer, length);
    }
    [[nodiscard]] CloseAwaitable close() noexcept {
        return CloseAwaitable(m_hub, m_channel);
    }

private:
    void close_on_drop() noexcept {
        if (m_hub != nullptr && m_channel != nullptr && !m_owner_closed) {
            m_owner_closed = true;
            if (!m_channel->owner_closed.exchange(true, std::memory_order_acq_rel) &&
                !m_channel->closed.load(std::memory_order_acquire)) {
                const auto cmd_type = m_channel->has_unread_rx()
                    ? DpdkStreamHub::CommandType::kReset
                    : DpdkStreamHub::CommandType::kClose;
                if (!m_hub->submit_command({cmd_type, m_channel->id, 0})) {
                    m_channel->owner_abandoned.store(true, std::memory_order_release);
                    m_channel->closed.store(true, std::memory_order_release);
                    m_hub->notify_abandoned();
                }
            }
        }
    }

    DpdkStreamHub* m_hub = nullptr;
    DpdkStreamHub::ChannelPtr m_channel;
    bool m_owner_closed = true;
};

static_assert(galay::async::AsyncByteStream<DpdkAsyncByteStream>,
              "DpdkAsyncByteStream must satisfy galay::async::AsyncByteStream");

class DpdkStreamHub::AcceptAwaitable : public detail::SlotOwner {
public:
    explicit AcceptAwaitable(DpdkStreamHub* hub) noexcept : m_hub(hub) {}

    AcceptAwaitable(AcceptAwaitable&& other) noexcept
        : SlotOwner(std::move(other))
        , m_hub(std::exchange(other.m_hub, nullptr))
        , m_stream(std::move(other.m_stream))
        , m_error(std::move(other.m_error)) {}

    ~AcceptAwaitable() = default;

    bool await_ready() noexcept {
        if (m_hub == nullptr) {
            m_error = IOError(galay::kernel::kClosed, EBADF);
            return true;
        }
        return try_take();
    }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) noexcept {
        bool busy = false;
        const bool suspended = suspend_poll_slot(
            m_hub->m_accept_slot, handle, [this]() noexcept { return try_take(); }, &busy);
        if (busy) {
            m_error = IOError(galay::kernel::kNotReady, EBUSY);
        }
        return suspended;
    }

    std::expected<DpdkAsyncByteStream, IOError> await_resume() noexcept {
        release_owned_slot();
        if (m_error.has_value()) {
            return std::unexpected(*m_error);
        }
        if (!m_stream.has_value() && !try_take()) {
            return std::unexpected(IOError(galay::kernel::kNotReady, EAGAIN));
        }
        return std::move(*m_stream);
    }

private:
    bool try_take() noexcept {
        ChannelPtr ch;
        if (m_hub != nullptr && m_hub->m_accepted.try_dequeue(ch)) {
            m_stream.emplace(m_hub, std::move(ch));
            return true;
        }
        return false;
    }

    DpdkStreamHub* m_hub = nullptr;
    std::optional<DpdkAsyncByteStream> m_stream;
    std::optional<IOError> m_error;
};

inline std::optional<DpdkAsyncByteStream> DpdkStreamHub::try_take_stream() {
    ChannelPtr ch;
    if (!m_accepted.try_dequeue(ch)) {
        return std::nullopt;
    }
    return DpdkAsyncByteStream(this, std::move(ch));
}

inline DpdkStreamHub::AcceptAwaitable DpdkStreamHub::accept_stream() noexcept {
    return AcceptAwaitable(this);
}

} // namespace galay::dpdk::tcp

#endif // GALAY_DPDK_TCP_ASYNC_STREAM_H
