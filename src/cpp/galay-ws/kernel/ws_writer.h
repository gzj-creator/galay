/**
 * @file ws_writer.h
 * @brief WebSocket 写入器，基于异步状态机将 WebSocket 帧写入 Socket
 * @author galay-http
 * @version 1.0.0
 *
 * @details 提供 WsWriterImpl 模板类，支持将文本、二进制和控制帧
 *          异步写入 AsyncTcpSocket 或 SslSocket。TCP 模式使用 writev 零拷贝，
 *          SSL 模式使用 send。内部实现快速路径优化常用帧的发送。
 */

#ifndef GALAY_WS_WRITER_H
#define GALAY_WS_WRITER_H

#include "writer_cfg.h"
#include "ws_ring_buffer.h"
#include "../../galay-http/common/iovec_utils.h"
#include "../protoc/ws_frame.h"
#include "../protoc/ws_error.h"
#include "../utils/ws_helper.h"
#include "../../galay-kernel/core/awaitable.h"
#include "../../galay-kernel/core/task.h"
#include "../../galay-kernel/async/async_mutex.h"
#include "../../galay-kernel/async/async_tcp.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits.h>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <sys/uio.h>

#ifdef GALAY_SSL_FEATURE_ENABLED
#include "../../galay-utils/buffer/bytes.hpp"
#include "../../galay-ssl/async/ssl_await.h"
#include "../../galay-ssl/async/ssl_socket.h"
#endif

namespace galay::websocket
{

template<typename SocketType>
class WsWriterImpl;

template<typename T>
struct is_tcp_socket : std::false_type {};

template<>
struct is_tcp_socket<galay::async::AsyncTcpSocket> : std::true_type {};

template<typename T>
inline constexpr bool is_tcp_socket_v = is_tcp_socket<T>::value;

template<typename T>
using is_ws_writer_ssl_socket = galay::utils::IsSslSocket<T>;

template<typename T>
inline constexpr bool is_ws_writer_ssl_socket_v = galay::utils::is_ssl_socket_v<T>;

namespace detail {

template<typename SocketType,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
struct WsEchoCore;

#if defined(IOV_MAX)
inline constexpr size_t kWsMaxWritevIovecs = static_cast<size_t>(IOV_MAX);
#elif defined(UIO_MAXIOV)
inline constexpr size_t kWsMaxWritevIovecs = static_cast<size_t>(UIO_MAXIOV);
#else
inline constexpr size_t kWsMaxWritevIovecs = 1024;
#endif

inline constexpr size_t kWsBatchZeroCopyPayloadThreshold = 512;

template<typename SocketType>
struct WsTcpWritevMachine {
    using result_type = std::expected<bool, WsError>;
    static constexpr auto kSequenceOwnerDomain = galay::kernel::SequenceOwnerDomain::Write;

    explicit WsTcpWritevMachine(WsWriterImpl<SocketType>* writer)
        : m_writer(writer) {}

private:
    WsTcpWritevMachine(const WsTcpWritevMachine&) = delete;
    WsTcpWritevMachine& operator=(const WsTcpWritevMachine&) = delete;
public:
    WsTcpWritevMachine(WsTcpWritevMachine&&) noexcept = default;
    WsTcpWritevMachine& operator=(WsTcpWritevMachine&&) noexcept = default;

    galay::kernel::MachineAction<result_type> advance() {
        if (m_result.has_value()) {
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_result));
        }

        if (m_writer->get_remaining_bytes() == 0) {
            m_result = true;
            return galay::kernel::MachineAction<result_type>::complete(true);
        }

        const auto* iov_data = m_writer->get_iovecs_data();
        const auto iov_count = m_writer->get_iovecs_count();
        if (iov_data == nullptr || iov_count == 0) {
            fail_with_message("No remaining iovec to write");
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_result));
        }

        return galay::kernel::MachineAction<result_type>::wait_writev(
            iov_data,
            std::min<size_t>(iov_count, kWsMaxWritevIovecs));
    }

    void on_read(std::expected<size_t, galay::kernel::IOError>) {}

    void on_write(std::expected<size_t, galay::kernel::IOError> result) {
        if (!result) {
            if (m_writer->sent_bytes() > 0 && m_writer->get_remaining_bytes() > 0) {
                m_writer->mark_write_poisoned();
            }
            if (galay::kernel::IOError::contains(result.error().code(), galay::kernel::kTimeout)) {
                m_result = std::unexpected(WsError(kWsTimeout, result.error().message()));
            } else {
                m_result = std::unexpected(WsError(kWsSendError, result.error().message()));
            }
            return;
        }

        const size_t written = result.value();
        if (written == 0 && m_writer->get_remaining_bytes() > 0) {
            if (m_writer->sent_bytes() > 0) {
                m_writer->mark_write_poisoned();
            }
            m_writer->reset_pending_state();
            fail_with_message("TCP writev returned zero bytes");
            return;
        }
        if (written > 0) {
            m_writer->update_remaining_writev(written);
        }

        if (m_writer->get_remaining_bytes() == 0) {
            m_result = true;
            return;
        }

        if (m_writer->get_iovecs_data() == nullptr || m_writer->get_iovecs_count() == 0) {
            fail_with_message("No remaining iovec to write");
        }
    }

private:
    void fail_with_message(const char* message) {
        m_result = std::unexpected(WsError(kWsSendError, message));
    }

    WsWriterImpl<SocketType>* m_writer;
    std::optional<result_type> m_result;
};

#ifdef GALAY_SSL_FEATURE_ENABLED
template<typename SocketType>
struct WsSslSendMachine {
    using result_type = std::expected<bool, WsError>;
    static constexpr auto kSequenceOwnerDomain = galay::kernel::SequenceOwnerDomain::Write;

    explicit WsSslSendMachine(WsWriterImpl<SocketType>* writer)
        : m_writer(writer) {}

private:
    WsSslSendMachine(const WsSslSendMachine&) = delete;
    WsSslSendMachine& operator=(const WsSslSendMachine&) = delete;
public:
    WsSslSendMachine(WsSslSendMachine&&) noexcept = default;
    WsSslSendMachine& operator=(WsSslSendMachine&&) noexcept = default;

    galay::ssl::SslMachineAction<result_type> advance() {
        if (m_result.has_value()) {
            return galay::ssl::SslMachineAction<result_type>::complete(std::move(*m_result));
        }

        if (m_writer->get_remaining_bytes() == 0) {
            m_result = true;
            return galay::ssl::SslMachineAction<result_type>::complete(true);
        }

        const auto* iov_data = m_writer->get_iovecs_data();
        const size_t iov_count = m_writer->get_iovecs_count();
        if (iov_data != nullptr && iov_count > 0) {
            m_using_writev_cursor = true;
            const auto sel = galay::ssl::detail::select_ssl_coalesced_chunk(
                std::span<const struct iovec>(iov_data, iov_count),
                std::span<char>(m_coalesce));
            if (sel.invalid_segment) {
                m_result = std::unexpected(WsError(kWsSendError, "Invalid SSL writev segment"));
                return galay::ssl::SslMachineAction<result_type>::complete(std::move(*m_result));
            }
            if (sel.chunk.empty()) {
                m_result = true;
                return galay::ssl::SslMachineAction<result_type>::complete(true);
            }
            return galay::ssl::SslMachineAction<result_type>::send(
                sel.chunk.data(), sel.chunk.size());
        }

        m_using_writev_cursor = false;
        return galay::ssl::SslMachineAction<result_type>::send(
            m_writer->buffer_data() + m_writer->sent_bytes(),
            m_writer->get_remaining_bytes());
    }

    void on_handshake(std::expected<void, galay::ssl::SslError>) {}
    void on_recv(std::expected<size_t, galay::ssl::SslError>) {}
    void on_shutdown(std::expected<void, galay::ssl::SslError>) {}

