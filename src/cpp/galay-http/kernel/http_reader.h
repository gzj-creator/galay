/**
 * @file http_reader.h
 * @brief HTTP 读取器，基于异步状态机从 Socket 读取并解析 HTTP 消息
 * @author galay-http
 * @version 1.0.0
 *
 * @details 提供 HttpReaderImpl 模板类，支持从 AsyncTcpSocket 或 SslSocket 读取
 * HTTP 请求、HTTP 响应和 HTTP Chunk 数据。
 * 内部使用 RingBuffer + iovec 零拷贝技术，结合异步状态机实现高效的
 * 非阻塞读取。支持明文 TCP（readv）和 SSL 两种 IO 模式。
 */

#ifndef GALAY_HTTP_READER_H
#define GALAY_HTTP_READER_H

#include "reader_settings.h"
#include "../common/iovec_utils.h"
#include "../protoc/http_chunk.h"
#include "../protoc/http_error.h"
#include "../protoc/parse_utils.h"
#include "../protoc/http_request.h"
#include "../protoc/http_response.h"
#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-utils/buffer/bytes.hpp"
#include "../../galay-utils/buffer/ring_buffer.hpp"
#include "../../galay-kernel/core/awaitable.h"
#include "../../galay-kernel/core/task.h"
#include <chrono>
#include <coroutine>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef GALAY_SSL_FEATURE_ENABLED
#include "../../galay-ssl/async/ssl_await.h"
#include "../../galay-ssl/async/ssl_socket.h"
#endif

namespace galay::http {

using namespace galay::async;
using namespace galay::kernel;
using ::galay::utils::Bytes;
using ::galay::utils::RingBuffer;

/**
 * @brief SSL Socket 类型判断特征（默认为 false）
 * @tparam T 待判断的类型
 */
template<typename T>
struct is_ssl_socket : std::false_type {};

#ifdef GALAY_SSL_FEATURE_ENABLED
/**
 * @brief SslSocket 的特化，标记为 true
 */
template<>
struct is_ssl_socket<galay::ssl::SslSocket> : std::true_type {};
#endif

/**
 * @brief 判断 T 是否为 SSL Socket 的内联常量
 * @tparam T 待判断的类型
 */
template<typename T>
inline constexpr bool is_ssl_socket_v = is_ssl_socket<T>::value;

namespace detail {

/**
 * @brief HTTP RingBuffer TCP 读取状态机
 * @tparam StateT 读取状态类型（如 HttpRequestReadState）
 * @details 从 RingBuffer 读取数据并委托给 StateT 进行解析，
 *          使用 readv 系统调用实现零拷贝接收。
 */
template<typename StateT>
struct HttpRingBufferTcpReadMachine {
    using result_type = typename StateT::ResultType;
    static constexpr auto kSequenceOwnerDomain = galay::kernel::SequenceOwnerDomain::Read;

    explicit HttpRingBufferTcpReadMachine(std::shared_ptr<StateT> state)
        : m_state(std::move(state)) {}

    MachineAction<result_type> advance() {
        if (m_result.has_value()) {
            return MachineAction<result_type>::complete(std::move(*m_result));
        }

        if (m_state->parse_from_ring_buffer()) {
            m_result = m_state->take_result();
            return MachineAction<result_type>::complete(std::move(*m_result));
        }

        if (!m_state->prepare_recv_window()) {
            m_result = m_state->take_result();
            return MachineAction<result_type>::complete(std::move(*m_result));
        }

        return MachineAction<result_type>::wait_readv(
            m_state->recv_iovecs_data(),
            m_state->recv_iovecs_count());
    }

    void on_read(std::expected<size_t, IOError> result) {
        if (!result) {
            m_state->set_recv_error(result.error());
            m_result = m_state->take_result();
            return;
        }

        if (result.value() == 0) {
            m_state->on_peer_closed();
            m_result = m_state->take_result();
            return;
        }

        m_state->on_bytes_received(result.value());
    }

    void on_write(std::expected<size_t, IOError>) {}

    std::shared_ptr<StateT> m_state;
    std::optional<result_type> m_result;
};

#ifdef GALAY_SSL_FEATURE_ENABLED
/**
 * @brief HTTP RingBuffer SSL 读取状态机
 * @tparam StateT 读取状态类型
 * @details SSL 版本的读取状态机，使用 SSL recv 接收数据。
 */
template<typename StateT>
struct HttpRingBufferSslReadMachine {
    using result_type = typename StateT::ResultType;
    static constexpr auto kSequenceOwnerDomain = galay::kernel::SequenceOwnerDomain::Read;

    explicit HttpRingBufferSslReadMachine(std::shared_ptr<StateT> state)
        : m_state(std::move(state)) {}

    galay::ssl::SslMachineAction<result_type> advance() {
        if (m_result.has_value()) {
            return galay::ssl::SslMachineAction<result_type>::complete(std::move(*m_result));
        }

        if (m_state->parse_from_ring_buffer()) {
            m_result = m_state->take_result();
            return galay::ssl::SslMachineAction<result_type>::complete(std::move(*m_result));
        }

        char* recv_buffer = nullptr;
        size_t recv_length = 0;
        if (!m_state->prepare_recv_window(recv_buffer, recv_length)) {
            m_result = m_state->take_result();
            return galay::ssl::SslMachineAction<result_type>::complete(std::move(*m_result));
        }

        return galay::ssl::SslMachineAction<result_type>::recv(recv_buffer, recv_length);
    }

    void on_handshake(std::expected<void, galay::ssl::SslError>) {}

