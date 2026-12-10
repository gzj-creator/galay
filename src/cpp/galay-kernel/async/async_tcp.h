/**
 * @file async_tcp.h
 * @brief 异步TCP Socket封装
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 提供基于协程的异步TCP Socket操作，包括：
 * - 服务端：create -> bind -> listen -> accept
 * - 客户端：create -> connect -> send/recv
 *
 * @example
 * @code
 * // 服务端示例
 * Task<void> server() {
 *     AsyncTcpSocket listener;
 *     listener.option().handle_reuse_addr();
 *     listener.option().handle_non_block();
 *     listener.bind(Host(IPType::IPV4, "0.0.0.0", 8080));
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
 * // 客户端示例
 * Task<void> client() {
 *     AsyncTcpSocket socket;
 *     socket.option().handle_non_block();
 *
 *     co_await socket.connect(Host(IPType::IPV4, "127.0.0.1", 8080));
 *     co_await socket.send("Hello", 5);
 *
 *     char buffer[1024];
 *     auto result = co_await socket.recv(buffer, sizeof(buffer));
 *
 *     co_await socket.close();
 * }
 * @endcode
 */

#ifndef GALAY_KERNEL_ASYNC_TCP_H
#define GALAY_KERNEL_ASYNC_TCP_H

#include "async_byte_stream.h"
#include "../common/defn.hpp"
#include "../common/error.h"
#include "../common/host.hpp"
#include "../common/handle_option.h"
#include "../core/io_scheduler.hpp"
#include "../core/awaitable.h"
#include <array>
#include <cstddef>
#include <expected>
#include <memory>
#include <span>
#include <string_view>

namespace galay::async
{
/**
 * @brief 异步TCP Socket类
 *
 * @details 封装底层 socket 操作，提供 Task 友好的异步 IO 接口。
 * 内部包含：
 * - GHandle: 底层socket句柄
 * - IOScheduler*: IO调度器指针
 * - IOController: IO事件控制器
 *
 * @note
 * - 不可拷贝，仅支持移动语义；clone() 可派生共享同一底层句柄的副本
 * - 多个持有者共享同一 IOController（shared_ptr 引用计数，初始 1）；
 *   最后一个持有者 close()/析构时才真正关闭 socket
 * - 协程内可显式 co_await close() 释放持有并获取错误
 * - 所有异步操作需要在任务中使用 co_await
 *
 * @see IOScheduler, HandleOption, Host
 */
class AsyncTcpSocket
{
public:
    using ExactReadAwaitable = galay::kernel::StateMachineAwaitable<galay::kernel::detail::ExactStreamMachine<false>>;
    using ExactWriteAwaitable = galay::kernel::StateMachineAwaitable<galay::kernel::detail::ExactStreamMachine<true>>;
    using ExactWritevAwaitable = galay::kernel::StateMachineAwaitable<galay::kernel::detail::ExactWritevMachine>;
    using ExactViewsWriteAwaitable = galay::kernel::StateMachineAwaitable<galay::kernel::detail::ExactViewsWriteMachine>;

    /**
     * @brief 构造函数，创建Socket
     * @param type IP协议类型（IPV4/IPV6）
     * @note 兼容旧调用；创建失败时内部句柄保持 invalid。需要错误原因时请使用 create()。
     */
    explicit AsyncTcpSocket(galay::kernel::IPType type = galay::kernel::IPType::IPV4);

    /**
     * @brief 创建 TCP socket 并以返回值报告系统调用错误。
     * @param type IP 协议类型（IPV4/IPV6）
     * @return 成功返回可用 AsyncTcpSocket；socket() 或 socket 局部选项配置失败时返回 IOError。
     * @note 不启动任何协程，也不阻塞。
     *       支持 SO_NOSIGPIPE 的平台会在创建时启用该 socket 局部选项。
     */
    static std::expected<AsyncTcpSocket, galay::kernel::IOError> create(
        galay::kernel::IPType type = galay::kernel::IPType::IPV4);

