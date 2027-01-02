/**
 * @file ssl_await.h
 * @brief SSL 异步状态机与操作驱动器
 * @author galay-ssl
 * @version 1.0.0
 *
 * @details 提供 SSL 异步操作的核心基础设施：
 * - SslMachineSignal/SslMachineAction: 状态机信号与动作
 * - SslOperationDriver: 驱动 SSL IO 操作的底层引擎
 * - SslStateMachineAwaitable: 通用 SSL 状态机协程可等待对象
 * - SslAwaitableBuilder: 线性 SSL 操作流水线构建器
 * - SslLinearMachine: 线性多步骤 SSL 状态机
 *
 * @note 本文件是 galay-ssl 异步架构的核心，通常不直接使用，
 * 而是通过 SslSocket 的高层接口或 SslAwaitableBuilder 间接使用。
 */

#ifndef GALAY_SSL_AWAIT_H
#define GALAY_SSL_AWAIT_H

#include "../common/error.h"
#include "../../galay-kernel/core/awaitable.h"
#include "../../galay-kernel/core/timeout.hpp"
#include <array>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <sys/uio.h>
#include <type_traits>
#include <utility>
#include <vector>

namespace galay::ssl
{

using namespace galay::kernel;

class SslSocket;

/**
 * @brief SSL 状态机信号
 * @details 表示状态机当前步骤需要执行的 SSL 操作类型
 */
enum class SslMachineSignal : uint8_t {
    kContinue,     ///< 继续当前操作
    kHandshake,    ///< 执行握手
    kRecv,         ///< 执行接收
    kSend,         ///< 执行发送
    kShutdown,     ///< 执行关闭
    kComplete,     ///< 操作完成
    kFail,         ///< 操作失败
};

/**
 * @brief SSL 状态机动作
 * @tparam ResultT 操作结果类型
 * @details 描述状态机一步的输出：信号类型、IO 缓冲区和可选结果/错误
 */
template <typename ResultT>
struct SslMachineAction {
    char* read_buffer = nullptr;                             ///< 接收缓冲区指针
    size_t read_length = 0;                                  ///< 接收缓冲区大小
    const char* write_buffer = nullptr;                      ///< 发送缓冲区指针
    size_t write_length = 0;                                 ///< 发送数据长度
    std::optional<ResultT> result;                           ///< 操作结果（kComplete 时有效）
    std::optional<SslError> error;                           ///< 操作错误（kFail 时有效）
    SslMachineSignal signal = SslMachineSignal::kContinue;  ///< 当前信号
    bool made_progress = false;                              ///< 是否在当前内联轮次中取得了有效解析/状态推进

    /**
     * @brief 创建继续信号的动作
     * @return kContinue 动作
     */
    static SslMachineAction continue_()
    {
        return {};
    }

    /**
     * @brief 创建已取得有效推进的继续信号动作
     * @return 带推进标记的 kContinue 动作
     */
    static SslMachineAction continue_progress()
    {
        SslMachineAction action;
        action.made_progress = true;
        return action;
    }

    /**
     * @brief 创建握手信号的动作
     * @return kHandshake 动作
     */
    static SslMachineAction handshake()
    {
        SslMachineAction action;
        action.signal = SslMachineSignal::kHandshake;
        return action;
    }

    /**
     * @brief 创建接收信号的动作
     * @param buffer 接收缓冲区
     * @param length 缓冲区大小
     * @return kRecv 动作
     */
    static SslMachineAction recv(char* buffer, size_t length)
    {
        SslMachineAction action;
        action.signal = SslMachineSignal::kRecv;
        action.read_buffer = buffer;
        action.read_length = length;
        return action;
    }

    /**
     * @brief 创建发送信号的动作
     * @param buffer 发送数据
     * @param length 数据长度
     * @return kSend 动作
     */
    static SslMachineAction send(const char* buffer, size_t length)
    {
        SslMachineAction action;
        action.signal = SslMachineSignal::kSend;
        action.write_buffer = buffer;
        action.write_length = length;
        return action;
    }

    /**
     * @brief 创建关闭信号的动作
     * @return kShutdown 动作
     */
    static SslMachineAction shutdown()
    {
        SslMachineAction action;
        action.signal = SslMachineSignal::kShutdown;
        return action;
    }

    /**
     * @brief 创建完成信号的动作
     * @param value 操作结果
     * @return kComplete 动作
     */
    static SslMachineAction complete(ResultT value)
    {
        SslMachineAction action;
        action.signal = SslMachineSignal::kComplete;
        action.result = std::move(value);
        return action;
    }

    /**
     * @brief 创建失败信号的动作
     * @param error 错误信息
     * @return kFail 动作
     */
    static SslMachineAction fail(SslError error)
    {
        SslMachineAction action;
        action.signal = SslMachineSignal::kFail;
        action.error = std::move(error);
        return action;
    }
};

/**
 * @brief 内部辅助类型
 */
namespace detail {

/**
 * @brief 提取 std::expected 的 value_type 和 error_type
 * @tparam ResultT expected 类型
 */
template <typename ResultT>
struct expected_traits;

template <typename T, typename E>
struct expected_traits<std::expected<T, E>> {
    using value_type = T;   ///< 值类型
    using error_type = E;   ///< 错误类型
};

} // namespace detail

/**
 * @brief SSL awaitable 结果类型概念
 * @tparam ResultT 状态机结果类型
 * @details 结果必须是 std::expected<T, E>，且 E 可由 SslError 构造。
 */
template <typename ResultT>
concept SslAwaitableResult =
    requires {
        typename detail::expected_traits<std::remove_cvref_t<ResultT>>::error_type;
    } && std::is_constructible_v<
             typename detail::expected_traits<std::remove_cvref_t<ResultT>>::error_type,
             SslError>;

/**
 * @brief SSL 可等待状态机概念
 * @tparam MachineT 状态机类型
 * @details 约束状态机必须提供 advance、on_handshake、on_recv、on_send、on_shutdown 接口，
 *          且 result_type 必须是错误类型可由 SslError 构造的 std::expected。
 */
template <typename MachineT>
concept SslAwaitableStateMachine =
    requires(MachineT& machine,
             std::expected<void, SslError> handshake_result,
             std::expected<size_t, SslError> recv_result,
             std::expected<size_t, SslError> send_result,
             std::expected<void, SslError> shutdown_result) {
        typename MachineT::result_type;
        { machine.advance() } -> std::same_as<SslMachineAction<typename MachineT::result_type>>;
        { machine.on_handshake(std::move(handshake_result)) } -> std::same_as<void>;
        { machine.on_recv(std::move(recv_result)) } -> std::same_as<void>;
        { machine.on_send(std::move(send_result)) } -> std::same_as<void>;
        { machine.on_shutdown(std::move(shutdown_result)) } -> std::same_as<void>;
    } && SslAwaitableResult<typename MachineT::result_type>;

/**
 * @brief SSL 握手上下文
 * @details 保存握手操作的结果
 */
struct SslHandshakeContext {
    std::expected<void, SslError> m_result{};  ///< 握手结果
};

/**
 * @brief SSL 接收上下文
 * @details 保存接收操作的缓冲区和已解密写入的字节数
 */
struct SslRecvContext {
    /**
     * @brief 构造接收上下文
     * @param buffer 接收缓冲区指针
     * @param length 缓冲区大小
     */
    SslRecvContext(char* buffer = nullptr, size_t length = 0)
        : m_buffer(buffer)
        , m_length(length) {}

    char* m_buffer = nullptr;                      ///< 接收缓冲区指针
    size_t m_length = 0;                           ///< 缓冲区大小
    std::expected<size_t, SslError> m_result{};    ///< 接收结果（实际写入 m_buffer 的明文字节数，0 表示对端关闭）
};

/**
 * @brief SSL 发送上下文
 * @details 保存发送操作的缓冲区和结果
 */
struct SslSendContext {
    /**
     * @brief 构造发送上下文
     * @param buffer 发送数据指针
     * @param length 数据长度
     */
    SslSendContext(const char* buffer = nullptr, size_t length = 0)
        : m_buffer(buffer)
        , m_length(length) {}

    const char* m_buffer = nullptr;                ///< 发送数据指针
    size_t m_length = 0;                           ///< 数据长度
    std::expected<size_t, SslError> m_result{};    ///< 发送结果（已发送字节数）
};

/**
 * @brief SSL 关闭上下文
 * @details 保存关闭操作的结果
 */
struct SslShutdownContext {
    std::expected<void, SslError> m_result{};      ///< 关闭结果
};

/**
 * @brief SSL 构建器结果容器
 * @tparam ResultT 结果类型
 * @details 管理线性流水线中某一步的结果，支持设置、获取和重置
 */
template <typename ResultT>
class SslBuilderOutcome
{
public:
    /**
     * @brief 设置完成值
     * @tparam ValueT 可转换到 ResultT 的值类型
     * @param value 结果值
     * @return 无返回值
     */
    template <typename ValueT>
    void complete(ValueT&& value)
    {
        m_result = std::forward<ValueT>(value);
        m_result_set = true;
    }

    /**
     * @brief 清除状态
     * @return 无返回值
     */
    void clear()
    {
        m_result.reset();
        m_result_set = false;
    }

    /**
     * @brief 检查是否有结果值
     * @return 是否已设置结果
     */
    bool has_result_value() const
    {
        return m_result_set && m_result.has_value();
    }

    /**
     * @brief 取出结果值
     * @return 结果值，取出后内部状态重置
     */
    std::optional<ResultT> take_result_value()
    {
        m_result_set = false;
        auto result = std::move(m_result);
        m_result.reset();
        return result;
    }

    /**
     * @brief 重置（等同于 clear）
     * @return 无返回值
     */
    void reset()
    {
        clear();
    }

private:
    std::optional<ResultT> m_result;  ///< 结果值
    bool m_result_set = false;        ///< 结果是否已设置
};

/**
 * @brief SSL 构建器操作辅助类
 * @tparam ResultT 结果类型
 * @tparam InlineN 内联步骤容量
 * @details 提供线性流水线步骤中的操作接口，如队列管理和结果设置
 */
template <typename ResultT, size_t InlineN = 4>
class SslBuilderOps
{
public:
    /**
     * @brief 构造操作辅助对象
     * @param owner 所属的结果容器
     */
    explicit SslBuilderOps(SslBuilderOutcome<ResultT>& owner)
        : m_owner(owner) {}

    /**
     * @brief 清除所属结果容器
     * @return 无返回值
     */
    void clear()
    {
        m_owner.clear();
    }

