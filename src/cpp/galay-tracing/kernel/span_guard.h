/**
 * @file span_guard.h
 * @brief Span RAII 守卫与自动 Span 创建函数
 * @author galay-tracing
 * @version 1.0.0
 *
 * @details 提供 SpanGuard RAII 守卫，在构造时自动创建 Span 并设置当前线程上下文，
 * 析构时自动结束 Span 并恢复之前的上下文。同时提供 start_span 和 start_server_span
 * 便捷函数用于创建不同类型的 Span。
 */

#pragma once

#include "../context/context_storage.h"
#include "span.h"

#include <optional>
#include <string>
#include <string_view>

namespace galay::tracing {

/**
 * @brief Span 的 RAII 守卫
 * @details 在构造时保存之前的追踪上下文并激活新 Span 的上下文，
 * 析构时自动结束 Span 并恢复之前的上下文。支持移动语义，禁止复制。
 */
class SpanGuard {
public:
    SpanGuard() noexcept = default;

    /**
     * @brief 构造 Span 守卫
     * @param span 要守卫的 Span
     * @param previousContext 之前的 SpanContext（用于析构时恢复）
     * @param previousTracestate 之前的 tracestate（用于析构时恢复）
     */
    SpanGuard(Span span, std::optional<SpanContext> previousContext, std::string previousTracestate);

    /**
     * @brief 析构时自动结束 Span 并恢复之前的上下文
     */
    ~SpanGuard() noexcept;

    SpanGuard(const SpanGuard&) = delete;
    SpanGuard& operator=(const SpanGuard&) = delete;

    /**
     * @brief 移动构造 Span 守卫
     * @param other 源守卫（移动后源守卫变为非活跃状态）
     */
    SpanGuard(SpanGuard&& other) noexcept;

    /**
     * @brief 移动赋值 Span 守卫
     * @param other 源守卫
     * @return 当前守卫的引用
     */
    SpanGuard& operator=(SpanGuard&& other) noexcept;

    /**
     * @brief 获取被守卫的 Span（可变引用，支持写入属性、事件与状态）
     * @return Span 的可变引用
     */
    [[nodiscard]] Span& span() noexcept {
        return m_span;
    }

    /**
     * @brief 获取被守卫的 Span
     * @return Span 的常量引用
     */
    [[nodiscard]] const Span& span() const noexcept {
        return m_span;
    }

    /**
     * @brief 检查守卫是否仍然活跃
     * @return 活跃返回 true，已结束或已移动返回 false
     */
    [[nodiscard]] bool active() const noexcept {
        return m_active;
    }

    /**
     * @brief 手动结束 Span 并恢复之前的上下文
     * @return 无返回值
     */
    void end() noexcept;

private:
    SpanGuard(Span span, detail::SavedContextToken savedToken) noexcept;

    void finish_span() noexcept;

    /**
     * @brief 恢复之前的追踪上下文
     * @return 无返回值
     */
    void restore() noexcept;

    friend SpanGuard start_span(std::string_view name);
    friend SpanGuard start_server_span(std::string_view name, const TraceContext& parent);

    Span m_span;                              ///< 被守卫的 Span
    detail::SavedContextToken m_savedToken;   ///< 零分配上下文恢复令牌
    std::string m_previousTracestate;         ///< 显式构造回退保存的 tracestate
    std::optional<SpanContext> m_previousContext; ///< 显式构造回退保存的 Span 上下文
    bool m_active{false};                     ///< 守卫是否活跃
};

/**
 * @brief 创建并激活一个新的内部 Span
 * @details 自动采样、创建 Span，设置当前线程上下文，返回 RAII 守卫。
 * @param name Span 操作名称
 * @return 守卫新创建 Span 的 SpanGuard
 */
[[nodiscard]] SpanGuard start_span(std::string_view name);

/**
 * @brief 创建并激活一个新的服务端 Span（带父上下文）
 * @details 用于服务端接收到外部请求时，从父上下文创建子 Span。
 * @param name Span 操作名称
 * @param parent 父 Span 的追踪上下文
 * @return 守卫新创建 Span 的 SpanGuard
 */
[[nodiscard]] SpanGuard start_server_span(std::string_view name, const TraceContext& parent);

} // namespace galay::tracing