    void on_recv(std::expected<size_t, galay::ssl::SslError> result) {
        if (!result) {
            m_state->set_ssl_recv_error(result.error());
            m_result = m_state->take_result();
            return;
        }

        const size_t recv_bytes = result.value();
        if (recv_bytes == 0) {
            m_state->on_peer_closed();
            m_result = m_state->take_result();
            return;
        }

        m_state->on_bytes_received(recv_bytes);
    }

    void on_send(std::expected<size_t, galay::ssl::SslError>) {}

    void on_shutdown(std::expected<void, galay::ssl::SslError>) {}

    std::shared_ptr<StateT> m_state;
    std::optional<result_type> m_result;
};
#endif

/**
 * @brief HTTP 请求读取状态
 * @details 管理 RingBuffer 中 HTTP 请求的读取与解析过程，
 *          跟踪接收字节数、解析进度和错误状态。
 */
struct HttpRequestReadState {
    using ResultType = std::expected<bool, HttpError>; ///< 结果类型

    /**
     * @brief 构造函数
     * @param ring_buffer 环形缓冲区引用
     * @param setting 读取器配置
     * @param request 待填充的 HTTP 请求对象
     */
    HttpRequestReadState(RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>& ring_buffer,
                         const HttpReaderSetting& setting,
                         HttpRequest& request)
        : m_ring_buffer(&ring_buffer)
        , m_setting(&setting)
        , m_request(&request) {}

    /**
     * @brief 重置状态用于下一次读取
     * @param request 新的 HTTP 请求对象
     * @return 无返回值
     */
    void reset_for_next_read(HttpRequest& request) {
        m_request = &request;
        m_request->reset();
        m_total_received = 0;
        m_parse_iovecs.clear();
        m_write_iovecs = {};
        m_http_error.reset();
        m_read_active = false;
        ++m_generation;
    }

    /**
     * @brief 从 RingBuffer 中尝试解析 HTTP 请求
     * @return 解析完成返回 true，数据不足返回 false，出错时也返回 true（通过 take_result 获取错误）
     */
    bool parse_from_ring_buffer() {
        auto read_iovecs = borrow_read_iovecs(*m_ring_buffer);
        if (read_iovecs.empty()) {
            return false;
        }

        m_request->header().set_parse_limits(m_setting->get_max_header_count(),
                                           m_setting->get_max_header_line_size(),
                                           m_setting->get_max_uri_size());

        if (IoVecWindow::build_window(read_iovecs, m_parse_iovecs) == 0) {
            return false;
        }

        auto [error_code, consumed] =
            m_request->from_io_vec(m_parse_iovecs, m_setting->get_max_body_size());
        if (consumed > 0) {
            m_ring_buffer->consume(consumed);
        }

        if (check_body_limit_exceeded(m_request->header(), m_request->body_str())) {
            return true;
        }

        if (!m_request->header().is_header_complete() &&
            m_total_received >= m_setting->get_max_header_size()) {
            set_parse_error(HttpError(kHeaderTooLarge));
            return true;
        }

        if (error_code == kHeaderInComplete || error_code == kIncomplete) {
            return false;
        }

        if (error_code != kNoError) {
            set_parse_error(HttpError(error_code));
            return true;
        }

        if (!m_request->is_complete()) {
            return false;
        }

        return true;
    }

    bool check_body_limit_exceeded(HttpRequestHeader& header, const std::string& body) {
        const size_t max_body_size = m_setting->get_max_body_size();
        if (max_body_size == 0) {
            return false;
        }

        const auto* transfer_encoding =
            detail::get_header_value_ptr_loose(header.header_pairs(), "transfer-encoding");
        const bool is_chunked =
            transfer_encoding != nullptr &&
            detail::header_value_contains_token(*transfer_encoding, "chunked");

        if (!is_chunked) {
            const auto* content_length =
                detail::get_header_value_ptr_loose(header.header_pairs(), "content-length");
            if (content_length != nullptr && !content_length->empty()) {
                auto parsed_length = detail::parse_size_t_strict(*content_length);
                if (parsed_length.has_value() && *parsed_length > max_body_size) {
                    set_parse_error(HttpError(kRequestEntityTooLarge, "Content-Length exceeds max body size"));
                    return true;
                }
            }
        }

        if (body.size() > max_body_size) {
            set_parse_error(HttpError(kRequestEntityTooLarge, "HTTP body exceeds max body size"));
            return true;
        }

        return false;
    }

    /**
     * @brief 准备接收窗口（用于 readv）
     * @return 成功返回 true，缓冲区满返回 false
     */
    bool prepare_recv_window() {
        m_write_iovecs = borrow_write_iovecs(*m_ring_buffer);
        if (m_write_iovecs.empty()) {
            set_parse_error(HttpError(kHeaderTooLarge));
            return false;
        }
        return true;
    }

    bool prepare_recv_window(char*& buffer, size_t& length) {
        if (!prepare_recv_window()) {
            buffer = nullptr;
            length = 0;
            return false;
        }
        if (!IoVecWindow::bind_first_non_empty(m_write_iovecs, buffer, length)) {
            set_parse_error(HttpError(kHeaderTooLarge));
            return false;
        }
        return true;
    }

    const struct iovec* recv_iovecs_data() const { return m_write_iovecs.data(); }
    size_t recv_iovecs_count() const { return m_write_iovecs.size(); }

