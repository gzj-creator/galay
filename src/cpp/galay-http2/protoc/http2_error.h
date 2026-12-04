/**
 * @file http2_error.h
 * @brief HTTP/2 协议错误类型定义
 * @author galay-http
 * @version 1.0.0
 *
 * @details 定义 HTTP/2 协议层面的错误类、运行时错误分类以及 GOAWAY 错误结构，
 *          用于区分连接级致命错误与流级可恢复错误。
 */

#ifndef GALAY_HTTP2_ERROR_H
#define GALAY_HTTP2_ERROR_H

#include "http2_base.h"
#include "../../galay-kernel/common/error.h"
#ifdef GALAY_SSL_FEATURE_ENABLED
#include "../../galay-ssl/common/error.h"
#endif
#include <optional>
#include <string>
#include <expected>

namespace galay::http2
{

/**
 * @brief HTTP/2 错误类
 * @details 封装 HTTP/2 错误码与描述信息，提供静态工厂方法快速创建常见错误
 */
class Http2Error
{
public:
    Http2Error() = default;

    /**
     * @brief 构造 Http2Error
     * @param code 错误码
     * @param message 附加描述信息
     */
    Http2Error(Http2ErrorCode code, std::string message = "")
        : m_message(std::move(message)), m_code(code) {}