    /**
     * @brief 设置完成值
     * @tparam ValueT 值类型
     * @param value 结果值
     * @return 无返回值
     */
    template <typename ValueT>
    void complete(ValueT&& value)
    {
        m_owner.complete(std::forward<ValueT>(value));
    }

private:
    SslBuilderOutcome<ResultT>& m_owner;  ///< 所属结果容器
};

/**
 * @brief SSL IO 操作驱动器
 * @details 驱动单个 SSL 操作（握手/接收/发送/关闭）的底层引擎，
 * 管理 SSL 引擎与网络 IO 之间的数据流转。
 */
class SslOperationDriver
{
public:
    /**
     * @brief 等待类型
     */
    enum class WaitKind : uint8_t {
        kNone,   ///< 无需等待
        kRead,   ///< 等待读取
        kWrite,  ///< 等待写入
    };

    /**
     * @brief 等待动作
     */
    struct WaitAction {
        IOContextBase* context = nullptr;  ///< IO 上下文
        WaitKind kind = WaitKind::kNone;  ///< 等待类型
    };

    /**
     * @brief 构造操作驱动器
     * @param socket SSL Socket 指针
     */
    explicit SslOperationDriver(SslSocket* socket);
    ~SslOperationDriver() noexcept;

    /// @brief 禁用拷贝，驱动器持有单次 TLS/IO 进度状态
private:
    SslOperationDriver(const SslOperationDriver&) = delete;
    SslOperationDriver& operator=(const SslOperationDriver&) = delete;
public:

    /// @brief 支持显式移动，用于转移尚未暴露等待上下文的驱动状态
    SslOperationDriver(SslOperationDriver&& other) noexcept;
    SslOperationDriver& operator=(SslOperationDriver&& other) noexcept;

    /**
     * @brief 启动握手操作
     * @return 无返回值
     */
    void start_handshake();

    /**
     * @brief 启动接收操作
     * @param buffer 接收缓冲区
     * @param length 缓冲区大小
     * @return 无返回值
     */
    void start_recv(char* buffer, size_t length);

    /**
     * @brief 启动发送操作
     * @param buffer 发送数据
     * @param length 数据长度
     * @return 无返回值
     */
    void start_send(const char* buffer, size_t length);

    /**
     * @brief 启动关闭操作
     * @return 无返回值
     */
    void start_shutdown();

    /**
     * @brief 轮询驱动器状态
     * @return 等待动作，指示下一步需要等待的 IO 类型
     */
    WaitAction poll();

    /**
     * @brief 处理读取完成事件
     * @param result 读取结果
     * @return 无返回值
     */
    void on_read(std::expected<size_t, IOError> result);

    /**
     * @brief 处理写入完成事件
     * @param result 写入结果
     * @return 无返回值
     */
    void on_write(std::expected<size_t, IOError> result);

    /**
     * @brief 检查操作是否已完成
     * @return 是否完成
     */
    bool completed() const;

    /**
     * @brief 取出握手结果
     * @return 握手结果
     */
    std::expected<void, SslError> take_handshake_result();

    /**
     * @brief 取出接收结果
     * @return 接收结果（写入调用方缓冲区的明文字节数，0 表示对端关闭）
     */
    std::expected<size_t, SslError> take_recv_result();

    /**
     * @brief 取出发送结果
     * @return 发送结果（已发送字节数）
     */
    std::expected<size_t, SslError> take_send_result();

    /**
     * @brief 取出关闭结果
     * @return 关闭结果
     */
    std::expected<void, SslError> take_shutdown_result();

    /**
     * @brief 标记写方向超时取消，防止后续续写重复发送已入核密文破坏 TLS 流
     */
    void mark_send_timed_out() noexcept;

    /**
     * @brief 获取接收 IO 上下文
     * @return 接收上下文引用
     */
    RecvIOContext& recv_context() { return m_recv_context; }

    /**
     * @brief 获取发送 IO 上下文
     * @return 发送上下文引用
     */
    SendIOContext& send_context() { return m_send_context; }

private:
    /**
     * @brief 操作类型
     */
    enum class OperationKind : uint8_t {
        kNone,       ///< 无操作
        kHandshake,  ///< 握手
        kRecv,       ///< 接收
        kSend,       ///< 发送
        kShutdown,   ///< 关闭
    };

    /**
     * @brief 接收轮询动作
     */
    enum class RecvPollAction : uint8_t {
        kNeedRecv,   ///< 需要接收
        kNeedSend,   ///< 需要发送
        kCompleted,  ///< 已完成
    };

    /**
     * @brief 重置所有 IO 上下文
     * @return 无返回值
     */
    void reset_contexts();
    /**
     * @brief 重置握手状态
     * @return 无返回值
     */
    void reset_handshake_state();
    /**
     * @brief 重置接收状态
     * @return 无返回值
     */
    void reset_recv_state();
    /**
     * @brief 重置发送状态
     * @return 无返回值
     */
    void reset_send_state();
    /**
     * @brief 重置关闭状态
     * @return 无返回值
     */
    void reset_shutdown_state();
    /**
     * @brief 清除当前操作
     * @return 无返回值
     */
    void clear_operation();

    /**
     * @brief 轮询握手进度
     * @return WaitAction 操作结果
     */
    WaitAction poll_handshake();
    /**
     * @brief 轮询接收进度
     * @return WaitAction 操作结果
     */
    WaitAction poll_recv();
    /**
     * @brief 轮询发送进度
     * @return WaitAction 操作结果
     */
    WaitAction poll_send();
    /**
     * @brief 轮询关闭进度
     * @return WaitAction 操作结果
     */
    WaitAction poll_shutdown();

    /**
     * @brief 处理握手读取完成
     * @param result 结果对象
     * @return 无返回值
     */
    void on_handshake_read(std::expected<size_t, IOError> result);
    /**
     * @brief 处理握手写入完成
     * @param result 结果对象
     * @return 无返回值
     */
    void on_handshake_write(std::expected<size_t, IOError> result);
    /**
     * @brief 处理接收读取完成
     * @param result 结果对象
     * @return 无返回值
     */
    void on_recv_read(std::expected<size_t, IOError> result);
    /**
     * @brief 处理接收写入完成
     * @param result 结果对象
     * @return 无返回值
     */
    void on_recv_write(std::expected<size_t, IOError> result);
    /**
     * @brief 处理发送读取完成
     * @param result 结果对象
     * @return 无返回值
     */
    void on_send_read(std::expected<size_t, IOError> result);
    /**
     * @brief 处理发送写入完成
     * @param result 结果对象
     * @return 无返回值
     */
    void on_send_write(std::expected<size_t, IOError> result);
    /**
     * @brief 处理关闭读取完成
     * @param result 结果对象
     * @return 无返回值
     */
    void on_shutdown_read(std::expected<size_t, IOError> result);
    /**
     * @brief 处理关闭写入完成
     * @param result 结果对象
     * @return 无返回值
     */
    void on_shutdown_write(std::expected<size_t, IOError> result);

    /**
     * @brief 准备读取缓冲区
     * @return 操作成功时返回 true，否则返回 false
     */
    bool prepare_read_buffer();
    /**
     * @brief 从 wbio 待发送密文中零拷贝准备写入缓冲区
     * @param pending 待处理字节数
     * @return 操作成功时返回 true，否则返回 false
     */
    bool prepare_write_from_pending(size_t pending);
    /**
     * @brief 回收或托管读取临时缓冲
     * @param completed_cleanly 底层读 IO 是否已完成
     */
    void release_read_buffer(bool completed_cleanly) noexcept;
    /**
     * @brief 准备接收发送块
     * @param pending 待处理字节数
     * @return 操作成功时返回 true，否则返回 false
     */
    bool prepare_recv_send_chunk(size_t pending);
    /**
     * @brief 填充发送块
     * @param pending 待发送的加密输出字节数；为 0 时查询 SSL 引擎
     * @return 有加密块待写入时返回 true；否则返回 false，并通过 read_pending 或 result_set 区分等待读取、发送完成或失败
     */
    bool fill_send_chunk(size_t pending = 0);
    /**
     * @brief 排空接收明文
     * @return RecvPollAction 操作结果
     */
    RecvPollAction drain_recv_plaintext();

    /**
     * @brief 设置握手失败
     * @param error 错误信息
     * @return 无返回值
     */
    void set_handshake_failure(SslError error);
    /**
     * @brief 设置接收失败
     * @param error 错误信息
     * @return 无返回值
     */
    void set_recv_failure(SslError error);
    /**
     * @brief 设置发送失败
     * @param error 错误信息
     * @return 无返回值
     */
    void set_send_failure(SslError error);
    /**
     * @brief 保存关闭结果
     * @param result 成功或错误
     */
    void set_shutdown_result(std::expected<void, SslError> result = {});
    /**
     * @brief 清除临时缓冲区
     * @return 无返回值
     */
    void clear_transient_buffers();

    SslSocket* m_socket = nullptr;                     ///< SSL Socket 指针
    RecvIOContext m_recv_context;                       ///< 接收 IO 上下文
    SendIOContext m_send_context;                       ///< 发送 IO 上下文

    /**
     * @brief 握手状态
     */
    struct HandshakeState {
        std::expected<void, SslError> result{};          ///< 握手结果
        bool result_set = false;                         ///< 结果是否已设置
        bool flush_success = false;                      ///< 是否已成功刷新
        bool wait_read_after_write = false;              ///< 写入后是否等待读取
        bool read_pending = false;                       ///< 是否有待处理的读取
    } m_handshake;

    /**
     * @brief 接收状态
     */
    struct RecvState {
        char* plain_buffer = nullptr;                    ///< 明文缓冲区
        size_t plain_length = 0;                         ///< 明文长度
        std::expected<size_t, SslError> result{};        ///< 接收结果（明文字节数）
        bool result_set = false;                         ///< 结果是否已设置
        bool flush_success = false;                      ///< 待刷回后握手控制帧后再标记完成
    } m_recv;

    /**
     * @brief 发送状态
     */
    struct SendState {
        const char* plain_buffer = nullptr;              ///< 明文缓冲区
        size_t plain_length = 0;                         ///< 明文总长度
        size_t plain_offset = 0;                         ///< 当前发送偏移
        std::expected<size_t, SslError> result{};        ///< 发送结果
        bool read_pending = false;                       ///< 是否有待处理的读取
        bool result_set = false;                         ///< 结果是否已设置
    } m_send;