    void set_recv_error(const IOError& io_error) {
        if (IOError::contains(io_error.code(), kTimeout)) {
            m_http_error = HttpError(kRecvTimeOut, io_error.message());
            return;
        }
        if (IOError::contains(io_error.code(), kDisconnectError)) {
            m_http_error = HttpError(kConnectionClose);
            return;
        }
        m_http_error = HttpError(kRecvError, io_error.message());
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    /**
     * @brief 设置 SSL 接收错误
     * @param error SSL 错误
     * @return 无返回值
     */
    void set_ssl_recv_error(const galay::ssl::SslError& error) {
        m_http_error = HttpError(error);
    }
#endif

    /**
     * @brief 对端关闭连接
     * @return 无返回值
     */
    void on_peer_closed() { m_http_error = HttpError(kConnectionClose); }

    /**
     * @brief 处理接收到的字节数
     * @param recv_bytes 接收字节数
     * @return 无返回值
     */
    void on_bytes_received(size_t recv_bytes) {
        m_ring_buffer->produce(recv_bytes);
        m_total_received += recv_bytes;
    }

    /**
     * @brief 设置解析错误
     * @param error 错误信息
     * @return 无返回值
     */
    void set_parse_error(HttpError&& error) { m_http_error = std::move(error); }

    /**
     * @brief 获取读取结果
     * @return std::expected<bool, HttpError>；成功值为 true，失败时 error() 为 HttpError
     */
    ResultType take_result() {
        if (m_http_error.has_value()) {
            return std::unexpected(std::move(*m_http_error));
        }
        return true;
    }

    RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>* m_ring_buffer;                        ///< 环形缓冲区指针
    const HttpReaderSetting* m_setting;                 ///< 读取器配置指针
    HttpRequest* m_request;                             ///< HTTP 请求对象指针
    size_t m_total_received = 0;                        ///< 已接收总字节数
    std::vector<iovec> m_parse_iovecs;                  ///< 解析用 iovec 缓冲
    BorrowedIovecs<2> m_write_iovecs;                   ///< 接收窗口 iovec
    std::optional<HttpError> m_http_error;              ///< HTTP 解析错误
    uint64_t m_generation = 0;                           ///< 状态复用代数，用于识别陈旧 awaitable
    bool m_read_active = false;                         ///< 是否有正在执行的读取协程
};

/**
 * @brief HTTP 响应读取状态
 * @details 管理 RingBuffer 中 HTTP 响应的读取与解析过程
 */
struct HttpResponseReadState {
    using ResultType = std::expected<bool, HttpError>; ///< 结果类型

    /**
     * @brief 构造函数
     * @param ring_buffer 环形缓冲区引用
     * @param setting 读取器配置
     * @param response 待填充的 HTTP 响应对象
     */
    HttpResponseReadState(RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>& ring_buffer,
                          const HttpReaderSetting& setting,
                          HttpResponse& response,
                          HttpMethod request_method = HttpMethod::GET)
        : m_ring_buffer(&ring_buffer)
        , m_setting(&setting)
        , m_response(&response)
        , m_request_method(request_method) {}

    /**
     * @brief 从 RingBuffer 中尝试解析 HTTP 响应
     * @return 解析完成返回 true，数据不足返回 false
     */
    bool parse_from_ring_buffer() {
        while (true) {
            auto read_iovecs = borrow_read_iovecs(*m_ring_buffer);
            if (read_iovecs.empty()) {
                return false;
            }

            if (IoVecWindow::build_window(read_iovecs, m_parse_iovecs) == 0) {
                return false;
            }

            auto [error_code, consumed] =
                m_response->from_io_vec(m_parse_iovecs, m_setting->get_max_body_size(), m_request_method);
            if (consumed > 0) {
                m_ring_buffer->consume(static_cast<size_t>(consumed));
            }

            if (!m_response->is_body_suppressed() &&
                check_body_limit_exceeded(m_response->header(), m_response->body_str())) {
                return true;
            }

            if (!m_response->header().is_header_complete() &&
                m_total_received >= m_setting->get_max_header_size()) {
                set_parse_error(HttpError(kHeaderTooLarge));
                return true;
            }

            if (error_code == kHeaderInComplete || error_code == kIncomplete) {
                return false;
            }

            if (error_code != kNoError) {
                set_parse_error(HttpError(error_code));
                return true;
            }

            if (!m_response->is_complete()) {
                return false;
            }

            const int status_int = static_cast<int>(m_response->header().code());
            if (status_int >= 100 && status_int < 200 && status_int != 101) {
                m_response->reset();
                m_total_received = m_ring_buffer->readable();
                continue;
            }

            return true;
        }
    }

    bool check_body_limit_exceeded(HttpResponseHeader& header, const std::string& body) {
        const size_t max_body_size = m_setting->get_max_body_size();
        if (max_body_size == 0) {
            return false;
        }

        const auto* transfer_encoding =
            detail::get_header_value_ptr_loose(header.header_pairs(), "transfer-encoding");
        const bool is_chunked =
            transfer_encoding != nullptr &&
            detail::header_value_contains_token(*transfer_encoding, "chunked");

        if (!is_chunked) {
            const auto* content_length =
                detail::get_header_value_ptr_loose(header.header_pairs(), "content-length");
            if (content_length != nullptr && !content_length->empty()) {
                auto parsed_length = detail::parse_size_t_strict(*content_length);
                if (parsed_length.has_value() && *parsed_length > max_body_size) {
                    set_parse_error(HttpError(kRequestEntityTooLarge, "Content-Length exceeds max body size"));
                    return true;
                }
            }
        }

        if (body.size() > max_body_size) {
            set_parse_error(HttpError(kRequestEntityTooLarge, "HTTP body exceeds max body size"));
            return true;
        }

        return false;
    }

