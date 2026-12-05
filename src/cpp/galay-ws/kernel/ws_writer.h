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
            m_result = std::unexpected(WsError(kWsSendError, result.error().message()));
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
        size_t send_awaitables_started = 0; ///< 发送操作启动次数
    };

    struct FastPathCounters {
        size_t hits = 0;     ///< 快速路径命中次数
        size_t fallbacks = 0; ///< 回退路径次数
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

        class Awaiter {
        public:
            using TaskType = Task<ResultType>;
            using InnerTaskAwaiter = decltype(std::declval<TaskType>().operator co_await());

            struct DirectState {
                WsWriterImpl* writer = nullptr;
                std::shared_ptr<galay::kernel::AsyncMutex> mutex_owner;
                galay::kernel::AsyncMutex* locked_mutex = nullptr;
                bool owns_active_slot = false;
                DirectSendAwaitable inner;

                DirectState(WsWriterImpl* w,
                            std::shared_ptr<galay::kernel::AsyncMutex> m_owner,
                            galay::kernel::AsyncMutex* locked,
                            bool owns_slot)
                    : writer(w)
                    , mutex_owner(std::move(m_owner))
                    , locked_mutex(locked)
                    , owns_active_slot(owns_slot)
                    , inner(detail::build_send_awaitable(*w->m_socket, *w)) {}

                DirectState(const DirectState&) = delete;
                DirectState& operator=(const DirectState&) = delete;

                DirectState(DirectState&& other) noexcept
                    : writer(std::exchange(other.writer, nullptr))
                    , mutex_owner(std::move(other.mutex_owner))
                    , locked_mutex(std::exchange(other.locked_mutex, nullptr))
                    , owns_active_slot(std::exchange(other.owns_active_slot, false))
                    , inner(std::move(other.inner)) {}

                ~DirectState() noexcept {
                    release();
                }

                void release() noexcept {
                    if (owns_active_slot && writer != nullptr) {
                        writer->m_send_active = false;
                        owns_active_slot = false;
                    }
                    if (locked_mutex != nullptr) {
                        locked_mutex->unlock();
                        locked_mutex = nullptr;
                    }
                }
            };

            explicit Awaiter(std::in_place_type_t<DirectState>,
                             WsWriterImpl* w,
                             std::shared_ptr<galay::kernel::AsyncMutex> m_owner,
                             galay::kernel::AsyncMutex* locked,
                             bool owns_slot) noexcept
                : m_state(std::in_place_type<DirectState>, w, std::move(m_owner), locked, owns_slot) {}

            explicit Awaiter(TaskType task)
                : m_state(std::in_place_type<InnerTaskAwaiter>, std::move(task).operator co_await()) {}

            bool await_ready() noexcept {
                if (auto* direct = std::get_if<DirectState>(&m_state)) {
                    return direct->inner.await_ready();
                }
                return std::get<InnerTaskAwaiter>(m_state).await_ready();
            }

            template<typename Promise>
            std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> handle) {
                if (auto* direct = std::get_if<DirectState>(&m_state)) {
                    if (direct->inner.await_suspend(handle)) {
                        return std::noop_coroutine();
                    }
                    return handle;
                }
                return std::get<InnerTaskAwaiter>(m_state).await_suspend(handle);
            }

            ResultType await_resume() {
                if (auto* direct = std::get_if<DirectState>(&m_state)) {
                    auto send_res = direct->inner.await_resume();
                    if (!send_res && direct->writer != nullptr) {
                        direct->writer->reset_pending_state();
                    }
                    direct->release();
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
            std::variant<DirectState, InnerTaskAwaiter> m_state;
        };

        SendOperation(WsWriterImpl* writer,
                      bool owns_active_slot,
                      std::optional<WsFrame> deferred_frame = std::nullopt) noexcept
            : m_writer(writer)
            , m_owns_active_slot(owns_active_slot)
            , m_deferred_frame(std::move(deferred_frame)) {}

        SendOperation(const SendOperation&) = delete;
        SendOperation& operator=(const SendOperation&) = delete;

        SendOperation(SendOperation&& other) noexcept
            : m_writer(std::exchange(other.m_writer, nullptr))
            , m_owns_active_slot(std::exchange(other.m_owns_active_slot, false))
            , m_deferred_frame(std::move(other.m_deferred_frame))
            , m_timeout(other.m_timeout) {}

        SendOperation& operator=(SendOperation&& other) noexcept {
            if (this == &other) {
                return *this;
            }
            release_unawaited_slot();
            m_writer = std::exchange(other.m_writer, nullptr);
            m_owns_active_slot = std::exchange(other.m_owns_active_slot, false);
            m_deferred_frame = std::move(other.m_deferred_frame);
            m_timeout = other.m_timeout;
            return *this;
        }

        ~SendOperation() noexcept {
            release_unawaited_slot();
        }

        bool await_ready() const noexcept {
            return m_writer != nullptr &&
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

        Awaiter operator co_await() & {
            return build_awaiter();
        }

        Awaiter operator co_await() && {
            return build_awaiter();
        }

    private:
        Awaiter build_awaiter() {
            const bool owns_slot = std::exchange(m_owns_active_slot, false);
            if (!m_timeout.has_value() && !m_deferred_frame.has_value() && m_writer != nullptr) {
                auto& mutex = m_writer->m_write_mutex;
                if (mutex == nullptr) {
                    return Awaiter(std::in_place_type<typename Awaiter::DirectState>,
                                   m_writer, nullptr, nullptr, owns_slot);
                }
                if (mutex->lock().await_ready()) {
                    return Awaiter(std::in_place_type<typename Awaiter::DirectState>,
                                   m_writer, mutex, mutex.get(), owns_slot);
                }
            }
            return Awaiter(m_writer->execute_send(owns_slot, std::move(m_deferred_frame), m_timeout));
        }

        void release_unawaited_slot() noexcept {
            if (m_owns_active_slot && m_writer != nullptr) {
                m_writer->m_send_active = false;
                m_owns_active_slot = false;
            }
        }

        WsWriterImpl* m_writer = nullptr;
        bool m_owns_active_slot = false;
        std::optional<WsFrame> m_deferred_frame;
        std::optional<std::chrono::milliseconds> m_timeout;
    };

    WsWriterImpl(const WsWriterSetting& setting,
                 SocketType& socket,
                 std::shared_ptr<galay::kernel::AsyncMutex> write_mutex = nullptr)
        : m_setting(setting)
        , m_socket(&socket)
        , m_write_mutex(std::move(write_mutex))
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
        if (m_send_active) {
            ++m_operation_counters.send_awaitables_started;
            return SendOperation(this, false, WsFrameParser::create_text_frame(text, fin));
        }
        if (m_remaining_bytes == 0) {
            ++m_operation_counters.send_awaitables_started;
            if constexpr (!is_tcp_socket_v<SocketType>) {
                prepare_ssl_message(WsOpcode::Text, text, fin);
            } else if (!try_prepare_common_tcp_frame(WsOpcode::Text, text, fin)) {
                WsFrame frame = WsFrameParser::create_text_frame(text, fin);
                prepare_send_frame(std::move(frame));
            }
        }
        m_send_active = true;
        return SendOperation(this, true);
    }

    SendOperation send_text(std::string&& text, bool fin = true) {
        if (m_send_active) {
            ++m_operation_counters.send_awaitables_started;
            return SendOperation(
                this,
                false,
                WsFrameBuilder().text(std::move(text), fin).build_move());
        }
        if (m_remaining_bytes == 0) {
            ++m_operation_counters.send_awaitables_started;
            if constexpr (!is_tcp_socket_v<SocketType>) {
                prepare_ssl_message(WsOpcode::Text, std::move(text), fin);
            } else if (!try_prepare_common_tcp_frame(WsOpcode::Text, std::move(text), fin)) {
                WsFrame frame = WsFrameBuilder().text(std::move(text), fin).build_move();
                prepare_send_frame(std::move(frame));
            }
        }
        m_send_active = true;
        return SendOperation(this, true);
    }

    SendOperation send_binary(const std::string& data, bool fin = true) {
        if (m_send_active) {
            ++m_operation_counters.send_awaitables_started;
            return SendOperation(this, false, WsFrameParser::create_binary_frame(data, fin));
        }
        if (m_remaining_bytes == 0) {
            ++m_operation_counters.send_awaitables_started;
            if constexpr (!is_tcp_socket_v<SocketType>) {
                prepare_ssl_message(WsOpcode::Binary, data, fin);
            } else if (!try_prepare_common_tcp_frame(WsOpcode::Binary, data, fin)) {
                WsFrame frame = WsFrameParser::create_binary_frame(data, fin);
                prepare_send_frame(std::move(frame));
            }
        }
        m_send_active = true;
        return SendOperation(this, true);
    }

    SendOperation send_binary(std::string&& data, bool fin = true) {
        if (m_send_active) {
            ++m_operation_counters.send_awaitables_started;
            return SendOperation(
                this,
                false,
                WsFrameBuilder().binary(std::move(data), fin).build_move());
        }
        if (m_remaining_bytes == 0) {
            ++m_operation_counters.send_awaitables_started;
            if constexpr (!is_tcp_socket_v<SocketType>) {
                prepare_ssl_message(WsOpcode::Binary, std::move(data), fin);
            } else if (!try_prepare_common_tcp_frame(WsOpcode::Binary, data, fin)) {
                WsFrame frame = WsFrameBuilder().binary(std::move(data), fin).build_move();
                prepare_send_frame(std::move(frame));
            }
        }
        m_send_active = true;
        return SendOperation(this, true);
    }

    SendOperation send_ping(const std::string& data = "") {
        if (m_send_active) {
            ++m_operation_counters.send_awaitables_started;
            return SendOperation(this, false, WsFrameParser::create_ping_frame(data));
        }
        if (m_remaining_bytes == 0) {
            ++m_operation_counters.send_awaitables_started;
            WsFrame frame = WsFrameParser::create_ping_frame(data);
            prepare_send_frame(std::move(frame));
        }
        m_send_active = true;
        return SendOperation(this, true);
    }

    SendOperation send_pong(const std::string& data = "") {
        if (m_send_active) {
            ++m_operation_counters.send_awaitables_started;
            return SendOperation(this, false, WsFrameParser::create_pong_frame(data));
        }
        if (m_remaining_bytes == 0) {
            ++m_operation_counters.send_awaitables_started;
            WsFrame frame = WsFrameParser::create_pong_frame(data);
            prepare_send_frame(std::move(frame));
        }
        m_send_active = true;
        return SendOperation(this, true);
    }

    SendOperation send_close(WsCloseCode code = WsCloseCode::Normal, const std::string& reason = "") {
        if (m_send_active) {
            ++m_operation_counters.send_awaitables_started;
            return SendOperation(this, false, WsFrameParser::create_close_frame(code, reason));
        }
        if (m_remaining_bytes == 0) {
            ++m_operation_counters.send_awaitables_started;
            WsFrame frame = WsFrameParser::create_close_frame(code, reason);
            prepare_send_frame(std::move(frame));
        }
        m_send_active = true;
        return SendOperation(this, true);
    }

    SendOperation send_frame(const WsFrame& frame) {
        if (m_send_active) {
            ++m_operation_counters.send_awaitables_started;
            return SendOperation(this, false, frame);
        }
        if (m_remaining_bytes == 0) {
            ++m_operation_counters.send_awaitables_started;
            prepare_send_frame(frame);
        }
        m_send_active = true;
        return SendOperation(this, true);
    }

    SendOperation send_frame(WsFrame&& frame) {
        if (m_send_active) {
            ++m_operation_counters.send_awaitables_started;
            return SendOperation(this, false, std::move(frame));
        }
        if (m_remaining_bytes == 0) {
            ++m_operation_counters.send_awaitables_started;
            prepare_send_frame(std::move(frame));
        }
        m_send_active = true;
        return SendOperation(this, true);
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

    struct ActiveSlotGuard {
        WsWriterImpl* writer = nullptr;
        ~ActiveSlotGuard() {
            if (writer != nullptr) {
                writer->m_send_active = false;
            }
        }
    };

    struct WriteMutexGuard {
        galay::kernel::AsyncMutex* mutex = nullptr;
        ~WriteMutexGuard() {
            if (mutex != nullptr) {
                mutex->unlock();
            }
        }
    };

    auto make_send_awaitable() {
        return detail::build_send_awaitable(*m_socket, *this);
    }

    Task<std::expected<bool, WsError>> execute_send(
        bool owns_active_slot,
        std::optional<WsFrame> deferred_frame,
        std::optional<std::chrono::milliseconds> timeout_ms)
    {
        ActiveSlotGuard slot_guard{owns_active_slot ? this : nullptr};
        auto mutex = m_write_mutex;
        WriteMutexGuard lock_guard{nullptr};
        if (mutex != nullptr) {
            auto lock_res = co_await mutex->lock();
            if (!lock_res) {
                co_return std::unexpected(WsError(kWsSendError, lock_res.error().message()));
            }
            lock_guard.mutex = mutex.get();
        }

        if (deferred_frame.has_value()) {
            m_send_active = true;
            slot_guard.writer = this;
            reset_pending_state();
            prepare_send_frame(std::move(*deferred_frame));
        }

        std::expected<bool, WsError> send_res = false;
        if (timeout_ms.has_value()) {
            send_res = co_await make_send_awaitable().timeout(*timeout_ms);
        } else {
            send_res = co_await make_send_awaitable();
        }
        if (!send_res) {
            reset_pending_state();
        }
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
        m_write_mutex = std::move(other.m_write_mutex);
        m_buffer = std::move(other.m_buffer);
        m_payload_buffer = std::move(other.m_payload_buffer);
        m_writev_cursor = std::move(other.m_writev_cursor);
        m_remaining_bytes = other.m_remaining_bytes;
        m_send_active = std::exchange(other.m_send_active, false);
        m_operation_counters = other.m_operation_counters;
        m_fast_path_counters = other.m_fast_path_counters;
        for (size_t i = 0; i < sizeof(m_masking_key); ++i) {
            m_masking_key[i] = other.m_masking_key[i];
        }

        restore_pending_writev(pending_writev);
        other.reset_pending_state();
    }

    static constexpr bool can_use_common_tcp_fast_path(WsOpcode opcode, bool fin) {
        return fin &&
               (opcode == WsOpcode::Text || opcode == WsOpcode::Binary);
    }

    static constexpr bool can_use_common_tcp_frame_fast_path(const WsFrameHeader& header) {
        return can_use_common_tcp_fast_path(header.opcode, header.fin) &&
               !header.rsv1 && !header.rsv2 && !header.rsv3;
    }

    bool try_prepare_common_tcp_frame(WsOpcode opcode, const std::string& payload, bool fin) {
        if constexpr (!is_tcp_socket_v<SocketType>) {
            return false;
        } else {
            if (!can_use_common_tcp_fast_path(opcode, fin)) {
                return false;
            }

            prepare_common_tcp_frame_header(opcode, payload.size());
            m_payload_buffer = payload;
            finalize_writev_buffers(true);
            return true;
        }
    }

    bool try_prepare_common_tcp_frame(WsOpcode opcode, std::string&& payload, bool fin) {
        if constexpr (!is_tcp_socket_v<SocketType>) {
            return false;
        } else {
            if (!can_use_common_tcp_fast_path(opcode, fin)) {
                return false;
            }

            prepare_common_tcp_frame_header(opcode, payload.size());
            m_payload_buffer = std::move(payload);
            finalize_writev_buffers(true);
            return true;
        }
    }

    bool try_prepare_common_tcp_frame(const WsFrame& frame) {
        if constexpr (!is_tcp_socket_v<SocketType>) {
            return false;
        } else {
            if (!can_use_common_tcp_frame_fast_path(frame.header)) {
                return false;
            }

            prepare_common_tcp_frame_header(frame.header.opcode, frame.payload.size());
            m_payload_buffer = frame.payload;
            finalize_writev_buffers(true);
            return true;
        }
    }

    bool try_prepare_common_tcp_frame(WsFrame&& frame) {
        if constexpr (!is_tcp_socket_v<SocketType>) {
            return false;
        } else {
            if (!can_use_common_tcp_frame_fast_path(frame.header)) {
                return false;
            }

            prepare_common_tcp_frame_header(frame.header.opcode, frame.payload.size());
            m_payload_buffer = std::move(frame.payload);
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

    void prepare_send_frame(const WsFrame& frame) {
        if constexpr (is_tcp_socket_v<SocketType>) {
            if (!try_prepare_common_tcp_frame(frame)) {
                prepare_writev_buffers(frame);
            }
        } else {
            WsFrameParser::encode_into(m_buffer, frame, m_setting.use_mask);
            m_remaining_bytes = m_buffer.size();
        }
    }

    void prepare_send_frame(WsFrame&& frame) {
        if constexpr (is_tcp_socket_v<SocketType>) {
            if (!try_prepare_common_tcp_frame(frame)) {
                prepare_writev_buffers(std::move(frame));
            }
        } else {
            WsFrameParser::encode_into(m_buffer, frame, m_setting.use_mask);
            m_remaining_bytes = m_buffer.size();
        }
    }

    void prepare_writev_buffers(const WsFrame& frame) {
        m_buffer = WsFrameParser::to_bytes_header(frame, m_setting.use_mask, m_masking_key);
        m_payload_buffer = frame.payload;
        finalize_writev_buffers(false);
    }

    void prepare_writev_buffers(WsFrame&& frame) {
        m_buffer = WsFrameParser::to_bytes_header(frame, m_setting.use_mask, m_masking_key);
        m_payload_buffer = std::move(frame.payload);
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
    std::shared_ptr<galay::kernel::AsyncMutex> m_write_mutex;
    std::string m_buffer;
    std::string m_payload_buffer;
    IoVecCursor m_writev_cursor;
    size_t m_remaining_bytes;
    bool m_send_active = false;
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