    /**
     * @brief 关闭状态
     */
    struct ShutdownState {
        std::expected<void, SslError> result{};          ///< 关闭结果
        bool result_set = false;                         ///< 结果是否已设置
        bool flush_success = false;                      ///< 是否已成功刷新对端关闭响应
    } m_shutdown;
    OperationKind m_operation = OperationKind::kNone;    ///< 当前操作类型
};

/**
 * @brief SSL 状态机协程可等待对象
 * @tparam MachineT 满足 SslAwaitableStateMachine 概念的状态机类型
 * @details 将 SSL 状态机与协程调度器集成，通过 co_await 驱动多步 SSL 操作。
 * 继承 SequenceAwaitableBase 以支持 IO 序列调度，继承 TimeoutMethods 以支持超时。
 */
template <SslAwaitableStateMachine MachineT>
class SslStateMachineAwaitable
    : public SequenceAwaitableBase
    , public TimeoutMethods<SslStateMachineAwaitable<MachineT>> {
public:
    using result_type = typename MachineT::result_type;  ///< 操作结果类型
    using ErrorT = typename detail::expected_traits<std::remove_cvref_t<result_type>>::error_type;
    static_assert(
        std::is_constructible_v<ErrorT, SslError>,
        "SslStateMachineAwaitable error_type must be constructible from SslError");

    /**
     * @brief 构造状态机可等待对象
     * @param controller IO 控制器
     * @param socket SSL Socket 指针
     * @param machine 状态机实例
     */
    SslStateMachineAwaitable(IOController* controller, SslSocket* socket, MachineT machine)
        : SequenceAwaitableBase(controller)
        , m_machine(std::move(machine))
        , m_driver(socket) {}

    /// @brief 禁用拷贝，awaitable 独占协程、IO 与状态机进度
private:
    SslStateMachineAwaitable(const SslStateMachineAwaitable&) = delete;
    SslStateMachineAwaitable& operator=(const SslStateMachineAwaitable&) = delete;
public:

    /// @brief 支持挂起前移动，便于 `.timeout(...)` 包装器接管完整 awaitable 状态
    SslStateMachineAwaitable(SslStateMachineAwaitable&&) noexcept = default;
    SslStateMachineAwaitable& operator=(SslStateMachineAwaitable&&) noexcept = default;

    /**
     * @brief 检查操作是否已完成（无需挂起）
     * @return 如果已有结果或错误则返回 true
     */
    bool await_ready()
    {
        return m_result_set || SequenceAwaitableBase::m_error.has_value();
    }

    /**
     * @brief 挂起协程并注册到调度器
     * @tparam Promise 协程 promise 类型
     * @param handle 协程句柄
     * @return 是否需要挂起
     */
    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle)
    {
        if (!m_context_bound) {
            galay::kernel::detail::bind_await_context_if_supported(
                m_machine,
                galay::kernel::detail::make_await_context(handle));
            m_context_bound = true;
        }
        return SequenceAwaitableBase::await_suspend(handle);
    }

    /**
     * @brief 恢复协程时返回操作结果
     * @return 操作结果，失败时返回包含错误的 expected
     */
    auto await_resume() -> result_type
    {
        on_completed();
        if (m_result_set) {
            return std::move(*m_result);
        }
        if (SequenceAwaitableBase::m_error.has_value()) {
            // Sequence registration can fail immediately before the SSL machine
            // produces a driver-level SslError. Bridge that base error instead of aborting.
            return make_unexpected(bridge_sequence_error(*SequenceAwaitableBase::m_error));
        }
        return make_unexpected(SslError(SslErrorCode::kUnknown));
    }

    /**
     * @brief 获取当前活跃的 IO 任务
     * @return IO 任务指针，无活跃任务时返回 nullptr
     */
    IOTask* front() override
    {
        return m_has_active_task ? &m_active_task : nullptr;
    }

    /**
     * @brief 获取当前活跃的 IO 任务（const 版本）
     * @return IOTask* 指针
     */
    const IOTask* front() const override
    {
        return m_has_active_task ? &m_active_task : nullptr;
    }

    /**
     * @brief 移除队首任务
     * @return 无返回值
     */
    void pop_front() override
    {
        clear_active_task();
    }

    /**
     * @brief 检查任务队列是否为空
     * @return 无活跃任务时返回 true
     */
    bool empty() const override
    {
        return !m_has_active_task;
    }

    /**
     * @brief 标记操作超时
     * @return 无返回值
     * @details 清除活跃任务，向状态机注入超时错误，继续驱动状态机
     */
    void mark_timeout()
    {
        // 若超时发生在密文 SEND 在途阶段，或 SSL_write 因重协商停在 WANT_READ 阶段，
        // 必须立即将 TLS 写流标记为损坏，避免后续写重复发送密文或触发 SSL_R_BAD_WRITE_RETRY。
        if ((m_has_active_task && m_active_task.type == SEND) ||
            m_running_signal == SslMachineSignal::kSend) {
            m_driver.mark_send_timed_out();
        }
        clear_active_task();
        const auto timeout = std::unexpected(SslError(SslErrorCode::kTimeout));
        try {
            switch (m_running_signal) {
            case SslMachineSignal::kHandshake:
                m_machine.on_handshake(std::expected<void, SslError>(timeout));
                break;
            case SslMachineSignal::kRecv:
                m_machine.on_recv(std::expected<size_t, SslError>(timeout));
                break;
            case SslMachineSignal::kSend:
                m_machine.on_send(std::expected<size_t, SslError>(timeout));
                break;
            case SslMachineSignal::kShutdown:
                m_machine.on_shutdown(std::expected<void, SslError>(timeout));
                break;
            case SslMachineSignal::kContinue:
            case SslMachineSignal::kComplete:
            case SslMachineSignal::kFail:
                break;
            }
            m_running_signal = SslMachineSignal::kContinue;
            (void)pump();
        } catch (...) {
            if ((m_has_active_task && m_active_task.type == SEND) ||
                m_running_signal == SslMachineSignal::kSend) {
                m_driver.mark_send_timed_out();
            }
            clear_active_task();
            m_running_signal = SslMachineSignal::kContinue;
            set_failure(SslError(SslErrorCode::kTimeout));
            return;
        }
        if (!m_result_set) {
            if ((m_has_active_task && m_active_task.type == SEND) ||
                m_running_signal == SslMachineSignal::kSend) {
                m_driver.mark_send_timed_out();
            }
            clear_active_task();
            m_running_signal = SslMachineSignal::kContinue;
            set_failure(SslError(SslErrorCode::kTimeout));
        }
    }

#ifdef USE_IOURING
    SequenceProgress prepare_for_submit() override
    {
        return pump();
    }

    SequenceProgress on_active_event(struct io_uring_cqe* cqe, GHandle handle) override
    {
        if (!m_has_active_task) {
            return pump();
        }
        if (m_active_kind == ActiveKind::kRead) {
            if (!m_driver.recv_context().handle_complete(cqe, handle)) {
                return SequenceProgress::kNeedWait;
            }
            auto io_result = std::move(m_driver.recv_context().m_result);
            clear_active_task();
            m_driver.on_read(std::move(io_result));
            return pump();
        }
        if (m_active_kind == ActiveKind::kWrite) {
            if (!m_driver.send_context().handle_complete(cqe, handle)) {
                return SequenceProgress::kNeedWait;
            }
            auto io_result = std::move(m_driver.send_context().m_result);
            clear_active_task();
            m_driver.on_write(std::move(io_result));
            return pump();
        }
        set_failure(SslError(SslErrorCode::kUnknown));
        return SequenceProgress::kCompleted;
    }
#else
    SequenceProgress prepare_for_submit(GHandle handle) override
    {
        size_t total_continue_steps = 0;
        for (size_t zero_progress_steps = 0; zero_progress_steps < kInlineTransitionCap;) {
            if (++total_continue_steps > kMaxContinueSteps) {
                break;
            }
            const SequenceProgress progress = pump();
            if (progress == SequenceProgress::kCompleted) {
                return progress;
            }
            if (!m_has_active_task) {
                return SequenceProgress::kCompleted;
            }
            if (m_active_kind == ActiveKind::kRead) {
                if (!m_driver.recv_context().handle_complete(handle)) {
                    return SequenceProgress::kNeedWait;
                }
                auto io_result = std::move(m_driver.recv_context().m_result);
                const bool advanced = io_result.has_value() && io_result.value() > 0;
                clear_active_task();
                m_driver.on_read(std::move(io_result));
                zero_progress_steps = advanced ? 0 : (zero_progress_steps + 1);
                continue;
            }
            if (m_active_kind == ActiveKind::kWrite) {
                if (!m_driver.send_context().handle_complete(handle)) {
                    return SequenceProgress::kNeedWait;
                }
                auto io_result = std::move(m_driver.send_context().m_result);
                const bool advanced = io_result.has_value() && io_result.value() > 0;
                clear_active_task();
                m_driver.on_write(std::move(io_result));
                zero_progress_steps = advanced ? 0 : (zero_progress_steps + 1);
                continue;
            }
            set_failure(SslError(SslErrorCode::kUnknown));
            return SequenceProgress::kCompleted;
        }
        set_failure(SslError(SslErrorCode::kUnknown));
        clear_active_task();
        return SequenceProgress::kCompleted;
    }

    SequenceProgress on_active_event(GHandle handle) override
    {
        if (!m_has_active_task) {
            return prepare_for_submit(handle);
        }
        if (m_active_kind == ActiveKind::kRead) {
            if (!m_driver.recv_context().handle_complete(handle)) {
                return SequenceProgress::kNeedWait;
            }
            auto io_result = std::move(m_driver.recv_context().m_result);
            clear_active_task();
            m_driver.on_read(std::move(io_result));
            return prepare_for_submit(handle);
        }
        if (m_active_kind == ActiveKind::kWrite) {
            if (!m_driver.send_context().handle_complete(handle)) {
                return SequenceProgress::kNeedWait;
            }
            auto io_result = std::move(m_driver.send_context().m_result);
            clear_active_task();
            m_driver.on_write(std::move(io_result));
            return prepare_for_submit(handle);
        }
        set_failure(SslError(SslErrorCode::kUnknown));
        return SequenceProgress::kCompleted;
    }
#endif

private:
    enum class ActiveKind : uint8_t {
        kNone,
        kRead,
        kWrite,
    };

    static constexpr size_t kInlineTransitionCap = 64;
    static constexpr size_t kMaxContinueSteps = 1u << 20;