    /**
     * @brief 准备接收窗口
     * @return 成功返回 true
     */
    bool prepare_recv_window() {
        m_write_iovecs = borrow_write_iovecs(*m_ring_buffer);
        if (m_write_iovecs.empty()) {
            set_parse_error(HttpError(kHeaderTooLarge));
            return false;
        }
        return true;
    }

    /**
     * @brief 准备 SSL 接收窗口
     * @param[out] buffer 输出缓冲区指针
     * @param[out] length 输出缓冲区长度
     * @return 成功返回 true
     */
    bool prepare_recv_window(char*& buffer, size_t& length) {
        if (!prepare_recv_window()) {
            buffer = nullptr;
            length = 0;
            return false;
        }
        if (!IoVecWindow::bind_first_non_empty(m_write_iovecs, buffer, length)) {
            set_parse_error(HttpError(kHeaderTooLarge));
            return false;
        }
        return true;
    }

    /**
     * @brief 获取接收 iovec 数据指针
     * @return const struct iovec* 指针
     */
    const struct iovec* recv_iovecs_data() const { return m_write_iovecs.data(); }
    /**
     * @brief 获取接收 iovec 数量
     * @return 对应的大小或数量
     */
    size_t recv_iovecs_count() const { return m_write_iovecs.size(); }

    /**
     * @brief 设置 TCP 接收错误
     * @param io_error IO 错误
     * @return 无返回值
     */
    void set_recv_error(const IOError& io_error) {
        if (IOError::contains(io_error.code(), kTimeout)) {
            m_http_error = HttpError(kRecvTimeOut, io_error.message());
            return;
        }
        if (IOError::contains(io_error.code(), kDisconnectError)) {
            m_http_error = HttpError(kConnectionClose);
            return;
        }
        m_http_error = HttpError(kRecvError, io_error.message());
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    /**
     * @brief 设置 SSL 接收错误
     * @param error SSL 错误
     * @return 无返回值
     */
    void set_ssl_recv_error(const galay::ssl::SslError& error) {
        if (error.code() == galay::ssl::SslErrorCode::kPeerClosed) {
            on_peer_closed();
            return;
        }
        m_http_error = HttpError(error);
    }
#endif

    /**
     * @brief 对端关闭连接
     * @return 无返回值
     */
    void on_peer_closed() {
        if (m_ring_buffer->readable() > 0) {
            if (parse_from_ring_buffer()) {
                return;
            }
        }
        if (!m_http_error.has_value() && m_response->is_close_delimited()) {
            m_response->complete_on_eof();
            return;
        }
        m_http_error = HttpError(kConnectionClose);
    }

    /**
     * @brief 处理接收到的字节数
     * @param recv_bytes 接收字节数
     * @return 无返回值
     */
    void on_bytes_received(size_t recv_bytes) {
        m_ring_buffer->produce(recv_bytes);
        m_total_received += recv_bytes;
    }

    /**
     * @brief 设置解析错误
     * @param error 错误信息
     * @return 无返回值
     */
    void set_parse_error(HttpError&& error) { m_http_error = std::move(error); }

    /**
     * @brief 获取读取结果
     * @return std::expected<bool, HttpError>；成功值为 true，失败时 error() 为 HttpError
     */
    ResultType take_result() {
        if (m_http_error.has_value()) {
            return std::unexpected(std::move(*m_http_error));
        }
        return true;
    }

    RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>* m_ring_buffer;                        ///< 环形缓冲区指针
    const HttpReaderSetting* m_setting;                 ///< 读取器配置指针
    HttpResponse* m_response;                           ///< HTTP 响应对象指针
    HttpMethod m_request_method = HttpMethod::GET;      ///< 关联请求方法（用于 HEAD 抑制正文）
    size_t m_total_received = 0;                        ///< 已接收总字节数
    std::vector<iovec> m_parse_iovecs;                  ///< 解析用 iovec 缓冲
    BorrowedIovecs<2> m_write_iovecs;                   ///< 接收窗口 iovec
    std::optional<HttpError> m_http_error;              ///< HTTP 解析错误
};

/**
 * @brief HTTP 响应头读取状态。
 * @details 只消费响应头，已同批收到的 body 字节留在 RingBuffer 中，
 *          便于 SSE、协议升级等长连接消费者继续增量读取。
 */
struct HttpResponseHeaderReadState {
    using ResultType = std::expected<bool, HttpError>;

    HttpResponseHeaderReadState(
        RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>& ring_buffer,
        const HttpReaderSetting& setting,
        HttpResponseHeader& header)
        : m_ring_buffer(&ring_buffer), m_setting(&setting), m_header(&header) {}

    bool parse_from_ring_buffer() {
        auto read_iovecs = borrow_read_iovecs(*m_ring_buffer);
        if (read_iovecs.empty()) return false;
        if (IoVecWindow::build_window(read_iovecs, m_parse_iovecs) == 0) return false;

        auto [error_code, consumed] = m_header->from_io_vec(m_parse_iovecs);
        if (consumed > 0) m_ring_buffer->consume(static_cast<size_t>(consumed));
        if (error_code == kIncomplete || error_code == kHeaderInComplete) {
            if (m_total_received >= m_setting->get_max_header_size()) {
                m_http_error = HttpError(kHeaderTooLarge);
                return true;
            }
            return false;
        }
        if (error_code != kNoError) {
            m_http_error = HttpError(error_code);
            return true;
        }
        return m_header->is_header_complete();
    }

