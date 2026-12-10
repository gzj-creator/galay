/**
 * @file async_udp.h
 * @brief 异步UDP Socket封装
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 提供基于协程的异步UDP Socket操作，包括：
 * - 服务端：create -> bind -> recvfrom/sendto
 * - 客户端：create -> sendto/recvfrom
 *
 * @example
 * @code
 * // 服务端示例
 * Task<void> server() {
 *     AsyncUdpSocket socket;
 *     socket.option().handle_reuse_addr();
 *     socket.option().handle_non_block();
 *     socket.bind(Host(IPType::IPV4, "0.0.0.0", 8080));
 *
 *     while (true) {
 *         Host clientHost;
 *         char buffer[1024];
 *         auto result = co_await socket.recvfrom(buffer, sizeof(buffer), &clientHost);
 *         if (result) {
 *             // 处理接收到的数据
 *             co_await socket.sendto(buffer, result.value().size(), clientHost);
 *         }
 *     }
 * }
 *
 * // 客户端示例
 * Task<void> client() {
 *     AsyncUdpSocket socket;
 *     socket.option().handle_non_block();
 *
 *     Host server(IPType::IPV4, "127.0.0.1", 8080);
 *     co_await socket.sendto("Hello", 5, server);
 *
 *     char buffer[1024];
 *     Host from;
 *     auto result = co_await socket.recvfrom(buffer, sizeof(buffer), &from);
 *
 *     co_await socket.close();
 * }
 * @endcode
 */

#ifndef GALAY_KERNEL_ASYNC_UDP_H
#define GALAY_KERNEL_ASYNC_UDP_H

#include "../common/defn.hpp"
#include "../common/error.h"
#include "../common/host.hpp"
#include "../common/handle_option.h"
#include "../core/awaitable.h"
#include "../core/io_scheduler.hpp"
#include <cstddef>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

namespace galay::async
{

/**
 * @brief UDP 批量发送数据报描述符（保持报文边界）
 */
struct UdpSendPacket {
    std::string_view payload;  ///< 待发送单条报文负载视图
    galay::kernel::Host to{};  ///< 目标对端地址
};

/**
 * @brief UDP 批量接收数据报描述符（保持报文边界）
 */
struct UdpRecvPacket {
    std::span<char> buffer;      ///< 单条报文接收缓冲区视图
    size_t bytes = 0;            ///< 实际接收字节数（完成后回填；0 表示合法空数据报）
    galay::kernel::Host from{};  ///< 来源对端地址（完成后回填）
};

namespace detail {

class UdpSendBatchInner : public galay::kernel::SendToAwaitable {
public:
    UdpSendBatchInner(galay::kernel::IOController* controller,
                      std::span<const UdpSendPacket> packets) noexcept;

    UdpSendBatchInner(const UdpSendBatchInner&) = delete;
    UdpSendBatchInner& operator=(const UdpSendBatchInner&) = delete;
    UdpSendBatchInner(UdpSendBatchInner&&) noexcept = default;
    UdpSendBatchInner& operator=(UdpSendBatchInner&&) noexcept = default;

    bool await_ready();

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) {
        if (!prepare_before_suspend(
                handle.promise().task_ref_view().belong_scheduler())) {
            return false;
        }
        return galay::kernel::SendToAwaitable::await_suspend(handle);
    }

    std::expected<size_t, galay::kernel::IOError> await_resume();

    void mark_timeout() noexcept {
        m_result = std::unexpected(
            galay::kernel::IOError(galay::kernel::kTimeout, 0));
    }

#ifdef USE_IOURING
    bool handle_complete(struct io_uring_cqe* cqe, GHandle handle) override;
#else
    bool handle_complete(GHandle handle) override;
#endif

private:
    bool prepare_before_suspend(galay::kernel::Scheduler* scheduler) noexcept;
    bool drain_nonblocking(int fd) noexcept;
    void bind_current_packet() noexcept;

    std::span<const UdpSendPacket> m_packets{};
    size_t m_index = 0;
    bool m_param_invalid = false;
};

} // namespace detail

