/**
 * @file context_storage.h
 * @brief 线程本地追踪上下文的存储与访问接口
 * @author galay-tracing
 * @version 1.0.0
 *
 * @details 提供线程本地的追踪上下文存储机制，支持获取、设置和清除当前线程的
 * 活跃 TraceContext。上下文传播和 Span 守卫依赖此模块实现自动上下文管理。
 */

#pragma once

#include "trace_context.h"

#include <cstdint>
#include <optional>
#include <string>

namespace galay::kernel {
struct TaskState;
} // namespace galay::kernel

namespace galay::tracing {

namespace detail {

/**
 * @brief 当前线程的上下文状态快照
 * @details 包含 SpanContext 和 tracestate，用于内部序列化/反序列化线程本地存储
 */
struct CurrentContextState {
    std::string tracestate;                 ///< W3C tracestate 不透明字符串
    std::optional<SpanContext> spanContext; ///< 当前活跃的 Span 上下文
};

/**
 * @brief 零拷贝上下文保存令牌（供 SpanGuard 压栈/弹栈使用）
 */
struct SavedContextToken {
    SavedContextToken() noexcept = default;
    ~SavedContextToken() noexcept;
    SavedContextToken(SavedContextToken&& other) noexcept;
    SavedContextToken& operator=(SavedContextToken&& other) noexcept;
    SavedContextToken(const SavedContextToken&) = delete;
    SavedContextToken& operator=(const SavedContextToken&) = delete;

    [[nodiscard]] bool saved_span_is(const SpanContext& context) const noexcept;

    void* saved_node{nullptr};                           ///< 协程上下文节点引用（from_coroutine 为 true 时有效）
    galay::kernel::TaskState* owner_task{nullptr};       ///< 压栈时的宿主协程指针（仅在与 current_task_state() 相等且代次一致时恢复）
    std::string previous_tracestate;                     ///< 普通线程模式保存的 tracestate
    std::optional<SpanContext> previous_context;         ///< 普通线程模式保存的 SpanContext
    uint32_t owner_epoch{0};                             ///< 宿主协程上下文代次（避免 TaskState 回收复用后的 ABA 误写）
    bool from_coroutine{false};                          ///< 是否来自协程上下文槽
    bool engaged{false};                                 ///< 令牌是否有效
};

/**
 * @brief 只读借用当前活跃上下文状态（不拷贝 tracestate 字符串）
 */
[[nodiscard]] const CurrentContextState* peek_current_context_state() noexcept;

/**
 * @brief 压入新上下文状态并返回零分配恢复令牌
 */
[[nodiscard]] SavedContextToken push_context_state(CurrentContextState next) noexcept;

/**
 * @brief 按令牌恢复先前的上下文状态
 */
void pop_context_state(SavedContextToken& token) noexcept;

/**
 * @brief 获取当前线程的上下文状态快照
 * @return 当前线程的 CurrentContextState
 */
[[nodiscard]] CurrentContextState current_context_state();

/** @brief 获取当前追踪标识作为日志上下文，避免构造含字符串的 TraceContext。 */
[[nodiscard]] std::optional<LogContext> current_log_context() noexcept;

/**
 * @brief 设置当前线程的上下文状态
 * @param state 要设置的上下文状态
 * @return 无返回值
 */
void set_current_context_state(CurrentContextState state);

} // namespace detail

/**
 * @brief 获取当前线程的活跃追踪上下文
 * @return 当前线程的 TraceContext，若未设置则返回空
 */
[[nodiscard]] std::optional<TraceContext> current_context();

/**
 * @brief 设置当前线程的活跃追踪上下文
 * @param context 要设置的追踪上下文，传入空值表示清除
 * @return 无返回值
 */
void set_current_context(std::optional<TraceContext> context);

/**
 * @brief 设置当前线程的活跃追踪上下文（便捷重载）
 * @param context 要设置的追踪上下文引用
 * @return 无返回值
 */
inline void set_current_context(const TraceContext& context) {
    set_current_context(std::optional<TraceContext>(context));
}

/**
 * @brief 清除当前线程的活跃追踪上下文
 * @return 无返回值
 */
void clear_current_context() noexcept;

} // namespace galay::tracing