    bool prepare_recv_window() {
        m_write_iovecs = borrow_write_iovecs(*m_ring_buffer);
        if (m_write_iovecs.empty()) {
            m_http_error = HttpError(kHeaderTooLarge);
            return false;
        }
        return true;
    }

    bool prepare_recv_window(char*& buffer, size_t& length) {
        if (!prepare_recv_window() ||
            !IoVecWindow::bind_first_non_empty(m_write_iovecs, buffer, length)) {
            buffer = nullptr;
            length = 0;
            m_http_error = HttpError(kHeaderTooLarge);
            return false;
        }
        return true;
    }

    const struct iovec* recv_iovecs_data() const { return m_write_iovecs.data(); }
    size_t recv_iovecs_count() const { return m_write_iovecs.size(); }
    void set_recv_error(const IOError& error) {
        m_http_error = IOError::contains(error.code(), kTimeout)
            ? HttpError(kRecvTimeOut, error.message())
            : HttpError(kRecvError, error.message());
    }
#ifdef GALAY_SSL_FEATURE_ENABLED
    void set_ssl_recv_error(const galay::ssl::SslError& error) {
        m_http_error = HttpError(error);
    }
#endif
    void on_peer_closed() { m_http_error = HttpError(kConnectionClose); }
    void on_bytes_received(size_t bytes) {
        m_ring_buffer->produce(bytes);
        m_total_received += bytes;
    }
    ResultType take_result() {
        if (m_http_error) return std::unexpected(std::move(*m_http_error));
        return true;
    }

    RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>* m_ring_buffer;
    const HttpReaderSetting* m_setting;
    HttpResponseHeader* m_header;
    size_t m_total_received = 0;
    std::vector<iovec> m_parse_iovecs;
    BorrowedIovecs<2> m_write_iovecs;
    std::optional<HttpError> m_http_error;
};

/**
 * @brief HTTP Chunked 传输编码读取状态
 * @details 管理 HTTP chunked 编码数据的读取与解析
 */
struct HttpChunkReadState {
    using ResultType = std::expected<bool, HttpError>; ///< 结果类型

    /**
     * @brief 构造函数
     * @param ring_buffer 环形缓冲区引用
     * @param setting 读取器配置
     * @param chunk_data 用于存储 chunk 数据的字符串引用
     * @param parser 解析器
     * @param emitAvailable 是否输出当前可用的 chunk 数据
     */
    HttpChunkReadState(RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>& ring_buffer,
                       const HttpReaderSetting& setting,
                       std::string& chunk_data,
                       ChunkParser* parser = nullptr,
                       bool emitAvailable = false)
        : m_ring_buffer(&ring_buffer)
        , m_setting(&setting)
        , m_chunk_data(&chunk_data)
        , m_parser(parser)
        , m_emit_available(emitAvailable) {}

    /**
     * @brief 从 RingBuffer 中尝试解析 chunked 数据
     * @return 最后一个 chunk 解析完成返回 true
     */
    bool parse_from_ring_buffer() {
        auto read_iovecs = borrow_read_iovecs(*m_ring_buffer);
        if (read_iovecs.empty()) {
            return false;
        }

        if (IoVecWindow::build_window(read_iovecs, m_parse_iovecs) == 0) {
            return false;
        }

        ChunkParser& parser = m_parser != nullptr ? *m_parser : m_chunk_parser;
        auto result = parser.parse(
            m_parse_iovecs,
            *m_chunk_data,
            m_setting->get_max_body_size());
        if (!result) {
            const auto& error = result.error();
            if (error.code() == kIncomplete) {
                return false;
            }
            set_parse_error(HttpError(error.code(), error.message()));
            return true;
        }

        auto [is_last, consumed] = result.value();
        m_ring_buffer->consume(consumed);
        if (check_body_limit_exceeded()) {
            return true;
        }
        m_is_last = is_last;
        return m_emit_available ? (is_last || !m_chunk_data->empty()) : is_last;
    }

    bool check_body_limit_exceeded() {
        const size_t max_body_size = m_setting->get_max_body_size();
        if (max_body_size == 0 || m_chunk_data->size() <= max_body_size) {
            return false;
        }

        set_parse_error(HttpError(kRequestEntityTooLarge, "chunked body exceeds max body size"));
        return true;
    }

    /**
     * @brief 准备接收窗口
     * @return 成功返回 true
     */
    bool prepare_recv_window() {
        m_write_iovecs = borrow_write_iovecs(*m_ring_buffer);
        if (m_write_iovecs.empty()) {
            set_parse_error(HttpError(kRecvError, "RingBuffer is full"));
            return false;
        }
        return true;
    }

    /**
     * @brief 准备 SSL 接收窗口
     * @param[out] buffer 输出缓冲区指针
     * @param[out] length 输出缓冲区长度
     * @return 成功返回 true
     */
    bool prepare_recv_window(char*& buffer, size_t& length) {
        if (!prepare_recv_window()) {
            buffer = nullptr;
            length = 0;
            return false;
        }
        if (!IoVecWindow::bind_first_non_empty(m_write_iovecs, buffer, length)) {
            set_parse_error(HttpError(kRecvError, "RingBuffer is full"));
            return false;
        }
        return true;
    }

    /**
     * @brief 获取接收 iovec 数据指针
     * @return const struct iovec* 指针
     */
    const struct iovec* recv_iovecs_data() const { return m_write_iovecs.data(); }
    /**
     * @brief 获取接收 iovec 数量
     * @return 对应的大小或数量
     */
    size_t recv_iovecs_count() const { return m_write_iovecs.size(); }

