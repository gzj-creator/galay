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
#include "../../galay-http/common/iovec_utils.h"
#include "../protoc/ws_frame.h"
#include "../protoc/ws_error.h"
#include "../utils/ws_helper.h"
#include "../../galay-kernel/core/awaitable.h"
#include "../../galay-kernel/core/task.h"
#include "../../galay-kernel/async/async_mutex.h"
#include "../../galay-kernel/async/async_tcp.h"
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <sys/uio.h>

#ifdef GALAY_SSL_FEATURE_ENABLED
#include "../../galay-utils/buffer/bytes.hpp"
#include "../../galay-ssl/async/ssl_await.h"
#include "../../galay-ssl/async/ssl_socket.h"
#endif

namespace galay::websocket
{

using namespace galay::kernel;
using namespace galay::async;
#ifdef GALAY_SSL_FEATURE_ENABLED
using ::galay::utils::Bytes;
#endif

template<typename SocketType>
class WsWriterImpl;

template<typename T>
struct is_tcp_socket : std::false_type {};

template<>
struct is_tcp_socket<AsyncTcpSocket> : std::true_type {};

template<typename T>
inline constexpr bool is_tcp_socket_v = is_tcp_socket<T>::value;

template<typename T>
struct is_ws_writer_ssl_socket : std::false_type {};

#ifdef GALAY_SSL_FEATURE_ENABLED
template<>
struct is_ws_writer_ssl_socket<galay::ssl::SslSocket> : std::true_type {};
#endif

template<typename T>
inline constexpr bool is_ws_writer_ssl_socket_v = is_ws_writer_ssl_socket<T>::value;

namespace detail {

template<typename SocketType>
struct WsEchoMachine;

template<typename SocketType>
struct WsSslEchoMachine;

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

    MachineAction<result_type> advance() {
        if (m_result.has_value()) {
            return MachineAction<result_type>::complete(std::move(*m_result));
        }

        if (m_writer->get_remaining_bytes() == 0) {
            m_result = true;
            return MachineAction<result_type>::complete(true);
        }

        const auto* iov_data = m_writer->get_iovecs_data();
        const auto iov_count = m_writer->get_iovecs_count();
        if (iov_data == nullptr || iov_count == 0) {
            fail_with_message("No remaining iovec to write");
            return MachineAction<result_type>::complete(std::move(*m_result));
        }

        return MachineAction<result_type>::wait_writev(iov_data, iov_count);
    }

    void on_read(std::expected<size_t, IOError>) {}

    void on_write(std::expected<size_t, IOError> result) {
        if (!result) {
            if (IOError::contains(result.error().code(), galay::kernel::kTimeout)) {
                m_result = std::unexpected(WsError(kWsTimeout, result.error().message()));
            } else {
                m_result = std::unexpected(WsError(kWsSendError, result.error().message()));
            }
            return;
        }

        const size_t written = result.value();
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

        return galay::ssl::SslMachineAction<result_type>::send(
            m_writer->buffer_data() + m_writer->sent_bytes(),
            m_writer->get_remaining_bytes());
    }

    void on_handshake(std::expected<void, galay::ssl::SslError>) {}
    void on_recv(std::expected<size_t, galay::ssl::SslError>) {}
    void on_shutdown(std::expected<void, galay::ssl::SslError>) {}

    void on_send(std::expected<size_t, galay::ssl::SslError> result) {
        if (!result) {
            m_writer->reset_pending_state();
            m_result = std::unexpected(WsError(result.error()));
            return;
        }

        if (result.value() == 0) {
            m_writer->reset_pending_state();
            m_result = std::unexpected(WsError(kWsSendError, "SSL send returned zero bytes"));
            return;
        }

        m_writer->update_remaining(result.value());
        if (m_writer->get_remaining_bytes() == 0) {
            m_result = true;
        }
    }

private:
    WsWriterImpl<SocketType>* m_writer;
    std::optional<result_type> m_result;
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
        return AwaitableBuilder<ResultType>::from_state_machine(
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
                         bool pending_prepared) noexcept
            : m_writer(writer)
            , m_mutex(mutex)
            , m_owns_slot(owns_slot)
            , m_pending_prepared(pending_prepared) {}