/**
 * @brief UDP 批量接收可等待对象（单次唤醒排空多条数据报，支持 `.timeout(...)`）
 */
class UdpRecvBatchAwaitable
    : public galay::kernel::ForwardingAwaitable<UdpRecvBatchAwaitable>
    , public galay::kernel::TimeoutSupport<UdpRecvBatchAwaitable> {
    using Base = galay::kernel::ForwardingAwaitable<UdpRecvBatchAwaitable>;
public:
    friend class galay::kernel::ForwardingAwaitable<UdpRecvBatchAwaitable>;
    static constexpr bool kSupportsPostSuspendTimeoutBind = true;

    UdpRecvBatchAwaitable(galay::kernel::IOController* controller,
                          std::span<UdpRecvPacket> packets) noexcept;

    UdpRecvBatchAwaitable(const UdpRecvBatchAwaitable&) = delete;
    UdpRecvBatchAwaitable& operator=(const UdpRecvBatchAwaitable&) = delete;
    UdpRecvBatchAwaitable(UdpRecvBatchAwaitable&&) noexcept = default;
    UdpRecvBatchAwaitable& operator=(UdpRecvBatchAwaitable&&) noexcept = default;

    bool await_ready();

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) {
        if (m_packets.empty()) {
            return suspend_empty(
                handle.promise().task_ref_view().belong_scheduler());
        }
        return m_inner.await_suspend(handle);
    }

    std::expected<size_t, galay::kernel::IOError> await_resume();

    void mark_timeout() noexcept {
        m_immediate_result = std::unexpected(
            galay::kernel::IOError(galay::kernel::kTimeout, 0));
        m_inner.m_result = std::unexpected(
            galay::kernel::IOError(galay::kernel::kTimeout, 0));
    }

    using Base::bind_timeout_timer;
    using Base::bind_inline_timeout_timer;
    using Base::cancel_bound_timeout_timer;

private:
    bool suspend_empty(galay::kernel::Scheduler* scheduler) noexcept;

    galay::kernel::RecvFromAwaitable m_inner;
    std::span<UdpRecvPacket> m_packets{};
    std::optional<std::expected<size_t, galay::kernel::IOError>> m_immediate_result{};
};

/**
 * @brief UDP 批量发送可等待对象（Linux `sendmmsg` 批量直发 + `EAGAIN` 自动续发，支持 `.timeout(...)`）
 */
class UdpSendBatchAwaitable
    : public galay::kernel::ForwardingAwaitable<UdpSendBatchAwaitable, detail::UdpSendBatchInner>
    , public galay::kernel::TimeoutSupport<UdpSendBatchAwaitable> {
    using Base = galay::kernel::ForwardingAwaitable<UdpSendBatchAwaitable, detail::UdpSendBatchInner>;
public:
    static constexpr bool kSupportsPostSuspendTimeoutBind = true;

    UdpSendBatchAwaitable(galay::kernel::IOController* controller,
                          std::span<const UdpSendPacket> packets) noexcept
        : Base(detail::UdpSendBatchInner(controller, packets)) {}

    UdpSendBatchAwaitable(const UdpSendBatchAwaitable&) = delete;
    UdpSendBatchAwaitable& operator=(const UdpSendBatchAwaitable&) = delete;
    UdpSendBatchAwaitable(UdpSendBatchAwaitable&&) noexcept = default;
    UdpSendBatchAwaitable& operator=(UdpSendBatchAwaitable&&) noexcept = default;

    using Base::bind_timeout_timer;
    using Base::bind_inline_timeout_timer;
    using Base::cancel_bound_timeout_timer;
};
/**
 * @brief 异步UDP Socket类
 *
 * @details 封装底层 UDP socket 操作，提供 Task 友好的异步 IO 接口。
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
 * - UDP是无连接协议，不需要listen/accept/connect操作
 *
 * @see IOScheduler, HandleOption, Host
 */
class AsyncUdpSocket
{
public:
    /**
     * @brief 构造函数，创建Socket
     * @param type IP协议类型（IPV4/IPV6）
     * @note 兼容旧调用；创建失败时内部句柄保持 invalid。需要错误原因时请使用 create()。
     */
    explicit AsyncUdpSocket(galay::kernel::IPType type = galay::kernel::IPType::IPV4);