    void set_recv_error(const IOError& io_error) {
        if (IOError::contains(io_error.code(), kTimeout)) {
            m_http_error = HttpError(kRecvTimeOut, io_error.message());
            return;
        }
        if (IOError::contains(io_error.code(), kDisconnectError)) {
            m_http_error = HttpError(kConnectionClose);
            return;
        }
        m_http_error = HttpError(kRecvError, io_error.message());
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    /**
     * @brief 设置 SSL 接收错误
     * @param error SSL 错误
     * @return 无返回值
     */
    void set_ssl_recv_error(const galay::ssl::SslError& error) {
        m_http_error = HttpError(error);
    }
#endif

    /**
     * @brief 对端关闭连接
     * @return 无返回值
     */
    void on_peer_closed() { m_http_error = HttpError(kConnectionClose); }
    /**
     * @brief 处理接收到的字节数
     * @param recv_bytes 收到的字节数
     * @return 无返回值
     */
    void on_bytes_received(size_t recv_bytes) { m_ring_buffer->produce(recv_bytes); }
    /**
     * @brief 设置解析错误
     * @param error 错误信息
     * @return 无返回值
     */
    void set_parse_error(HttpError&& error) { m_http_error = std::move(error); }

    /**
     * @brief 获取读取结果
     * @return std::expected<bool, HttpError>；成功值表示是否为最后一个 chunk，
     *         失败时 error() 为 HttpError
     */
    ResultType take_result() {
        if (m_http_error.has_value()) {
            return std::unexpected(std::move(*m_http_error));
        }
        return m_is_last;
    }

    RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>* m_ring_buffer;                        ///< 环形缓冲区指针
    const HttpReaderSetting* m_setting;                 ///< 读取器配置指针
    std::string* m_chunk_data;                          ///< chunk 数据输出
    ChunkParser m_chunk_parser;                         ///< chunked body 增量解析状态
    ChunkParser* m_parser = nullptr;                    ///< 外部持有的增量解析器
    bool m_emit_available = false;                      ///< 产生 payload 时立即返回
    std::vector<iovec> m_parse_iovecs;                  ///< 解析用 iovec 缓冲
    BorrowedIovecs<2> m_write_iovecs;                   ///< 接收窗口 iovec
    std::optional<HttpError> m_http_error;              ///< HTTP 解析错误
    bool m_is_last = false;                             ///< 是否为最后一个 chunk
};

/**
 * @brief 构建异步读取操作
 * @tparam SocketType Socket 类型
 * @tparam StateT 读取状态类型
 * @param socket Socket 引用
 * @param state 共享的读取状态
 * @return 可 co_await 的异步操作；co_await 结果为 StateT::ResultType，当前读取状态均为
 *         std::expected<bool, HttpError>
 */
template<typename SocketType, typename StateT>
auto build_read_operation(SocketType& socket, std::shared_ptr<StateT> state) {
    using ResultType = typename StateT::ResultType;
    if constexpr (is_ssl_socket_v<SocketType>) {
#ifdef GALAY_SSL_FEATURE_ENABLED
        return galay::ssl::SslAwaitableBuilder<ResultType>::from_state_machine(
                   socket.controller(),
                   &socket,
                   HttpRingBufferSslReadMachine<StateT>(std::move(state)))
            .build();
#else
        static_assert(!sizeof(SocketType), "SSL support is disabled");
#endif
    } else {
        return AwaitableBuilder<ResultType>::from_state_machine(
                   socket.controller(),
                   HttpRingBufferTcpReadMachine<StateT>(std::move(state)))
            .build();
    }
}

} // namespace detail

/**
 * @brief HTTP 读取器模板类
 * @tparam SocketType Socket 类型（AsyncTcpSocket 或 SslSocket）
 * @details 从 Socket 异步读取 HTTP 请求、响应和 chunked 数据。
 *          内部使用 RingBuffer + iovec 零拷贝技术和异步状态机。
 */
template<typename SocketType>
class HttpReaderImpl {
public:
    template<typename StateT>
    class ReadOperation {
    public:
        using ResultType = typename StateT::ResultType;
        static constexpr bool kUsesSharedState =
            std::is_same_v<StateT, detail::HttpRequestReadState>;
        using StateStorage = std::conditional_t<kUsesSharedState, std::shared_ptr<StateT>, StateT>;

        class Awaiter {
        public:
            using TaskType = Task<ResultType>;
            using InnerAwaiter = decltype(std::declval<TaskType>().operator co_await());

            explicit Awaiter(TaskType task)
                : m_awaiter(std::move(task).operator co_await()) {}

            bool await_ready() noexcept {
                return m_awaiter.await_ready();
            }

            template <typename Promise>
            std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> handle) noexcept {
                return m_awaiter.await_suspend(handle);
            }

            ResultType await_resume() {
                auto task_result = m_awaiter.await_resume();
                if (!task_result) {
                    return std::unexpected(HttpError(
                        kInternalError,
                        std::string(task_result.error().message())));
                }
                return std::move(task_result.value());
            }

        private:
            InnerAwaiter m_awaiter;
        };

        ReadOperation(HttpReaderImpl& reader,
                      StateStorage state,
                      uint64_t generation = 0)
            : m_reader(&reader)
            , m_state(std::move(state))
            , m_generation(generation) {}

        ReadOperation& timeout(std::chrono::milliseconds timeout) & {
            m_timeout = timeout;
            return *this;
        }

        ReadOperation timeout(std::chrono::milliseconds timeout) && {
            m_timeout = timeout;
            return std::move(*this);
        }

