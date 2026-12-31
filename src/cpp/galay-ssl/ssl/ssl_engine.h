/**
 * @file ssl_engine.h
 * @brief SSL 引擎
 * @author galay-ssl
 * @version 1.0.0
 *
 * @details 封装单个 SSL 连接的状态和操作，提供非阻塞的握手、读写和关闭接口。
 * 使用 Memory BIO 模式将网络 IO 与 SSL 操作解耦，支持异步事件驱动架构。
 */

#ifndef GALAY_SSL_ENGINE_H
#define GALAY_SSL_ENGINE_H

#include "../common/defn.hpp"
#include "../common/error.h"
#include "ssl_context.h"
#include <expected>
#include <optional>
#include <utility>
#include <string>
#include <string_view>

namespace galay::ssl
{

/**
 * @brief SSL 引擎类
 *
 * @details 封装单个 SSL 连接的状态和操作。
 * 每个 SSL 连接需要一个独立的 SslEngine 实例。
 *
 * @note
 * - 不可拷贝，仅支持移动语义
 * - 必须在 TCP 连接建立后使用
 */
class SslEngine
{
public:
    /**
     * @brief 构造 SSL 引擎
     * @param ctx SSL 上下文
     */
    explicit SslEngine(SslContext* ctx);

    /**
     * @brief 析构函数
     */
    ~SslEngine();

    /// @brief 禁用拷贝
    SslEngine(const SslEngine&) = delete;
    SslEngine& operator=(const SslEngine&) = delete;

    /**
     * @brief 移动构造
     * @param other 源对象
     */
    SslEngine(SslEngine&& other) noexcept;

    /**
     * @brief 移动赋值
     * @param other 源对象
     * @return SslEngine& 引用
     */
    SslEngine& operator=(SslEngine&& other) noexcept;

    /**
     * @brief 检查引擎是否有效
     * @return 有效时返回 true，否则返回 false
     */
    bool is_valid() const noexcept { return m_ssl != nullptr; }

    /**
     * @brief 获取底层 SSL 指针
     * @return SSL* 指针
     */
    SSL* native() const noexcept { return m_ssl; }

    /**
     * @brief 设置文件描述符（旧模式，已弃用）
     * @param fd socket 文件描述符
     * @return 成功返回 void，失败返回 SslError
     * @deprecated 使用 init_memory_bio() 替代
     */
    std::expected<void, SslError> set_fd(int fd);

    /**
     * @brief 使用 Memory BIO 初始化（IO 与 SSL 解耦）
     * @return 成功返回 void，失败返回 SslError
     */
    std::expected<void, SslError> init_memory_bio();

    /**
     * @brief 将从网络 recv 到的密文喂给 SSL（写入 rbio）
     * @param data 密文数据
     * @param length 数据长度
     * @return 成功返回 length。失败返回 SslError，BIO 中可能已保留部分输入。
     */
    std::expected<size_t, SslError> feed_encrypted_input(const char* data, size_t length);

    /**
     * @brief 从 SSL 取出待发送的密文（读取 wbio）
     * @param buffer 输出缓冲区
     * @param length 缓冲区大小
     * @return 成功返回实际读取的字节数，失败返回 SslError；不会阻塞
     */
    std::expected<size_t, SslError> extract_encrypted_output(char* buffer, size_t length);

    /**
     * @brief 检查 wbio 中是否有待发送的密文
     * @return 待发送的密文字节数
     */
    size_t pending_encrypted_output() const;

    /**
     * @brief 零拷贝查看 wbio 中待发送的连续密文片段
     * @return 待发送密文的只读视图（无待发送数据时为空）
     */
    std::string_view peek_encrypted_output() const noexcept;

    /**
     * @brief 消费 wbio 中已成功写出的密文字节（完全排空时自动 BIO_reset）
     * @param bytes 已写出的密文字节数
     */
    void consume_encrypted_output(size_t bytes) noexcept;

    /**
     * @brief 检查 rbio 中尚未被 OpenSSL 消费的密文字节数
     * @return 待解密的密文字节数
     */
    size_t pending_encrypted_input() const noexcept;

    /**
     * @brief 标记底层传输读方向已到达 EOF（令未收到 close_notify 的截断流触发 SSL 错误）
     */
    void mark_input_eof() noexcept;

    /**
     * @brief 查询底层传输读方向是否已标记 EOF
     * @return 已标记 EOF 返回 true
     */
    bool is_input_eof() const noexcept { return m_input_eof; }

    /**
     * @brief 查询是否已收到对端发送的 TLS close_notify 告警
     * @return 已收到 close_notify 返回 true
     */
    bool has_received_close_notify() const noexcept;

    /**
     * @brief 设置 SNI 与对端主机名/IP 证书校验目标
     * @param hostname 服务器域名或 IP 字面量（IP 字面量自动走 IP-SAN 校验且不发送非法 SNI）
     * @return 成功返回 void，失败返回 SslError
     */
    std::expected<void, SslError> set_hostname(const std::string& hostname);

    /**
     * @brief 仅设置 TLS SNI 扩展主机名（不开启 X.509 主机名校验，IP 字面量自动忽略）
     * @param hostname 服务器域名
     * @return 成功返回 void，失败返回 SslError
     */
    std::expected<void, SslError> set_sni_hostname(const std::string& hostname);

    /**
     * @brief 设置为客户端模式
     * @return 无返回值
     */
    void set_connect_state();

    /**
     * @brief 设置为服务端模式
     * @return 无返回值
     */
    void set_accept_state();