    static SslError bridge_sequence_error(const IOError& error)
    {
        if (IOError::contains(error.code(), kTimeout)) {
            return SslError(SslErrorCode::kTimeout);
        }
        if (IOError::contains(error.code(), kDisconnectError)) {
            return SslError(SslErrorCode::kPeerClosed);
        }
        if (IOError::contains(error.code(), kReadFailed)) {
            return SslError(SslErrorCode::kReadFailed);
        }
        if (IOError::contains(error.code(), kWriteFailed)) {
            return SslError(SslErrorCode::kWriteFailed);
        }
        return SslError(SslErrorCode::kUnknown);
    }

    auto make_unexpected(const SslError& error) -> result_type
    {
        return std::unexpected(ErrorT(error));
    }

    void set_failure(SslError error)
    {
        m_result = make_unexpected(error);
        m_result_set = true;
    }

    void activate_read()
    {
        m_active_task = IOTask{nullptr, &m_driver.recv_context(), RECV};
        m_has_active_task = true;
        m_active_kind = ActiveKind::kRead;
    }

    void activate_write()
    {
        m_active_task = IOTask{nullptr, &m_driver.send_context(), SEND};
        m_has_active_task = true;
        m_active_kind = ActiveKind::kWrite;
    }

    void clear_active_task()
    {
        m_active_task = IOTask{};
        m_has_active_task = false;
        m_active_kind = ActiveKind::kNone;
    }

    bool deliver_driver_result()
    {
        bool advanced_bytes = false;
        switch (m_running_signal) {
        case SslMachineSignal::kHandshake:
            m_machine.on_handshake(m_driver.take_handshake_result());
            break;
        case SslMachineSignal::kRecv: {
            auto res = m_driver.take_recv_result();
            advanced_bytes = res.has_value() && *res > 0;
            m_machine.on_recv(std::move(res));
            break;
        }
        case SslMachineSignal::kSend: {
            auto res = m_driver.take_send_result();
            advanced_bytes = res.has_value() && *res > 0;
            m_machine.on_send(std::move(res));
            break;
        }
        case SslMachineSignal::kShutdown:
            m_machine.on_shutdown(m_driver.take_shutdown_result());
            break;
        default:
            set_failure(SslError(SslErrorCode::kUnknown));
            break;
        }
        m_running_signal = SslMachineSignal::kContinue;
        return advanced_bytes;
    }

    SequenceProgress start_action(SslMachineAction<result_type> action)
    {
        switch (action.signal) {
        case SslMachineSignal::kContinue:
            return SequenceProgress::kNeedWait;
        case SslMachineSignal::kHandshake:
            m_running_signal = SslMachineSignal::kHandshake;
            m_driver.start_handshake();
            return SequenceProgress::kNeedWait;
        case SslMachineSignal::kRecv:
            if (action.read_buffer == nullptr && action.read_length != 0) {
                set_failure(SslError(SslErrorCode::kReadFailed));
                return SequenceProgress::kCompleted;
            }
            m_running_signal = SslMachineSignal::kRecv;
            m_driver.start_recv(action.read_buffer, action.read_length);
            return SequenceProgress::kNeedWait;
        case SslMachineSignal::kSend:
            if (action.write_buffer == nullptr && action.write_length != 0) {
                set_failure(SslError(SslErrorCode::kWriteFailed));
                return SequenceProgress::kCompleted;
            }
            m_running_signal = SslMachineSignal::kSend;
            m_driver.start_send(action.write_buffer, action.write_length);
            return SequenceProgress::kNeedWait;
        case SslMachineSignal::kShutdown:
            m_running_signal = SslMachineSignal::kShutdown;
            m_driver.start_shutdown();
            return SequenceProgress::kNeedWait;
        case SslMachineSignal::kComplete:
            if (!action.result.has_value()) {
                set_failure(SslError(SslErrorCode::kUnknown));
                return SequenceProgress::kCompleted;
            }
            m_result = std::move(*action.result);
            m_result_set = true;
            return SequenceProgress::kCompleted;
        case SslMachineSignal::kFail:
            set_failure(action.error.value_or(SslError(SslErrorCode::kUnknown)));
            return SequenceProgress::kCompleted;
        }
        set_failure(SslError(SslErrorCode::kUnknown));
        return SequenceProgress::kCompleted;
    }

    SequenceProgress pump()
    {
        try {
            return pump_impl();
        } catch (...) {
            if ((m_has_active_task && m_active_task.type == SEND) ||
                m_running_signal == SslMachineSignal::kSend) {
                m_driver.mark_send_timed_out();
            }
            clear_active_task();
            m_running_signal = SslMachineSignal::kContinue;
            set_failure(SslError(SslErrorCode::kUnknown));
            return SequenceProgress::kCompleted;
        }
    }

    SequenceProgress pump_impl()
    {
        size_t total_continue_steps = 0;
        for (size_t zero_progress_steps = 0; zero_progress_steps < kInlineTransitionCap;) {
            if (++total_continue_steps > kMaxContinueSteps) {
                break;
            }
            if (m_result_set) {
                return SequenceProgress::kCompleted;
            }
            if (m_has_active_task) {
                return SequenceProgress::kNeedWait;
            }

            if (m_running_signal != SslMachineSignal::kContinue) {
                const auto wait = m_driver.poll();
                if (m_driver.completed()) {
                    const bool advanced = deliver_driver_result();
                    zero_progress_steps = advanced ? 0 : (zero_progress_steps + 1);
                    continue;
                }
                if (wait.kind == SslOperationDriver::WaitKind::kRead) {
                    activate_read();
                    return SequenceProgress::kNeedWait;
                }
                if (wait.kind == SslOperationDriver::WaitKind::kWrite) {
                    activate_write();
                    return SequenceProgress::kNeedWait;
                }
                set_failure(SslError(SslErrorCode::kUnknown));
                return SequenceProgress::kCompleted;
            }

            auto action = m_machine.advance();
            const bool action_progressed = action.made_progress;
            const SequenceProgress progress = start_action(std::move(action));
            if (progress == SequenceProgress::kCompleted) {
                return progress;
            }
            zero_progress_steps = action_progressed ? 0 : (zero_progress_steps + 1);
        }

        set_failure(SslError(SslErrorCode::kUnknown));
        clear_active_task();
        return SequenceProgress::kCompleted;
    }

    MachineT m_machine;
    SslOperationDriver m_driver;
    IOTask m_active_task{};
    std::optional<result_type> m_result;
    ActiveKind m_active_kind = ActiveKind::kNone;
    SslMachineSignal m_running_signal = SslMachineSignal::kContinue;
    bool m_has_active_task = false;
    bool m_context_bound = false;
    bool m_result_set = false;
};

/**
 * @brief SSL 状态机构建器
 * @tparam MachineT 状态机类型
 * @details 从状态机实例构建 SslStateMachineAwaitable 对象
 */
template <SslAwaitableStateMachine MachineT>
class SslStateMachineBuilder
{
public:
    /**
     * @brief 构造状态机构建器
     * @param controller IO 控制器
     * @param socket SSL Socket 指针
     * @param machine 状态机实例
     */
    SslStateMachineBuilder(IOController* controller, SslSocket* socket, MachineT machine)
        : m_controller(controller)
        , m_socket(socket)
        , m_machine(std::move(machine)) {}

    /**
     * @brief 构建可等待对象（左值引用）
     * @return 状态机可等待对象
     */
    auto build() & -> SslStateMachineAwaitable<MachineT>
    {
        return SslStateMachineAwaitable<MachineT>(m_controller, m_socket, std::move(m_machine));
    }

    /**
     * @brief 构建可等待对象（右值引用）
     * @return 状态机可等待对象
     */
    auto build() && -> SslStateMachineAwaitable<MachineT>
    {
        return SslStateMachineAwaitable<MachineT>(m_controller, m_socket, std::move(m_machine));
    }

private:
    IOController* m_controller;  ///< IO 控制器
    SslSocket* m_socket;         ///< SSL Socket 指针
    MachineT m_machine;          ///< 状态机实例
};

/**
 * @brief 单步握手状态机
 * @details 执行一次 SSL 握手操作，完成后返回结果
 */
namespace detail {

struct SslSingleHandshakeMachine {
    using result_type = std::expected<void, SslError>;  ///< 结果类型

    SslSingleHandshakeMachine() = default;
private:
    SslSingleHandshakeMachine(const SslSingleHandshakeMachine&) = delete;
    SslSingleHandshakeMachine& operator=(const SslSingleHandshakeMachine&) = delete;
public:
    SslSingleHandshakeMachine(SslSingleHandshakeMachine&&) noexcept = default;
    SslSingleHandshakeMachine& operator=(SslSingleHandshakeMachine&&) noexcept = default;

    /**
     * @brief 推进状态机
     * @return 下一步动作
     */
    SslMachineAction<result_type> advance()
    {
        if (m_result.has_value()) {
            return SslMachineAction<result_type>::complete(std::move(*m_result));
        }
        return SslMachineAction<result_type>::handshake();
    }

    /**
     * @brief 处理握手结果
     * @param result 结果对象
     * @return 无返回值
     */
    void on_handshake(std::expected<void, SslError> result) { m_result = std::move(result); }
    /**
     * @brief 未使用
     * @return 无返回值
     */
    void on_recv(std::expected<size_t, SslError>) {}
    /**
     * @brief 未使用
     * @return 无返回值
     */
    void on_send(std::expected<size_t, SslError>) {}
    /**
     * @brief 未使用
     * @return 无返回值
     */
    void on_shutdown(std::expected<void, SslError>) {}

    std::optional<result_type> m_result;  ///< 握手结果
};

/**
 * @brief 单步接收状态机
 * @details 执行一次 SSL 接收操作，完成后返回接收到的数据
 */
struct SslSingleRecvMachine {
    using result_type = std::expected<size_t, SslError>;  ///< 结果类型

    /**
     * @brief 构造接收状态机
     * @param buffer 接收缓冲区
     * @param length 缓冲区大小
     */
    SslSingleRecvMachine(char* buffer, size_t length)
        : m_buffer(buffer)
        , m_length(length) {}

private:
    SslSingleRecvMachine(const SslSingleRecvMachine&) = delete;
    SslSingleRecvMachine& operator=(const SslSingleRecvMachine&) = delete;
public:
    SslSingleRecvMachine(SslSingleRecvMachine&&) noexcept = default;
    SslSingleRecvMachine& operator=(SslSingleRecvMachine&&) noexcept = default;

