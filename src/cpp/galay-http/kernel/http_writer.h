/**
 * @file http_writer.h
 * @brief HTTP 写入器，基于异步状态机将 HTTP 消息写入 Socket
 * @author galay-http
 * @version 1.0.0
 *
 * @details 提供 HttpWriterImpl 模板类，支持将 HTTP 响应、请求和 chunked 数据
 * 写入 AsyncTcpSocket 或 SslSocket。内部使用 iovec 零拷贝技术，
 * 结合异步状态机实现高效的非阻塞写入。
 */

#ifndef GALAY_HTTP_WRITER_H
#define GALAY_HTTP_WRITER_H

#include "writer_settings.h"
#include "../common/http_log.h"
#include "../common/iovec_utils.h"
#include "../protoc/http_response.h"
#include "../protoc/http_request.h"
#include "../protoc/http_error.h"
#include "../protoc/http_chunk.h"
#include "../../galay-kernel/core/awaitable.h"
#include "../../galay-kernel/core/configured_io_timeout.hpp"
#include "../../galay-kernel/async/async_tcp.h"
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <concepts>
#include <expected>
#include <limits.h>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>
#include <sys/uio.h>

#ifdef GALAY_SSL_FEATURE_ENABLED
#include "../../galay-utils/buffer/bytes.hpp"
#include "../../galay-ssl/async/ssl_await.h"
#include "../../galay-ssl/async/ssl_socket.h"
#endif

namespace galay::http
{

using namespace galay::kernel;
using namespace galay::async;
#ifdef GALAY_SSL_FEATURE_ENABLED
using ::galay::utils::Bytes;
#endif

template<typename SocketType>
class HttpWriterImpl;

/**
 * @brief TCP Socket 类型判断特征
 */
template<typename T>
struct is_tcp_socket : std::false_type {};

template<>
struct is_tcp_socket<AsyncTcpSocket> : std::true_type {};

/**
 * @brief 判断 T 是否为 TCP Socket 的内联常量
 */
template<typename T>
inline constexpr bool is_tcp_socket_v = is_tcp_socket<T>::value;

/**
 * @brief SSL Socket 类型判断特征（用于 writer）
 */
template<typename T>
struct is_http_writer_ssl_socket : std::false_type {};

#ifdef GALAY_SSL_FEATURE_ENABLED
template<>
struct is_http_writer_ssl_socket<galay::ssl::SslSocket> : std::true_type {};
#endif

/**
 * @brief 判断 T 是否为 SSL Socket 的内联常量（用于 writer）
 */
template<typename T>
inline constexpr bool is_http_writer_ssl_socket_v = is_http_writer_ssl_socket<T>::value;

namespace detail {

#if defined(IOV_MAX)
inline constexpr size_t kHttpMaxWritevIovecs = static_cast<size_t>(IOV_MAX);
#elif defined(UIO_MAXIOV)
inline constexpr size_t kHttpMaxWritevIovecs = static_cast<size_t>(UIO_MAXIOV);
#else
inline constexpr size_t kHttpMaxWritevIovecs = 1024;
#endif

inline constexpr size_t kHttpBatchZeroCopyPayloadThreshold = 512;

inline HttpError make_send_http_error(const IOError& io_error) {
    if (IOError::contains(io_error.code(), kTimeout)) {
        return HttpError(kSendTimeOut, io_error.message());
    }
    return HttpError(kSendError, io_error.message());
}

/**
 * @brief HTTP TCP 写入状态机
 * @tparam SocketType Socket 类型
 * @tparam UseWritev 是否使用 writev（true）或 send（false）
 */
template<typename SocketType, bool UseWritev>
struct HttpTcpWriteMachine {
    using result_type = std::expected<bool, HttpError>;
    static constexpr auto kSequenceOwnerDomain = galay::kernel::SequenceOwnerDomain::Write;

    explicit HttpTcpWriteMachine(HttpWriterImpl<SocketType>* writer)
        : m_writer(writer) {}

    MachineAction<result_type> advance() {
        if (m_result.has_value()) {
            return MachineAction<result_type>::complete(std::move(*m_result));
        }

        if (m_writer->get_remaining_bytes() == 0) {
            m_result = true;
            return MachineAction<result_type>::complete(true);
        }

        if constexpr (UseWritev) {
            const auto* iov_data = m_writer->get_iovecs_data();
            const size_t iov_count = m_writer->get_iovecs_count();
            if (iov_data == nullptr || iov_count == 0) {
                m_writer->reset_pending_write_state();
                fail_with_message("No remaining iovec to write");
                return MachineAction<result_type>::complete(std::move(*m_result));
            }
            return MachineAction<result_type>::wait_writev(
                iov_data,
                std::min<size_t>(iov_count, kHttpMaxWritevIovecs));
        } else {
            if (m_writer->get_remaining_bytes() > m_writer->buffer_size()) {
                m_writer->reset_pending_write_state();
                fail_with_message("Writer buffer state inconsistent");
                return MachineAction<result_type>::complete(std::move(*m_result));
            }
            return MachineAction<result_type>::wait_write(
                m_writer->buffer_data() + m_writer->sent_bytes(),
                m_writer->get_remaining_bytes());
        }
    }