        ClaimedSlotLease(const ClaimedSlotLease&) = delete;
        ClaimedSlotLease& operator=(const ClaimedSlotLease&) = delete;

        ClaimedSlotLease(ClaimedSlotLease&& other) noexcept
            : m_writer(std::exchange(other.m_writer, nullptr))
            , m_mutex(std::exchange(other.m_mutex, nullptr))
            , m_owns_slot(std::exchange(other.m_owns_slot, false))
            , m_pending_prepared(std::exchange(other.m_pending_prepared, false)) {}

        ClaimedSlotLease& operator=(ClaimedSlotLease&& other) noexcept {
            if (this != &other) {
                release();
                m_writer = std::exchange(other.m_writer, nullptr);
                m_mutex = std::exchange(other.m_mutex, nullptr);
                m_owns_slot = std::exchange(other.m_owns_slot, false);
                m_pending_prepared = std::exchange(other.m_pending_prepared, false);
            }
            return *this;
        }

        ~ClaimedSlotLease() noexcept {
            release();
        }

        bool owns_slot() const noexcept { return m_owns_slot; }

        void attach_locked(WsWriterImpl* writer,
                           galay::kernel::AsyncMutex* mutex) noexcept {
            m_writer = writer;
            m_mutex = mutex;
            if (m_writer != nullptr) {
                m_owns_slot = true;
            }
        }

        void mark_pending_prepared() noexcept {
            m_pending_prepared = true;
        }

        void mark_completed() noexcept {
            m_pending_prepared = false;
        }

        void release() noexcept {
            if (m_pending_prepared && m_writer != nullptr) {
                m_writer->reset_pending_state();
                m_pending_prepared = false;
            }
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
        bool m_owns_slot = false;
        bool m_pending_prepared = false;
    };

    /**
     * @brief 构造函数
     * @param setting 写入器配置
     * @param socket Socket 引用
     */
    class SendOperation {
    public:
        using ResultType = std::expected<bool, WsError>;
        using DirectSendAwaitable = decltype(
            detail::build_send_awaitable(std::declval<SocketType&>(), std::declval<WsWriterImpl&>()));
        using DirectTimedSendAwaitable = decltype(
            detail::build_send_awaitable(std::declval<SocketType&>(), std::declval<WsWriterImpl&>())
                .timeout(std::chrono::milliseconds{}));

        class Awaiter {
        public:
            using TaskType = Task<ResultType>;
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

        SendOperation(WsWriterImpl* writer,
                      ClaimedSlotLease lease,
                      std::optional<WsFrame> deferred_frame = std::nullopt) noexcept
            : m_writer(writer)
            , m_lease(std::move(lease))
            , m_deferred_frame(std::move(deferred_frame)) {}

        SendOperation(const SendOperation&) = delete;
        SendOperation& operator=(const SendOperation&) = delete;

        SendOperation(SendOperation&& other) noexcept
            : m_writer(std::exchange(other.m_writer, nullptr))
            , m_lease(std::move(other.m_lease))
            , m_deferred_frame(std::move(other.m_deferred_frame))
            , m_timeout(other.m_timeout)
            , m_immediate_error(std::move(other.m_immediate_error)) {}

        SendOperation& operator=(SendOperation&& other) noexcept {
            if (this != &other) {
                release_unawaited_slot();
                m_writer = std::exchange(other.m_writer, nullptr);
                m_lease = std::move(other.m_lease);
                m_deferred_frame = std::move(other.m_deferred_frame);
                m_timeout = other.m_timeout;
                m_immediate_error = std::move(other.m_immediate_error);
            }
            return *this;
        }

        ~SendOperation() noexcept {
            release_unawaited_slot();
        }

        bool await_ready() const noexcept {
            if (m_immediate_error.has_value()) {
                return true;
            }
            return m_writer != nullptr &&
                   m_lease.owns_slot() &&
                   m_writer->get_remaining_bytes() == 0 &&
                   !m_deferred_frame.has_value();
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
            auto lease = std::move(m_lease);
            if (!m_deferred_frame.has_value() && m_writer != nullptr && lease.owns_slot()) {
                if (!m_timeout.has_value()) {
                    return Awaiter(std::in_place_type<typename Awaiter::DirectState>,
                                   m_writer, std::move(lease));
                }
                return Awaiter(std::in_place_type<typename Awaiter::DirectTimedState>,
                               m_writer, std::move(lease), *m_timeout);
            }
            return Awaiter(m_writer->execute_send(
                std::move(lease), std::move(m_deferred_frame), m_timeout));
        }