    /**
     * @brief 推进状态机
     * @return 下一步动作
     */
    SslMachineAction<result_type> advance()
    {
        if (m_result.has_value()) {
            return SslMachineAction<result_type>::complete(std::move(*m_result));
        }
        return SslMachineAction<result_type>::recv(m_buffer, m_length);
    }

    /**
     * @brief 未使用
     * @return 无返回值
     */
    void on_handshake(std::expected<void, SslError>) {}
    /**
     * @brief 处理接收结果
     * @param result 结果对象
     * @return 无返回值
     */
    void on_recv(std::expected<size_t, SslError> result) { m_result = std::move(result); }
    /**
     * @brief 未使用
     * @return 无返回值
     */
    void on_send(std::expected<size_t, SslError>) {}
    /**
     * @brief 未使用
     * @return 无返回值
     */
    void on_shutdown(std::expected<void, SslError>) {}

    char* m_buffer = nullptr;              ///< 接收缓冲区
    size_t m_length = 0;                   ///< 缓冲区大小
    std::optional<result_type> m_result;   ///< 接收结果
};

/**
 * @brief 单步发送状态机
 * @details 执行一次 SSL 发送操作，完成后返回已发送字节数
 */
struct SslSingleSendMachine {
    using result_type = std::expected<size_t, SslError>;  ///< 结果类型

    /**
     * @brief 构造发送状态机
     * @param buffer 发送数据
     * @param length 数据长度
     */
    SslSingleSendMachine(const char* buffer, size_t length)
        : m_buffer(buffer)
        , m_length(length) {}

private:
    SslSingleSendMachine(const SslSingleSendMachine&) = delete;
    SslSingleSendMachine& operator=(const SslSingleSendMachine&) = delete;
public:
    SslSingleSendMachine(SslSingleSendMachine&&) noexcept = default;
    SslSingleSendMachine& operator=(SslSingleSendMachine&&) noexcept = default;

    /**
     * @brief 推进状态机
     * @return 下一步动作
     */
    SslMachineAction<result_type> advance()
    {
        if (m_result.has_value()) {
            return SslMachineAction<result_type>::complete(std::move(*m_result));
        }
        return SslMachineAction<result_type>::send(m_buffer, m_length);
    }

    /**
     * @brief 未使用
     * @return 无返回值
     */
    void on_handshake(std::expected<void, SslError>) {}
    /**
     * @brief 未使用
     * @return 无返回值
     */
    void on_recv(std::expected<size_t, SslError>) {}
    /**
     * @brief 处理发送结果
     * @param result 结果对象
     * @return 无返回值
     */
    void on_send(std::expected<size_t, SslError> result) { m_result = std::move(result); }
    /**
     * @brief 未使用
     * @return 无返回值
     */
    void on_shutdown(std::expected<void, SslError>) {}

    const char* m_buffer = nullptr;        ///< 发送数据指针
    size_t m_length = 0;                   ///< 数据长度
    std::optional<result_type> m_result;   ///< 发送结果
};

/**
 * @brief 定长完整接收状态机
 * @details 在单个 SslStateMachineAwaitable 内循环驱动 SSL 解密接收，直至填满 length 字节；
 *          对端提前关闭时返回 SslErrorCode::kPeerClosed。
 */
struct SslExactRecvMachine {
    using result_type = std::expected<size_t, SslError>;

    SslExactRecvMachine(char* buffer, size_t length) noexcept
        : m_buffer(buffer)
        , m_length(length) {}

private:
    SslExactRecvMachine(const SslExactRecvMachine&) = delete;
    SslExactRecvMachine& operator=(const SslExactRecvMachine&) = delete;
public:
    SslExactRecvMachine(SslExactRecvMachine&&) noexcept = default;
    SslExactRecvMachine& operator=(SslExactRecvMachine&&) noexcept = default;

    SslMachineAction<result_type> advance()
    {
        if (m_error.has_value()) {
            return SslMachineAction<result_type>::complete(std::unexpected(std::move(*m_error)));
        }
        if (m_length == 0) {
            if (!m_dispatched) {
                m_dispatched = true;
                return SslMachineAction<result_type>::recv(m_buffer, 0);
            }
            return SslMachineAction<result_type>::complete(size_t{0});
        }
        if (m_offset >= m_length) {
            return SslMachineAction<result_type>::complete(m_offset);
        }
        return SslMachineAction<result_type>::recv(m_buffer + m_offset, m_length - m_offset);
    }

    void on_handshake(std::expected<void, SslError>) {}
    void on_recv(std::expected<size_t, SslError> result)
    {
        if (!result.has_value()) {
            m_error = std::move(result.error());
            return;
        }
        if (m_length == 0) {
            return;
        }
        if (*result == 0) {
            m_error = SslError(SslErrorCode::kPeerClosed);
            return;
        }
        m_offset += *result;
    }
    void on_send(std::expected<size_t, SslError>) {}
    void on_shutdown(std::expected<void, SslError>) {}

    char* m_buffer = nullptr;
    size_t m_length = 0;
    size_t m_offset = 0;
    bool m_dispatched = false;
    std::optional<SslError> m_error{};
};

inline constexpr size_t kSslBatchCoalesceCap = 16384;

template <typename SegmentT>
constexpr const char* ssl_segment_data(const SegmentT& seg) noexcept {
    if constexpr (std::is_same_v<SegmentT, struct iovec>) {
        return static_cast<const char*>(seg.iov_base);
    } else {
        return seg.data();
    }
}

template <typename SegmentT>
constexpr size_t ssl_segment_size(const SegmentT& seg) noexcept {
    if constexpr (std::is_same_v<SegmentT, struct iovec>) {
        return seg.iov_len;
    } else {
        return seg.size();
    }
}

struct SslCoalescedChunk {
    std::string_view chunk{};
    size_t consumed_segments = 0;
    bool invalid_segment = false;
};

/**
 * @brief 从多段切片（`std::string_view` 或 `struct iovec`）中选择下一次 SSL 发送片段
 * @details 单段或大段直接零拷贝返回原指针；相邻小段拷贝进栈上 `scratch` 合并为单条 TLS Record。
 */
template <typename SegmentT>
inline SslCoalescedChunk select_ssl_coalesced_chunk(
    std::span<const SegmentT> segments,
    std::span<char> scratch) noexcept
{
    size_t first_idx = 0;
    while (first_idx < segments.size()) {
        const size_t len = ssl_segment_size(segments[first_idx]);
        const char* ptr = ssl_segment_data(segments[first_idx]);
        if (ptr == nullptr && len != 0) {
            return SslCoalescedChunk{{}, 0, true};
        }
        if (len > 0) {
            break;
        }
        ++first_idx;
    }
    if (first_idx >= segments.size()) {
        return SslCoalescedChunk{{}, segments.size(), false};
    }

    const char* first_ptr = ssl_segment_data(segments[first_idx]);
    const size_t first_len = ssl_segment_size(segments[first_idx]);

    size_t next_idx = first_idx + 1;
    while (next_idx < segments.size()) {
        const size_t len = ssl_segment_size(segments[next_idx]);
        const char* ptr = ssl_segment_data(segments[next_idx]);
        if (ptr == nullptr && len != 0) {
            return SslCoalescedChunk{{}, 0, true};
        }
        if (len > 0) {
            break;
        }
        ++next_idx;
    }

    if (next_idx >= segments.size() ||
        first_len > scratch.size() ||
        ssl_segment_size(segments[next_idx]) > scratch.size() - first_len) {
        return SslCoalescedChunk{
            std::string_view(first_ptr, first_len),
            first_idx + 1,
            false,
        };
    }

    size_t filled = 0;
    size_t idx = first_idx;
    while (idx < segments.size()) {
        const size_t len = ssl_segment_size(segments[idx]);
        const char* ptr = ssl_segment_data(segments[idx]);
        if (len == 0) {
            ++idx;
            continue;
        }
        if (ptr == nullptr || len > scratch.size() - filled) {
            break;
        }
        std::memcpy(scratch.data() + filled, ptr, len);
        filled += len;
        ++idx;
    }
    return SslCoalescedChunk{
        std::string_view(scratch.data(), filled),
        idx,
        false,
    };
}

struct SslCoalesceScratchPool {
    static constexpr size_t kMaxCached = 32;
    std::unique_ptr<char[]> slots[kMaxCached]{};
    size_t count = 0;

    std::unique_ptr<char[]> acquire() noexcept
    {
        if (count > 0) {
            return std::move(slots[--count]);
        }
        return std::unique_ptr<char[]>(new (std::nothrow) char[kSslBatchCoalesceCap]);
    }

    void release(std::unique_ptr<char[]> buf) noexcept
    {
        if (!buf) {
            return;
        }
        if (count < kMaxCached) {
            slots[count++] = std::move(buf);
        }
    }
};

inline SslCoalesceScratchPool& thread_local_ssl_coalesce_pool() noexcept
{
    static thread_local SslCoalesceScratchPool pool;
    return pool;
}

/**
 * @brief 多段切片（`std::string_view` 或 `struct iovec`）批量 SSL 发送状态机
 * @details 按需从线程局部 LIFO 池借用 16KB 聚合缓冲（避免每协程帧内联 16KB 数组与零初始化开销），
 *          并支持将小头部与后续大载荷的前缀拼满首条 16KB TLS Record，其余大段零拷贝直传。
 */
template <typename SegmentT>
struct SslSegmentsSendMachine {
    using result_type = std::expected<size_t, SslError>;

    explicit SslSegmentsSendMachine(std::span<const SegmentT> segments) noexcept
        : m_segments(segments) {}

    ~SslSegmentsSendMachine() noexcept
    {
        release_coalesce_scratch();
    }

private:
    SslSegmentsSendMachine(const SslSegmentsSendMachine&) = delete;
    SslSegmentsSendMachine& operator=(const SslSegmentsSendMachine&) = delete;
public:
    SslSegmentsSendMachine(SslSegmentsSendMachine&&) noexcept = default;
    SslSegmentsSendMachine& operator=(SslSegmentsSendMachine&& other) noexcept
    {
        if (this != &other) {
            release_coalesce_scratch();
            m_segments = other.m_segments;
            m_index = other.m_index;
            m_segment_offset = other.m_segment_offset;
            m_next_index = other.m_next_index;
            m_next_segment_offset = other.m_next_segment_offset;
            m_total_sent = other.m_total_sent;
            m_dispatched = other.m_dispatched;
            m_error = std::move(other.m_error);
            m_coalesce_buf = std::move(other.m_coalesce_buf);
        }
        return *this;
    }