    void on_send(std::expected<size_t, galay::ssl::SslError> result) {
        if (m_result.has_value()) {
            return;
        }
        if (!result) {
            bool should_poison = (m_writer->sent_bytes() > 0 && m_writer->get_remaining_bytes() > 0);
            if (m_writer->socket() != nullptr && m_writer->socket()->engine() != nullptr &&
                m_writer->socket()->engine()->pending_encrypted_output() > 0) {
                m_writer->socket()->engine()->mark_write_corrupted();
                should_poison = true;
            }
            if (should_poison) {
                m_writer->mark_write_poisoned();
            }
            m_writer->reset_pending_state();
            m_result = std::unexpected(WsError(result.error()));
            return;
        }

        if (result.value() == 0) {
            bool should_poison = (m_writer->sent_bytes() > 0 && m_writer->get_remaining_bytes() > 0);
            if (m_writer->socket() != nullptr && m_writer->socket()->engine() != nullptr &&
                m_writer->socket()->engine()->pending_encrypted_output() > 0) {
                m_writer->socket()->engine()->mark_write_corrupted();
                should_poison = true;
            }
            if (should_poison) {
                m_writer->mark_write_poisoned();
            }
            m_writer->reset_pending_state();
            m_result = std::unexpected(WsError(kWsSendError, "SSL send returned zero bytes"));
            return;
        }

        if (m_using_writev_cursor) {
            m_writer->update_remaining_writev(result.value());
        } else {
            m_writer->update_remaining(result.value());
        }
        if (m_writer->get_remaining_bytes() == 0) {
            m_result = true;
        }
    }

private:
    WsWriterImpl<SocketType>* m_writer;
    std::optional<result_type> m_result;
    bool m_using_writev_cursor = false;
    std::array<char, galay::ssl::detail::kSslBatchCoalesceCap> m_coalesce{};
};
#endif

template<typename SocketType>
auto build_send_awaitable(SocketType& socket, WsWriterImpl<SocketType>& writer) {
    using ResultType = std::expected<bool, WsError>;
    if constexpr (is_ws_writer_ssl_socket_v<SocketType>) {
#ifdef GALAY_SSL_FEATURE_ENABLED
        return galay::ssl::SslAwaitableBuilder<ResultType>::from_state_machine(
                   socket.controller(),
                   &socket,
                   WsSslSendMachine<SocketType>(&writer))
            .build();
#else
        static_assert(!sizeof(SocketType), "SSL support is disabled");
#endif
    } else {
        return galay::kernel::AwaitableBuilder<ResultType>::from_state_machine(
                   socket.controller(),
                   WsTcpWritevMachine<SocketType>(&writer))
            .build();
    }
}

} // namespace detail

/**
 * @brief WebSocket 写入器模板类
 * @tparam SocketType Socket 类型（AsyncTcpSocket 或 SslSocket）
 * @details 将 WebSocket 帧（文本、二进制、控制帧）异步写入 Socket。
 *          TCP 模式使用 writev 零拷贝，SSL 模式使用 send。
 *          内部实现快速路径优化常用帧的序列化。
 */
template<typename SocketType>
class WsWriterImpl
{
public:
    struct OperationCounters {
        std::atomic<size_t> send_awaitables_started{0}; ///< 发送操作启动次数

        OperationCounters() noexcept = default;
        OperationCounters(const OperationCounters& other) noexcept
            : send_awaitables_started(
                  other.send_awaitables_started.load(std::memory_order_relaxed)) {}
        OperationCounters& operator=(const OperationCounters& other) noexcept {
            if (this != &other) {
                send_awaitables_started.store(
                    other.send_awaitables_started.load(std::memory_order_relaxed),
                    std::memory_order_relaxed);
            }
            return *this;
        }
        OperationCounters(OperationCounters&& other) noexcept
            : send_awaitables_started(
                  other.send_awaitables_started.load(std::memory_order_relaxed)) {}
        OperationCounters& operator=(OperationCounters&& other) noexcept {
            if (this != &other) {
                send_awaitables_started.store(
                    other.send_awaitables_started.load(std::memory_order_relaxed),
                    std::memory_order_relaxed);
            }
            return *this;
        }
    };

    struct FastPathCounters {
        size_t hits = 0;     ///< 快速路径命中次数
        size_t fallbacks = 0; ///< 回退路径次数
    };

    class ClaimedSlotLease {
    public:
        ClaimedSlotLease() noexcept = default;

        ClaimedSlotLease(WsWriterImpl* writer,
                         galay::kernel::AsyncMutex* mutex,
                         bool owns_slot,
                         bool pending_prepared,
                         detail::WsSslIoGate* ssl_gate = nullptr) noexcept
            : m_writer(writer)
            , m_mutex(mutex)
            , m_ssl_gate(ssl_gate)
            , m_owns_slot(owns_slot)
            , m_pending_prepared(pending_prepared) {}

        ClaimedSlotLease(const ClaimedSlotLease&) = delete;
        ClaimedSlotLease& operator=(const ClaimedSlotLease&) = delete;

        ClaimedSlotLease(ClaimedSlotLease&& other) noexcept
            : m_writer(std::exchange(other.m_writer, nullptr))
            , m_mutex(std::exchange(other.m_mutex, nullptr))
            , m_ssl_gate(std::exchange(other.m_ssl_gate, nullptr))
            , m_owns_slot(std::exchange(other.m_owns_slot, false))
            , m_pending_prepared(std::exchange(other.m_pending_prepared, false)) {}

        ClaimedSlotLease& operator=(ClaimedSlotLease&& other) noexcept {
            if (this != &other) {
                release();
                m_writer = std::exchange(other.m_writer, nullptr);
                m_mutex = std::exchange(other.m_mutex, nullptr);
                m_ssl_gate = std::exchange(other.m_ssl_gate, nullptr);
                m_owns_slot = std::exchange(other.m_owns_slot, false);
                m_pending_prepared = std::exchange(other.m_pending_prepared, false);
            }
            return *this;
        }

        ~ClaimedSlotLease() noexcept {
            release();
        }

        bool owns_slot() const noexcept { return m_owns_slot; }
        bool owns_ssl_gate() const noexcept { return m_ssl_gate != nullptr; }

        void attach_locked(WsWriterImpl* writer,
                           galay::kernel::AsyncMutex* mutex) noexcept {
            m_writer = writer;
            m_mutex = mutex;
            if (m_writer != nullptr) {
                m_owns_slot = true;
            }
        }

        void attach_ssl_gate(detail::WsSslIoGate* ssl_gate) noexcept {
            m_ssl_gate = ssl_gate;
        }

        void mark_pending_prepared() noexcept {
            m_pending_prepared = true;
        }

        void mark_completed() noexcept {
            m_pending_prepared = false;
        }

        void release() noexcept {
            if (m_pending_prepared && m_writer != nullptr) {
                bool should_poison = (m_writer->sent_bytes() > 0 && m_writer->get_remaining_bytes() > 0);
#ifdef GALAY_SSL_FEATURE_ENABLED
                if constexpr (is_ws_writer_ssl_socket_v<SocketType>) {
                    if (m_writer->socket() != nullptr && m_writer->socket()->engine() != nullptr &&
                        m_writer->socket()->engine()->pending_encrypted_output() > 0) {
                        m_writer->socket()->engine()->mark_write_corrupted();
                        should_poison = true;
                    }
                }
#endif
                if (should_poison) {
                    m_writer->mark_write_poisoned();
                }
                m_writer->reset_pending_state();
                m_pending_prepared = false;
            }
#ifdef GALAY_SSL_FEATURE_ENABLED
            if (m_ssl_gate != nullptr) {
                auto* gate = std::exchange(m_ssl_gate, nullptr);
                gate->finish_write();
            }
#else
            m_ssl_gate = nullptr;
#endif
            m_owns_slot = false;
            if (m_mutex != nullptr) {
                m_mutex->unlock();
                m_mutex = nullptr;
            }
            m_writer = nullptr;
        }

    private:
        WsWriterImpl* m_writer = nullptr;
        galay::kernel::AsyncMutex* m_mutex = nullptr;
        detail::WsSslIoGate* m_ssl_gate = nullptr;
        bool m_owns_slot = false;
        bool m_pending_prepared = false;
    };

    using DeferredSendPayload = std::variant<std::monostate,
                                             WsFrame,
                                             WsFrameView,
                                             std::span<const WsFrameView>,
                                             std::span<const WsFrame>>;