        ReadOperation& body_timeout(std::chrono::milliseconds timeout) & {
            m_body_timeout = timeout;
            return *this;
        }

        ReadOperation body_timeout(std::chrono::milliseconds timeout) && {
            m_body_timeout = timeout;
            return std::move(*this);
        }

        auto operator co_await() & {
            if constexpr (kUsesSharedState) {
                return Awaiter(m_reader->read_from_socket<StateT>(
                    m_state, m_generation, m_timeout, m_body_timeout));
            } else {
                return Awaiter(m_reader->read_from_socket<StateT>(
                    std::move(m_state), m_generation, m_timeout, m_body_timeout));
            }
        }

        auto operator co_await() && {
            return Awaiter(m_reader->read_from_socket<StateT>(
                std::move(m_state), m_generation, m_timeout, m_body_timeout));
        }

    private:
        HttpReaderImpl* m_reader;
        StateStorage m_state;
        uint64_t m_generation;
        std::optional<std::chrono::milliseconds> m_timeout;
        std::optional<std::chrono::milliseconds> m_body_timeout;
    };

    /**
     * @brief 构造函数
     * @param ring_buffer 环形缓冲区引用
     * @param setting 读取器配置
     * @param socket Socket 引用
     */
    HttpReaderImpl(RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>& ring_buffer, const HttpReaderSetting& setting, SocketType& socket)
        : m_ring_buffer(&ring_buffer)
        , m_setting(setting)
        , m_socket(&socket) {}

    /**
     * @brief 异步读取一个完整的 HTTP 请求
     * @param request 待填充的 HTTP 请求对象
     * @return 可 co_await 的异步操作；co_await 结果为
     *         std::expected<bool, HttpError>，成功值为 true，失败时 error() 为 HttpError
     */
    ReadOperation<detail::HttpRequestReadState> get_request(HttpRequest& request) {
        auto state = get_reusable_request_read_state(request);
        const uint64_t generation = state->m_generation;
        return ReadOperation<detail::HttpRequestReadState>(*this, std::move(state), generation);
    }

    /**
     * @brief 异步读取一个完整的 HTTP 响应
     * @param response 待填充的 HTTP 响应对象
     * @return 可 co_await 的异步操作；co_await 结果为
     *         std::expected<bool, HttpError>，成功值为 true，失败时 error() 为 HttpError
     */
    ReadOperation<detail::HttpResponseReadState> get_response(
        HttpResponse& response,
        HttpMethod request_method = HttpMethod::GET) {
        return ReadOperation<detail::HttpResponseReadState>(
            *this,
            detail::HttpResponseReadState(*m_ring_buffer, m_setting, response, request_method));
    }

    /**
     * @brief 异步读取一个 HTTP 响应头，不消费后续 body 字节。
     * @param header 待填充的响应头。
     * @return 响应头完成时返回 true，连接、超时或解析失败通过 HttpError 返回。
     */
    ReadOperation<detail::HttpResponseHeaderReadState> get_response_header(
        HttpResponseHeader& header) {
        return ReadOperation<detail::HttpResponseHeaderReadState>(
            *this,
            detail::HttpResponseHeaderReadState(*m_ring_buffer, m_setting, header));
    }

    /**
     * @brief 异步读取一个 HTTP chunked 编码的 chunk
     * @param chunk_data 用于存储 chunk 数据的字符串
     * @return 可 co_await 的异步操作；co_await 结果为
     *         std::expected<bool, HttpError>，成功值表示该 chunk 是否为最后一个，
     *         失败时 error() 为 HttpError
     */
    ReadOperation<detail::HttpChunkReadState> get_chunk(std::string& chunk_data) {
        return ReadOperation<detail::HttpChunkReadState>(
            *this,
            detail::HttpChunkReadState(*m_ring_buffer, m_setting, chunk_data));
    }

    /**
     * @brief 增量读取下一个已完整的 chunk，不等待末尾 0 chunk。
     * @param chunk_data 分块数据
     * @param parser 解析器
     * @return 下一块 HTTP chunk 的读取等待体，通过 co_await 取得读取结果
     */
    ReadOperation<detail::HttpChunkReadState> get_next_chunk(
        std::string& chunk_data, ChunkParser& parser) {
        return ReadOperation<detail::HttpChunkReadState>(
            *this,
            detail::HttpChunkReadState(*m_ring_buffer, m_setting, chunk_data, &parser, true));
    }

private:
    using SteadyClock = std::chrono::steady_clock;

    static std::optional<std::chrono::milliseconds> remaining_timeout(
        const std::optional<SteadyClock::time_point>& deadline) {
        if (!deadline.has_value()) {
            return std::nullopt;
        }
        const auto now = SteadyClock::now();
        if (now >= *deadline) {
            return std::chrono::milliseconds(0);
        }
        auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(*deadline - now);
        if (remaining <= std::chrono::milliseconds(0)) {
            remaining = std::chrono::milliseconds(1);
        }
        return remaining;
    }

    struct RequestReadActiveGuard {
        detail::HttpRequestReadState* state = nullptr;

        ~RequestReadActiveGuard() {
            if (state != nullptr) {
                state->m_read_active = false;
            }
        }
    };