    void on_read(std::expected<size_t, IOError>) {}

    void on_write(std::expected<size_t, IOError> result) {
        if (!result) {
            m_writer->reset_pending_write_state();
            fail_with_io(result.error(), UseWritev ? "writev" : "send");
            return;
        }

        const size_t written = result.value();
        if (written == 0) {
            m_writer->reset_pending_write_state();
            fail_with_message("TCP send returned zero bytes");
            return;
        }
        if constexpr (UseWritev) {
            m_writer->update_remaining_writev(written);
        } else {
            m_writer->update_remaining(written);
        }

        if (m_writer->get_remaining_bytes() == 0) {
            m_result = true;
            return;
        }

        if constexpr (UseWritev) {
            if (m_writer->get_iovecs_data() == nullptr || m_writer->get_iovecs_count() == 0) {
                m_writer->reset_pending_write_state();
                fail_with_message("No remaining iovec to write");
            }
        }
    }

private:
    void fail_with_io(const IOError& io_error, const char*) {
        m_result = std::unexpected(make_send_http_error(io_error));
    }

    void fail_with_message(const char* message) {
        m_result = std::unexpected(HttpError(kSendError, message));
    }

    HttpWriterImpl<SocketType>* m_writer;
    std::optional<result_type> m_result;
};

#ifdef GALAY_SSL_FEATURE_ENABLED
/**
 * @brief HTTP SSL 发送状态机
 * @tparam SocketType Socket 类型
 */
template<typename SocketType>
struct HttpSslSendMachine {
    using result_type = std::expected<bool, HttpError>;
    static constexpr auto kSequenceOwnerDomain = galay::kernel::SequenceOwnerDomain::Write;

    explicit HttpSslSendMachine(HttpWriterImpl<SocketType>* writer)
        : m_writer(writer) {}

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
                m_writer->reset_pending_write_state();
                m_result = std::unexpected(HttpError(kSendError, "Invalid SSL writev segment"));
                return galay::ssl::SslMachineAction<result_type>::complete(std::move(*m_result));
            }
            if (sel.chunk.empty()) {
                m_writer->reset_pending_write_state();
                m_result = true;
                return galay::ssl::SslMachineAction<result_type>::complete(true);
            }
            return galay::ssl::SslMachineAction<result_type>::send(
                sel.chunk.data(), sel.chunk.size());
        }

        if (m_writer->get_remaining_bytes() > m_writer->buffer_size()) {
            m_writer->reset_pending_write_state();
            m_result = std::unexpected(HttpError(kSendError, "Writer buffer state inconsistent"));
            return galay::ssl::SslMachineAction<result_type>::complete(std::move(*m_result));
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
        if (!result) {
            m_writer->reset_pending_write_state();
            if (result.error().code() == galay::ssl::SslErrorCode::kTimeout) {
                m_result = std::unexpected(HttpError(kSendTimeOut, result.error().message()));
            } else {
                m_result = std::unexpected(HttpError(result.error()));
            }
            return;
        }

        if (result.value() == 0) {
            m_writer->reset_pending_write_state();
            m_result = std::unexpected(HttpError(kSendError, "SSL send returned zero bytes"));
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
    HttpWriterImpl<SocketType>* m_writer;
    std::optional<result_type> m_result;
    bool m_using_writev_cursor = false;
    std::array<char, galay::ssl::detail::kSslBatchCoalesceCap> m_coalesce{};
};
#endif

/**
 * @brief 构建异步发送操作
 * @tparam SocketType Socket 类型
 * @tparam UseWritev 是否使用 writev
 * @param socket Socket 引用
 * @param writer 写入器引用
 * @return 可 co_await 的异步操作；co_await 结果为
 *         std::expected<bool, HttpError>，成功值为 true，失败时 error() 为 HttpError
 */
template<typename SocketType, bool UseWritev>
auto build_send_awaitable(SocketType& socket, HttpWriterImpl<SocketType>& writer) {
    using ResultType = std::expected<bool, HttpError>;
    if constexpr (is_http_writer_ssl_socket_v<SocketType>) {
#ifdef GALAY_SSL_FEATURE_ENABLED
        return galay::ssl::SslAwaitableBuilder<ResultType>::from_state_machine(
                   socket.controller(),
                   &socket,
                   HttpSslSendMachine<SocketType>(&writer))
            .build();
#else
        static_assert(!sizeof(SocketType), "SSL support is disabled");
#endif
    } else {
        return AwaitableBuilder<ResultType>::from_state_machine(
                   socket.controller(),
                   HttpTcpWriteMachine<SocketType, UseWritev>(&writer))
            .build();
    }
}

template <typename InnerAwaitableT>
class HttpConfiguredTimeoutAwaitable
    : public galay::kernel::ForwardingAwaitable<HttpConfiguredTimeoutAwaitable<InnerAwaitableT>>
    , public galay::kernel::TimeoutSupport<HttpConfiguredTimeoutAwaitable<InnerAwaitableT>>
{
public:
    static constexpr bool kSupportsPostSuspendTimeoutBind = true;
    friend class galay::kernel::ForwardingAwaitable<HttpConfiguredTimeoutAwaitable<InnerAwaitableT>>;
    using Result = decltype(std::declval<InnerAwaitableT&>().await_resume());

    HttpConfiguredTimeoutAwaitable(InnerAwaitableT&& inner,
                                   std::chrono::milliseconds configured_timeout) noexcept(
        std::is_nothrow_move_constructible_v<InnerAwaitableT>)
        : m_inner(std::move(inner))
        , m_cfg_timeout(configured_timeout > std::chrono::milliseconds::zero()
                            ? configured_timeout
                            : std::chrono::milliseconds(-1))
    {
    }

    HttpConfiguredTimeoutAwaitable(HttpConfiguredTimeoutAwaitable&&) noexcept = default;
    HttpConfiguredTimeoutAwaitable& operator=(HttpConfiguredTimeoutAwaitable&&) noexcept = default;
    HttpConfiguredTimeoutAwaitable(const HttpConfiguredTimeoutAwaitable&) = delete;
    HttpConfiguredTimeoutAwaitable& operator=(const HttpConfiguredTimeoutAwaitable&) = delete;

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &&
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<HttpConfiguredTimeoutAwaitable<InnerAwaitableT>>{
            std::move(*this), t};
    }

    [[nodiscard]] auto timeout(std::chrono::milliseconds t) &
    {
        m_cfg_timeout.disable();
        return galay::kernel::WithTimeout<HttpConfiguredTimeoutAwaitable<InnerAwaitableT>>{
            std::move(*this), t};
    }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle)
    {
        return m_cfg_timeout.suspend_with_optional_timeout(m_inner, handle);
    }