    /**
     * @brief 构造函数
     * @param setting 写入器配置
     * @param socket Socket 引用
     */
    class SendOperation {
    public:
        using ResultType = std::expected<bool, WsError>;
        using DeferredPayload = DeferredSendPayload;
        using DirectSendAwaitable = decltype(
            detail::build_send_awaitable(std::declval<SocketType&>(), std::declval<WsWriterImpl&>()));
        using DirectTimedSendAwaitable = decltype(
            detail::build_send_awaitable(std::declval<SocketType&>(), std::declval<WsWriterImpl&>())
                .timeout(std::chrono::milliseconds{}));

        class Awaiter {
        public:
            using TaskType = galay::kernel::Task<ResultType>;
            using InnerTaskAwaiter = decltype(std::declval<TaskType>().operator co_await());

            struct ImmediateErrorState {
                WsError error;
                explicit ImmediateErrorState(WsError err) noexcept
                    : error(std::move(err)) {}
            };

            struct DirectState {
                ClaimedSlotLease lease;
                std::optional<DirectSendAwaitable> inner;
                bool inner_armed = false;
                bool inner_completed = false;

                DirectState() noexcept = default;

                DirectState(WsWriterImpl* w, ClaimedSlotLease claimed_lease)
                    : lease(std::move(claimed_lease))
                    , inner(std::in_place, detail::build_send_awaitable(*w->m_socket, *w)) {}

                DirectState(const DirectState&) = delete;
                DirectState& operator=(const DirectState&) = delete;

                DirectState(DirectState&& other) noexcept
                    : lease(std::move(other.lease))
                    , inner(std::move(other.inner))
                    , inner_armed(std::exchange(other.inner_armed, false))
                    , inner_completed(std::exchange(other.inner_completed, false)) {}

                ~DirectState() noexcept {
                    teardown();
                }

                void teardown() noexcept {
                    if (inner.has_value()) {
                        if (inner_armed && !inner_completed) {
                            if constexpr (requires(DirectSendAwaitable& op) { op.on_completed(); }) {
                                inner->on_completed();
                            }
                            inner_completed = true;
                        }
                        inner.reset();
                    }
                    lease.release();
                }
            };

            struct DirectTimedState {
                ClaimedSlotLease lease;
                std::optional<DirectTimedSendAwaitable> inner;
                bool inner_armed = false;
                bool inner_completed = false;

                DirectTimedState(WsWriterImpl* w,
                                 ClaimedSlotLease claimed_lease,
                                 std::chrono::milliseconds timeout_ms)
                    : lease(std::move(claimed_lease))
                    , inner(std::in_place,
                            detail::build_send_awaitable(*w->m_socket, *w).timeout(timeout_ms)) {}

                DirectTimedState(const DirectTimedState&) = delete;
                DirectTimedState& operator=(const DirectTimedState&) = delete;

                DirectTimedState(DirectTimedState&& other) noexcept
                    : lease(std::move(other.lease))
                    , inner(std::move(other.inner))
                    , inner_armed(std::exchange(other.inner_armed, false))
                    , inner_completed(std::exchange(other.inner_completed, false)) {}

                ~DirectTimedState() noexcept {
                    teardown();
                }

                void teardown() noexcept {
                    if (inner.has_value()) {
                        if (inner_armed && !inner_completed) {
                            if (inner->m_using_inline_timer) {
                                inner->m_inline_timer.cancel_on_owner();
                            } else if (inner->m_timer) {
                                inner->m_timer->cancel();
                            }
                            if constexpr (requires(DirectSendAwaitable& op) { op.on_completed(); }) {
                                inner->m_inner.on_completed();
                            }
                            inner_completed = true;
                        }
                        inner.reset();
                    }
                    lease.release();
                }
            };

            explicit Awaiter(std::in_place_type_t<ImmediateErrorState>, WsError err) noexcept
                : m_state(std::in_place_type<ImmediateErrorState>, std::move(err)) {}

            explicit Awaiter(std::in_place_type_t<DirectState>) noexcept
                : m_state(std::in_place_type<DirectState>) {}

            explicit Awaiter(std::in_place_type_t<DirectState>,
                             WsWriterImpl* w,
                             ClaimedSlotLease claimed_lease) noexcept
                : m_state(std::in_place_type<DirectState>, w, std::move(claimed_lease)) {}

            explicit Awaiter(std::in_place_type_t<DirectTimedState>,
                             WsWriterImpl* w,
                             ClaimedSlotLease claimed_lease,
                             std::chrono::milliseconds timeout_ms) noexcept
                : m_state(std::in_place_type<DirectTimedState>,
                          w,
                          std::move(claimed_lease),
                          timeout_ms) {}

            explicit Awaiter(TaskType task)
                : m_state(std::in_place_type<InnerTaskAwaiter>, std::move(task).operator co_await()) {}

            bool await_ready() noexcept {
                if (std::holds_alternative<ImmediateErrorState>(m_state)) {
                    return true;
                }
                if (auto* direct = std::get_if<DirectState>(&m_state)) {
                    return !direct->inner.has_value();
                }
                if (auto* timed = std::get_if<DirectTimedState>(&m_state)) {
                    return !timed->inner.has_value();
                }
                return std::get<InnerTaskAwaiter>(m_state).await_ready();
            }

            template<typename Promise>
            std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> handle) {
                if (std::holds_alternative<ImmediateErrorState>(m_state)) {
                    return handle;
                }
                if (auto* direct = std::get_if<DirectState>(&m_state)) {
                    if (!direct->inner.has_value() || direct->inner->await_ready()) {
                        return handle;
                    }
                    direct->inner_armed = true;
                    using SuspendResult = decltype(direct->inner->await_suspend(handle));
                    if constexpr (std::is_same_v<SuspendResult, bool>) {
                        if (direct->inner->await_suspend(handle)) {
                            return std::noop_coroutine();
                        }
                        return handle;
                    } else if constexpr (std::is_void_v<SuspendResult>) {
                        direct->inner->await_suspend(handle);
                        return std::noop_coroutine();
                    } else {
                        return direct->inner->await_suspend(handle);
                    }
                }
                if (auto* timed = std::get_if<DirectTimedState>(&m_state)) {
                    if (!timed->inner.has_value() || timed->inner->await_ready()) {
                        return handle;
                    }
                    timed->inner_armed = true;
                    if (timed->inner->await_suspend(handle)) {
                        return std::noop_coroutine();
                    }
                    return handle;
                }
                return std::get<InnerTaskAwaiter>(m_state).await_suspend(handle);
            }

            ResultType await_resume() {
                if (auto* immediate_err = std::get_if<ImmediateErrorState>(&m_state)) {
                    return std::unexpected(std::move(immediate_err->error));
                }
                if (auto* direct = std::get_if<DirectState>(&m_state)) {
                    direct->inner_completed = true;
                    ResultType send_res = true;
                    if (direct->inner.has_value()) {
                        send_res = direct->inner->await_resume();
                    }
                    if (send_res && *send_res) {
                        direct->lease.mark_completed();
                    }
                    direct->inner.reset();
                    direct->lease.release();
                    return send_res;
                }
                if (auto* timed = std::get_if<DirectTimedState>(&m_state)) {
                    timed->inner_completed = true;
                    ResultType send_res = true;
                    if (timed->inner.has_value()) {
                        send_res = timed->inner->await_resume();
                    }
                    if (send_res && *send_res) {
                        timed->lease.mark_completed();
                    }
                    timed->inner.reset();
                    timed->lease.release();
                    return send_res;
                }
                auto task_result = std::get<InnerTaskAwaiter>(m_state).await_resume();
                if (!task_result) {
                    return std::unexpected(WsError(
                        kWsSendError,
                        std::string(task_result.error().message())));
                }
                return std::move(task_result.value());
            }

        private:
            std::variant<ImmediateErrorState, DirectState, DirectTimedState, InnerTaskAwaiter> m_state;
        };

        explicit SendOperation(WsError immediate_error) noexcept
            : m_immediate_error(std::move(immediate_error)) {}

        explicit SendOperation(bool immediate_done) noexcept
            : m_immediate_done(immediate_done) {}