    /**
     * @brief 从已有句柄构造Socket
     * @param handle 已有的socket句柄（如accept返回的句柄）
     * @note 用于包装已存在的socket，如服务端accept得到的客户端连接
     */
    explicit AsyncTcpSocket(GHandle handle);

    /**
     * @brief 析构函数
     * @note 递减共享计数；计数减到 0 时关闭仍由对象持有的 socket，若已通过 close() 关闭则不重复处理
     */
    ~AsyncTcpSocket();

    /// @brief 禁用拷贝构造
    AsyncTcpSocket(const AsyncTcpSocket&) = delete;
    /// @brief 禁用拷贝赋值
    /// @return 该操作已禁用，不可调用
    AsyncTcpSocket& operator=(const AsyncTcpSocket&) = delete;

    /**
     * @brief 移动构造函数
     * @param other 被移动的对象，移动后other变为无效状态
     */
    AsyncTcpSocket(AsyncTcpSocket&& other) noexcept;

    /**
     * @brief 移动赋值运算符
     * @param other 被移动的对象
     * @return 当前对象的引用
     */
    AsyncTcpSocket& operator=(AsyncTcpSocket&& other) noexcept;

    /**
     * @brief 获取底层socket句柄
     * @return GHandle 底层句柄，可用于底层操作；对象为 moved-from 状态时返回 invalid
     */
    GHandle handle() const {
        return m_controller ? m_controller->m_handle : GHandle::invalid();
    }

    /**
     * @brief 获取IO控制器指针
     * @return IOController* 内部IO控制器，用于高级操作；对象为 moved-from 状态时返回 nullptr
     */
    galay::kernel::IOController* controller() { return m_controller.get(); }


    /**
     * @brief 绑定本地地址
     *
     * @param host 要绑定的地址（IP和端口）
     * @return std::expected<void, IOError> 成功返回void，失败返回IOError
     *
     * @note 服务端必须调用，客户端通常不需要
     *
     * @code
     * socket.bind(Host(IPType::IPV4, "0.0.0.0", 8080));
     * @endcode
     */
    /**
     * @brief 半关闭方向枚举
     */
    enum class ShutdownHow {
        kRead,
        kWrite,
        kBoth,
    };

    /**
     * @brief 半关闭或全关闭底层 TCP 连接（不释放 fd，仍需 close()）
     * @param how 关闭方向（默认双向）
     * @return 成功返回 void，失败返回 IOError
     */
    std::expected<void, galay::kernel::IOError> shutdown(ShutdownHow how = ShutdownHow::kBoth);

    /**
     * @brief 查询本地绑定地址与端口（getsockname）
     * @return 成功返回 Host，失败返回 IOError
     */
    std::expected<galay::kernel::Host, galay::kernel::IOError> local_addr() const;

    /**
     * @brief 查询对端地址与端口（getpeername）
     * @return 成功返回 Host，失败返回 IOError
     */
    std::expected<galay::kernel::Host, galay::kernel::IOError> peer_addr() const;

    /**
     * @brief 绑定本地地址；成功返回 void，失败返回 IOError
     * @param host 目标主机地址
     * @return 成功时返回空值，失败时返回 galay::kernel::IOError 错误
     */
    std::expected<void, galay::kernel::IOError> bind(const galay::kernel::Host& host);

    /**
     * @brief 开始监听连接
     *
     * @param backlog 等待连接队列的最大长度，默认128
     * @return std::expected<void, IOError> 成功返回void，失败返回IOError
     *
     * @note 仅服务端需要，必须在bind之后调用
     */
    std::expected<void, galay::kernel::IOError> listen(int backlog = 128);

    /**
     * @brief 获取句柄选项配置器
     *
     * @return HandleOption 选项配置器对象
     *
     * @code
     * socket.option().handle_reuse_addr();  // 设置地址重用
     * socket.option().handle_non_block();   // 设置非阻塞
     * @endcode
     */
    galay::kernel::HandleOption option() {
        return galay::kernel::HandleOption(handle());
    }