    Result await_resume()
    {
        m_cfg_timeout.finish_before_resume(m_inner);
        return m_inner.await_resume();
    }

    void bind_timeout_timer(galay::kernel::TimeoutTimer* timer) noexcept
    {
        m_inner.bind_timeout_timer(timer);
    }

    void bind_inline_timeout_timer(galay::kernel::InlineIoTimeoutTimer* timer) noexcept
    {
        m_inner.bind_inline_timeout_timer(timer);
    }

    void cancel_bound_timeout_timer() noexcept
    {
        m_inner.cancel_bound_timeout_timer();
    }

private:
    InnerAwaitableT m_inner;
    galay::kernel::detail::ConfiguredTimeoutBinder m_cfg_timeout{};
};

} // namespace detail

/**
 * @brief HTTP 写入器模板类
 * @tparam SocketType Socket 类型（AsyncTcpSocket 或 SslSocket）
 * @details 将 HTTP 响应、请求和 chunked 数据异步写入 Socket。
 *          TCP 模式使用 writev 零拷贝，SSL 模式使用 send。
 */
template<typename SocketType>
class HttpWriterImpl
{
public:
    struct FastPathCounters {
        size_t ssl_coalesced_layout_hits = 0; ///< SSL 合并布局命中次数
    };

    /**
     * @brief 构造函数
     * @param setting 写入器配置
     * @param socket Socket 引用
     */
    HttpWriterImpl(const HttpWriterSetting& setting, SocketType& socket)
        : m_setting(setting)
        , m_socket(&socket)
        , m_remaining_bytes(0)
    {
        m_writev_cursor.reserve(2);
    }

    /**
     * @brief 异步发送 HTTP 响应
     * @param response HTTP 响应对象
     * @return 可 co_await 的异步操作；co_await 结果为
     *         std::expected<bool, HttpError>，成功值为 true，失败时 error() 为 HttpError
     * @note 启动新发送时会复制响应体到 writer，不转移 response 的响应体
     */
    auto send_response(HttpResponse& response) {
        reset_pending_write_state();
        log_response_status(response.header().code());
        const int status_int = static_cast<int>(response.header().code());
        const bool is_1xx_or_204 = (status_int >= 100 && status_int < 200) || status_int == 204;
        const bool suppress_body = is_1xx_or_204 || status_int == 205 || status_int == 304;
        const std::string& body = response.body_str();
        if (is_1xx_or_204) {
            (void)response.header().header_pairs().remove_header_pair("Content-Length");
            (void)response.header().header_pairs().remove_header_pair("Transfer-Encoding");
        } else if (status_int == 205) {
            (void)response.header().header_pairs().remove_header_pair("Transfer-Encoding");
            (void)response.header().header_pairs().set_header_pair("Content-Length", "0");
        } else if (!suppress_body && !response.header().is_chunked()) {
            ensure_content_length(response.header().header_pairs(), body.size());
        }

        const std::string_view effective_body =
            suppress_body ? std::string_view{} : std::string_view(body);
        if constexpr (is_tcp_socket_v<SocketType>) {
            prepare_tcp_message_copy(response.header(), effective_body);
        } else {
            prepare_ssl_message(response.header(), effective_body);
        }

        if constexpr (is_tcp_socket_v<SocketType>) {
            return with_configured_timeout(make_writev_awaitable());
        } else {
            return with_configured_timeout(make_send_awaitable());
        }
    }

