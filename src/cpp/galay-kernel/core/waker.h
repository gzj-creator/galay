/**
 * @file waker.h
 * @brief Task<void> 唤醒句柄
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 定义 Waker 轻量句柄；它持有 TaskRef，并可请求任务所属 scheduler
 * 恢复关联协程。IO completion callback、timeout 和其他异步事件通过它重新调度
 * 已挂起的协程。
 */

#ifndef GALAY_KERNEL_WAKER_H
#define GALAY_KERNEL_WAKER_H

#include "task_ref.h"

#include <concepts>
#include <coroutine>
#include <cstdint>

namespace galay::kernel
{

namespace detail {

/**
 * @brief C 协程恢复 token 的 hook 表。
 * @details ResumeToken 是“可请求恢复”的停泊引用，不是已经入队的 ReadyEntry。
 *          C 协程实现必须提供 retain/release，使 Waker 继续保持可拷贝语义。
 */
struct ResumeTokenHooks
{
    /**
     * @brief 返回 owner scheduler
     * @param state 状态对象
     * @return Scheduler* 指针
     */
    Scheduler* (*owner_scheduler)(void* state) noexcept = nullptr;
    /**
     * @brief 请求将协程重新放入 ready 队列
     * @param state 状态对象
     * @return 操作成功时返回 true，否则返回 false
     */
    bool (*request_resume)(void* state) noexcept = nullptr;
    /**
     * @brief 复制 token 时增加停泊引用
     * @param state 状态对象
     * @return 无返回值
     */
    void (*retain)(void* state) noexcept = nullptr;
    /**
     * @brief 销毁 token 时释放停泊引用
     * @param state 状态对象
     * @return 无返回值
     */
    void (*release)(void* state) noexcept = nullptr;
};

/**
 * @brief C 协程 ResumeToken 状态首字段。
 * @note 该结构不拥有 hooks；hooks 应指向静态生命周期表。
 */
struct ResumeTokenHeader
{
    const ResumeTokenHooks* hooks = nullptr;
};

/**
 * @brief Waker 内部使用的语言中立恢复 token。
 * @details C++ 分支保存 TaskRef 并复用 request_task_resume() 的 queued 合并语义；
 *          C 分支保存以 ResumeTokenHeader 开头的状态指针，通过 hook retain/release/request。
 */
class ResumeToken
{
public:
    ResumeToken() noexcept = default;
    explicit ResumeToken(TaskRef task) noexcept;
    static ResumeToken from_c_coroutine(void* state) noexcept;
    /**
     * @brief 构造由调用栈拥有状态的单次 C 恢复 token。
     * @param state 状态对象
     * @return 不拥有 C 协程状态的单次恢复令牌
     * @note request_resume 可立即恢复并销毁 state；请求返回后 token 不再解引用 state。
     *       仅用于 reactor 在一次 wake_up 调用期间持有的 direct C coroutine operation。
     */
    static ResumeToken from_non_owning_c_coroutine(void* state) noexcept;

    ResumeToken(const ResumeToken& other) noexcept;
    ResumeToken(ResumeToken&& other) noexcept
        : m_encoded(other.m_encoded)
    {
        other.m_encoded = 0;
    }
    ~ResumeToken()
    {
        if (m_encoded != 0) [[unlikely]] {
            release();
        }
    }

    ResumeToken& operator=(const ResumeToken& other) noexcept;
    ResumeToken& operator=(ResumeToken&& other) noexcept
    {
        if (this != &other) {
            if (m_encoded != 0) [[unlikely]] {
                release();
            }
            m_encoded = other.m_encoded;
            other.m_encoded = 0;
        }
        return *this;
    }

    bool is_valid() const noexcept { return m_encoded != 0; }
    Scheduler* scheduler() const noexcept;
    bool request_resume() noexcept;
    void wake() noexcept;

private:
    enum class Kind : uintptr_t {
        Empty,
        CppTask,
        CCoroutine,
        NonOwningCCoroutine,
    };
    static constexpr uintptr_t kKindMask = 0x3U;

    void copy_from(const ResumeToken& other) noexcept;
    void release() noexcept;
    void* state() const noexcept;
    Kind kind() const noexcept;
    const ResumeTokenHooks* coro_hooks() const noexcept;
    static uintptr_t encode(Kind kind, void* state) noexcept;

    uintptr_t m_encoded = 0;
};

}  // namespace detail

/**
 * @brief 任务唤醒器
 * @details 持有语言中立 ResumeToken，可在其他线程或回调中把关联协程重新交回所属调度器。
 */
class Waker
{
public:
    Waker() = default;  ///< 构造空 waker
    /**
     * @brief 以任务引用构造唤醒器
     * @param task 协程任务
     */
    explicit Waker(TaskRef task) noexcept
        : m_token(detail::ResumeToken(std::move(task)))
    {
    }
    /**
     * @brief 以语言中立恢复 token 构造唤醒器
     * @param token 操作令牌
     */
    explicit Waker(detail::ResumeToken token) noexcept
        : m_token(std::move(token))
    {
    }
    template <typename Promise>
    requires requires(const Promise& promise) {
        { promise.task_ref_view() } -> std::same_as<const TaskRef&>;
    }
    explicit Waker(std::coroutine_handle<Promise> handle) noexcept
        : m_token(detail::ResumeToken(handle.promise().task_ref_view()))
    {
    }
    /**
     * @brief 拷贝唤醒器，底层共享同一恢复 token
     * @param other 源对象
     */
    Waker(const Waker& other) = default;
    /**
     * @brief 移动唤醒器
     * @param waker 协程唤醒器
     */
    Waker(Waker&& waker) noexcept = default;
    /**
     * @brief 拷贝赋值唤醒器
     * @param other 源对象
     * @return 当前对象引用
     */
    Waker& operator=(const Waker& other) = default;
    /**
     * @brief 移动赋值唤醒器
     * @param other 源对象
     * @return 当前对象引用
     */
    Waker& operator=(Waker&& other) noexcept = default;

    /**
     * @brief 返回关联任务的所属调度器；无任务时返回 nullptr
     * @return Scheduler* 指针
     */
    Scheduler* get_scheduler() noexcept
    {
        return m_token.is_valid() ? m_token.scheduler() : nullptr;
    }

    [[nodiscard]] bool is_valid() const noexcept
    {
        return m_token.is_valid();
    }

    /**
     * @brief 清空内部恢复 token 并释放所持有的任务引用
     */
    void reset() noexcept
    {
        m_token = detail::ResumeToken{};
    }

    /**
     * @brief 通过 owner scheduler 的无分配入口请求恢复关联任务。
     * @return 无返回值
     * @note 重复请求、无效 token 或已完成任务是安全 no-op。有效 waiter 要求其
     *       owner scheduler 仍在运行；停止 scheduler 前必须先结束所有异步等待。
     */
    void wake_up() noexcept
    {
        if (m_token.is_valid()) {
            m_token.wake();
        }
    }

private:
    detail::ResumeToken m_token;  ///< 被唤醒的目标 token
};



} // namespace galay::kernel

#endif // GALAY_KERNEL_WAKER_H