    /**
     * @brief 异步接受新连接
     *
     * @param clientHost 输出参数，接收客户端地址信息，可为nullptr
     * @return AcceptAwaitable 可等待对象，co_await后返回新连接的句柄
     *
     * @note
     * - 仅服务端使用
     * - 必须在listen之后调用
     * - 返回的GHandle需要用新的TcpSocket包装
     *
     * @code
     * Host clientHost;
     * auto result = co_await listener.accept(&clientHost);
     * if (result) {
     *     AsyncTcpSocket client(scheduler, result.value());
     *     // 处理客户端连接
     * }
     * @endcode
     */
    galay::kernel::AcceptAwaitable accept(galay::kernel::Host* clientHost) {
        return galay::kernel::AcceptAwaitable(m_controller.get(), clientHost);
    }

    /**
     * @brief 异步连接到服务器
     *
     * @param host 目标服务器地址
     * @return ConnectAwaitable 可等待对象，co_await后返回连接结果
     *
     * @note
     * - 仅客户端使用
     * - 必须在create之后调用
     * - 建议先设置非阻塞模式
     *
     * @code
     * auto result = co_await socket.connect(Host(IPType::IPV4, "127.0.0.1", 8080));
     * if (!result) {
     *     // 连接失败
     * }
     * @endcode
     */
    galay::kernel::ConnectAwaitable connect(const galay::kernel::Host& host) {
        return galay::kernel::ConnectAwaitable(m_controller.get(), host);
    }

    /**
     * @brief 异步接收数据
     *
     * @param buffer 接收缓冲区指针
     * @param length 缓冲区大小
     * @return RecvAwaitable 可等待对象，co_await后返回接收到的字节数
     *
     * @note
     * - 返回值为0表示对端关闭连接
     * - 缓冲区生命周期必须持续到co_await完成
     *
     * @code
     * char buffer[1024];
     * auto result = co_await socket.recv(buffer, sizeof(buffer));
     * if (result) {
     *     size_t bytes = result.value();
     *     if (bytes == 0) {
     *         // 对端关闭
     *     } else {
     *         // 处理数据
     *     }
     * }
     * @endcode
     */
    galay::kernel::RecvAwaitable recv(char* buffer, size_t length) {
        return galay::kernel::RecvAwaitable(m_controller.get(), buffer, length);
    }

    /**
     * @brief 异步接收数据到连续缓冲区视图
     * @param buffer 接收缓冲区视图；生命周期须持续到 co_await 完成
     * @return RecvAwaitable 可等待对象
     */
    galay::kernel::RecvAwaitable recv(std::span<char> buffer) {
        return recv(buffer.data(), buffer.size());
    }

    /**
     * @brief 异步读取指定长度的 TCP 流数据。
     *
     * 与 recv() 的单次系统调用语义不同，此操作会在同一个 awaitable
     * 中持续处理部分读取，直到 length 字节全部到达。底层状态机复用
     * 当前协程的挂起帧，不创建每段读取的子 Task。
     *
     * @param buffer 输出缓冲区；必须持续到 co_await 完成
     * @param length 期望读取的字节数；为 0 时立即返回 0
     * @return 成功返回 length；连接在完整帧到达前关闭或发生 I/O 错误时返回 IOError
     */
    ExactReadAwaitable read_exact(char* buffer, size_t length) {
        return ExactReadAwaitable(
            m_controller.get(),
            galay::kernel::detail::ExactStreamMachine<false>{.read_buffer = buffer, .length = length});
    }

    /**
     * @brief 异步完整填满指定缓冲区视图
     * @param buffer 输出缓冲区视图；必须持续到 co_await 完成
     * @return ExactReadAwaitable 可等待对象
     */
    ExactReadAwaitable read_exact(std::span<char> buffer) {
        return read_exact(buffer.data(), buffer.size());
    }