    SslMachineAction<result_type> advance()
    {
        if (m_error.has_value()) {
            release_coalesce_scratch();
            return SslMachineAction<result_type>::complete(std::unexpected(std::move(*m_error)));
        }
        while (m_index < m_segments.size()) {
            const size_t raw_len = ssl_segment_size(m_segments[m_index]);
            const char* raw_ptr = ssl_segment_data(m_segments[m_index]);
            if (raw_ptr == nullptr && raw_len != 0) {
                release_coalesce_scratch();
                return SslMachineAction<result_type>::complete(
                    std::unexpected(SslError(SslErrorCode::kWriteFailed)));
            }
            if (m_segment_offset >= raw_len) {
                ++m_index;
                m_segment_offset = 0;
                continue;
            }
            break;
        }
        if (m_index >= m_segments.size()) {
            release_coalesce_scratch();
            if (!m_dispatched) {
                m_dispatched = true;
                m_next_index = m_segments.size();
                m_next_segment_offset = 0;
                return SslMachineAction<result_type>::send(nullptr, 0);
            }
            return SslMachineAction<result_type>::complete(m_total_sent);
        }

        const char* first_ptr = ssl_segment_data(m_segments[m_index]) + m_segment_offset;
        const size_t first_rem = ssl_segment_size(m_segments[m_index]) - m_segment_offset;

        // 寻找下一个非空段以判断是否需要聚合进单条 16KB TLS Record
        size_t second_idx = m_index + 1;
        while (second_idx < m_segments.size()) {
            const size_t len = ssl_segment_size(m_segments[second_idx]);
            const char* ptr = ssl_segment_data(m_segments[second_idx]);
            if (ptr == nullptr && len != 0) {
                release_coalesce_scratch();
                return SslMachineAction<result_type>::complete(
                    std::unexpected(SslError(SslErrorCode::kWriteFailed)));
            }
            if (len > 0) {
                break;
            }
            ++second_idx;
        }

        // 单段或当前剩余 >= 16KB：完全零拷贝直发，不借用任何聚合缓冲！
        if (first_rem >= kSslBatchCoalesceCap || second_idx >= m_segments.size()) {
            m_next_index = m_index + 1;
            m_next_segment_offset = 0;
            release_coalesce_scratch();
            return SslMachineAction<result_type>::send(first_ptr, first_rem);
        }

        if (!m_coalesce_buf) {
            m_coalesce_buf = thread_local_ssl_coalesce_pool().acquire();
            if (!m_coalesce_buf) {
                // OOM 降级：安全退回逐段零拷贝发送
                m_next_index = m_index + 1;
                m_next_segment_offset = 0;
                return SslMachineAction<result_type>::send(first_ptr, first_rem);
            }
        }

        std::memcpy(m_coalesce_buf.get(), first_ptr, first_rem);
        size_t filled = first_rem;
        size_t idx = second_idx;
        size_t next_offset = 0;
        while (idx < m_segments.size() && filled < kSslBatchCoalesceCap) {
            const size_t len = ssl_segment_size(m_segments[idx]);
            const char* ptr = ssl_segment_data(m_segments[idx]);
            if (len == 0) {
                ++idx;
                continue;
            }
            if (ptr == nullptr) {
                release_coalesce_scratch();
                return SslMachineAction<result_type>::complete(
                    std::unexpected(SslError(SslErrorCode::kWriteFailed)));
            }
            const size_t room = kSslBatchCoalesceCap - filled;
            if (len <= room) {
                std::memcpy(m_coalesce_buf.get() + filled, ptr, len);
                filled += len;
                ++idx;
            } else {
                // 小头 + 大载荷前缀拼满整条 16KB TLS Record，剩余大载荷下一轮零拷贝发送
                std::memcpy(m_coalesce_buf.get() + filled, ptr, room);
                filled += room;
                next_offset = room;
                break;
            }
        }
        m_next_index = idx;
        m_next_segment_offset = next_offset;
        return SslMachineAction<result_type>::send(m_coalesce_buf.get(), filled);
    }

    void on_handshake(std::expected<void, SslError>) {}
    void on_recv(std::expected<size_t, SslError>) {}
    void on_send(std::expected<size_t, SslError> result)
    {
        m_dispatched = true;
        if (!result.has_value()) {
            release_coalesce_scratch();
            m_error = std::move(result.error());
            return;
        }
        m_total_sent += *result;
        m_index = m_next_index;
        m_segment_offset = m_next_segment_offset;
        if (m_index >= m_segments.size()) {
            release_coalesce_scratch();
        }
    }
    void on_shutdown(std::expected<void, SslError>) {}

private:
    void release_coalesce_scratch() noexcept
    {
        if (m_coalesce_buf) {
            thread_local_ssl_coalesce_pool().release(std::move(m_coalesce_buf));
        }
    }

public:
    std::span<const SegmentT> m_segments{};
    size_t m_index = 0;
    size_t m_segment_offset = 0;
    size_t m_next_index = 0;
    size_t m_next_segment_offset = 0;
    size_t m_total_sent = 0;
    bool m_dispatched = false;
    std::optional<SslError> m_error{};
    std::unique_ptr<char[]> m_coalesce_buf{};
};

using SslSpanSendMachine = SslSegmentsSendMachine<std::string_view>;
using SslIovecSendMachine = SslSegmentsSendMachine<struct iovec>;

/**
 * @brief 单步关闭状态机
 * @details 执行一次 SSL 关闭操作，完成后返回结果
 */
struct SslSingleShutdownMachine {
    using result_type = std::expected<void, SslError>;  ///< 结果类型

    SslSingleShutdownMachine() = default;
private:
    SslSingleShutdownMachine(const SslSingleShutdownMachine&) = delete;
    SslSingleShutdownMachine& operator=(const SslSingleShutdownMachine&) = delete;
public:
    SslSingleShutdownMachine(SslSingleShutdownMachine&&) noexcept = default;
    SslSingleShutdownMachine& operator=(SslSingleShutdownMachine&&) noexcept = default;

    /**
     * @brief 推进状态机
     * @return 下一步动作
     */
    SslMachineAction<result_type> advance()
    {
        if (m_result.has_value()) {
            return SslMachineAction<result_type>::complete(std::move(*m_result));
        }
        return SslMachineAction<result_type>::shutdown();
    }

    /**
     * @brief 未使用
     * @return 无返回值
     */
    void on_handshake(std::expected<void, SslError>) {}
    /**
     * @brief 未使用
     * @return 无返回值
     */
    void on_recv(std::expected<size_t, SslError>) {}
    /**
     * @brief 未使用
     * @return 无返回值
     */
    void on_send(std::expected<size_t, SslError>) {}
    /**
     * @brief 处理关闭结果
     * @param result 结果对象
     * @return 无返回值
     */
    void on_shutdown(std::expected<void, SslError> result) { m_result = std::move(result); }

    std::optional<result_type> m_result;   ///< 关闭结果
};

/**
 * @brief 线性多步骤 SSL 状态机
 * @tparam ResultT 结果类型
 * @tparam InlineN 内联步骤容量
 * @tparam FlowT 用户流水线类型
 * @details 按顺序执行一组预定义的 SSL 操作步骤（握手/接收/发送/关闭/解析/本地），
 * 每步可附带用户回调处理结果。支持解析步骤的循环重入（如协议解析需要更多数据时）。
 */
template <typename ResultT, size_t InlineN, typename FlowT>
requires SslAwaitableResult<ResultT>
class SslLinearMachine
{
public:
    using result_type = ResultT;                              ///< 结果类型
    using ErrorT = typename detail::expected_traits<std::remove_cvref_t<result_type>>::error_type;
    using OpsT = SslBuilderOps<ResultT, InlineN>;             ///< 操作辅助类型

    static constexpr size_t kInvalidIndex = static_cast<size_t>(-1);  ///< 无效索引常量

    /**
     * @brief 步骤节点类型
     */
    enum class NodeKind : uint8_t {
        kHandshake,  ///< 握手步骤
        kRecv,       ///< 接收步骤
        kSend,       ///< 发送步骤
        kShutdown,   ///< 关闭步骤
        kParse,      ///< 解析步骤（可循环重入）
        kLocal,      ///< 本地处理步骤
        kFinish,     ///< 完成步骤
    };

    using HandshakeHandlerFn = void(*)(FlowT*, OpsT&, SslHandshakeContext&);  ///< 握手回调类型
    using RecvHandlerFn = void(*)(FlowT*, OpsT&, SslRecvContext&);            ///< 接收回调类型
    using SendHandlerFn = void(*)(FlowT*, OpsT&, SslSendContext&);            ///< 发送回调类型
    using ShutdownHandlerFn = void(*)(FlowT*, OpsT&, SslShutdownContext&);    ///< 关闭回调类型
    using LocalHandlerFn = void(*)(FlowT*, OpsT&);                            ///< 本地回调类型
    using ParseHandlerFn = ParseStatus(*)(FlowT*, OpsT&);                     ///< 解析回调类型

    /**
     * @brief 步骤节点
     */
    struct Node {
        NodeKind kind = NodeKind::kLocal;              ///< 节点类型
        HandshakeHandlerFn handshake_handler = nullptr; ///< 握手回调
        RecvHandlerFn recv_handler = nullptr;           ///< 接收回调
        SendHandlerFn send_handler = nullptr;           ///< 发送回调
        ShutdownHandlerFn shutdown_handler = nullptr;   ///< 关闭回调
        LocalHandlerFn local_handler = nullptr;         ///< 本地回调
        ParseHandlerFn parse_handler = nullptr;         ///< 解析回调
        char* read_buffer = nullptr;                    ///< 读取缓冲区
        const char* write_buffer = nullptr;             ///< 写入缓冲区
        size_t io_length = 0;                           ///< IO 长度
        size_t parse_rearm_recv_index = kInvalidIndex;  ///< 解析步骤重入的接收节点索引
    };

    using NodeList = std::vector<Node>;  ///< 节点列表类型

    /**
     * @brief 构造线性状态机
     * @param controller IO 控制器
     * @param flow 用户流水线指针
     * @param nodes 步骤节点列表
     */
    SslLinearMachine(IOController* controller, FlowT* flow, NodeList nodes)
        : m_flow(flow)
        , m_nodes(std::move(nodes))
    {
        (void)controller;
    }