    /**
     * @brief 异步发送 HTTP 响应（右值重载）
     * @param response HTTP 响应对象；启动新的 TCP 发送时会转移其响应体
     * @return 可 co_await 的异步操作；co_await 结果为
     *         std::expected<bool, HttpError>，成功值为 true，失败时 error() 为 HttpError
     * @note 启动新发送时，待发送数据会在返回异步操作前保存到 writer，不持有 response 引用
     */
    auto send_response(HttpResponse&& response) {
        reset_pending_write_state();
        log_response_status(response.header().code());
        const int status_int = static_cast<int>(response.header().code());
        const bool is_1xx_or_204 = (status_int >= 100 && status_int < 200) || status_int == 204;
        const bool suppress_body = is_1xx_or_204 || status_int == 205 || status_int == 304;
        const size_t body_size = response.body_str().size();
        if (is_1xx_or_204) {
            (void)response.header().header_pairs().remove_header_pair("Content-Length");
            (void)response.header().header_pairs().remove_header_pair("Transfer-Encoding");
        } else if (status_int == 205) {
            (void)response.header().header_pairs().remove_header_pair("Transfer-Encoding");
            (void)response.header().header_pairs().set_header_pair("Content-Length", "0");
        } else if (!suppress_body && !response.header().is_chunked()) {
            ensure_content_length(response.header().header_pairs(), body_size);
        }

        if constexpr (is_tcp_socket_v<SocketType>) {
            prepare_tcp_message_move(response.header(),
                                     suppress_body ? std::string{} : response.get_body_str());
        } else {
            prepare_ssl_message(response.header(),
                                suppress_body ? std::string_view{} : std::string_view(response.body_str()));
        }

        if constexpr (is_tcp_socket_v<SocketType>) {
            return with_configured_timeout(make_writev_awaitable());
        } else {
            return with_configured_timeout(make_send_awaitable());
        }
    }

    /**
     * @brief 异步批量发送 HTTP/1.1 响应（适用于 HTTP Pipelining 批量回包）
     * @param responses 待发送响应切片；调用方需保证切片在 co_await 完成前有效
     */
    auto send_responses(std::span<HttpResponse> responses) {
        reset_pending_write_state();
        prepare_batch_responses(responses);
        return with_configured_timeout(make_writev_awaitable());
    }

    /**
     * @brief 异步发送 HTTP 请求
     * @param request HTTP 请求对象
     * @return 可 co_await 的异步操作；co_await 结果为
     *         std::expected<bool, HttpError>，成功值为 true，失败时 error() 为 HttpError
     */
    auto send_request(HttpRequest& request) {
        reset_pending_write_state();
        const std::string& body = request.body_str();
        if (!request.header().is_chunked()) {
            ensure_content_length(request.header().header_pairs(), body.size());
        }

        if constexpr (is_tcp_socket_v<SocketType>) {
            prepare_tcp_message_copy(request.header(), body);
        } else {
            prepare_ssl_message(request.header(), body);
        }

        if constexpr (is_tcp_socket_v<SocketType>) {
            return with_configured_timeout(make_writev_awaitable());
        } else {
            return with_configured_timeout(make_send_awaitable());
        }
    }

    /**
     * @brief 异步发送 HTTP 请求（右值重载）
     * @param request HTTP 请求对象；启动新的 TCP 发送时会转移其请求体
     * @return 可 co_await 的异步操作；co_await 结果为
     *         std::expected<bool, HttpError>，成功值为 true，失败时 error() 为 HttpError
     * @note 启动新发送时，待发送数据会在返回异步操作前保存到 writer，不持有 request 引用
     */
    auto send_request(HttpRequest&& request) {
        reset_pending_write_state();
        const size_t body_size = request.body_str().size();
        if (!request.header().is_chunked()) {
            ensure_content_length(request.header().header_pairs(), body_size);
        }

        if constexpr (is_tcp_socket_v<SocketType>) {
            prepare_tcp_message_move(request.header(), request.get_body_str());
        } else {
            prepare_ssl_message(request.header(), request.body_str());
        }

        if constexpr (is_tcp_socket_v<SocketType>) {
            return with_configured_timeout(make_writev_awaitable());
        } else {
            return with_configured_timeout(make_send_awaitable());
        }
    }

    /**
     * @brief 异步发送 HTTP 响应头
     * @param header HTTP 响应头
     * @return 可 co_await 的异步操作；co_await 结果为
     *         std::expected<bool, HttpError>，成功值为 true，失败时 error() 为 HttpError
     * @note 启动新发送时，待发送数据会在返回异步操作前保存到 writer，不持有 header 引用
     */
    auto send_header(HttpResponseHeader& header) {
        reset_pending_write_state();
        log_response_status(header.code());
        header.append_to(m_buffer);
        m_remaining_bytes = m_buffer.size();

        return with_configured_timeout(make_send_awaitable());
    }

    /**
     * @brief 异步发送 HTTP 响应头（右值重载）
     * @param header HTTP 响应头
     * @return 可 co_await 的异步操作；co_await 结果为
     *         std::expected<bool, HttpError>，成功值为 true，失败时 error() 为 HttpError
     */
    auto send_header(HttpResponseHeader&& header) {
        return send_header(header);
    }