    /**
     * @brief 执行握手（非阻塞）
     * @return 握手结果
     */
    SslIOResult do_handshake();

    /**
     * @brief 读取数据（非阻塞）
     * @param buffer 接收缓冲区
     * @param length 缓冲区大小
     * @param bytesRead 输出实际读取的字节数
     * @return IO 结果
     */
    SslIOResult read(char* buffer, size_t length, size_t& bytesRead);

    /**
     * @brief 写入数据（非阻塞）
     * @param buffer 发送数据
     * @param length 数据长度
     * @param bytesWritten 输出实际写入的字节数
     * @return IO 结果
     */
    SslIOResult write(const char* buffer, size_t length, size_t& bytesWritten);

    /**
     * @brief 关闭 SSL 连接（非阻塞）
     * @return IO 结果
     */
    SslIOResult shutdown();

    /**
     * @brief 获取握手状态
     * @return 当前 SSL 握手状态
     */
    SslHandshakeState handshake_state() const { return m_handshakeState; }

    /**
     * @brief 检查握手是否完成
     * @return 满足所检查条件时返回 true，否则返回 false
     */
    bool is_handshake_completed() const {
        return m_handshakeState == SslHandshakeState::Completed;
    }

    /**
     * @brief 获取对端证书
     * @return X509 证书指针，需要调用者释放
     */
    X509* get_peer_certificate() const;

    /**
     * @brief 获取证书验证结果
     * @return 验证结果码
     */
    long get_verify_result() const;

    /**
     * @brief 获取协商的协议版本
     * @return 协议版本字符串
     */
    std::string get_protocol_version() const;

    /**
     * @brief 获取协商的密码套件
     * @return 密码套件名称
     */
    std::string get_cipher() const;

    /**
     * @brief 获取协商的 ALPN 协议
     * @return ALPN 协议名称
     */
    std::string get_alpn_protocol() const;

    /**
     * @brief 获取最后一次操作的 SSL 错误
     * @param ret SSL 操作返回值
     * @return SSL 错误码
     */
    int get_error(int ret) const;

    /**
     * @brief 获取待发送数据大小
     * @return 已解密且可立即读取的字节数；SSL 对象不存在时为 0
     */
    size_t pending() const;

    /**
     * @brief 设置 Session（用于客户端 Session 复用）
     * @param session SSL_SESSION 指针
     * @return 成功返回 true
     */
    bool set_session(SSL_SESSION* session);

    /**
     * @brief 获取当前 Session（握手完成后调用）
     * @return SSL_SESSION 指针，调用者需要 SSL_SESSION_free
     */
    SSL_SESSION* get_session() const;

    /**
     * @brief 检查是否复用了 Session
     * @return 是否复用
     */
    bool is_session_reused() const;

    /**
     * @brief 查询写方向 BIO 是否已激活内核态 kTLS 卸载
     * @return 写方向 kTLS 已激活返回 true
     */
    bool is_ktls_send_enabled() const noexcept;

    /**
     * @brief 查询读方向 BIO 是否已激活内核态 kTLS 卸载
     * @return 读方向 kTLS 已激活返回 true
     */
    bool is_ktls_recv_enabled() const noexcept;

    /**
     * @brief 标记写方向密文流已因中断/取消而损坏，禁止继续复用写路径
     */
    void mark_write_corrupted() noexcept { m_write_corrupted = true; }

    /**
     * @brief 查询写方向密文流是否已损坏
     */
    bool is_write_corrupted() const noexcept { return m_write_corrupted; }

    /**
     * @brief 标记读方向密文流已因在途 io_uring 读超时而损坏，禁止继续复用读路径
     */
    void mark_read_corrupted() noexcept { m_read_corrupted = true; }

    /**
     * @brief 查询读方向密文流是否已损坏
     */
    bool is_read_corrupted() const noexcept { return m_read_corrupted; }

    /**
     * @brief 刷新 TLS 1.3 后握手控制帧（如待回发的 KeyUpdate 响应）到 wbio
     * @param failure_code 失败时使用的错误码
     * @return 成功或无需刷新返回 void，失败返回 SslError
     */
    [[nodiscard]] std::expected<void, SslError> flush_post_handshake_control(
        SslErrorCode failure_code = SslErrorCode::kWriteFailed);

    /**
     * @brief 暂存部分明文交付后延迟上报的读错误
     */
    void set_deferred_read_error(SslError error) noexcept { m_deferred_read_error = std::move(error); }

    /**
     * @brief 取出并清空延迟上报的读错误
     */
    std::optional<SslError> take_deferred_read_error() noexcept {
        std::optional<SslError> out = std::move(m_deferred_read_error);
        m_deferred_read_error.reset();
        return out;
    }

private:
    SSL* m_ssl;                         ///< OpenSSL SSL 对象
    BIO* m_rbio = nullptr;             ///< read BIO（网络密文 → SSL）
    BIO* m_wbio = nullptr;             ///< write BIO（SSL → 网络密文）
    SslHandshakeState m_handshakeState; ///< 握手状态
    std::optional<SslError> m_deferred_read_error; ///< 已交付部分明文后待下次 recv 上报的错误
    bool m_input_eof = false;           ///< 底层网络是否已到达读方向 EOF
    bool m_write_corrupted = false;     ///< 写路径超时取消后禁止续写以防密文重复破坏 TLS 记录流
    bool m_read_corrupted = false;      ///< 读路径在途超时取消后禁止续读以防密文失步与内核 DMA UAF
};

} // namespace galay::ssl

#endif // GALAY_SSL_ENGINE_H