    /**
     * @brief 分多轮读取并解析 HTTP 消息
     * @param state 状态对象
     * @param generation 操作代次
     * @param timeout 超时时长
     * @param body_timeout 消息体读取超时时长
     * @return 协程任务，完成后返回 typename StateT::ResultType 结果
     * @details 不使用单个 StateMachineAwaitable 连续驱动完整消息，避免大 body 在单次
     *          awaitable 内触发底层状态机的内联推进上限。每次 socket 读取后让出调度，
     *          下一轮再继续解析或读取，因此合法消息可以跨任意多次 I/O 推进。
     */
    template<typename StateT>
    Task<typename StateT::ResultType> read_from_socket(
        typename ReadOperation<StateT>::StateStorage state,
        uint64_t generation = 0,
        std::optional<std::chrono::milliseconds> timeout = std::nullopt,
        std::optional<std::chrono::milliseconds> body_timeout = std::nullopt) {
        RequestReadActiveGuard active_guard;
        std::optional<SteadyClock::time_point> deadline;
        bool body_timeout_armed = false;
        if (timeout.has_value()) {
            deadline = SteadyClock::now() + *timeout;
        }

        StateT& state_ref = [&]() -> StateT& {
            if constexpr (ReadOperation<StateT>::kUsesSharedState) {
                return *state;
            } else {
                return state;
            }
        }();

        if constexpr (std::is_same_v<StateT, detail::HttpRequestReadState>) {
            if (state_ref.m_generation != generation) {
                co_return std::unexpected(HttpError(kInternalError, "stale request read operation"));
            }
            if (state_ref.m_read_active) {
                co_return std::unexpected(HttpError(kInternalError, "request read operation already active"));
            }
            state_ref.m_read_active = true;
            active_guard.state = &state_ref;
        }

        while (true) {
            if (state_ref.parse_from_ring_buffer()) {
                co_return state_ref.take_result();
            }

            if constexpr (std::is_same_v<StateT, detail::HttpRequestReadState>) {
                if (!body_timeout_armed &&
                    body_timeout.has_value() &&
                    state_ref.m_request->header().is_header_complete() &&
                    !state_ref.m_request->is_complete()) {
                    deadline = SteadyClock::now() + *body_timeout;
                    body_timeout_armed = true;
                }
            }

            if constexpr (is_ssl_socket_v<SocketType>) {
#ifdef GALAY_SSL_FEATURE_ENABLED
                char* recv_buffer = nullptr;
                size_t recv_length = 0;
                if (!state_ref.prepare_recv_window(recv_buffer, recv_length)) {
                    co_return state_ref.take_result();
                }

                auto remaining = remaining_timeout(deadline);
                if (remaining.has_value() && *remaining == std::chrono::milliseconds(0)) {
                    co_return std::unexpected(HttpError(kRecvTimeOut, "HTTP read timeout"));
                }

                auto recv_operation = m_socket->recv(recv_buffer, recv_length);
                auto recv_result = remaining.has_value()
                    ? co_await std::move(recv_operation).timeout(*remaining)
                    : co_await std::move(recv_operation);
                if (!recv_result) {
                    state_ref.set_ssl_recv_error(recv_result.error());
                    co_return state_ref.take_result();
                }

                const size_t recv_bytes = recv_result.value();
                if (recv_bytes == 0) {
                    state_ref.on_peer_closed();
                    co_return state_ref.take_result();
                }
                state_ref.on_bytes_received(recv_bytes);
#else
                static_assert(!sizeof(SocketType), "SSL support is disabled");
#endif
            } else {
                if (!state_ref.prepare_recv_window()) {
                    co_return state_ref.take_result();
                }

                std::span<const struct iovec> recv_iovecs(
                    state_ref.recv_iovecs_data(),
                    state_ref.recv_iovecs_count());
                auto remaining = remaining_timeout(deadline);
                if (remaining.has_value() && *remaining == std::chrono::milliseconds(0)) {
                    co_return std::unexpected(HttpError(kRecvTimeOut, "HTTP read timeout"));
                }

                auto recv_operation = m_socket->readv(recv_iovecs);
                auto recv_result = remaining.has_value()
                    ? co_await std::move(recv_operation).timeout(*remaining)
                    : co_await std::move(recv_operation);
                if (!recv_result) {
                    state_ref.set_recv_error(recv_result.error());
                    co_return state_ref.take_result();
                }

                if (recv_result.value() == 0) {
                    state_ref.on_peer_closed();
                    co_return state_ref.take_result();
                }
                state_ref.on_bytes_received(recv_result.value());
            }
        }
    }

    /**
     * @brief 获取可复用的请求读取状态（减少内存分配）
     * @param request HTTP 请求对象
     * @return 共享的请求读取状态
     */
    std::shared_ptr<detail::HttpRequestReadState> get_reusable_request_read_state(HttpRequest& request) {
        if (m_request_read_state && !m_request_read_state->m_read_active) {
            m_request_read_state->reset_for_next_read(request);
            return m_request_read_state;
        }

        m_request_read_state = std::make_shared<detail::HttpRequestReadState>(
            *m_ring_buffer,
            m_setting,
            request);
        return m_request_read_state;
    }

    RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>* m_ring_buffer;                                        ///< 环形缓冲区指针
    HttpReaderSetting m_setting;                                        ///< 读取器配置
    SocketType* m_socket;                                               ///< Socket 指针
    std::shared_ptr<detail::HttpRequestReadState> m_request_read_state; ///< 可复用的请求读取状态
};

using HttpReader = HttpReaderImpl<AsyncTcpSocket>; ///< HTTP 明文读取器类型别名

} // namespace galay::http

#ifdef GALAY_SSL_FEATURE_ENABLED
namespace galay::http {
using HttpsReader = HttpReaderImpl<galay::ssl::SslSocket>;
} // namespace galay::http
#endif

#endif // GALAY_HTTP_READER_H