    /**
     * @brief 异步发送 HTTP 请求头
     * @param header HTTP 请求头
     * @return 可 co_await 的异步操作；co_await 结果为
     *         std::expected<bool, HttpError>，成功值为 true，失败时 error() 为 HttpError
     * @note 启动新发送时，待发送数据会在返回异步操作前保存到 writer，不持有 header 引用
     */
    auto send_header(HttpRequestHeader& header) {
        reset_pending_write_state();
        header.append_to(m_buffer);
        m_remaining_bytes = m_buffer.size();

        return with_configured_timeout(make_send_awaitable());
    }

    /**
     * @brief 异步发送 HTTP 请求头（右值重载）
     * @param header HTTP 请求头
     * @return 可 co_await 的异步操作；co_await 结果为
     *         std::expected<bool, HttpError>，成功值为 true，失败时 error() 为 HttpError
     */
    auto send_header(HttpRequestHeader&& header) {
        return send_header(header);
    }

    /**
     * @brief 异步发送原始数据（拷贝持有）
     */
    auto send(const std::string& data) {
        reset_pending_write_state();
        m_buffer = data;
        m_remaining_bytes = m_buffer.size();

        return with_configured_timeout(make_send_awaitable());
    }

    /**
     * @brief 异步发送原始数据（移动语义）
     * @param data 待发送数据
     * @return 可 co_await 的异步操作；co_await 结果为
     *         std::expected<bool, HttpError>，成功值为 true，失败时 error() 为 HttpError
     */
    auto send(std::string&& data) {
        reset_pending_write_state();
        m_buffer = std::move(data);
        m_remaining_bytes = m_buffer.size();

        return with_configured_timeout(make_send_awaitable());
    }

    /**
     * @brief 异步发送原始数据（指针+长度）
     * @param buffer 数据指针
     * @param length 数据长度
     * @return 可 co_await 的异步操作；co_await 结果为
     *         std::expected<bool, HttpError>，成功值为 true，失败时 error() 为 HttpError
     */
    auto send(const char* buffer, size_t length) {
        reset_pending_write_state();
        if (buffer != nullptr && length > 0) {
            m_buffer.assign(buffer, length);
        }
        m_remaining_bytes = m_buffer.size();

        return with_configured_timeout(make_send_awaitable());
    }

    /**
     * @brief 零拷贝借用发送外部连续字节视图
     * @note 调用方必须保证 data 对应的底层存储在 co_await 完成前保持有效
     */
    template<std::same_as<std::string_view> View>
    auto send(View data) {
        reset_pending_write_state();
        m_external_buffer = data.data();
        m_external_buffer_size = data.size();
        m_remaining_bytes = data.size();

        return with_configured_timeout(make_send_awaitable());
    }

    /**
     * @brief 批量零拷贝发送多段连续字节视图（TCP writev / SSL 游标小段合并 + 大段零拷贝）
     * @note 调用方必须保证 buffers 及各段底层存储在 co_await 完成前保持有效
     */
    auto send(std::span<const std::string_view> buffers) {
        reset_pending_write_state();
        m_writev_cursor.reserve(buffers.size());
        for (const auto sv : buffers) {
            if (!sv.empty()) {
                m_writev_cursor.append({const_cast<char*>(sv.data()), sv.size()});
            }
        }
        m_remaining_bytes = m_writev_cursor.remaining_bytes();
        return with_configured_timeout(make_writev_awaitable());
    }

    /**
     * @brief 异步发送 chunked 编码数据块（拷贝持有）
     */
    auto send_chunk(const std::string& data, bool is_last = false) {
        reset_pending_write_state();
        m_buffer = Chunk::to_chunk(data, is_last);
        m_remaining_bytes = m_buffer.size();

        return with_configured_timeout(make_send_awaitable());
    }

    /**
     * @brief 异步发送 chunked 编码数据块（移动持有）
     */
    auto send_chunk(std::string&& data, bool is_last = false) {
        reset_pending_write_state();
        if (is_last) {
            m_buffer.assign("0\r\n\r\n", 5);
            m_writev_cursor.append({const_cast<char*>(m_buffer.data()), m_buffer.size()});
        } else if (!data.empty()) {
            const size_t threshold = m_setting.get_writev_coalesce_threshold();
            if (threshold > 0 && data.size() + 24 <= threshold) {
                append_encoded_chunk(m_buffer, data);
                m_writev_cursor.append({const_cast<char*>(m_buffer.data()), m_buffer.size()});
            } else {
                m_body_buffer = std::move(data);
                prepare_single_chunk_writev(m_body_buffer);
            }
        }
        m_remaining_bytes = m_writev_cursor.remaining_bytes();
        return with_configured_timeout(make_writev_awaitable());
    }