        void release_unawaited_slot() noexcept {
            m_lease.release();
        }

        WsWriterImpl* m_writer = nullptr;
        ClaimedSlotLease m_lease;
        std::optional<WsFrame> m_deferred_frame;
        std::optional<std::chrono::milliseconds> m_timeout;
        std::optional<WsError> m_immediate_error;
    };

    WsWriterImpl(const WsWriterSetting& setting, SocketType& socket)
        : m_setting(setting)
        , m_socket(&socket)
        , m_owned_write_mutex(std::make_unique<galay::kernel::AsyncMutex>())
        , m_write_mutex(m_owned_write_mutex.get())
        , m_remaining_bytes(0)
    {
        m_writev_cursor.reserve(2);
    }

    WsWriterImpl(const WsWriterSetting& setting, SocketType& socket, std::nullptr_t)
        : WsWriterImpl(setting, socket) {}

    WsWriterImpl(const WsWriterSetting& setting,
                 SocketType& socket,
                 galay::kernel::AsyncMutex* write_mutex)
        : m_setting(setting)
        , m_socket(&socket)
        , m_owned_write_mutex(write_mutex == nullptr
                                  ? std::make_unique<galay::kernel::AsyncMutex>()
                                  : nullptr)
        , m_write_mutex(write_mutex != nullptr ? write_mutex : m_owned_write_mutex.get())
        , m_remaining_bytes(0)
    {
        m_writev_cursor.reserve(2);
    }

    WsWriterImpl(const WsWriterSetting& setting,
                 SocketType& socket,
                 std::shared_ptr<galay::kernel::AsyncMutex> write_mutex)
        : m_setting(setting)
        , m_socket(&socket)
        , m_owned_write_mutex(write_mutex == nullptr
                                  ? std::make_unique<galay::kernel::AsyncMutex>()
                                  : nullptr)
        , m_shared_write_mutex(std::move(write_mutex))
        , m_write_mutex(m_shared_write_mutex != nullptr
                            ? m_shared_write_mutex.get()
                            : m_owned_write_mutex.get())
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

    SendOperation send_binary(const std::string& data, bool fin = true) {
        return begin_payload_send(WsOpcode::Binary, data, fin);
    }

    SendOperation send_binary(std::string&& data, bool fin = true) {
        return begin_payload_send(WsOpcode::Binary, std::move(data), fin);
    }

    SendOperation send_ping(const std::string& data = "") {
        return begin_frame_send(WsFrameParser::create_ping_frame(data));
    }

    SendOperation send_pong(const std::string& data = "") {
        return begin_frame_send(WsFrameParser::create_pong_frame(data));
    }

    SendOperation send_close(WsCloseCode code = WsCloseCode::Normal, const std::string& reason = "") {
        return begin_frame_send(WsFrameParser::create_close_frame(code, reason));
    }

    SendOperation send_frame(const WsFrame& frame) {
        return begin_frame_send(frame);
    }