    /**
     * @brief 创建 UDP socket 并以返回值报告系统调用错误。
     * @param type IP 协议类型（IPV4/IPV6）
     * @return 成功返回可用 AsyncUdpSocket；socket() 失败时返回 IOError(kOpenFailed, errno)。
     * @note 不启动任何协程，也不阻塞。
     */
    static std::expected<AsyncUdpSocket, galay::kernel::IOError> create(
        galay::kernel::IPType type = galay::kernel::IPType::IPV4);

    /**
     * @brief 从已有句柄构造Socket
     * @param handle 已有的socket句柄
     * @note 用于包装已存在的socket
     */
    explicit AsyncUdpSocket(GHandle handle);

    /**
     * @brief 析构函数
     * @note 递减共享计数；计数减到 0 时关闭仍由对象持有的 socket，若已通过 close() 关闭则不重复处理。
     */
    ~AsyncUdpSocket();

    /// @brief 禁用拷贝构造
    AsyncUdpSocket(const AsyncUdpSocket&) = delete;
    /// @brief 禁用拷贝赋值
    /// @return 该操作已禁用，不可调用
    AsyncUdpSocket& operator=(const AsyncUdpSocket&) = delete;

    /**
     * @brief 移动构造函数
     * @param other 被移动的对象，移动后other变为无效状态
     */
    AsyncUdpSocket(AsyncUdpSocket&& other) noexcept;

    /**
     * @brief 移动赋值运算符
     * @param other 被移动的对象
     * @return 当前对象的引用
     */
    AsyncUdpSocket& operator=(AsyncUdpSocket&& other) noexcept;

    /**
     * @brief 获取底层socket句柄
     * @return GHandle 底层句柄，可用于底层操作；对象为 moved-from 状态时返回 invalid
     */
    GHandle handle() const {
        return m_controller ? m_controller->m_handle : GHandle::invalid();
    }

    /**
     * @brief 获取IO控制器指针
     * @return IOController* 内部IO控制器，用于高级操作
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
     * @brief 绑定本地地址；成功返回 void，失败返回 IOError
     * @param host 目标主机地址
     * @return 成功时返回空值，失败时返回 galay::kernel::IOError 错误
     */
    std::expected<void, galay::kernel::IOError> bind(const galay::kernel::Host& host);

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
    galay::kernel::HandleOption option() { return galay::kernel::HandleOption(handle()); }

    /**
     * @brief 异步接收数据报
     *
     * @param buffer 接收缓冲区指针
     * @param length 缓冲区大小
     * @param from 输出参数，接收发送方地址信息，可为nullptr
     * @return RecvFromAwaitable 可等待对象，co_await后返回接收到的字节数
     *
     * @note
     * - UDP是数据报协议，每次接收一个完整的数据报
     * - 返回值为0表示收到合法的空数据报，不表示连接关闭
     * - 如果数据报大于缓冲区，超出部分会被丢弃
     * - 缓冲区生命周期必须持续到co_await完成
     *
     * @code
     * char buffer[1024];
     * Host from;
     * auto result = co_await socket.recvfrom(buffer, sizeof(buffer), &from);
     * if (result) {
     *     size_t bytes = result.value();
     *     // 处理数据，from包含发送方地址
     * }
     * @endcode
     */
    galay::kernel::RecvFromAwaitable recvfrom(
        char* buffer,
        size_t length,
        galay::kernel::Host* from);

    /**
     * @brief 异步接收单条数据报到缓冲区视图
     * @param buffer 接收缓冲区视图；生命周期须持续到 co_await 完成
     * @param from 可选对端地址输出参数
     * @return RecvFromAwaitable 可等待对象
     */
    galay::kernel::RecvFromAwaitable recvfrom(
        std::span<char> buffer,
        galay::kernel::Host* from = nullptr) {
        return recvfrom(buffer.data(), buffer.size(), from);
    }