    /**
     * @brief 从底层 I/O 错误构造 HTTP/2 错误
     * @param io_error galay-kernel 返回的 I/O 错误
     * @details 供使用 Http2Error 作为 expected error_type 的状态机承载 I/O 错误，
     *          避免可恢复 I/O 错误落入内核 awaitable 的进程终止兜底路径。
     */
    explicit Http2Error(const galay::kernel::IOError& io_error)
        : m_message(io_error.message())
        , m_code(Http2ErrorCode::kInternalError)
    {
        const uint64_t code = io_error.code();
        if (galay::kernel::IOError::contains(code, galay::kernel::kTimeout) ||
            galay::kernel::IOError::contains(code, galay::kernel::kDisconnectError) ||
            galay::kernel::IOError::contains(code, galay::kernel::kConnectFailed)) {
            m_code = Http2ErrorCode::kConnectError;
        }
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    /**
     * @brief 从 SSL 错误构造 HTTP/2 错误
     * @param ssl_error galay-ssl 返回的 SSL 错误
     * @details 供 SSL awaitable 将底层 SSL 错误直接转换为 HTTP/2 层错误。
     */
    explicit Http2Error(const galay::ssl::SslError& ssl_error)
        : m_message(ssl_error.message())
        , m_code(Http2ErrorCode::kInternalError)
    {
        using galay::ssl::SslErrorCode;

        switch (ssl_error.code()) {
        case SslErrorCode::kTimeout:
        case SslErrorCode::kHandshakeTimeout:
            m_code = Http2ErrorCode::kSettingsTimeout;
            return;
        case SslErrorCode::kPeerClosed:
            m_message = "peer closed";
            m_code = Http2ErrorCode::kProtocolError;
            return;
        case SslErrorCode::kVerificationFailed:
            m_code = Http2ErrorCode::kInadequateSecurity;
            return;
        case SslErrorCode::kHandshakeFailed:
        case SslErrorCode::kSNISetFailed:
            m_code = Http2ErrorCode::kConnectError;
            return;
        default:
            m_code = Http2ErrorCode::kInternalError;
            return;
        }
    }
#endif

    /**
     * @brief 获取错误码
     * @return 当前对象的类型、状态或错误码
     */
    Http2ErrorCode code() const { return m_code; }
    /**
     * @brief 获取错误描述
     * @return 当前错误的描述消息
     */
    const std::string& message() const { return m_message; }

    /**
     * @brief 判断是否存在错误
     * @return 非无错误时返回 true
     */
    bool is_error() const { return m_code != Http2ErrorCode::kNoError; }

    /**
     * @brief 转换为可读字符串
     * @return 格式为 "错误码名称: 附加信息"
     */
    std::string to_string() const {
        return http2_error_code_to_string(m_code) + (m_message.empty() ? "" : ": " + m_message);
    }

    /**
     * @brief 创建无错误对象
     * @return Http2Error 操作结果
     */
    static Http2Error no_error() { return Http2Error(Http2ErrorCode::kNoError); }
    /**
     * @brief 创建协议错误
     * @param msg 消息文本
     * @return Http2Error 操作结果
     */
    static Http2Error protocol_error(const std::string& msg = "") { return Http2Error(Http2ErrorCode::kProtocolError, msg); }
    /**
     * @brief 创建内部错误
     * @param msg 消息文本
     * @return Http2Error 操作结果
     */
    static Http2Error internal_error(const std::string& msg = "") { return Http2Error(Http2ErrorCode::kInternalError, msg); }
    /**
     * @brief 创建流量控制错误
     * @param msg 消息文本
     * @return Http2Error 操作结果
     */
    static Http2Error flow_control_error(const std::string& msg = "") { return Http2Error(Http2ErrorCode::kFlowControlError, msg); }
    /**
     * @brief 创建帧大小错误
     * @param msg 消息文本
     * @return Http2Error 操作结果
     */
    static Http2Error frame_size_error(const std::string& msg = "") { return Http2Error(Http2ErrorCode::kFrameSizeError, msg); }
    /**
     * @brief 创建压缩错误
     * @param msg 消息文本
     * @return Http2Error 操作结果
     */
    static Http2Error compression_error(const std::string& msg = "") { return Http2Error(Http2ErrorCode::kCompressionError, msg); }

private:
    std::string m_message; ///< 附加描述信息
    Http2ErrorCode m_code = Http2ErrorCode::kNoError; ///< 错误码
};

/**
 * @brief 连接/流运行时错误分类
 * @details 用于区分连接级致命错误与流级可恢复错误。
 */
enum class Http2RuntimeError
{
    kProtocolViolation,      ///< 协议违规
    kFlowControlViolation,   ///< 流量控制违规
    kStreamClosed,           ///< 流已关闭
    kStreamReset,            ///< 流被重置
    kTimeout,                ///< 超时
    kPeerClosed,             ///< 对端关闭连接
    kIoError                 ///< I/O 错误
};

/**
 * @brief 将运行时错误分类转换为字符串
 * @param error 运行时错误枚举
 * @return 错误名称字符串
 */
inline std::string http2_runtime_error_to_string(Http2RuntimeError error) {
    switch (error) {
        case Http2RuntimeError::kProtocolViolation:    return "protocol-violation";
        case Http2RuntimeError::kFlowControlViolation: return "flow-control-violation";
        case Http2RuntimeError::kStreamClosed:         return "stream-closed";
        case Http2RuntimeError::kStreamReset:          return "stream-reset";
        case Http2RuntimeError::kTimeout:              return "timeout";
        case Http2RuntimeError::kPeerClosed:           return "peer-closed";
        case Http2RuntimeError::kIoError:              return "io-error";
    }
    return "unknown";
}

/**
 * @brief 判断运行时错误是否为连接级致命错误
 * @param error 运行时错误枚举
 * @return 致命错误返回 true（kProtocolViolation/kFlowControlViolation）
 */
inline bool http2_is_connection_fatal(Http2RuntimeError error) {
    switch (error) {
        case Http2RuntimeError::kProtocolViolation:
        case Http2RuntimeError::kFlowControlViolation:
            return true;
        case Http2RuntimeError::kStreamClosed:
        case Http2RuntimeError::kStreamReset:
        case Http2RuntimeError::kTimeout:
        case Http2RuntimeError::kPeerClosed:
        case Http2RuntimeError::kIoError:
            return false;
    }
    return false;
}

/**
 * @brief GOAWAY 导致的请求拒绝错误
 * @details retryable=true 表示该 stream 未被服务端接收，可安全重试
 */
struct Http2GoAwayError
{
    uint32_t stream_id = 0;                                ///< 当前流 ID
    uint32_t last_stream_id = 0;                           ///< GOAWAY 中最后处理的流 ID
    Http2ErrorCode error_code = Http2ErrorCode::kNoError;   ///< GOAWAY 错误码
    bool retryable = false;                                ///< 是否可安全重试
    std::string debug;                                     ///< 调试信息

    std::string to_string() const {
        return "GOAWAY stream_id=" + std::to_string(stream_id) +
               " last_stream_id=" + std::to_string(last_stream_id) +
               " error=" + http2_error_code_to_string(error_code) +
               " retryable=" + std::string(retryable ? "true" : "false") +
               (debug.empty() ? "" : (" debug=" + debug));
    }
};

/**
 * @brief HTTP/2 core 边界错误
 * @details 用于在连接核心边界区分协议、流控、I/O 与超时错误，避免用异常表达可恢复错误。
 */
struct H2CoreError
{
    enum class Kind
    {
        Protocol,    ///< HTTP/2 协议错误
        FlowControl, ///< HTTP/2 流控错误
        Io,          ///< 底层 I/O 错误
        Timeout      ///< 定时器超时
    };

    Kind kind = Kind::Protocol;                               ///< 错误分类
    Http2ErrorCode h2_code = Http2ErrorCode::kNoError;         ///< HTTP/2 错误码
    std::optional<galay::kernel::IOError> io_error;           ///< 可选 I/O 错误
};

} // namespace galay::http2

#endif // GALAY_HTTP2_ERROR_H