    SendOperation send_frame(WsFrame&& frame) {
        return begin_frame_send(std::move(frame));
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
    enum class PendingWritevBuffer : uint8_t {
        kHeader,
        kPayload,
    };

    struct PendingWritevSegment {
        size_t offset = 0;
        size_t length = 0;
        PendingWritevBuffer buffer = PendingWritevBuffer::kHeader;
    };

    struct PendingWritevSnapshot {
        std::array<PendingWritevSegment, 2> segments{};
        size_t count = 0;
    };

    static std::optional<WsError> validate_outbound_frame(WsOpcode opcode,
                                                          bool fin,
                                                          size_t payload_size) {
        if (is_control_frame(opcode)) {
            if (!fin) {
                return WsError(kWsControlFrameFragmented);
            }
            if (payload_size > 125) {
                return WsError(kWsControlFrameTooLarge);
            }
        }
        return std::nullopt;
    }

    bool try_claim_direct_slot(galay::kernel::AsyncMutex*& claimed_mutex) noexcept {
        if (m_write_mutex == nullptr) {
            return false;
        }
        if (!m_write_mutex->try_lock()) {
            return false;
        }
        claimed_mutex = m_write_mutex;
        return true;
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
        if (auto invalid = validate_outbound_frame(opcode, fin, payload.size()); invalid.has_value()) {
            return SendOperation(std::move(*invalid));
        }
        galay::kernel::AsyncMutex* claimed_mutex = nullptr;
        if (!try_claim_direct_slot(claimed_mutex)) {
            return SendOperation(this,
                                 ClaimedSlotLease{},
                                 make_payload_frame(opcode, std::forward<Payload>(payload), fin));
        }
        ClaimedSlotLease lease(this, claimed_mutex, true, true);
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
        if (auto invalid = validate_outbound_frame(
                frame.header.opcode, frame.header.fin, frame.payload.size());
            invalid.has_value()) {
            return SendOperation(std::move(*invalid));
        }
        galay::kernel::AsyncMutex* claimed_mutex = nullptr;
        if (!try_claim_direct_slot(claimed_mutex)) {
            return SendOperation(this,
                                 ClaimedSlotLease{},
                                 WsFrame(std::forward<FrameArg>(frame)));
        }
        ClaimedSlotLease lease(this, claimed_mutex, true, true);
        reset_pending_state();
        prepare_send_frame(std::forward<FrameArg>(frame));
        return SendOperation(this, std::move(lease));
    }

    auto make_send_awaitable() {
        return detail::build_send_awaitable(*m_socket, *this);
    }

    Task<std::expected<bool, WsError>> execute_send(
        ClaimedSlotLease lease,
        std::optional<WsFrame> deferred_frame,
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

        bool waited_for_lock = false;
        if (!lease.owns_slot()) {
            waited_for_lock = true;
            std::expected<void, IOError> lock_res{};
            if (timeout_ms.has_value()) {
                lock_res = co_await mutex->lock().timeout(*timeout_ms);
            } else {
                lock_res = co_await mutex->lock();
            }
            if (!lock_res) {
                const bool timed_out =
                    IOError::contains(lock_res.error().code(), galay::kernel::kTimeout);
                co_return std::unexpected(WsError(
                    timed_out ? kWsTimeout : kWsSendError,
                    lock_res.error().message()));
            }
            lease.attach_locked(this, mutex);
        }

        if (deferred_frame.has_value()) {
            lease.mark_pending_prepared();
            reset_pending_state();
            prepare_send_frame(std::move(*deferred_frame));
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

    static bool capture_pending_segment(const struct iovec& segment,
                                      const std::string& buffer,
                                      PendingWritevBuffer buffer_kind,
                                      PendingWritevSnapshot& snapshot) noexcept {
        if (buffer.empty() || segment.iov_base == nullptr || segment.iov_len == 0) {
            return false;
        }

        const auto begin = reinterpret_cast<std::uintptr_t>(buffer.data());
        const auto current = reinterpret_cast<std::uintptr_t>(segment.iov_base);
        const auto end = begin + buffer.size();
        if (current < begin || current >= end) {
            return false;
        }

        const size_t offset = static_cast<size_t>(current - begin);
        if (segment.iov_len > buffer.size() - offset ||
            snapshot.count >= snapshot.segments.size()) {
            return false;
        }

        snapshot.segments[snapshot.count++] = PendingWritevSegment{
            .offset = offset,
            .length = segment.iov_len,
            .buffer = buffer_kind,
        };
        return true;
    }

    static PendingWritevSnapshot snapshot_pending_writev(const WsWriterImpl& writer) noexcept {
        PendingWritevSnapshot snapshot;
        const struct iovec* iovecs = writer.m_writev_cursor.data();
        const size_t iovec_count = writer.m_writev_cursor.count();
        for (size_t i = 0; i < iovec_count && snapshot.count < snapshot.segments.size(); ++i) {
            if (capture_pending_segment(
                    iovecs[i],
                    writer.m_buffer,
                    PendingWritevBuffer::kHeader,
                    snapshot)) {
                continue;
            }
            const bool captured_payload = capture_pending_segment(
                iovecs[i],
                writer.m_payload_buffer,
                PendingWritevBuffer::kPayload,
                snapshot);
            if (!captured_payload) {
                return snapshot;
            }
        }
        return snapshot;
    }

    void restore_pending_writev(const PendingWritevSnapshot& snapshot) noexcept {
        if (snapshot.count == 0) {
            return;
        }

        m_writev_cursor.clear();
        for (size_t i = 0; i < snapshot.count; ++i) {
            const auto& segment = snapshot.segments[i];
            std::string& buffer =
                segment.buffer == PendingWritevBuffer::kHeader ? m_buffer : m_payload_buffer;
            m_writev_cursor.append({
                buffer.data() + segment.offset,
                segment.length,
            });
        }
        m_remaining_bytes = m_writev_cursor.remaining_bytes();
    }

    void move_from(WsWriterImpl&& other) noexcept {
        const PendingWritevSnapshot pending_writev = snapshot_pending_writev(other);

        m_setting = other.m_setting;
        m_socket = other.m_socket;
        m_owned_write_mutex = std::move(other.m_owned_write_mutex);
        m_shared_write_mutex = std::move(other.m_shared_write_mutex);
        m_write_mutex = std::exchange(other.m_write_mutex, nullptr);
        m_buffer = std::move(other.m_buffer);
        m_payload_buffer = std::move(other.m_payload_buffer);
        m_writev_cursor = std::move(other.m_writev_cursor);
        m_remaining_bytes = other.m_remaining_bytes;
        m_operation_counters = other.m_operation_counters;
        m_fast_path_counters = other.m_fast_path_counters;
        for (size_t i = 0; i < sizeof(m_masking_key); ++i) {
            m_masking_key[i] = other.m_masking_key[i];
        }

        restore_pending_writev(pending_writev);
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
    }

    void update_remaining(size_t bytes_sent) {
        if (bytes_sent >= m_remaining_bytes) {
            m_remaining_bytes = 0;
            m_buffer.clear();
        } else {
            m_remaining_bytes -= bytes_sent;
        }
    }

    void update_remaining_writev(size_t bytes_sent) {
        const size_t advanced = m_writev_cursor.advance(bytes_sent);
        if (advanced >= m_remaining_bytes) {
            m_remaining_bytes = 0;
            m_buffer.clear();
            m_payload_buffer.clear();
            m_writev_cursor.clear();
            return;
        }

        m_remaining_bytes -= advanced;
    }

    size_t get_remaining_bytes() const {
        return m_remaining_bytes;
    }

    const char* buffer_data() const {
        return m_buffer.data();
    }

    size_t sent_bytes() const {
        return m_buffer.size() - m_remaining_bytes;
    }

    const iovec* get_iovecs_data() const {
        return m_writev_cursor.data();
    }

    size_t get_iovecs_count() const {
        return m_writev_cursor.count();
    }

private:
    WsWriterSetting m_setting;
    SocketType* m_socket;
    std::unique_ptr<galay::kernel::AsyncMutex> m_owned_write_mutex;
    std::shared_ptr<galay::kernel::AsyncMutex> m_shared_write_mutex;
    galay::kernel::AsyncMutex* m_write_mutex = nullptr;
    std::string m_buffer;
    std::string m_payload_buffer;
    IoVecCursor m_writev_cursor;
    size_t m_remaining_bytes;
    OperationCounters m_operation_counters;
    FastPathCounters m_fast_path_counters;
    uint8_t m_masking_key[4];

    friend struct detail::WsEchoMachine<SocketType>;
    friend struct detail::WsSslEchoMachine<SocketType>;
};

using WsWriter = WsWriterImpl<AsyncTcpSocket>;

} // namespace galay::websocket

#ifdef GALAY_SSL_FEATURE_ENABLED
namespace galay::websocket {
using WssWriter = WsWriterImpl<galay::ssl::SslSocket>;
} // namespace galay::websocket
#endif

#endif // GALAY_WS_WRITER_H