    /// @brief 禁用拷贝，线性状态机独占流水线进度与中间结果
private:
    SslLinearMachine(const SslLinearMachine&) = delete;
    SslLinearMachine& operator=(const SslLinearMachine&) = delete;
public:

    /// @brief 支持显式移动，用于 builder 到 awaitable 的状态转移
    SslLinearMachine(SslLinearMachine&&) noexcept = default;
    SslLinearMachine& operator=(SslLinearMachine&&) noexcept = default;

    /**
     * @brief 创建握手节点
     * @tparam Handler 成员函数指针回调
     * @return 握手步骤节点
     */
    template <auto Handler>
    static Node make_handshake_node()
    {
        Node node;
        node.kind = NodeKind::kHandshake;
        node.handshake_handler = &invoke_handshake<Handler>;
        return node;
    }

    /**
     * @brief 创建接收节点
     * @tparam Handler 成员函数指针回调
     * @param buffer 接收缓冲区
     * @param length 缓冲区大小
     * @return 接收步骤节点
     */
    template <auto Handler>
    static Node make_recv_node(char* buffer, size_t length)
    {
        Node node;
        node.kind = NodeKind::kRecv;
        node.recv_handler = &invoke_recv<Handler>;
        node.read_buffer = buffer;
        node.io_length = length;
        return node;
    }

    /**
     * @brief 创建发送节点
     * @tparam Handler 成员函数指针回调
     * @param buffer 发送数据
     * @param length 数据长度
     * @return 发送步骤节点
     */
    template <auto Handler>
    static Node make_send_node(const char* buffer, size_t length)
    {
        Node node;
        node.kind = NodeKind::kSend;
        node.send_handler = &invoke_send<Handler>;
        node.write_buffer = buffer;
        node.io_length = length;
        return node;
    }

    /**
     * @brief 创建关闭节点
     * @tparam Handler 成员函数指针回调
     * @return 关闭步骤节点
     */
    template <auto Handler>
    static Node make_shutdown_node()
    {
        Node node;
        node.kind = NodeKind::kShutdown;
        node.shutdown_handler = &invoke_shutdown<Handler>;
        return node;
    }

    /**
     * @brief 创建本地处理节点
     * @tparam Handler 成员函数指针回调
     * @return 本地步骤节点
     */
    template <auto Handler>
    static Node make_local_node()
    {
        Node node;
        node.kind = NodeKind::kLocal;
        node.local_handler = &invoke_local<Handler>;
        return node;
    }

    /**
     * @brief 创建完成节点
     * @tparam Handler 成员函数指针回调
     * @return 完成步骤节点
     */
    template <auto Handler>
    static Node make_finish_node()
    {
        Node node;
        node.kind = NodeKind::kFinish;
        node.local_handler = &invoke_local<Handler>;
        return node;
    }

    /**
     * @brief 创建解析节点
     * @tparam Handler 成员函数指针回调
     * @param rearm_recv_index 解析需要更多数据时回退到的接收节点索引
     * @return 解析步骤节点
     */
    template <auto Handler>
    static Node make_parse_node(size_t rearm_recv_index)
    {
        Node node;
        node.kind = NodeKind::kParse;
        node.parse_handler = &invoke_parse<Handler>;
        node.parse_rearm_recv_index = rearm_recv_index;
        return node;
    }

    /**
     * @brief 绑定协程上下文到流水线
     * @param ctx 协程上下文
     * @return 无返回值
     */
    void on_await_context(const AwaitContext& ctx)
    {
        if constexpr (requires(FlowT& flow, const AwaitContext& context) {
            flow.on_await_context(context);
        }) {
            if (m_flow != nullptr) {
                m_flow->on_await_context(ctx);
            }
        }
    }

    /**
     * @brief 推进线性状态机
     * @details 根据当前游标位置执行对应步骤，返回下一步动作
     * @return 当前步骤的动作
     */
    SslMachineAction<result_type> advance()
    {
        if (m_result.has_value()) {
            return SslMachineAction<result_type>::complete(std::move(*m_result));
        }
        if (m_cursor >= m_nodes.size()) {
            set_error(SslError(SslErrorCode::kUnknown));
            return emit_action_from_outcome();
        }

        const Node& node = m_nodes[m_cursor];
        switch (node.kind) {
        case NodeKind::kHandshake:
            m_pending_kind = NodeKind::kHandshake;
            m_pending_index = m_cursor;
            return SslMachineAction<result_type>::handshake();
        case NodeKind::kRecv:
            m_recv_context.m_buffer = node.read_buffer;
            m_recv_context.m_length = node.io_length;
            m_pending_kind = NodeKind::kRecv;
            m_pending_index = m_cursor;
            return SslMachineAction<result_type>::recv(node.read_buffer, node.io_length);
        case NodeKind::kSend:
            m_send_context.m_buffer = node.write_buffer;
            m_send_context.m_length = node.io_length;
            m_pending_kind = NodeKind::kSend;
            m_pending_index = m_cursor;
            return SslMachineAction<result_type>::send(node.write_buffer, node.io_length);
        case NodeKind::kShutdown:
            m_pending_kind = NodeKind::kShutdown;
            m_pending_index = m_cursor;
            return SslMachineAction<result_type>::shutdown();
        case NodeKind::kParse:
            return run_parse(node);
        case NodeKind::kLocal:
        case NodeKind::kFinish:
            return run_local(node);
        }
        set_error(SslError(SslErrorCode::kUnknown));
        return emit_action_from_outcome();
    }

    /**
     * @brief 处理握手结果
     * @param result 握手结果
     * @return 无返回值
     */
    void on_handshake(std::expected<void, SslError> result)
    {
        if (m_pending_kind != NodeKind::kHandshake || m_pending_index >= m_nodes.size()) {
            set_error(SslError(SslErrorCode::kUnknown));
            return;
        }

        const bool has_value = result.has_value();
        std::optional<SslError> error;
        if (!has_value) {
            error = result.error();
        }
        m_handshake_context.m_result = std::move(result);

        const Node& node = m_nodes[m_pending_index];
        invoke_handshake_node(node);
        clear_pending();

        if (absorb_ops_outcome()) {
            return;
        }
        if (error.has_value()) {
            set_error(std::move(*error));
            return;
        }
        ++m_cursor;
    }

    /**
     * @brief 处理接收结果
     * @param result 接收结果
     * @return 无返回值
     */
    void on_recv(std::expected<size_t, SslError> result)
    {
        if (m_pending_kind != NodeKind::kRecv || m_pending_index >= m_nodes.size()) {
            set_error(SslError(SslErrorCode::kUnknown));
            return;
        }

        const bool has_value = result.has_value();
        std::optional<SslError> error;
        if (!has_value) {
            error = result.error();
        }
        m_recv_context.m_result = std::move(result);

        const Node& node = m_nodes[m_pending_index];
        invoke_recv_node(node);
        clear_pending();

        if (absorb_ops_outcome()) {
            return;
        }
        if (error.has_value()) {
            set_error(std::move(*error));
            return;
        }
        ++m_cursor;
    }

    /**
     * @brief 处理发送结果
     * @param result 发送结果
     * @return 无返回值
     */
    void on_send(std::expected<size_t, SslError> result)
    {
        if (m_pending_kind != NodeKind::kSend || m_pending_index >= m_nodes.size()) {
            set_error(SslError(SslErrorCode::kUnknown));
            return;
        }

        const bool has_value = result.has_value();
        std::optional<SslError> error;
        if (!has_value) {
            error = result.error();
        }
        m_send_context.m_result = std::move(result);

        const Node& node = m_nodes[m_pending_index];
        invoke_send_node(node);
        clear_pending();

        if (absorb_ops_outcome()) {
            return;
        }
        if (error.has_value()) {
            set_error(std::move(*error));
            return;
        }
        ++m_cursor;
    }

    /**
     * @brief 处理关闭结果
     * @param result 关闭结果
     * @return 无返回值
     */
    void on_shutdown(std::expected<void, SslError> result)
    {
        if (m_pending_kind != NodeKind::kShutdown || m_pending_index >= m_nodes.size()) {
            set_error(SslError(SslErrorCode::kUnknown));
            return;
        }

        const bool has_value = result.has_value();
        std::optional<SslError> error;
        if (!has_value) {
            error = result.error();
        }
        m_shutdown_context.m_result = std::move(result);

        const Node& node = m_nodes[m_pending_index];
        invoke_shutdown_node(node);
        clear_pending();

        if (absorb_ops_outcome()) {
            return;
        }
        if (error.has_value()) {
            set_error(std::move(*error));
            return;
        }
        ++m_cursor;
    }

private:
    template <auto Handler>
    static void invoke_handshake(FlowT* flow, OpsT& ops, SslHandshakeContext& ctx)
    {
        (flow->*Handler)(ops, ctx);
    }

    template <auto Handler>
    static void invoke_recv(FlowT* flow, OpsT& ops, SslRecvContext& ctx)
    {
        (flow->*Handler)(ops, ctx);
    }

    template <auto Handler>
    static void invoke_send(FlowT* flow, OpsT& ops, SslSendContext& ctx)
    {
        (flow->*Handler)(ops, ctx);
    }

    template <auto Handler>
    static void invoke_shutdown(FlowT* flow, OpsT& ops, SslShutdownContext& ctx)
    {
        (flow->*Handler)(ops, ctx);
    }

    template <auto Handler>
    static void invoke_local(FlowT* flow, OpsT& ops)
    {
        (flow->*Handler)(ops);
    }

    template <auto Handler>
    static ParseStatus invoke_parse(FlowT* flow, OpsT& ops)
    {
        return (flow->*Handler)(ops);
    }

    void invoke_handshake_node(const Node& node)
    {
        if (node.handshake_handler == nullptr) {
            set_error(SslError(SslErrorCode::kUnknown));
            return;
        }
        m_ops_owner.reset();
        OpsT ops(m_ops_owner);
        node.handshake_handler(m_flow, ops, m_handshake_context);
    }

    void invoke_recv_node(const Node& node)
    {
        if (node.recv_handler == nullptr) {
            set_error(SslError(SslErrorCode::kUnknown));
            return;
        }
        m_ops_owner.reset();
        OpsT ops(m_ops_owner);
        node.recv_handler(m_flow, ops, m_recv_context);
    }

    void invoke_send_node(const Node& node)
    {
        if (node.send_handler == nullptr) {
            set_error(SslError(SslErrorCode::kUnknown));
            return;
        }
        m_ops_owner.reset();
        OpsT ops(m_ops_owner);
        node.send_handler(m_flow, ops, m_send_context);
    }