    /**
     * @brief 零拷贝借用发送 chunked 编码数据块
     * @note 调用方必须保证 data 对应的底层存储在 co_await 完成前保持有效
     */
    template<std::same_as<std::string_view> View>
    auto send_chunk(View data, bool is_last = false) {
        reset_pending_write_state();
        if (is_last) {
            m_buffer.assign("0\r\n\r\n", 5);
            m_writev_cursor.append({const_cast<char*>(m_buffer.data()), m_buffer.size()});
        } else if (!data.empty()) {
            prepare_single_chunk_writev(data);
        }
        m_remaining_bytes = m_writev_cursor.remaining_bytes();
        return with_configured_timeout(make_writev_awaitable());
    }

    /**
     * @brief 批量发送 chunked 编码数据块（小块聚合 + 大块零拷贝游标发送，TCP 与 SSL 共享单一布局）
     * @param chunks 待编码的非空 chunk 视图数组（空视图自动跳过）
     * @param finish 是否在批次末尾追加终止 chunk "0\r\n\r\n"
     * @note 调用方必须保证 chunks 及各段底层存储在 co_await 完成前保持有效
     */
    auto send_chunks(std::span<const std::string_view> chunks, bool finish = false) {
        reset_pending_write_state();
        prepare_batch_chunks(chunks, finish);
        return with_configured_timeout(make_writev_awaitable());
    }

    void update_remaining(size_t bytes_sent) {
        if (bytes_sent >= m_remaining_bytes) {
            m_remaining_bytes = 0;
            m_buffer.clear();
            m_body_buffer.clear();
            clear_external_buffer();
            m_writev_cursor.clear();
        } else {
            m_remaining_bytes -= bytes_sent;
        }
    }

    void update_remaining_writev(size_t bytes_sent) {
        const size_t advanced = m_writev_cursor.advance(bytes_sent);
        if (advanced >= m_remaining_bytes) {
            m_remaining_bytes = 0;
            m_buffer.clear();
            m_body_buffer.clear();
            clear_external_buffer();
            m_writev_cursor.clear();
        } else {
            m_remaining_bytes -= advanced;
        }
    }

    void reset_pending_write_state() noexcept {
        m_remaining_bytes = 0;
        m_buffer.clear();
        m_body_buffer.clear();
        clear_external_buffer();
        m_writev_cursor.clear();
    }

    size_t get_remaining_bytes() const {
        return m_remaining_bytes;
    }

    const char* buffer_data() const {
        return m_external_buffer != nullptr ? m_external_buffer : m_buffer.data();
    }

    size_t buffer_size() const {
        return current_buffer_size();
    }

    size_t sent_bytes() const {
        const size_t total = current_buffer_size();
        return m_remaining_bytes <= total ? (total - m_remaining_bytes) : total;
    }

    std::vector<iovec> get_iovecs_copy() const {
        std::vector<iovec> out;
        m_writev_cursor.export_window(out);
        return out;
    }

    void copy_iovecs_to(std::vector<iovec>& out) const {
        m_writev_cursor.export_window(out);
    }

    const iovec* get_iovecs_data() const {
        return m_writev_cursor.data();
    }

    size_t get_iovecs_count() const {
        return m_writev_cursor.count();
    }

private:
    template<typename Awaitable>
    auto with_configured_timeout(Awaitable&& awaitable) {
        return detail::HttpConfiguredTimeoutAwaitable<std::remove_cvref_t<Awaitable>>(
            std::forward<Awaitable>(awaitable),
            std::chrono::milliseconds(m_setting.get_send_timeout()));
    }

    auto make_send_awaitable() {
        return detail::build_send_awaitable<SocketType, false>(*m_socket, *this);
    }

    auto make_writev_awaitable() {
        return detail::build_send_awaitable<SocketType, true>(*m_socket, *this);
    }

    static void ensure_content_length(HeaderPair& headers, size_t size) {
        char buf[24];
        const auto [end, ec] = std::to_chars(buf, buf + sizeof(buf), size);
        const HttpErrorCode result = headers.add_header_pair_if_not_exist(
            "Content-Length",
            ec == std::errc{} ? std::string(buf, static_cast<size_t>(end - buf)) : std::to_string(size));
        if (result != kNoError && result != kHeaderPairExist) {
            HTTP_LOG_WARN("[writer] [content-length-header-fail]", "code={}", static_cast<int>(result));
        }
    }

    template <typename HeaderType>
    void prepare_tcp_message_copy(const HeaderType& header, std::string_view body) {
        clear_external_buffer();
        m_buffer.clear();
        header.append_to(m_buffer);
        const size_t total_size = m_buffer.size() + body.size();
        const size_t coalesce_threshold = m_setting.get_writev_coalesce_threshold();
        if (coalesce_threshold > 0 && total_size <= coalesce_threshold) {
            if (!body.empty()) {
                if (m_buffer.capacity() < total_size) {
                    m_buffer.reserve(total_size);
                }
                m_buffer.append(body.data(), body.size());
            }
            m_body_buffer.clear();
            std::array<iovec, 2> iovecs{};
            iovecs[0] = {const_cast<char*>(m_buffer.data()), m_buffer.size()};
            m_writev_cursor.reset(iovecs, 1);
            m_remaining_bytes = m_writev_cursor.remaining_bytes();
            return;
        }
        m_body_buffer.assign(body.data(), body.size());
        set_two_segment_writev_cursor();
    }

