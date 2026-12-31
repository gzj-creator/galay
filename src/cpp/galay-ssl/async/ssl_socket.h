/**
 * @file ssl_socket.h
 * @brief 异步 SSL Socket
 * @author galay-ssl
 * @version 1.0.0
 *
 * @details 封装 SSL/TLS 加密的异步 TCP Socket，提供协程友好的异步 IO 接口，
 * 支持连接、握手、收发和关闭等操作，使用 Memory BIO 模式解耦网络 IO 与 SSL。
 */

#ifndef GALAY_SSL_SOCKET_H
#define GALAY_SSL_SOCKET_H

#include "../common/error.h"
#include "../ssl/ssl_context.h"
#include "../ssl/ssl_engine.h"
#include "awaitable.h"
#include "../../galay-kernel/async/async_byte_stream.h"
#include "../../galay-kernel/common/defn.hpp"
#include "../../galay-kernel/common/host.hpp"
#include "../../galay-kernel/common/handle_option.h"
#include "../../galay-kernel/core/io_scheduler.hpp"
#include "../../galay-kernel/core/awaitable.h"
#include <expected>
#include <memory>
#include <span>
#include <string_view>
#include <sys/uio.h>
#include <vector>

namespace galay::ssl
{

using namespace galay::kernel;

/**
 * @brief 异步 SSL Socket 类
 *
 * @details 封装 SSL/TLS 加密的 TCP Socket，提供协程友好的异步 IO 接口。
 * 内部包含：
 * - GHandle: 底层 socket 句柄
 * - IOScheduler*: IO 调度器指针
 * - IOController: IO 事件控制器
 * - SslEngine: SSL 引擎
 *
 * @example
 * @code
 * // SSL 服务端
 * Task<void> ssl_server(SslContext* ctx) {
 *     SslSocket listener(ctx);
 *     listener.option().handle_reuse_addr();
 *     listener.option().handle_non_block();
 *     listener.bind(Host(IPType::IPV4, "0.0.0.0", 8443));
 *     listener.listen(1024);
 *
 *     while (true) {
 *         Host clientHost;
 *         auto result = co_await listener.accept(&clientHost);
 *         if (result) {
 *             // 处理新连接
 *         }
 *     }
 * }
 *
 * // SSL 客户端
 * Task<void> ssl_client(SslContext* ctx) {
 *     SslSocket socket(ctx);
 *     socket.option().handle_non_block();
 *
 *     co_await socket.connect(Host(IPType::IPV4, "127.0.0.1", 8443));
 *     co_await socket.handshake();
 *
 *     co_await socket.send("Hello", 5);
 *
 *     char buffer[1024];
 *     auto result = co_await socket.recv(buffer, sizeof(buffer));
 *
 *     co_await socket.shutdown();
 *     co_await socket.close();
 * }
 * @endcode
 *
 * @note
 * - 不可拷贝，仅支持移动语义
 * - 析构会释放 socket。注册过 I/O 的 socket 应在所属调度器关闭或销毁，或等该调度器停止后销毁。
 * - 所有异步操作需要在协程中使用 co_await
 * - 同一个 SslSocket 当前应由单一上层 I/O owner 串行驱动；不要在同一连接上并发挂多个
 *   SSL sequence/state-machine awaitable（例如一个 reader 协程加一个 writer 协程各自独立 co_await
 *   SSL 状态机），否则会与底层 controller/SSL 驱动的单 owner 语义冲突
 */
class SslSocket
{
public:
    /**
     * @brief 构造函数，创建 SSL Socket
     * @param ctx SSL 上下文指针，不能为 nullptr
     * @param type IP 协议类型，默认 IPv4
     * @note 构造时自动创建底层 socket
     */
    SslSocket(SslContext* ctx, IPType type = IPType::IPV4);

    /**
     * @brief 从已有句柄构造 SSL Socket
     * @param ctx SSL 上下文指针，不能为 nullptr
     * @param handle 已有的 socket 句柄（如 accept 返回的句柄）
     * @note 用于包装已存在的 socket，如服务端 accept 得到的客户端连接
     */
    SslSocket(SslContext* ctx, GHandle handle);

    /**
     * @brief 析构函数
     * @note 销毁前须完成依赖当前 SslSocket 的操作。
     */
    ~SslSocket();

    /// @brief 禁用拷贝
    SslSocket(const SslSocket&) = delete;
    SslSocket& operator=(const SslSocket&) = delete;

    /**
     * @brief 移动构造函数
     * @param other 源对象
     * @note 保持 IO 控制器地址稳定；移动前须完成依赖当前 SslSocket 的 TLS 操作。
     */
    SslSocket(SslSocket&& other) noexcept;