        SendOperation(WsWriterImpl* writer,
                      ClaimedSlotLease lease,
                      DeferredPayload deferred = std::monostate{}) noexcept
            : m_writer(writer)
            , m_lease(std::move(lease))
            , m_deferred(std::move(deferred)) {}

        SendOperation(const SendOperation&) = delete;
        SendOperation& operator=(const SendOperation&) = delete;

        SendOperation(SendOperation&& other) noexcept
            : m_writer(std::exchange(other.m_writer, nullptr))
            , m_lease(std::move(other.m_lease))
            , m_deferred(std::move(other.m_deferred))
            , m_timeout(other.m_timeout)
            , m_immediate_error(std::move(other.m_immediate_error))
            , m_immediate_done(std::exchange(other.m_immediate_done, false)) {
            other.m_deferred = std::monostate{};
        }

        SendOperation& operator=(SendOperation&& other) noexcept {
            if (this != &other) {
                release_unawaited_slot();
                m_writer = std::exchange(other.m_writer, nullptr);
                m_lease = std::move(other.m_lease);
                m_deferred = std::move(other.m_deferred);
                other.m_deferred = std::monostate{};
                m_timeout = other.m_timeout;
                m_immediate_error = std::move(other.m_immediate_error);
                m_immediate_done = std::exchange(other.m_immediate_done, false);
            }
            return *this;
        }

        ~SendOperation() noexcept {
            release_unawaited_slot();
        }

        bool await_ready() const noexcept {
            if (m_immediate_error.has_value() || m_immediate_done) {
                return true;
            }
            return m_writer != nullptr &&
                   m_lease.owns_slot() &&
                   m_writer->get_remaining_bytes() == 0 &&
                   std::holds_alternative<std::monostate>(m_deferred);
        }

        SendOperation& timeout(std::chrono::milliseconds timeout_ms) & noexcept {
            m_timeout = timeout_ms;
            return *this;
        }

        SendOperation timeout(std::chrono::milliseconds timeout_ms) && noexcept {
            m_timeout = timeout_ms;
            return std::move(*this);
        }

        Awaiter operator co_await() & { return build_awaiter(); }
        Awaiter operator co_await() && { return build_awaiter(); }

    private:
        Awaiter build_awaiter() {
            if (m_immediate_error.has_value()) {
                WsError err = std::move(*m_immediate_error);
                m_immediate_error.reset();
                return Awaiter(std::in_place_type<typename Awaiter::ImmediateErrorState>,
                               std::move(err));
            }
            if (m_immediate_done) {
                return Awaiter(std::in_place_type<typename Awaiter::DirectState>);
            }
            auto lease = std::move(m_lease);
            if (std::holds_alternative<std::monostate>(m_deferred) &&
                m_writer != nullptr &&
                lease.owns_slot()) {
                if (!m_timeout.has_value()) {
                    return Awaiter(std::in_place_type<typename Awaiter::DirectState>,
                                   m_writer, std::move(lease));
                }
                return Awaiter(std::in_place_type<typename Awaiter::DirectTimedState>,
                               m_writer, std::move(lease), *m_timeout);
            }
            DeferredPayload deferred = std::move(m_deferred);
            m_deferred = std::monostate{};
            return Awaiter(m_writer->execute_send(
                std::move(lease), std::move(deferred), m_timeout));
        }

        void release_unawaited_slot() noexcept {
            m_lease.release();
        }

        WsWriterImpl* m_writer = nullptr;
        ClaimedSlotLease m_lease;
        DeferredPayload m_deferred;
        std::optional<std::chrono::milliseconds> m_timeout;
        std::optional<WsError> m_immediate_error;
        bool m_immediate_done = false;
    };

    WsWriterImpl(const WsWriterSetting& setting, SocketType& socket)
        : m_setting(setting)
        , m_socket(&socket)
        , m_owned_write_mutex(std::make_unique<galay::kernel::AsyncMutex>())
        , m_write_mutex(m_owned_write_mutex.get())
        , m_write_poisoned(std::make_shared<std::atomic<bool>>(false))
        , m_remaining_bytes(0)
    {
        m_writev_cursor.reserve(2);
    }

    WsWriterImpl(const WsWriterSetting& setting, SocketType& socket, std::nullptr_t)
        : WsWriterImpl(setting, socket) {}

    WsWriterImpl(const WsWriterSetting& setting,
                 SocketType& socket,
                 galay::kernel::AsyncMutex* write_mutex,
                 std::shared_ptr<std::atomic<bool>> write_poisoned = nullptr,
                 std::shared_ptr<detail::WsSslIoGate> ssl_io_gate = nullptr)
        : m_setting(setting)
        , m_socket(&socket)
        , m_owned_write_mutex(write_mutex == nullptr
                                  ? std::make_unique<galay::kernel::AsyncMutex>()
                                  : nullptr)
        , m_write_mutex(write_mutex != nullptr ? write_mutex : m_owned_write_mutex.get())
        , m_write_poisoned(write_poisoned != nullptr
                               ? std::move(write_poisoned)
                               : std::make_shared<std::atomic<bool>>(false))
        , m_ssl_io_gate(std::move(ssl_io_gate))
        , m_remaining_bytes(0)
    {
        m_writev_cursor.reserve(2);
    }

    WsWriterImpl(const WsWriterSetting& setting,
                 SocketType& socket,
                 std::shared_ptr<galay::kernel::AsyncMutex> write_mutex,
                 std::shared_ptr<std::atomic<bool>> write_poisoned = nullptr,
                 std::shared_ptr<detail::WsSslIoGate> ssl_io_gate = nullptr)
        : m_setting(setting)
        , m_socket(&socket)
        , m_owned_write_mutex(write_mutex == nullptr
                                  ? std::make_unique<galay::kernel::AsyncMutex>()
                                  : nullptr)
        , m_shared_write_mutex(std::move(write_mutex))
        , m_write_mutex(m_shared_write_mutex != nullptr
                            ? m_shared_write_mutex.get()
                            : m_owned_write_mutex.get())
        , m_write_poisoned(write_poisoned != nullptr
                               ? std::move(write_poisoned)
                               : std::make_shared<std::atomic<bool>>(false))
        , m_ssl_io_gate(std::move(ssl_io_gate))
        , m_remaining_bytes(0)
    {
        m_writev_cursor.reserve(2);
    }

private:
    WsWriterImpl(const WsWriterImpl&) = delete;
    WsWriterImpl& operator=(const WsWriterImpl&) = delete;