    template <typename HeaderType>
    void prepare_tcp_message_move(const HeaderType& header, std::string&& body) {
        clear_external_buffer();
        m_buffer.clear();
        header.append_to(m_buffer);
        const size_t total_size = m_buffer.size() + body.size();
        const size_t coalesce_threshold = m_setting.get_writev_coalesce_threshold();
        if (coalesce_threshold > 0 && total_size <= coalesce_threshold) {
            if (!body.empty()) {
                if (m_buffer.capacity() < total_size) {
                    m_buffer.reserve(total_size);
                }
                m_buffer.append(body.data(), body.size());
            }
            m_body_buffer.clear();
            std::array<iovec, 2> iovecs{};
            iovecs[0] = {const_cast<char*>(m_buffer.data()), m_buffer.size()};
            m_writev_cursor.reset(iovecs, 1);
            m_remaining_bytes = m_writev_cursor.remaining_bytes();
            return;
        }
        m_body_buffer = std::move(body);
        set_two_segment_writev_cursor();
    }

    void set_two_segment_writev_cursor() {
        std::array<iovec, 2> iovecs{};
        size_t iov_count = 0;
        iovecs[iov_count++] = {const_cast<char*>(m_buffer.data()), m_buffer.size()};
        if (!m_body_buffer.empty()) {
            iovecs[iov_count++] = {const_cast<char*>(m_body_buffer.data()), m_body_buffer.size()};
        }
        m_writev_cursor.reset(iovecs, iov_count);
        m_remaining_bytes = m_writev_cursor.remaining_bytes();
    }

    template <typename HeaderType>
    void prepare_ssl_message(const HeaderType& header, std::string_view body) {
        clear_external_buffer();
        m_buffer.clear();
        header.append_to(m_buffer);
        if (!body.empty()) {
            const size_t total_size = m_buffer.size() + body.size();
            if (m_buffer.capacity() < total_size) {
                m_buffer.reserve(total_size);
            }
            m_buffer.append(body.data(), body.size());
        }
        m_remaining_bytes = m_buffer.size();
        ++m_fast_path_counters.ssl_coalesced_layout_hits;
    }

    static size_t format_chunk_prefix(char (&prefix)[24], size_t len) noexcept {
        const auto [ptr, ec] = std::to_chars(prefix, prefix + sizeof(prefix) - 2, len, 16);
        if (ec != std::errc{}) {
            return 0;
        }
        const size_t n = static_cast<size_t>(ptr - prefix);
        prefix[n] = '\r';
        prefix[n + 1] = '\n';
        return n + 2;
    }

    static void append_encoded_chunk(std::string& out, std::string_view data) {
        char prefix[24];
        const size_t prefix_len = format_chunk_prefix(prefix, data.size());
        out.reserve(out.size() + prefix_len + data.size() + 2);
        out.append(prefix, prefix_len);
        if (!data.empty()) {
            out.append(data.data(), data.size());
        }
        out.append("\r\n", 2);
    }

    void prepare_single_chunk_writev(std::string_view data) {
        char prefix[24];
        const size_t prefix_len = format_chunk_prefix(prefix, data.size());
        m_buffer.reserve(prefix_len + 2);
        m_buffer.append(prefix, prefix_len);
        m_buffer.append("\r\n", 2);
        m_writev_cursor.append({const_cast<char*>(m_buffer.data()), prefix_len});
        if (!data.empty()) {
            m_writev_cursor.append({const_cast<char*>(data.data()), data.size()});
        }
        m_writev_cursor.append({const_cast<char*>(m_buffer.data()) + prefix_len, 2});
    }

    void prepare_batch_chunks(std::span<const std::string_view> chunks, bool finish) {
        clear_external_buffer();
        m_buffer.clear();
        m_body_buffer.clear();
        m_writev_cursor.clear();

        size_t buffer_bytes = finish ? 5 : 0;
        size_t zero_copy_count = 0;
        for (const auto sv : chunks) {
            if (sv.empty()) {
                continue;
            }
            buffer_bytes += 20;
            if (sv.size() > detail::kHttpBatchZeroCopyPayloadThreshold) {
                ++zero_copy_count;
            } else {
                buffer_bytes += sv.size();
            }
        }
        m_buffer.reserve(buffer_bytes);
        m_writev_cursor.reserve(1 + zero_copy_count * 2);
        size_t run_offset = 0;
        char prefix[24];
        for (const auto sv : chunks) {
            if (sv.empty()) {
                continue;
            }
            const size_t prefix_len = format_chunk_prefix(prefix, sv.size());
            m_buffer.append(prefix, prefix_len);
            if (sv.size() > detail::kHttpBatchZeroCopyPayloadThreshold) {
                const size_t run_len = m_buffer.size() - run_offset;
                if (run_len > 0) {
                    m_writev_cursor.append({const_cast<char*>(m_buffer.data()) + run_offset, run_len});
                }
                m_writev_cursor.append({const_cast<char*>(sv.data()), sv.size()});
                run_offset = m_buffer.size();
            } else {
                m_buffer.append(sv.data(), sv.size());
            }
            m_buffer.append("\r\n", 2);
        }
        if (finish) {
            m_buffer.append("0\r\n\r\n", 5);
        }
        if (m_buffer.size() > run_offset) {
            m_writev_cursor.append(
                {const_cast<char*>(m_buffer.data()) + run_offset, m_buffer.size() - run_offset});
        }
        m_remaining_bytes = m_writev_cursor.remaining_bytes();
    }