    void invoke_shutdown_node(const Node& node)
    {
        if (node.shutdown_handler == nullptr) {
            set_error(SslError(SslErrorCode::kUnknown));
            return;
        }
        m_ops_owner.reset();
        OpsT ops(m_ops_owner);
        node.shutdown_handler(m_flow, ops, m_shutdown_context);
    }

    SslMachineAction<result_type> run_local(const Node& node)
    {
        if (node.local_handler == nullptr) {
            set_error(SslError(SslErrorCode::kUnknown));
            return emit_action_from_outcome();
        }

        m_ops_owner.reset();
        OpsT ops(m_ops_owner);
        node.local_handler(m_flow, ops);

        if (absorb_ops_outcome()) {
            return emit_action_from_outcome();
        }
        ++m_cursor;
        return SslMachineAction<result_type>::continue_();
    }

    SslMachineAction<result_type> run_parse(const Node& node)
    {
        if (node.parse_handler == nullptr) {
            set_error(SslError(SslErrorCode::kUnknown));
            return emit_action_from_outcome();
        }

        m_ops_owner.reset();
        OpsT ops(m_ops_owner);
        const ParseStatus status = node.parse_handler(m_flow, ops);

        if (absorb_ops_outcome()) {
            return emit_action_from_outcome();
        }

        switch (status) {
        case ParseStatus::kNeedMore:
            if (node.parse_rearm_recv_index == kInvalidIndex ||
                node.parse_rearm_recv_index >= m_nodes.size() ||
                m_nodes[node.parse_rearm_recv_index].kind != NodeKind::kRecv) {
                set_error(SslError(SslErrorCode::kUnknown));
                return emit_action_from_outcome();
            }
            m_cursor = node.parse_rearm_recv_index;
            return SslMachineAction<result_type>::continue_();
        case ParseStatus::kContinue:
            return SslMachineAction<result_type>::continue_progress();
        case ParseStatus::kCompleted:
            ++m_cursor;
            return SslMachineAction<result_type>::continue_progress();
        }
        set_error(SslError(SslErrorCode::kUnknown));
        return emit_action_from_outcome();
    }

    bool absorb_ops_outcome()
    {
        if (m_ops_owner.has_result_value()) {
            auto result = m_ops_owner.take_result_value();
            if (result.has_value()) {
                m_result = std::move(*result);
            } else {
                set_error(SslError(SslErrorCode::kUnknown));
            }
            return true;
        }
        return false;
    }

    void set_error(SslError error)
    {
        m_result = std::unexpected(ErrorT(error));
    }

    SslMachineAction<result_type> emit_action_from_outcome()
    {
        if (m_result.has_value()) {
            return SslMachineAction<result_type>::complete(std::move(*m_result));
        }
        return SslMachineAction<result_type>::continue_();
    }

    void clear_pending()
    {
        m_pending_kind = NodeKind::kLocal;
        m_pending_index = kInvalidIndex;
    }

    FlowT* m_flow = nullptr;
    NodeList m_nodes;
    size_t m_cursor = 0;
    NodeKind m_pending_kind = NodeKind::kLocal;
    size_t m_pending_index = kInvalidIndex;

    SslBuilderOutcome<ResultT> m_ops_owner;
    SslHandshakeContext m_handshake_context;
    SslRecvContext m_recv_context;
    SslSendContext m_send_context;
    SslShutdownContext m_shutdown_context;
    std::optional<result_type> m_result;
};

} // namespace detail

/**
 * @brief SSL 异步操作流水线构建器
 * @tparam ResultT 结果类型
 * @tparam InlineN 内联步骤容量
 * @tparam FlowT 用户流水线类型（void 表示仅使用自定义状态机）
 * @details 提供链式 API 构建多步骤 SSL 操作流水线。
 * 每步通过成员函数指针回调处理结果，支持握手/接收/发送/关闭/解析/本地处理步骤。
 *
 * @code
 * auto awaitable = SslAwaitableBuilder<ExpectedType>(controller, socket, flow)
 *     .handshake<&Flow::on_connect>()
 *     .recv<&Flow::onResponse>(buffer, sizeof(buffer))
 *     .parse<&Flow::on_parse>()
 *     .finish<&Flow::onDone>()
 *     .build();
 * auto result = co_await awaitable;
 * @endcode
 */
template <typename ResultT, size_t InlineN = 4, typename FlowT = void>
requires SslAwaitableResult<ResultT>
class SslAwaitableBuilder
{
public:
    using MachineT = detail::SslLinearMachine<ResultT, InlineN, FlowT>;  ///< 线性状态机类型
    using MachineNode = typename MachineT::Node;                          ///< 节点类型

    /**
     * @brief 构建流水线构建器
     * @param controller IO 控制器
     * @param socket SSL Socket 指针
     * @param flow 用户流水线引用
     */
    SslAwaitableBuilder(IOController* controller, SslSocket* socket, FlowT& flow)
        : m_controller(controller)
        , m_socket(socket)
        , m_flow(&flow)
    {
        m_nodes.reserve(InlineN);
    }

    /**
     * @brief 从自定义状态机构建器创建
     * @tparam MachineTParam 状态机类型
     * @param controller IO 控制器
     * @param socket SSL Socket 指针
     * @param machine 状态机实例
     * @return 状态机构建器
     */
    template <SslAwaitableStateMachine MachineTParam>
    static auto from_state_machine(IOController* controller, SslSocket* socket, MachineTParam machine)
        -> SslStateMachineBuilder<MachineTParam>
    {
        static_assert(std::same_as<typename MachineTParam::result_type, ResultT>,
                      "SslAwaitableBuilder::fromStateMachine requires matching result_type");
        return SslStateMachineBuilder<MachineTParam>(controller, socket, std::move(machine));
    }

    /**
     * @brief 添加握手步骤
     * @tparam Handler 成员函数指针回调
     * @return 构建器引用（支持链式调用）
     */
    template <auto Handler>
    SslAwaitableBuilder& handshake()
    {
        m_nodes.push_back(MachineT::template make_handshake_node<Handler>());
        return *this;
    }

    /**
     * @brief 添加接收步骤
     * @tparam Handler 成员函数指针回调
     * @param buffer 接收缓冲区
     * @param length 缓冲区大小
     * @return 构建器引用
     */
    template <auto Handler>
    SslAwaitableBuilder& recv(char* buffer, size_t length)
    {
        m_nodes.push_back(MachineT::template make_recv_node<Handler>(buffer, length));
        m_last_recv_index = m_nodes.size() - 1;
        return *this;
    }

    /**
     * @brief 添加发送步骤
     * @tparam Handler 成员函数指针回调
     * @param buffer 发送数据
     * @param length 数据长度
     * @return 构建器引用
     */
    template <auto Handler>
    SslAwaitableBuilder& send(const char* buffer, size_t length)
    {
        m_nodes.push_back(MachineT::template make_send_node<Handler>(buffer, length));
        return *this;
    }

    /**
     * @brief 添加关闭步骤
     * @tparam Handler 成员函数指针回调
     * @return 构建器引用
     */
    template <auto Handler>
    SslAwaitableBuilder& shutdown()
    {
        m_nodes.push_back(MachineT::template make_shutdown_node<Handler>());
        return *this;
    }

    /**
     * @brief 添加本地处理步骤
     * @tparam Handler 成员函数指针回调
     * @return 构建器引用
     */
    template <auto Handler>
    SslAwaitableBuilder& local()
    {
        m_nodes.push_back(MachineT::template make_local_node<Handler>());
        return *this;
    }

    /**
     * @brief 添加解析步骤（可循环重入到最近的接收步骤）
     * @tparam Handler 成员函数指针回调，返回 ParseStatus
     * @return 构建器引用
     */
    template <auto Handler>
    SslAwaitableBuilder& parse()
    {
        m_nodes.push_back(MachineT::template make_parse_node<Handler>(m_last_recv_index));
        return *this;
    }

    /**
     * @brief 添加完成步骤
     * @tparam Handler 成员函数指针回调
     * @return 构建器引用
     */
    template <auto Handler>
    SslAwaitableBuilder& finish()
    {
        m_nodes.push_back(MachineT::template make_finish_node<Handler>());
        return *this;
    }

    /**
     * @brief 构建可等待对象（左值引用）
     * @return 状态机可等待对象
     */
    auto build() & -> SslStateMachineAwaitable<MachineT>
    {
        return build_impl();
    }

    /**
     * @brief 构建可等待对象（右值引用）
     * @return 状态机可等待对象
     */
    auto build() && -> SslStateMachineAwaitable<MachineT>
    {
        return build_impl();
    }

private:
    auto build_impl() -> SslStateMachineAwaitable<MachineT>
    {
        return SslStateMachineAwaitable<MachineT>(
            m_controller,
            m_socket,
            MachineT(m_controller, m_flow, std::move(m_nodes))
        );
    }

    IOController* m_controller;                                     ///< IO 控制器
    SslSocket* m_socket;                                            ///< SSL Socket 指针
    FlowT* m_flow;                                                  ///< 用户流水线指针
    std::vector<MachineNode> m_nodes;                               ///< 步骤节点列表
    size_t m_last_recv_index = MachineT::kInvalidIndex;             ///< 最近一次接收步骤的索引
};

/**
 * @brief SSL 异步操作流水线构建器（无用户流水线特化）
 * @tparam ResultT 结果类型
 * @tparam InlineN 内联步骤容量
 * @details 仅支持 from_state_machine 方式创建可等待对象，不提供链式构建 API
 */
template <typename ResultT, size_t InlineN>
requires SslAwaitableResult<ResultT>
class SslAwaitableBuilder<ResultT, InlineN, void>
{
public:
    /**
     * @brief 从自定义状态机创建
     * @tparam MachineT 状态机类型
     * @param controller IO 控制器
     * @param socket SSL Socket 指针
     * @param machine 状态机实例
     * @return 状态机构建器
     */
    template <SslAwaitableStateMachine MachineT>
    static auto from_state_machine(IOController* controller, SslSocket* socket, MachineT machine)
        -> SslStateMachineBuilder<MachineT>
    {
        static_assert(std::same_as<typename MachineT::result_type, ResultT>,
                      "SslAwaitableBuilder::fromStateMachine requires matching result_type");
        return SslStateMachineBuilder<MachineT>(controller, socket, std::move(machine));
    }
};

} // namespace galay::ssl

#endif // GALAY_SSL_AWAIT_H