    /**
     * @brief 移动赋值运算符
     * @param other 源对象
     * @return SslSocket& 引用
     * @note 赋值会释放原有句柄。赋值前须完成双方依赖 SslSocket 的操作。
     */
    SslSocket& operator=(SslSocket&& other) noexcept;

    /**
     * @brief 获取底层 socket 句柄
     * @return 底层 socket 句柄；控制器不存在时为无效句柄
     */
    GHandle handle() const { return m_controller ? m_controller->m_handle : GHandle::invalid(); }

    /**
     * @brief 获取 IO 控制器指针
     * @return IOController* 指针
     */
    IOController* controller() { return m_controller.get(); }

    /**
     * @brief 获取 SSL 引擎指针
     * @return SslEngine* 指针
     */
    SslEngine* engine() { return &m_engine; }

    /**
     * @brief 检查 socket 是否有效
     * @return 有效时返回 true，否则返回 false
     */
    bool is_valid() const { return handle().fd >= 0 && m_engine.is_valid(); }

    /**
     * @brief 检查 SSL 握手是否完成
     * @return 满足所检查条件时返回 true，否则返回 false
     */
    bool is_handshake_completed() const { return m_engine.is_handshake_completed(); }

    /**
     * @brief 绑定本地地址
     *
     * @param host 要绑定的地址
     * @return 成功返回 void，失败返回 IOError
     */
    std::expected<void, IOError> bind(const Host& host);

    /**
     * @brief 开始监听连接
     *
     * @param backlog 等待连接队列的最大长度
     * @return 成功返回 void，失败返回 IOError
     */
    std::expected<void, IOError> listen(int backlog = 128);

    /**
     * @brief 获取句柄选项配置器
     * @return 关联底层 socket 句柄的选项配置器
     */
    HandleOption option() { return HandleOption(handle()); }

    /**
     * @brief 设置 SNI 主机名（客户端使用）
     *
     * @param hostname 服务器主机名
     * @return 成功返回 void，失败返回 SslError
     */
    std::expected<void, SslError> set_hostname(const std::string& hostname);

    /**
     * @brief 异步接受新连接
     *
     * @param clientHost 输出参数，接收客户端地址信息
     * @return AcceptAwaitable 可等待对象
     *
     * @note 返回的是原始 TCP 连接，需要创建新的 SslSocket 并执行握手
     */
    AcceptAwaitable accept(Host* clientHost);

    /**
     * @brief 异步连接到服务器
     *
     * @param host 目标服务器地址
     * @return ConnectAwaitable 可等待对象
     *
     * @note 连接成功后需要调用 handshake() 执行 SSL 握手
     */
    ConnectAwaitable connect(const Host& host);

    /**
     * @brief 异步执行 SSL 握手
     *
     * @return SslHandshakeAwaitable 可等待对象
     *
     * @note
     * - 客户端：在 connect() 成功后调用
     * - 服务端：在 accept() 后创建新 SslSocket 并调用
     */
    SslHandshakeAwaitable handshake();

    /**
     * @brief 异步接收数据
     *
     * @param buffer 接收缓冲区指针
     * @param length 缓冲区大小
     * @return SslRecvAwaitable 可等待对象
     *
     * @note 必须在握手完成后调用
     */
    SslRecvAwaitable recv(char* buffer, size_t length);

    /**
     * @brief 异步接收数据到连续缓冲区视图
     */
    SslRecvAwaitable recv(std::span<char> buffer) {
        return recv(buffer.data(), buffer.size());
    }

    /**
     * @brief 异步定长完整接收数据（零额外子协程分配）
     */
    SslExactRecvAwaitable read_exact(char* buffer, size_t length);

    /**
     * @brief 异步完整填满指定缓冲区视图
     */
    SslExactRecvAwaitable read_exact(std::span<char> buffer) {
        return read_exact(buffer.data(), buffer.size());
    }

    /**
     * @brief 异步发送数据
     *
     * @param buffer 发送数据指针
     * @param length 数据长度
     * @return SslSendAwaitable 可等待对象
     *
     * @note 必须在握手完成后调用
     */
    SslSendAwaitable send(const char* buffer, size_t length);

    /**
     * @brief 异步发送单段只读字节视图
     */
    SslSendAwaitable send(std::string_view data) {
        return send(data.data(), data.size());
    }

    /**
     * @brief 异步完整写出指定长度数据（与 AsyncTcpSocket::write_all 对齐）
     */
    SslSendAwaitable write_all(const char* buffer, size_t length) {
        return send(buffer, length);
    }