    /**
     * @brief 异步发送数据
     *
     * @param buffer 发送数据指针
     * @param length 数据长度
     * @return SendAwaitable 可等待对象，co_await后返回实际发送的字节数
     *
     * @note
     * - 返回值可能小于length，表示部分发送
     * - 缓冲区生命周期必须持续到co_await完成
     *
     * @code
     * const char* msg = "Hello";
     * auto result = co_await socket.send(msg, strlen(msg));
     * if (result) {
     *     size_t sent = result.value();
     * }
     * @endcode
     */
    galay::kernel::SendAwaitable send(const char* buffer, size_t length) {
        return galay::kernel::SendAwaitable(m_controller.get(), buffer, length);
    }

    /**
     * @brief 异步单次发送只读字节视图
     * @param data 待发送数据视图；生命周期须持续到 co_await 完成
     * @return SendAwaitable 可等待对象
     */
    galay::kernel::SendAwaitable send(std::string_view data) {
        return send(data.data(), data.size());
    }

    /**
     * @brief 异步完整写出指定长度的 TCP 流数据。
     *
     * 该操作在一个 awaitable 状态机内处理部分 send，直到 length 字节
     * 全部提交；不会为每次部分写入创建子 Task。
     *
     * @param buffer 输入缓冲区；必须持续到 co_await 完成
     * @param length 要写出的字节数；为 0 时立即返回 0
     * @return 成功返回 length；连接关闭或发生 I/O 错误时返回 IOError
     */
    ExactWriteAwaitable write_all(const char* buffer, size_t length) {
        return ExactWriteAwaitable(
            m_controller.get(),
            galay::kernel::detail::ExactStreamMachine<true>{.write_buffer = buffer, .length = length});
    }

    /**
     * @brief 异步完整写出单段只读字节视图
     * @param data 待写出视图；必须持续到 co_await 完成
     * @return ExactWriteAwaitable 可等待对象
     */
    ExactWriteAwaitable write_all(std::string_view data) {
        return write_all(data.data(), data.size());
    }

    /**
     * @brief 异步完整写出多段只读字节视图（零堆分配内联滑窗 scatter-gather）
     * @param chunks 视图切片数组；数组与底层字节在 co_await 完成前保持有效
     * @return ExactViewsWriteAwaitable 可等待对象，成功返回总写出字节数
     */
    ExactViewsWriteAwaitable write_all(std::span<const std::string_view> chunks) {
        return ExactViewsWriteAwaitable(
            m_controller.get(),
            galay::kernel::detail::ExactViewsWriteMachine{.segments = chunks});
    }

    /**
     * @brief 异步完整写出 scatter-gather `iovec` 视图（不修改输入 `iovec`、自动处理部分写与超 `IOV_MAX` 分窗）
     * @param iovecs `iovec` 视图；数组与底层字节在 co_await 完成前保持有效
     * @return ExactWritevAwaitable 可等待对象，成功返回总写出字节数
     */
    ExactWritevAwaitable writev_all(std::span<const struct iovec> iovecs) {
        return ExactWritevAwaitable(
            m_controller.get(),
            galay::kernel::detail::ExactWritevMachine{.segments = iovecs});
    }

    /**
     * @brief 异步 scatter-gather 读取数据（span 动态视图）
     *
     * @param iovecs iovec 视图，协程挂起期间底层存储由调用方持有
     * @return ReadvAwaitable 可等待对象，co_await 后返回读取的总字节数
     *
     * @note
     * - 适合使用 vector/span 组织的动态批量缓冲区
     * - 底层 iovec 存储生命周期必须持续到 co_await 完成
     */
    galay::kernel::ReadvAwaitable readv(std::span<const struct iovec> iovecs) {
        return galay::kernel::ReadvAwaitable(m_controller.get(), iovecs);
    }