    static std::string_view normalize_response_for_send(HttpResponse& response) {
        log_response_status(response.header().code());
        const int status_int = static_cast<int>(response.header().code());
        const bool is_1xx_or_204 = (status_int >= 100 && status_int < 200) || status_int == 204;
        const bool suppress_body = is_1xx_or_204 || status_int == 205 || status_int == 304;
        const std::string& body = response.body_str();
        if (is_1xx_or_204) {
            (void)response.header().header_pairs().remove_header_pair("Content-Length");
            (void)response.header().header_pairs().remove_header_pair("Transfer-Encoding");
        } else if (status_int == 205) {
            (void)response.header().header_pairs().remove_header_pair("Transfer-Encoding");
            (void)response.header().header_pairs().set_header_pair("Content-Length", "0");
        } else if (!suppress_body && !response.header().is_chunked()) {
            ensure_content_length(response.header().header_pairs(), body.size());
        }
        return suppress_body ? std::string_view{} : std::string_view(body);
    }

    void prepare_batch_responses(std::span<HttpResponse> responses) {
        clear_external_buffer();
        m_buffer.clear();
        m_body_buffer.clear();
        m_writev_cursor.clear();
        if (responses.empty()) {
            m_remaining_bytes = 0;
            return;
        }

        size_t buffer_reserve = responses.size() * 192;
        size_t zero_copy_count = 0;
        for (auto& resp : responses) {
            const size_t body_len = resp.body_str().size();
            if (body_len > detail::kHttpBatchZeroCopyPayloadThreshold) {
                ++zero_copy_count;
            } else {
                buffer_reserve += body_len;
            }
        }
        // Pre-serialize into m_buffer using a 2-pass offset record if reallocation occurs,
        // so even arbitrarily long headers never invalidate iovec pointers.
        struct PendingSeg {
            bool external = false;
            size_t offset = 0;
            size_t len = 0;
            const char* ext_ptr = nullptr;
        };
        std::vector<PendingSeg> segs;
        segs.reserve(1 + zero_copy_count * 2);
        m_buffer.reserve(buffer_reserve);
        size_t run_offset = 0;
        for (auto& resp : responses) {
            const std::string_view body = normalize_response_for_send(resp);
            resp.header().append_to(m_buffer);
            if (body.size() > detail::kHttpBatchZeroCopyPayloadThreshold) {
                const size_t run_len = m_buffer.size() - run_offset;
                if (run_len > 0) {
                    segs.push_back(PendingSeg{false, run_offset, run_len, nullptr});
                }
                segs.push_back(PendingSeg{true, 0, body.size(), body.data()});
                run_offset = m_buffer.size();
            } else if (!body.empty()) {
                m_buffer.append(body.data(), body.size());
            }
        }
        if (m_buffer.size() > run_offset) {
            segs.push_back(PendingSeg{false, run_offset, m_buffer.size() - run_offset, nullptr});
        }
        m_writev_cursor.reserve(segs.size());
        for (const auto& s : segs) {
            if (s.external) {
                m_writev_cursor.append({const_cast<char*>(s.ext_ptr), s.len});
            } else {
                m_writev_cursor.append({const_cast<char*>(m_buffer.data()) + s.offset, s.len});
            }
        }
        m_remaining_bytes = m_writev_cursor.remaining_bytes();
    }

    static void log_response_status(HttpStatusCode code) {
        const int status = static_cast<int>(code);
        if (status >= 500) {
            HTTP_LOG_ERROR("[response]", "status={}", status);
        } else if (status >= 400) {
            HTTP_LOG_WARN("[response]", "status={}", status);
        } else {
            HTTP_LOG_DEBUG("[response]", "status={}", status);
        }
    }

    size_t current_buffer_size() const {
        return m_external_buffer != nullptr ? m_external_buffer_size : m_buffer.size();
    }

    void clear_external_buffer() {
        m_external_buffer = nullptr;
        m_external_buffer_size = 0;
    }

    HttpWriterSetting m_setting;
    SocketType* m_socket;
    std::string m_buffer;
    size_t m_remaining_bytes;
    std::string m_body_buffer;
    const char* m_external_buffer = nullptr;
    size_t m_external_buffer_size = 0;
    IoVecCursor m_writev_cursor;
    FastPathCounters m_fast_path_counters;
};

using HttpWriter = HttpWriterImpl<AsyncTcpSocket>;

} // namespace galay::http

#ifdef GALAY_SSL_FEATURE_ENABLED
namespace galay::http {
using HttpsWriter = HttpWriterImpl<galay::ssl::SslSocket>;
} // namespace galay::http
#endif

#endif // GALAY_HTTP_WRITER_H