    /**
     * @brief 异步完整写出单段只读字节视图
     */
    SslSendAwaitable write_all(std::string_view data) {
        return send(data.data(), data.size());
    }

    /**
     * @brief 异步批量完整写出多段只读字节视图（零堆分配 + 小段自动合并进单条 TLS Record）
     */
    SslBatchViewsSendAwaitable write_all(std::span<const std::string_view> chunks);

    /**
     * @brief 异步批量完整写出多段 `iovec` 视图（零堆分配 + 小段自动合并进单条 TLS Record）
     */
    SslWritevAllAwaitable writev_all(std::span<const struct iovec> iovecs);

    /**
     * @brief 异步关闭 SSL 连接
     *
     * @return SslShutdownAwaitable 可等待对象
     *
     * @note 执行 SSL 关闭握手，之后需要调用 close() 关闭底层 socket
     */
    SslShutdownAwaitable shutdown();

    /**
     * @brief 异步关闭底层 socket
     *
     * @return CloseAwaitable 可等待对象
     */
    CloseAwaitable close();

    /**
     * @brief 获取对端证书
     * @return X509 证书指针，需要调用者释放
     */
    X509* get_peer_certificate() const { return m_engine.get_peer_certificate(); }

    /**
     * @brief 获取证书验证结果
     * @return OpenSSL 证书验证结果；X509_V_OK 表示验证成功
     */
    long get_verify_result() const { return m_engine.get_verify_result(); }

    /**
     * @brief 获取协商的协议版本
     * @return 处理后的 std::string 结果
     */
    std::string get_protocol_version() const { return m_engine.get_protocol_version(); }

    /**
     * @brief 获取协商的密码套件
     * @return 处理后的 std::string 结果
     */
    std::string get_cipher() const { return m_engine.get_cipher(); }

    /**
     * @brief 获取协商的 ALPN 协议
     * @return 处理后的 std::string 结果
     */
    std::string get_alpn_protocol() const { return m_engine.get_alpn_protocol(); }

    /**
     * @brief 设置 Session（用于客户端 Session 复用）
     * @param session SSL_SESSION 指针
     * @return 成功返回 true
     */
    bool set_session(SSL_SESSION* session) { return m_engine.set_session(session); }

    /**
     * @brief 获取当前 Session（握手完成后调用）
     * @return SSL_SESSION 指针，调用者需要 SSL_SESSION_free
     */
    SSL_SESSION* get_session() const { return m_engine.get_session(); }

    /**
     * @brief 检查是否复用了 Session
     * @return 是否复用
     */
    bool is_session_reused() const { return m_engine.is_session_reused(); }

    /**
     * @brief 查询写方向是否已激活内核态 kTLS 卸载
     * @note 当前 SslSocket 默认使用 Memory BIO 解耦异步 IO，因此返回 false；仅当底层引擎直接绑定内核 socket BIO 时可能返回 true
     * @return 已激活返回 true
     */
    bool is_ktls_send_enabled() const noexcept { return m_engine.is_ktls_send_enabled(); }

    /**
     * @brief 查询读方向是否已激活内核态 kTLS 卸载
     * @note 当前 SslSocket 默认使用 Memory BIO 解耦异步 IO，因此返回 false；仅当底层引擎直接绑定内核 socket BIO 时可能返回 true
     * @return 已激活返回 true
     */
    bool is_ktls_recv_enabled() const noexcept { return m_engine.is_ktls_recv_enabled(); }

private:
    /**
     * @brief 初始化 SSL 引擎
     * @return 成功返回 true
     */
    bool init_engine();

    void release_controller() noexcept;

private:
    friend class SslOperationDriver;

    std::unique_ptr<IOController> m_controller;  ///< 地址稳定的 IO 事件控制器
    SslEngine m_engine;         ///< SSL 引擎
    std::unique_ptr<char[]> m_retired_read_buffer; ///< 超时取消时仍在途的底层读缓冲兜底托管（正常空闲为 nullptr / 0B）
    bool m_isServer;            ///< 是否为服务端模式
    bool m_engineInitialized;   ///< SSL 引擎是否已初始化
};

static_assert(galay::async::AsyncByteStream<SslSocket>);
static_assert(galay::async::HandleBackedAsyncByteStream<SslSocket>);
static_assert(galay::async::AsyncBatchByteStream<SslSocket>);

} // namespace galay::ssl

namespace galay::utils
{
template<>
struct IsSslSocket<galay::ssl::SslSocket> : std::true_type {};
} // namespace galay::utils

#endif // GALAY_SSL_SOCKET_H