    /**
     * @brief 异步 scatter-gather 读取数据（数组借用快路径）
     *
     * @param iovecs iovec 数组左值，协程挂起期间由调用方持有
     * @param count 实际使用的 iovec 数量，必须满足 count <= N
     * @return ReadvAwaitable 可等待对象，co_await 后返回读取的总字节数
     *
     * @note
     * - 该重载不会复制 iovec 元数据，适合热路径
     * - iovecs 必须是左值数组，生命周期必须持续到 co_await 完成
     * - count > N 会直接终止进程，而不是静默截断
     */
    template<size_t N>
    galay::kernel::ReadvAwaitable readv(std::array<struct iovec, N>& iovecs, size_t count = N) {
        return galay::kernel::ReadvAwaitable(m_controller.get(), iovecs, count);
    }

    /**
     * @brief 异步 scatter-gather 读取数据（C 数组借用快路径）
     *
     * @param iovecs iovec C 数组左值，协程挂起期间由调用方持有
     * @param count 实际使用的 iovec 数量，必须满足 count <= N
     * @return ReadvAwaitable 可等待对象，co_await 后返回读取的总字节数
     *
     * @note
     * - 该重载不会复制 iovec 元数据，适合热路径
     * - iovecs 必须是左值数组，生命周期必须持续到 co_await 完成
     * - count > N 会直接终止进程，而不是静默截断
     */
    template<size_t N>
    galay::kernel::ReadvAwaitable readv(struct iovec (&iovecs)[N], size_t count = N) {
        return galay::kernel::ReadvAwaitable(m_controller.get(), iovecs, count);
    }

    /**
     * @brief 异步 scatter-gather 写入数据（span 动态视图）
     *
     * @param iovecs iovec 视图，协程挂起期间底层存储由调用方持有
     * @return WritevAwaitable 可等待对象，co_await 后返回写入的总字节数
     *
     * @note
     * - 适合使用 vector/span 组织的动态批量缓冲区
     * - 底层 iovec 存储生命周期必须持续到 co_await 完成
     */
    galay::kernel::WritevAwaitable writev(std::span<const struct iovec> iovecs) {
        return galay::kernel::WritevAwaitable(m_controller.get(), iovecs);
    }

    /**
     * @brief 异步 scatter-gather 写入数据（数组借用快路径）
     *
     * @param iovecs iovec 数组左值，协程挂起期间由调用方持有
     * @param count 实际使用的 iovec 数量，必须满足 count <= N
     * @return WritevAwaitable 可等待对象，co_await 后返回写入的总字节数
     *
     * @note
     * - 该重载不会复制 iovec 元数据，适合热路径
     * - iovecs 必须是左值数组，生命周期必须持续到 co_await 完成
     * - count > N 会直接终止进程，而不是静默截断
     */
    template<size_t N>
    galay::kernel::WritevAwaitable writev(std::array<struct iovec, N>& iovecs, size_t count = N) {
        return galay::kernel::WritevAwaitable(m_controller.get(), iovecs, count);
    }

    /**
     * @brief 异步 scatter-gather 写入数据（C 数组借用快路径）
     *
     * @param iovecs iovec C 数组左值，协程挂起期间由调用方持有
     * @param count 实际使用的 iovec 数量，必须满足 count <= N
     * @return WritevAwaitable 可等待对象，co_await 后返回写入的总字节数
     *
     * @note
     * - 该重载不会复制 iovec 元数据，适合热路径
     * - iovecs 必须是左值数组，生命周期必须持续到 co_await 完成
     * - count > N 会直接终止进程，而不是静默截断
     */
    template<size_t N>
    galay::kernel::WritevAwaitable writev(struct iovec (&iovecs)[N], size_t count = N) {
        return galay::kernel::WritevAwaitable(m_controller.get(), iovecs, count);
    }

