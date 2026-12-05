/**
 * @file async_stream.h
 * @brief DPDK 用户态 TCP 与 galay-kernel 协程 `AsyncByteStream` 零虚函数桥接
 * @author galay-dpdk
 * @version 1.0.0
 *
 * @details 提供 `DpdkStreamHub`（满足 `TcpApplication` 概念）与 `DpdkAsyncByteStream`
 *          （满足 `galay::async::AsyncByteStream` 概念），使用无锁原子状态、`DeferredWaker`
 *          与 `moodycamel::ConcurrentQueue` 在 DPDK 轮询线程与 `galay-kernel` 协程调度器之间
 *          零阻塞传递字节流、背压事件和关闭命令。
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
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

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

/**
 * @brief DPDK 轮询线程与协程调度器之间的无锁 TCP 流桥接中心
 * @details 作为 `TcpEndpoint<DpdkStreamHub>` 的 `TcpApplication` 驱动连接事件，
 *          每轮轮询调用 `drive_commands(stack)` 即可把协程提交的写/关闭/窗口消费指令
 *          无锁交付给单线程 `TcpStack`。
 */
class DpdkStreamHub
{
public:
    struct PendingRead
    {
        galay::kernel::detail::DeferredWaker waker{};
    };

    struct PendingAccept
    {
        galay::kernel::detail::DeferredWaker waker{};
    };

    struct PendingWrite
    {
        const char* data = nullptr;
        size_t length = 0;
        size_t written = 0;
        std::optional<galay::kernel::IOError> error;
        galay::kernel::detail::DeferredWaker waker{};
    };

    struct PendingClose
    {
        std::optional<galay::kernel::IOError> error;
        galay::kernel::detail::DeferredWaker waker{};
    };

    struct Channel
    {
        explicit Channel(galay::tcp::ConnectionId conn_id) noexcept
            : id(conn_id)
        {
        }

        galay::tcp::ConnectionId id{};
        moodycamel::ConcurrentQueue<galay::tcp::TcpPayload> rx_queue{};
        std::optional<galay::tcp::TcpPayload> rx_current{};
        size_t rx_offset = 0;

        std::atomic<PendingRead*> pending_read{nullptr};
        std::atomic<PendingWrite*> pending_write{nullptr};
        std::atomic<PendingClose*> pending_close{nullptr};
        std::atomic<bool> peer_closed{false};
        std::atomic<bool> closed{false};
        std::atomic<uint8_t> error_code{static_cast<uint8_t>(galay::tcp::TcpErrorCode::kNone)};

        void wake_reader() noexcept
        {
            if (PendingRead* pr = pending_read.exchange(nullptr, std::memory_order_acq_rel);
                pr != nullptr) {
                (void)pr->waker.request_wake();
            }
        }
    };

    enum class CommandType : uint8_t
    {
        kWrite,
        kConsume,
        kClose,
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