    /**
     * @brief 异步批量接收多条数据报（保持每条 UDP 报文边界与对端地址）
     * @param packets 接收描述符数组视图；成功时返回实际收到的数据报条数（空批返回 0，非空批 >= 1）
     * @return UdpRecvBatchAwaitable 可等待对象（支持 `.timeout(...)`）
     */
    UdpRecvBatchAwaitable recv_batch(std::span<UdpRecvPacket> packets);

    /**
     * @brief 异步发送数据报
     *
     * @param buffer 发送数据指针
     * @param length 数据长度
     * @param to 目标地址
     * @return SendToAwaitable 可等待对象，co_await后返回实际发送的字节数
     *
     * @note
     * - UDP是数据报协议，每次发送一个完整的数据报
     * - 缓冲区生命周期必须持续到co_await完成
     * - UDP不保证数据送达，也不保证顺序
     *
     * @code
     * const char* msg = "Hello";
     * Host target(IPType::IPV4, "127.0.0.1", 8080);
     * auto result = co_await socket.sendto(msg, strlen(msg), target);
     * if (result) {
     *     size_t sent = result.value();
     * }
     * @endcode
     */
    galay::kernel::SendToAwaitable sendto(
        const char* buffer,
        size_t length,
        const galay::kernel::Host& to);

    /**
     * @brief 异步发送单条只读字节视图数据报
     * @param data 待发送报文负载视图；生命周期须持续到 co_await 完成
     * @param to 目标地址
     * @return SendToAwaitable 可等待对象
     */
    galay::kernel::SendToAwaitable sendto(
        std::string_view data,
        const galay::kernel::Host& to) {
        return sendto(data.data(), data.size(), to);
    }

    /**
     * @brief 异步批量发送多条数据报（保持每条 UDP 报文边界，写缓冲满时自动续传直至整批完成）
     * @param packets 待发送报文描述符数组视图；成功时返回 `packets.size()`
     * @return UdpSendBatchAwaitable 可等待对象（支持 `.timeout(...)`）
     */
    UdpSendBatchAwaitable send_batch(std::span<const UdpSendPacket> packets);

    /**
     * @brief 异步关闭socket
     *
     * @return CloseAwaitable 可等待对象，co_await后返回关闭结果
     *
     * @note 关闭后socket变为无效状态，不可再使用
     *
     * @code
     * co_await socket.close();
     * @endcode
     */
    /**
     * @brief 异步关闭 socket，恢复后返回关闭结果
     * @return galay::kernel::CloseAwaitable 等待体，通过 co_await 执行并取得操作结果
     */
    galay::kernel::CloseAwaitable close();

    /*
     * @brief 获取IO控制器
     * @return IOController* IO控制器
     */
    galay::kernel::IOController* get_controller() { return m_controller.get(); }

    /**
     * @brief 克隆当前socket，共享底层句柄与IO控制器
     *
     * @return 与当前对象共享同一 IOController 的新 AsyncUdpSocket
     *
     * @note
     * - 返回的对象与当前对象共享持有计数（shared_ptr 引用计数加 1）
     * - clone 出的对象与原对象在同一 IO 调度器上使用（IOController 非线程安全）
     * - 任一持有者 close() 或析构仅释放自己的引用；最后一个持有者才真正关闭句柄
     */
    AsyncUdpSocket clone() const {
        return AsyncUdpSocket(m_controller);
    }

    /**
     * @brief 获取当前socket的共享持有计数
     * @return shared_ptr 引用计数；对象为 moved-from 状态时返回 0
     */
    int get_shared_count() const { return static_cast<int>(m_controller.use_count()); }

private:
    /**
     * @brief 按协议版本创建底层 UDP socket
     * @param type IP 地址类型
     * @return 成功时返回 GHandle，失败时返回 galay::kernel::IOError 错误
     */
    static std::expected<GHandle, galay::kernel::IOError> open_handle(galay::kernel::IPType type);

    /**
     * @brief 从共享控制器构造（仅 clone 使用）
     * @param controller 共享的 IO 控制器
     */
    explicit AsyncUdpSocket(std::shared_ptr<galay::kernel::IOController> controller) noexcept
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

} // namespace galay::async

#endif // GALAY_KERNEL_ASYNC_UDP_H