public:

    /**
     * @brief 移动构造，保留 pending 发送进度
     * @param other 源对象
     * @details TCP writev 游标保存的是指向本对象缓冲区的 iovec，移动后会
     *          重新绑定到新对象的 header/payload 存储。
     */
    WsWriterImpl(WsWriterImpl&& other) noexcept
        : m_setting(other.m_setting)
        , m_socket(other.m_socket)
        , m_remaining_bytes(0)
    {
        move_from(std::move(other));
    }

    /**
     * @brief 移动赋值，保留 pending 发送进度
     * @param other 源对象
     * @return 当前对象引用
     * @details 与移动构造一样会重新绑定 TCP writev 游标到当前对象。
     */
    WsWriterImpl& operator=(WsWriterImpl&& other) noexcept {
        if (this == &other) {
            return *this;
        }
        move_from(std::move(other));
        return *this;
    }

    SendOperation send_text(const std::string& text, bool fin = true) {
        return begin_payload_send(WsOpcode::Text, text, fin);
    }

    SendOperation send_text(std::string&& text, bool fin = true) {
        return begin_payload_send(WsOpcode::Text, std::move(text), fin);
    }

    /**
     * @brief 发送借用视图文本帧（零拷贝 writev，调用方需保证视图底层存储在 co_await 完成前有效）
     */
    template<std::same_as<std::string_view> View>
    SendOperation send_text(View text, bool fin = true) {
        return begin_frame_view_send(WsFrameView{WsOpcode::Text, fin, text});
    }

    SendOperation send_binary(const std::string& data, bool fin = true) {
        return begin_payload_send(WsOpcode::Binary, data, fin);
    }

    SendOperation send_binary(std::string&& data, bool fin = true) {
        return begin_payload_send(WsOpcode::Binary, std::move(data), fin);
    }

    /**
     * @brief 发送借用视图二进制帧（零拷贝 writev，调用方需保证视图底层存储在 co_await 完成前有效）
     */
    template<std::same_as<std::string_view> View>
    SendOperation send_binary(View data, bool fin = true) {
        return begin_frame_view_send(WsFrameView{WsOpcode::Binary, fin, data});
    }

    SendOperation send_ping(const std::string& data = "") {
        return begin_frame_send(WsFrameParser::create_ping_frame(data));
    }

    template<std::same_as<std::string_view> View>
    SendOperation send_ping(View data) {
        return begin_frame_view_send(WsFrameView{WsOpcode::Ping, true, data});
    }

    SendOperation send_pong(const std::string& data = "") {
        return begin_frame_send(WsFrameParser::create_pong_frame(data));
    }

    template<std::same_as<std::string_view> View>
    SendOperation send_pong(View data) {
        return begin_frame_view_send(WsFrameView{WsOpcode::Pong, true, data});
    }

    SendOperation send_close(WsCloseCode code = WsCloseCode::Normal, const std::string& reason = "") {
        return begin_frame_send(WsFrameParser::create_close_frame(code, reason));
    }

    template<std::same_as<std::string_view> View>
    SendOperation send_close(WsCloseCode code, View reason) {
        if (2 + reason.size() > 125) {
            m_operation_counters.send_awaitables_started.fetch_add(1, std::memory_order_relaxed);
            return SendOperation(WsError(kWsControlFrameTooLarge));
        }
        std::string payload;
        payload.resize(2 + reason.size());
        const uint16_t raw_code = static_cast<uint16_t>(code);
        payload[0] = static_cast<char>((raw_code >> 8) & 0xFFU);
        payload[1] = static_cast<char>(raw_code & 0xFFU);
        if (!reason.empty()) {
            std::memcpy(payload.data() + 2, reason.data(), reason.size());
        }
        return begin_payload_send(WsOpcode::Close, std::move(payload), true);
    }

    SendOperation send_frame(const WsFrame& frame) {
        return begin_frame_send(frame);
    }

    SendOperation send_frame(WsFrame&& frame) {
        return begin_frame_send(std::move(frame));
    }

    /**
     * @brief 发送借用视图帧（调用方需保证 frame.payload 底层存储在 co_await 完成前有效）
     */
    SendOperation send_frame(WsFrameView frame) {
        return begin_frame_view_send(frame);
    }

    /**
     * @brief 批量发送零拷贝帧视图（单次锁抢占 + TCP writev 聚合/零拷贝写出，或 SSL 单缓冲一次写出）
     * @note 调用方需保证 frames span 及各 payload 底层存储在 co_await 完成前保持有效
     */
    SendOperation send_frames(std::span<const WsFrameView> frames) {
        return begin_frames_batch_send(frames);
    }

    /**
     * @brief 批量发送帧数组（单次锁抢占 + TCP writev 聚合/零拷贝写出，或 SSL 单缓冲一次写出）
     * @note 调用方需保证 frames span 在 co_await 完成前保持有效
     */
    SendOperation send_frames(std::span<const WsFrame> frames) {
        return begin_frames_batch_send(frames);
    }

    void prepare_ssl_message(WsOpcode opcode, std::string_view payload, bool fin = true) {
        reset_pending_state();
        WsFrameParser::encode_message_into(m_buffer, opcode, payload, fin, m_setting.use_mask);
        m_remaining_bytes = m_buffer.size();
    }

    void prepare_ssl_message(WsOpcode opcode, std::string&& payload, bool fin = true) {
        reset_pending_state();
        WsFrameParser::encode_message_into(m_buffer, opcode, std::move(payload), fin, m_setting.use_mask);
        m_remaining_bytes = m_buffer.size();
    }