    /// @brief 满足 `TcpApplication` 概念：在 DPDK 队列线程接收 `TcpStack` 事件并唤醒等待协程。
    void on_tcp_event(galay::tcp::TcpStack& stack, galay::tcp::TcpEvent event)
    {
        const uint32_t slot = event.connection.slot;
        if (slot >= m_slots.size()) {
            return;
        }
        switch (event.type) {
        case galay::tcp::TcpEventType::kConnected: {
            auto channel = std::make_shared<Channel>(event.connection);
            m_slots[slot] = channel;
            (void)m_accepted.enqueue(std::move(channel));
            wake_accepter();
            break;
        }
        case galay::tcp::TcpEventType::kData: {
            auto& channel = m_slots[slot];
            if (!channel || channel->id != event.connection) {
                (void)stack.consume(event.connection, event.data.size());
                return;
            }
            if (!event.data.empty()) {
                (void)channel->rx_queue.enqueue(std::move(event.data));
                channel->wake_reader();
            }
            break;
        }
        case galay::tcp::TcpEventType::kWritable: {
            auto& channel = m_slots[slot];
            if (channel && channel->id == event.connection) {
                flush_channel_write(stack, *channel);
            }
            break;
        }
        case galay::tcp::TcpEventType::kPeerClosed: {
            auto& channel = m_slots[slot];
            if (channel && channel->id == event.connection) {
                channel->peer_closed.store(true, std::memory_order_release);
                channel->wake_reader();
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

    /// @brief 在 DPDK 轮询线程每轮调用，执行协程提交的发送、窗口消费与关闭命令。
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
                flush_channel_write(stack, *channel);
                break;
            case CommandType::kConsume:
                (void)stack.consume(cmd.id, cmd.length);
                break;
            case CommandType::kClose: {
                PendingClose* pending = channel->pending_close.exchange(nullptr, std::memory_order_acq_rel);
                const auto shutdown_res = stack.shutdown_write(cmd.id);
                channel->closed.store(true, std::memory_order_release);
                channel->wake_reader();
                if (pending != nullptr) {
                    if (!shutdown_res &&
                        shutdown_res.error() != galay::tcp::TcpErrorCode::kInvalidState &&
                        shutdown_res.error() != galay::tcp::TcpErrorCode::kNoConnection) {
                        pending->error = detail::map_tcp_error(shutdown_res.error());
                    }
                    (void)pending->waker.request_wake();
                }
                break;
            }
            }
        }
    }

    /// @brief 非阻塞取出一条已建立连接的流（供客户端主动 connect 或服务端 accept 使用）。
    [[nodiscard]] std::optional<DpdkAsyncByteStream> try_take_stream();

    /// @brief 协程等待下一条就绪的 DPDK TCP 流（客户端 connect 完成或服务端 accept 完成）。
    class AcceptAwaitable;
    [[nodiscard]] AcceptAwaitable accept_stream() noexcept;

    void submit_command(Command cmd) noexcept
    {
        (void)m_commands.enqueue(cmd);
    }

private:
    friend class AcceptAwaitable;

    void wake_accepter() noexcept
    {
        if (PendingAccept* pa = m_pending_accept.exchange(nullptr, std::memory_order_acq_rel);
            pa != nullptr) {
            (void)pa->waker.request_wake();
        }
    }

    void flush_channel_write(galay::tcp::TcpStack& stack, Channel& channel) noexcept
    {
        PendingWrite* pending = channel.pending_write.load(std::memory_order_acquire);
        if (pending == nullptr) {
            return;
        }
        const auto bytes = std::span<const std::byte>(
            reinterpret_cast<const std::byte*>(pending->data),
            pending->length);
        const auto sent = stack.send(channel.id, bytes);
        if (!sent) {
            if (sent.error() == galay::tcp::TcpErrorCode::kWouldBlock) {
                return;
            }
            if (channel.pending_write.compare_exchange_strong(
                    pending, nullptr, std::memory_order_acq_rel, std::memory_order_acquire)) {
                pending->error = detail::map_tcp_error(sent.error());
                (void)pending->waker.request_wake();
            }
            return;
        }
        if (*sent == 0 && pending->length > 0) {
            return;
        }
        if (channel.pending_write.compare_exchange_strong(
                pending, nullptr, std::memory_order_acq_rel, std::memory_order_acquire)) {
            pending->written = *sent;
            (void)pending->waker.request_wake();
        }
    }

    void complete_closed_channel(Channel& channel, galay::tcp::TcpErrorCode err) noexcept
    {
        if (err != galay::tcp::TcpErrorCode::kNone) {
            channel.error_code.store(static_cast<uint8_t>(err), std::memory_order_release);
        }
        channel.closed.store(true, std::memory_order_release);
        channel.wake_reader();

        if (PendingWrite* pw = channel.pending_write.exchange(nullptr, std::memory_order_acq_rel);
            pw != nullptr) {
            pw->error = err != galay::tcp::TcpErrorCode::kNone
                ? detail::map_tcp_error(err)
                : galay::kernel::IOError(galay::kernel::kDisconnectError, EPIPE);
            (void)pw->waker.request_wake();
        }
        if (PendingClose* pc = channel.pending_close.exchange(nullptr, std::memory_order_acq_rel);
            pc != nullptr) {
            (void)pc->waker.request_wake();
        }
    }

    std::vector<std::shared_ptr<Channel>> m_slots;
    moodycamel::ConcurrentQueue<std::shared_ptr<Channel>> m_accepted{};
    moodycamel::ConcurrentQueue<Command> m_commands{};
    std::atomic<PendingAccept*> m_pending_accept{nullptr};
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

        bool await_ready() noexcept
        {
            return try_complete();
        }

        template <typename Promise>
        bool await_suspend(std::coroutine_handle<Promise> handle) noexcept
        {
            m_pending.waker.set_waker(galay::kernel::Waker(handle));
            DpdkStreamHub::PendingRead* expected = nullptr;
            if (!m_channel->pending_read.compare_exchange_strong(
                    expected, &m_pending, std::memory_order_seq_cst, std::memory_order_acquire)) {
                m_result = std::unexpected(galay::kernel::IOError(galay::kernel::kNotReady, EBUSY));
                return false;
            }
            if (try_complete()) {
                DpdkStreamHub::PendingRead* mine = &m_pending;
                if (m_channel->pending_read.compare_exchange_strong(
                        mine, nullptr, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    m_pending.waker.clear_waker();
                    return false;
                }
            }
            return m_pending.waker.arm();
        }

        std::expected<size_t, galay::kernel::IOError> await_resume() noexcept
        {
            m_pending.waker.clear_waker();
            if (!m_result.has_value()) {
                (void)try_complete();
            }
            if (m_result.has_value()) {
                return std::move(*m_result);
            }
            return std::unexpected(galay::kernel::IOError(galay::kernel::kNotReady, EAGAIN));
        }

    private:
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
            if (!m_channel->rx_current.has_value()) {
                galay::tcp::TcpPayload next;
                if (m_channel->rx_queue.try_dequeue(next)) {
                    m_channel->rx_current.emplace(std::move(next));
                    m_channel->rx_offset = 0;
                }
            }
            if (m_channel->rx_current.has_value()) {
                size_t total = 0;
                while (total < m_length && m_channel->rx_current.has_value()) {
                    const auto bytes = m_channel->rx_current->bytes();
                    const size_t avail = bytes.size() - m_channel->rx_offset;
                    const size_t take = std::min(avail, m_length - total);
                    if (take > 0) {
                        std::memcpy(m_buffer + total, bytes.data() + m_channel->rx_offset, take);
                        total += take;
                        m_channel->rx_offset += take;
                    }
                    if (m_channel->rx_offset >= bytes.size()) {
                        m_channel->rx_current.reset();
                        m_channel->rx_offset = 0;
                        galay::tcp::TcpPayload next;
                        if (m_channel->rx_queue.try_dequeue(next)) {
                            m_channel->rx_current.emplace(std::move(next));
                        }
                    }
                }
                if (total > 0) {
                    m_hub->submit_command({DpdkStreamHub::CommandType::kConsume, m_channel->id, total});
                }
                m_result = total;
                return true;
            }

            const auto err = static_cast<galay::tcp::TcpErrorCode>(
                m_channel->error_code.load(std::memory_order_acquire));
            if (err != galay::tcp::TcpErrorCode::kNone) {
                m_result = std::unexpected(detail::map_tcp_error(err));
                return true;
            }
            if (m_channel->peer_closed.load(std::memory_order_acquire) ||
                m_channel->closed.load(std::memory_order_acquire)) {
                m_result = size_t{0};
                return true;
            }
            return false;
        }

        DpdkStreamHub* m_hub;
        std::shared_ptr<DpdkStreamHub::Channel> m_channel;
        char* m_buffer;
        size_t m_length;
        DpdkStreamHub::PendingRead m_pending{};
        std::optional<std::expected<size_t, galay::kernel::IOError>> m_result;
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
        {
            m_pending.data = buffer;
            m_pending.length = length;
        }

        bool await_ready() noexcept
        {
            if (!m_channel || !m_hub) {
                m_pending.error = galay::kernel::IOError(galay::kernel::kClosed, EBADF);
                return true;
            }
            if (m_pending.length == 0) {
                m_pending.written = 0;
                return true;
            }
            if (m_channel->closed.load(std::memory_order_acquire)) {
                m_pending.error = galay::kernel::IOError(galay::kernel::kDisconnectError, EPIPE);
                return true;
            }
            return false;
        }

        template <typename Promise>
        bool await_suspend(std::coroutine_handle<Promise> handle) noexcept
        {
            m_pending.waker.set_waker(galay::kernel::Waker(handle));
            DpdkStreamHub::PendingWrite* expected = nullptr;
            if (!m_channel->pending_write.compare_exchange_strong(
                    expected, &m_pending, std::memory_order_acq_rel, std::memory_order_acquire)) {
                m_pending.error = galay::kernel::IOError(galay::kernel::kNotReady, EBUSY);
                m_pending.waker.clear_waker();
                return false;
            }
            if (m_channel->closed.load(std::memory_order_acquire)) {
                DpdkStreamHub::PendingWrite* mine = &m_pending;
                if (m_channel->pending_write.compare_exchange_strong(
                        mine, nullptr, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    m_pending.error = galay::kernel::IOError(galay::kernel::kDisconnectError, EPIPE);
                    m_pending.waker.clear_waker();
                    return false;
                }
                return m_pending.waker.arm();
            }
            m_hub->submit_command({DpdkStreamHub::CommandType::kWrite, m_channel->id, m_pending.length});
            return m_pending.waker.arm();
        }

        std::expected<size_t, galay::kernel::IOError> await_resume() noexcept
        {
            m_pending.waker.clear_waker();
            if (m_pending.error.has_value()) {
                return std::unexpected(*m_pending.error);
            }
            return m_pending.written;
        }

    private:
        DpdkStreamHub* m_hub;
        std::shared_ptr<DpdkStreamHub::Channel> m_channel;
        DpdkStreamHub::PendingWrite m_pending{};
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

        bool await_ready() noexcept
        {
            return !m_channel || !m_hub || m_channel->closed.load(std::memory_order_acquire);
        }

        template <typename Promise>
        bool await_suspend(std::coroutine_handle<Promise> handle) noexcept
        {
            m_pending.waker.set_waker(galay::kernel::Waker(handle));
            DpdkStreamHub::PendingClose* expected = nullptr;
            if (!m_channel->pending_close.compare_exchange_strong(
                    expected, &m_pending, std::memory_order_acq_rel, std::memory_order_acquire)) {
                m_pending.waker.clear_waker();
                return false;
            }
            if (m_channel->closed.load(std::memory_order_acquire)) {
                DpdkStreamHub::PendingClose* mine = &m_pending;
                if (m_channel->pending_close.compare_exchange_strong(
                        mine, nullptr, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    m_pending.waker.clear_waker();
                    return false;
                }
                return m_pending.waker.arm();
            }
            m_hub->submit_command({DpdkStreamHub::CommandType::kClose, m_channel->id, 0});
            return m_pending.waker.arm();
        }

        std::expected<void, galay::kernel::IOError> await_resume() noexcept
        {
            m_pending.waker.clear_waker();
            if (m_pending.error.has_value()) {
                return std::unexpected(*m_pending.error);
            }
            return {};
        }

    private:
        DpdkStreamHub* m_hub;
        std::shared_ptr<DpdkStreamHub::Channel> m_channel;
        DpdkStreamHub::PendingClose m_pending{};
    };

    DpdkAsyncByteStream() noexcept = default;
    DpdkAsyncByteStream(DpdkStreamHub* hub, std::shared_ptr<DpdkStreamHub::Channel> channel) noexcept
        : m_hub(hub)
        , m_channel(std::move(channel))
    {
    }

    DpdkAsyncByteStream(const DpdkAsyncByteStream&) = delete;
    DpdkAsyncByteStream& operator=(const DpdkAsyncByteStream&) = delete;
    DpdkAsyncByteStream(DpdkAsyncByteStream&&) noexcept = default;
    DpdkAsyncByteStream& operator=(DpdkAsyncByteStream&&) noexcept = default;
    ~DpdkAsyncByteStream() = default;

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
        return CloseAwaitable(m_hub, m_channel);
    }

private:
    DpdkStreamHub* m_hub = nullptr;
    std::shared_ptr<DpdkStreamHub::Channel> m_channel;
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

    bool await_ready() noexcept
    {
        return try_take();
    }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) noexcept
    {
        m_pending.waker.set_waker(galay::kernel::Waker(handle));
        PendingAccept* expected = nullptr;
        if (!m_hub->m_pending_accept.compare_exchange_strong(
                expected, &m_pending, std::memory_order_seq_cst, std::memory_order_acquire)) {
            m_pending.waker.clear_waker();
            return false;
        }
        if (try_take()) {
            PendingAccept* mine = &m_pending;
            if (m_hub->m_pending_accept.compare_exchange_strong(
                    mine, nullptr, std::memory_order_acq_rel, std::memory_order_acquire)) {
                m_pending.waker.clear_waker();
                return false;
            }
        }
        return m_pending.waker.arm();
    }

    std::expected<DpdkAsyncByteStream, galay::kernel::IOError> await_resume() noexcept
    {
        m_pending.waker.clear_waker();
        if (!m_stream.has_value()) {
            (void)try_take();
        }
        if (m_stream.has_value()) {
            return std::move(*m_stream);
        }
        return std::unexpected(galay::kernel::IOError(galay::kernel::kNotReady, EAGAIN));
    }

private:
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
    PendingAccept m_pending{};
    std::optional<DpdkAsyncByteStream> m_stream;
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