    /**
     * @brief 异步零拷贝发送文件
     *
     * @param file_fd 要发送的文件描述符
     * @param offset 文件偏移量（发送起始位置）
     * @param count 要发送的字节数
     * @return SendFileAwaitable 可等待对象，co_await后返回实际发送的字节数
     *
     * @note
     * - 使用 sendfile 系统调用实现零拷贝传输，性能优于 read + send
     * - 适用于发送大文件的场景
     * - 返回值可能小于 count，表示部分发送
     * - 不同平台的 sendfile 接口略有差异，本方法已做跨平台适配
     * - 文件描述符需要由调用者管理（打开和关闭）
     *
     * @code
     * int file_fd = open("large_file.dat", O_RDONLY);
     * if (file_fd >= 0) {
     *     auto result = co_await socket.sendfile(file_fd, 0, 1024*1024);
     *     if (result) {
     *         size_t sent = result.value();
     *         // 处理发送结果
     *     }
     *     close(file_fd);
     * }
     * @endcode
     */
    galay::kernel::SendFileAwaitable sendfile(int file_fd, off_t offset, size_t count) {
        return galay::kernel::SendFileAwaitable(m_controller.get(), file_fd, offset, count);
    }

    /**
     * @brief 异步关闭socket
     *
     * @return CloseAwaitable 可等待对象，co_await后返回关闭结果
     *
     * @note
     * - 调用后当前对象立即释放持有（不可再发起 IO 操作）
     * - 仅当自己是最后一个持有者时才真正关闭底层句柄；否则仅释放引用
     * - 已关闭的对象再调用返回 kClosed
     *
     * @code
     * co_await socket.close();
     * @endcode
     */
    galay::kernel::CloseAwaitable close() {
        return galay::kernel::CloseAwaitable(std::move(m_controller));
    }

    /*
     * @brief 获取IO控制器
     * @return IOController* IO控制器；对象为 moved-from 状态时返回 nullptr
     */
    galay::kernel::IOController* get_controller() { return m_controller.get(); }

    /**
     * @brief 克隆当前socket，共享底层句柄与IO控制器
     *
     * @return 与当前对象共享同一 IOController 的新 AsyncTcpSocket
     *
     * @note
     * - 返回的对象与当前对象共享持有计数（shared_ptr 引用计数加 1）
     * - clone 出的对象与原对象在同一 IO 调度器上使用（IOController 非线程安全）
     * - 任一持有者 close() 或析构仅释放自己的引用；最后一个持有者才真正关闭句柄
     */
    AsyncTcpSocket clone() const {
        return AsyncTcpSocket(m_controller);
    }

    /**
     * @brief 获取当前socket的共享持有计数
     * @return shared_ptr 引用计数；对象为 moved-from 状态时返回 0
     */
    int get_shared_count() const { return static_cast<int>(m_controller.use_count()); }

private:
    /**
     * @brief 按协议版本创建底层 socket
     * @param type IP 地址类型
     * @return 成功时返回 GHandle，失败时返回 galay::kernel::IOError 错误
     */
    static std::expected<GHandle, galay::kernel::IOError> open_handle(galay::kernel::IPType type);

    /**
     * @brief 从共享控制器构造（仅 clone 使用）
     * @param controller 共享的 IO 控制器
     */
    explicit AsyncTcpSocket(std::shared_ptr<galay::kernel::IOController> controller) noexcept
        : m_controller(std::move(controller)) {}

    /**
     * @brief 释放本对象对共享控制器的持有
     * @return 无返回值
     * @note 递减共享计数；计数减到 0 且句柄仍有效时关闭句柄
     */
    void release_shared_ownership() noexcept;

private:
    std::shared_ptr<galay::kernel::IOController> m_controller;  ///< IO事件控制器；clone 共享同一实例
};

static_assert(AsyncByteStream<AsyncTcpSocket>);
static_assert(HandleBackedAsyncByteStream<AsyncTcpSocket>);
static_assert(AsyncBatchByteStream<AsyncTcpSocket>);

} // namespace galay::async

#endif // GALAY_KERNEL_ASYNC_TCP_H