private:
    static WsOpcode batch_item_opcode(const WsFrameView& frame) noexcept { return frame.opcode; }
    static WsOpcode batch_item_opcode(const WsFrame& frame) noexcept { return frame.header.opcode; }
    static bool batch_item_fin(const WsFrameView& frame) noexcept { return frame.fin; }
    static bool batch_item_fin(const WsFrame& frame) noexcept { return frame.header.fin; }
    static bool batch_item_rsv1(const WsFrameView&) noexcept { return false; }
    static bool batch_item_rsv1(const WsFrame& frame) noexcept { return frame.header.rsv1; }
    static bool batch_item_rsv2(const WsFrameView&) noexcept { return false; }
    static bool batch_item_rsv2(const WsFrame& frame) noexcept { return frame.header.rsv2; }
    static bool batch_item_rsv3(const WsFrameView&) noexcept { return false; }
    static bool batch_item_rsv3(const WsFrame& frame) noexcept { return frame.header.rsv3; }
    static std::string_view batch_item_payload(const WsFrameView& frame) noexcept { return frame.payload; }
    static std::string_view batch_item_payload(const WsFrame& frame) noexcept { return frame.payload; }

    static std::optional<WsError> validate_outbound_frame(WsOpcode opcode,
                                                          bool fin,
                                                          std::string_view payload) {
        if (is_control_frame(opcode)) {
            if (!fin) {
                return WsError(kWsControlFrameFragmented);
            }
            if (payload.size() > 125) {
                return WsError(kWsControlFrameTooLarge);
            }
            if (opcode == WsOpcode::Close) {
                if (auto valid = WsFrameParser::validate_close_payload(payload); !valid) {
                    return std::move(valid.error());
                }
            }
        }
        return std::nullopt;
    }

    bool try_claim_direct_slot(galay::kernel::AsyncMutex*& claimed_mutex,
                               detail::WsSslIoGate*& claimed_ssl_gate) noexcept {
        claimed_ssl_gate = nullptr;
        if (m_write_mutex == nullptr) {
            return false;
        }
        if (!m_write_mutex->try_lock()) {
            return false;
        }
#ifdef GALAY_SSL_FEATURE_ENABLED
        if constexpr (is_ws_writer_ssl_socket_v<SocketType>) {
            if (m_ssl_io_gate != nullptr) {
                if (!m_ssl_io_gate->try_acquire_for_write()) {
                    m_write_mutex->unlock();
                    return false;
                }
                claimed_ssl_gate = m_ssl_io_gate.get();
            }
        }
#endif
        claimed_mutex = m_write_mutex;
        return true;
    }

    static constexpr const char* kPoisonedWriteErrorMsg =
        "WebSocket write stream poisoned after partial frame abort";

    std::optional<WsError> precheck_outbound_frame(WsOpcode opcode,
                                                   bool fin,
                                                   std::string_view payload) const {
        if (auto invalid = validate_outbound_frame(opcode, fin, payload); invalid.has_value()) {
            return invalid;
        }
        if (is_write_poisoned()) {
            return WsError(kWsSendError, kPoisonedWriteErrorMsg);
        }
        return std::nullopt;
    }

    template<typename Payload>
    static WsFrame make_payload_frame(WsOpcode opcode, Payload&& payload, bool fin) {
        WsFrame frame;
        frame.header.fin = fin;
        frame.header.opcode = opcode;
        frame.payload = std::forward<Payload>(payload);
        frame.header.payload_length = frame.payload.size();
        return frame;
    }

    template<typename Payload>
    SendOperation begin_payload_send(WsOpcode opcode, Payload&& payload, bool fin) {
        m_operation_counters.send_awaitables_started.fetch_add(1, std::memory_order_relaxed);
        if (auto err = precheck_outbound_frame(opcode, fin, payload); err.has_value()) {
            return SendOperation(std::move(*err));
        }
        galay::kernel::AsyncMutex* claimed_mutex = nullptr;
        detail::WsSslIoGate* claimed_ssl_gate = nullptr;
        if (!try_claim_direct_slot(claimed_mutex, claimed_ssl_gate)) {
            return SendOperation(this,
                                 ClaimedSlotLease{},
                                 make_payload_frame(opcode, std::forward<Payload>(payload), fin));
        }
        ClaimedSlotLease lease(this, claimed_mutex, true, true, claimed_ssl_gate);
        reset_pending_state();
        if constexpr (!is_tcp_socket_v<SocketType>) {
            prepare_ssl_message(opcode, std::forward<Payload>(payload), fin);
        } else if (!try_prepare_common_tcp_frame(opcode, std::forward<Payload>(payload), fin)) {
            prepare_send_frame(make_payload_frame(opcode, std::forward<Payload>(payload), fin));
        }
        return SendOperation(this, std::move(lease));
    }

    template<typename FrameArg>
    SendOperation begin_frame_send(FrameArg&& frame) {
        m_operation_counters.send_awaitables_started.fetch_add(1, std::memory_order_relaxed);
        if (auto err = precheck_outbound_frame(frame.header.opcode, frame.header.fin, frame.payload);
            err.has_value()) {
            return SendOperation(std::move(*err));
        }
        galay::kernel::AsyncMutex* claimed_mutex = nullptr;
        detail::WsSslIoGate* claimed_ssl_gate = nullptr;
        if (!try_claim_direct_slot(claimed_mutex, claimed_ssl_gate)) {
            return SendOperation(this,
                                 ClaimedSlotLease{},
                                 WsFrame(std::forward<FrameArg>(frame)));
        }
        ClaimedSlotLease lease(this, claimed_mutex, true, true, claimed_ssl_gate);
        reset_pending_state();
        prepare_send_frame(std::forward<FrameArg>(frame));
        return SendOperation(this, std::move(lease));
    }

    SendOperation begin_frame_view_send(WsFrameView frame) {
        m_operation_counters.send_awaitables_started.fetch_add(1, std::memory_order_relaxed);
        if (auto err = precheck_outbound_frame(frame.opcode, frame.fin, frame.payload); err.has_value()) {
            return SendOperation(std::move(*err));
        }
        galay::kernel::AsyncMutex* claimed_mutex = nullptr;
        detail::WsSslIoGate* claimed_ssl_gate = nullptr;
        if (!try_claim_direct_slot(claimed_mutex, claimed_ssl_gate)) {
            return SendOperation(this, ClaimedSlotLease{}, frame);
        }
        ClaimedSlotLease lease(this, claimed_mutex, true, true, claimed_ssl_gate);
        reset_pending_state();
        prepare_send_frame_view(frame);
        return SendOperation(this, std::move(lease));
    }

    template<typename FrameItem>
    SendOperation begin_frames_batch_send(std::span<const FrameItem> frames) {
        m_operation_counters.send_awaitables_started.fetch_add(1, std::memory_order_relaxed);
        for (const auto& item : frames) {
            if (auto invalid = validate_outbound_frame(
                    batch_item_opcode(item),
                    batch_item_fin(item),
                    batch_item_payload(item));
                invalid.has_value()) {
                return SendOperation(std::move(*invalid));
            }
        }
        if (is_write_poisoned()) {
            return SendOperation(WsError(kWsSendError, kPoisonedWriteErrorMsg));
        }
        if (frames.empty()) {
            return SendOperation(true);
        }
        galay::kernel::AsyncMutex* claimed_mutex = nullptr;
        detail::WsSslIoGate* claimed_ssl_gate = nullptr;
        if (!try_claim_direct_slot(claimed_mutex, claimed_ssl_gate)) {
            return SendOperation(this, ClaimedSlotLease{}, frames);
        }
        ClaimedSlotLease lease(this, claimed_mutex, true, true, claimed_ssl_gate);
        reset_pending_state();
        prepare_send_frames_batch(frames);
        return SendOperation(this, std::move(lease));
    }

    auto make_send_awaitable() {
        return detail::build_send_awaitable(*m_socket, *this);
    }

    galay::kernel::Task<std::expected<bool, WsError>> execute_send(
        ClaimedSlotLease lease,
        DeferredSendPayload deferred,
        std::optional<std::chrono::milliseconds> timeout_ms)
    {
        if (m_write_mutex == nullptr) {
            m_owned_write_mutex = std::make_unique<galay::kernel::AsyncMutex>();
            m_write_mutex = m_owned_write_mutex.get();
        }
        auto* mutex = m_write_mutex;

        std::optional<std::chrono::steady_clock::time_point> deadline;
        if (timeout_ms.has_value()) {
            deadline = std::chrono::steady_clock::now() + *timeout_ms;
        }

        if constexpr (is_ws_writer_ssl_socket_v<SocketType>) {
            if (m_ssl_io_gate != nullptr && !m_ssl_io_gate->claim_or_match_current_io_scheduler()) {
                lease.release();
                co_return std::unexpected(WsError(
                    kWsSendError, "WebSocket SSL write must run on the connection's owner IO scheduler"));
            }
        }

        bool waited_for_lock = false;
        if (!lease.owns_slot()) {
            waited_for_lock = true;
            std::expected<void, galay::kernel::IOError> lock_res{};
            if (timeout_ms.has_value()) {
                lock_res = co_await mutex->lock().timeout(*timeout_ms);
            } else {
                lock_res = co_await mutex->lock();
            }
            if (!lock_res) {
                const bool timed_out =
                    galay::kernel::IOError::contains(lock_res.error().code(), galay::kernel::kTimeout);
                co_return std::unexpected(WsError(
                    timed_out ? kWsTimeout : kWsSendError,
                    lock_res.error().message()));
            }
            lease.attach_locked(this, mutex);
        }

        if (is_write_poisoned()) {
            lease.release();
            co_return std::unexpected(WsError(
                kWsSendError, "WebSocket write stream poisoned after partial frame abort"));
        }

#ifdef GALAY_SSL_FEATURE_ENABLED
        if constexpr (is_ws_writer_ssl_socket_v<SocketType>) {
            if (m_ssl_io_gate != nullptr && !lease.owns_ssl_gate()) {
                while (!m_ssl_io_gate->try_acquire_for_write()) {
                    galay::kernel::AsyncWaiter<void> gate_waiter;
                    m_ssl_io_gate->waiting_writer = &gate_waiter;
                    struct WaitingWriterReset {
                        detail::WsSslIoGate* gate;
                        ~WaitingWriterReset() noexcept {
                            if (gate != nullptr) {
                                gate->waiting_writer = nullptr;
                            }
                        }
                    } reset_guard{m_ssl_io_gate.get()};

                    std::expected<void, galay::kernel::IOError> wait_res{};
                    constexpr auto kGateRetrySlice = std::chrono::milliseconds(5);
                    if (timeout_ms.has_value() && deadline.has_value()) {
                        const auto now = std::chrono::steady_clock::now();
                        if (now >= *deadline) {
                            lease.release();
                            co_return std::unexpected(WsError(kWsTimeout, "Send timeout"));
                        }
                        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                            *deadline - now + std::chrono::nanoseconds(999'999));
                        const auto wait_budget = std::min(remaining, kGateRetrySlice);
                        wait_res = co_await gate_waiter.wait().timeout(wait_budget);
                    } else {
                        wait_res = co_await gate_waiter.wait().timeout(kGateRetrySlice);
                    }
                    if (!wait_res) {
                        const bool timed_out =
                            galay::kernel::IOError::contains(wait_res.error().code(), galay::kernel::kTimeout);
                        if (timed_out) {
                            if (deadline.has_value() && std::chrono::steady_clock::now() >= *deadline) {
                                lease.release();
                                co_return std::unexpected(WsError(kWsTimeout, "Send timeout"));
                            }
                            waited_for_lock = true;
                            continue;
                        }
                        lease.release();
                        co_return std::unexpected(WsError(
                            kWsSendError,
                            wait_res.error().message()));
                    }
                    waited_for_lock = true;
                }
                lease.attach_ssl_gate(m_ssl_io_gate.get());
                if (is_write_poisoned()) {
                    lease.release();
                    co_return std::unexpected(WsError(
                        kWsSendError, "WebSocket write stream poisoned after partial frame abort"));
                }
            }
        }
#endif

        if (!std::holds_alternative<std::monostate>(deferred)) {
            lease.mark_pending_prepared();
            reset_pending_state();
            if (auto* owned_frame = std::get_if<WsFrame>(&deferred)) {
                prepare_send_frame(std::move(*owned_frame));
            } else if (auto* view_frame = std::get_if<WsFrameView>(&deferred)) {
                prepare_send_frame_view(*view_frame);
            } else if (auto* view_batch = std::get_if<std::span<const WsFrameView>>(&deferred)) {
                prepare_send_frames_batch(*view_batch);
            } else if (auto* frame_batch = std::get_if<std::span<const WsFrame>>(&deferred)) {
                prepare_send_frames_batch(*frame_batch);
            }
        }

        using SendAwaitableT = decltype(make_send_awaitable());
        std::expected<bool, WsError> send_res = false;
        if (timeout_ms.has_value()) {
            std::chrono::milliseconds send_budget = *timeout_ms;
            if (waited_for_lock && deadline.has_value()) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= *deadline) {
                    lease.release();
                    co_return std::unexpected(WsError(kWsTimeout, "Send timeout"));
                }
                send_budget = std::chrono::duration_cast<std::chrono::milliseconds>(
                    *deadline - now + std::chrono::nanoseconds(999'999));
            }
            auto timed_send = make_send_awaitable().timeout(send_budget);
            struct TimedSendCleanup {
                decltype(timed_send)* op = nullptr;
                ~TimedSendCleanup() noexcept {
                    if (op != nullptr) {
                        if (op->m_using_inline_timer) {
                            op->m_inline_timer.cancel_on_owner();
                        } else if (op->m_timer) {
                            op->m_timer->cancel();
                        }
                        if constexpr (requires(SendAwaitableT& inner) { inner.on_completed(); }) {
                            op->m_inner.on_completed();
                        }
                    }
                }
            } cleanup{&timed_send};
            send_res = co_await timed_send;
            cleanup.op = nullptr;
        } else {
            auto send_op = make_send_awaitable();
            struct DirectSendCleanup {
                SendAwaitableT* op = nullptr;
                ~DirectSendCleanup() noexcept {
                    if (op != nullptr) {
                        if constexpr (requires(SendAwaitableT& inner) { inner.on_completed(); }) {
                            op->on_completed();
                        }
                    }
                }
            } cleanup{&send_op};
            send_res = co_await send_op;
            cleanup.op = nullptr;
        }

        if (send_res && *send_res) {
            lease.mark_completed();
        }
        lease.release();
        co_return send_res;
    }

    void move_from(WsWriterImpl&& other) noexcept {
        const auto old_hdr_begin = reinterpret_cast<std::uintptr_t>(other.m_buffer.data());
        const size_t old_hdr_size = other.m_buffer.size();
        const auto old_pay_begin = reinterpret_cast<std::uintptr_t>(other.m_payload_buffer.data());
        const size_t old_pay_size = other.m_payload_buffer.size();

        m_setting = other.m_setting;
        m_socket = other.m_socket;
        m_owned_write_mutex = std::move(other.m_owned_write_mutex);
        m_shared_write_mutex = std::move(other.m_shared_write_mutex);
        m_write_mutex = std::exchange(other.m_write_mutex, nullptr);
        m_write_poisoned = other.m_write_poisoned;
        m_ssl_io_gate = std::move(other.m_ssl_io_gate);
        m_buffer = std::move(other.m_buffer);
        m_payload_buffer = std::move(other.m_payload_buffer);
        m_writev_cursor = std::move(other.m_writev_cursor);
        m_sent_bytes = other.m_sent_bytes;
        m_operation_counters = other.m_operation_counters;
        m_fast_path_counters = other.m_fast_path_counters;
        for (size_t i = 0; i < sizeof(m_masking_key); ++i) {
            m_masking_key[i] = other.m_masking_key[i];
        }

        struct iovec* iovs = m_writev_cursor.data();
        const size_t iov_count = m_writev_cursor.count();
        for (size_t i = 0; i < iov_count; ++i) {
            if (iovs[i].iov_base == nullptr || iovs[i].iov_len == 0) {
                continue;
            }
            const auto current = reinterpret_cast<std::uintptr_t>(iovs[i].iov_base);
            if (old_hdr_size > 0 &&
                current >= old_hdr_begin &&
                current < old_hdr_begin + old_hdr_size) {
                const size_t offset = static_cast<size_t>(current - old_hdr_begin);
                iovs[i].iov_base = m_buffer.data() + offset;
            } else if (old_pay_size > 0 &&
                       current >= old_pay_begin &&
                       current < old_pay_begin + old_pay_size) {
                const size_t offset = static_cast<size_t>(current - old_pay_begin);
                iovs[i].iov_base = m_payload_buffer.data() + offset;
            }
        }
        m_remaining_bytes = !m_writev_cursor.empty()
            ? m_writev_cursor.remaining_bytes()
            : other.m_remaining_bytes;
        other.reset_pending_state();
    }

    static constexpr bool can_use_common_tcp_fast_path(WsOpcode opcode, bool fin) {
        return fin && (opcode == WsOpcode::Text || opcode == WsOpcode::Binary);
    }

    static constexpr bool can_use_common_tcp_frame_fast_path(const WsFrameHeader& header) {
        return can_use_common_tcp_fast_path(header.opcode, header.fin) &&
               !header.rsv1 && !header.rsv2 && !header.rsv3;
    }

    template<typename Payload>
    bool try_prepare_common_tcp_frame(WsOpcode opcode, Payload&& payload, bool fin) {
        if constexpr (!is_tcp_socket_v<SocketType>) {
            return false;
        } else {
            if (!can_use_common_tcp_fast_path(opcode, fin)) {
                return false;
            }
            prepare_common_tcp_frame_header(opcode, payload.size());
            m_payload_buffer = std::forward<Payload>(payload);
            finalize_writev_buffers(true);
            return true;
        }
    }

    template<typename FrameArg>
    bool try_prepare_common_tcp_frame(FrameArg&& frame) {
        if constexpr (!is_tcp_socket_v<SocketType>) {
            return false;
        } else {
            if (!can_use_common_tcp_frame_fast_path(frame.header)) {
                return false;
            }
            prepare_common_tcp_frame_header(frame.header.opcode, frame.payload.size());
            m_payload_buffer = std::forward<FrameArg>(frame).payload;
            finalize_writev_buffers(true);
            return true;
        }
    }

    void prepare_common_tcp_frame_header(WsOpcode opcode, size_t payload_size) {
        m_buffer.clear();
        const uint64_t payload_len = static_cast<uint64_t>(payload_size);
        m_buffer.reserve(ws_frame_header_length(payload_len, m_setting.use_mask));
        append_ws_frame_header(
            m_buffer, opcode, true, false, false, false, payload_len, m_setting.use_mask, m_masking_key);
    }

    template<typename FrameArg>
    void prepare_send_frame(FrameArg&& frame) {
        if constexpr (is_tcp_socket_v<SocketType>) {
            if (!try_prepare_common_tcp_frame(std::forward<FrameArg>(frame))) {
                prepare_writev_buffers(std::forward<FrameArg>(frame));
            }
        } else {
            WsFrameParser::encode_into(m_buffer, frame, m_setting.use_mask);
            m_remaining_bytes = m_buffer.size();
        }
    }

    void prepare_send_frame_view(WsFrameView frame) {
        m_payload_buffer.clear();
        m_writev_cursor.clear();
        const bool fast_kind = can_use_common_tcp_fast_path(frame.opcode, frame.fin);
        if (!m_setting.use_mask) {
            m_buffer.clear();
            const uint64_t payload_len = static_cast<uint64_t>(frame.payload.size());
            m_buffer.reserve(ws_frame_header_length(payload_len, false));
            append_ws_frame_header(
                m_buffer, frame.opcode, frame.fin, false, false, false, payload_len, false, m_masking_key);
            m_writev_cursor.append({const_cast<char*>(m_buffer.data()), m_buffer.size()});
            if (!frame.payload.empty()) {
                m_writev_cursor.append({const_cast<char*>(frame.payload.data()), frame.payload.size()});
            }
        } else {
            WsFrameParser::encode_message_into(
                m_buffer, frame.opcode, frame.payload, frame.fin, true);
            if (!m_buffer.empty()) {
                m_writev_cursor.append({const_cast<char*>(m_buffer.data()), m_buffer.size()});
            }
        }
        m_remaining_bytes = m_writev_cursor.remaining_bytes();
        if (fast_kind) {
            ++m_fast_path_counters.hits;
        } else {
            ++m_fast_path_counters.fallbacks;
        }
    }

    template<typename FrameItem>
    void prepare_send_frames_batch(std::span<const FrameItem> frames) {
        m_payload_buffer.clear();
        m_buffer.clear();
        m_writev_cursor.clear();
        if (frames.empty()) {
            m_remaining_bytes = 0;
            return;
        }
        if constexpr (std::is_same_v<FrameItem, WsFrameView>) {
            if (frames.size() == 1) {
                prepare_send_frame_view(frames[0]);
                return;
            }
        }

        if (m_setting.use_mask) {
            size_t total_bytes = 0;
            for (const auto& item : frames) {
                const auto payload = batch_item_payload(item);
                total_bytes += ws_frame_header_length(payload.size(), true) + payload.size();
            }
            m_buffer.reserve(total_bytes);
            for (const auto& item : frames) {
                const auto payload = batch_item_payload(item);
                uint8_t mask_key[4] = {0, 0, 0, 0};
                append_ws_frame_header(
                    m_buffer,
                    batch_item_opcode(item),
                    batch_item_fin(item),
                    batch_item_rsv1(item),
                    batch_item_rsv2(item),
                    batch_item_rsv3(item),
                    payload.size(),
                    true,
                    mask_key);
                if (!payload.empty()) {
                    const size_t offset = m_buffer.size();
                    m_buffer.append(payload.data(), payload.size());
                    WsFrameParser::apply_mask_bytes(
                        m_buffer.data() + offset, payload.size(), mask_key);
                }
                if (can_use_common_tcp_fast_path(batch_item_opcode(item), batch_item_fin(item)) &&
                    !batch_item_rsv1(item) && !batch_item_rsv2(item) && !batch_item_rsv3(item)) {
                    ++m_fast_path_counters.hits;
                } else {
                    ++m_fast_path_counters.fallbacks;
                }
            }
            if (!m_buffer.empty()) {
                m_writev_cursor.append({const_cast<char*>(m_buffer.data()), m_buffer.size()});
            }
            m_remaining_bytes = m_writev_cursor.remaining_bytes();
            return;
        }

        size_t buffer_bytes = 0;
        size_t zero_copy_count = 0;
        for (const auto& item : frames) {
            const auto payload = batch_item_payload(item);
            buffer_bytes += ws_frame_header_length(payload.size(), false);
            if (payload.size() > detail::kWsBatchZeroCopyPayloadThreshold) {
                ++zero_copy_count;
            } else {
                buffer_bytes += payload.size();
            }
        }

        m_buffer.reserve(buffer_bytes);
        m_writev_cursor.reserve(1 + zero_copy_count * 2);
        size_t run_offset = 0;
        for (const auto& item : frames) {
            const auto opcode = batch_item_opcode(item);
            const bool fin = batch_item_fin(item);
            const bool rsv1 = batch_item_rsv1(item);
            const bool rsv2 = batch_item_rsv2(item);
            const bool rsv3 = batch_item_rsv3(item);
            const auto payload = batch_item_payload(item);
            append_ws_frame_header(
                m_buffer, opcode, fin, rsv1, rsv2, rsv3, payload.size(), false, m_masking_key);
            if (payload.size() > detail::kWsBatchZeroCopyPayloadThreshold) {
                const size_t run_len = m_buffer.size() - run_offset;
                if (run_len > 0) {
                    m_writev_cursor.append({const_cast<char*>(m_buffer.data()) + run_offset, run_len});
                }
                m_writev_cursor.append({const_cast<char*>(payload.data()), payload.size()});
                run_offset = m_buffer.size();
            } else if (!payload.empty()) {
                m_buffer.append(payload.data(), payload.size());
            }

            if (can_use_common_tcp_fast_path(opcode, fin) && !rsv1 && !rsv2 && !rsv3) {
                ++m_fast_path_counters.hits;
            } else {
                ++m_fast_path_counters.fallbacks;
            }
        }
        if (m_buffer.size() > run_offset) {
            m_writev_cursor.append(
                {const_cast<char*>(m_buffer.data()) + run_offset, m_buffer.size() - run_offset});
        }
        m_remaining_bytes = m_writev_cursor.remaining_bytes();
    }

    template<typename FrameArg>
    void prepare_writev_buffers(FrameArg&& frame) {
        m_buffer = WsFrameParser::to_bytes_header(frame, m_setting.use_mask, m_masking_key);
        m_payload_buffer = std::forward<FrameArg>(frame).payload;
        finalize_writev_buffers(false);
    }

    void finalize_writev_buffers(bool used_fast_path) {
        if (m_setting.use_mask && !m_payload_buffer.empty()) {
            WsFrameParser::apply_mask(m_payload_buffer, m_masking_key);
        }

        m_writev_cursor.clear();
        m_writev_cursor.append({const_cast<char*>(m_buffer.data()), m_buffer.size()});
        if (!m_payload_buffer.empty()) {
            m_writev_cursor.append({const_cast<char*>(m_payload_buffer.data()), m_payload_buffer.size()});
        }

        m_remaining_bytes = m_writev_cursor.remaining_bytes();
        if (used_fast_path) {
            ++m_fast_path_counters.hits;
        } else {
            ++m_fast_path_counters.fallbacks;
        }
    }

public:
    void reset_pending_state() {
        m_buffer.clear();
        m_payload_buffer.clear();
        m_writev_cursor.clear();
        m_remaining_bytes = 0;
        m_sent_bytes = 0;
    }

    void update_remaining(size_t bytes_sent) {
        if (bytes_sent >= m_remaining_bytes) {
            reset_pending_state();
        } else {
            m_remaining_bytes -= bytes_sent;
            m_sent_bytes += bytes_sent;
        }
    }

    void update_remaining_writev(size_t bytes_sent) {
        const size_t advanced = m_writev_cursor.advance(bytes_sent);
        if (advanced >= m_remaining_bytes) {
            reset_pending_state();
            return;
        }

        m_remaining_bytes -= advanced;
        m_sent_bytes += advanced;
    }

    size_t get_remaining_bytes() const {
        return m_remaining_bytes;
    }

    const char* buffer_data() const {
        return m_buffer.data();
    }

    size_t sent_bytes() const {
        return m_sent_bytes;
    }

    const iovec* get_iovecs_data() const {
        return m_writev_cursor.data();
    }

    size_t get_iovecs_count() const {
        return m_writev_cursor.count();
    }

    SocketType* socket() const noexcept { return m_socket; }

    bool is_write_poisoned() const noexcept {
        return m_write_poisoned != nullptr &&
               m_write_poisoned->load(std::memory_order_acquire);
    }

    void mark_write_poisoned() noexcept {
        if (m_write_poisoned != nullptr) {
            m_write_poisoned->store(true, std::memory_order_release);
        }
    }

private:
    WsWriterSetting m_setting;
    SocketType* m_socket;
    std::unique_ptr<galay::kernel::AsyncMutex> m_owned_write_mutex;
    std::shared_ptr<galay::kernel::AsyncMutex> m_shared_write_mutex;
    galay::kernel::AsyncMutex* m_write_mutex = nullptr;
    std::shared_ptr<std::atomic<bool>> m_write_poisoned;
    std::shared_ptr<detail::WsSslIoGate> m_ssl_io_gate;
    std::string m_buffer;
    std::string m_payload_buffer;
    galay::kernel::IoVecCursor m_writev_cursor;
    size_t m_remaining_bytes;
    size_t m_sent_bytes = 0;
    OperationCounters m_operation_counters;
    FastPathCounters m_fast_path_counters;
    uint8_t m_masking_key[4]{};

    template<typename S, RingBufferBackendStrategy Strategy>
    friend struct detail::WsEchoCore;
};

using WsWriter = WsWriterImpl<galay::async::AsyncTcpSocket>;

} // namespace galay::websocket

#ifdef GALAY_SSL_FEATURE_ENABLED
namespace galay::websocket {
using WssWriter = WsWriterImpl<galay::ssl::SslSocket>;
} // namespace galay::websocket
#endif

#endif // GALAY_WS_WRITER_H
