/**
 * @file async_aio.h
 * @brief 基于 Linux AIO (libaio) 的异步文件操作
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 通过 Linux libaio 接口和 O_DIRECT 提供协程友好的异步文件 I/O。
 * 所有缓冲区必须正确对齐。操作通过 pre_read/pre_write 累积，
 * 并通过 commit() 批量提交，commit() 返回一个可等待对象，会挂起调用协程，
 * 直到内核完成所有已提交的 I/O 请求。
 *
 * 仅在使用 USE_EPOLL 编译时可用。
 */

#ifndef GALAY_KERNEL_ASYNC_AIO_H
#define GALAY_KERNEL_ASYNC_AIO_H

#ifdef USE_EPOLL

#include "../core/io_scheduler.hpp"
#include "../core/waker.h"
#include "../common/error.h"
#include <cerrno>
#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>
#include <fcntl.h>
#include <libaio.h>

namespace galay::async
{

struct AioBatchState {
    galay::kernel::IOController* m_controller = nullptr;
    galay::kernel::Scheduler* m_scheduler = nullptr;
    io_context_t m_aio_ctx = nullptr;
    int m_event_fd = -1;
    uint32_t m_batch_gen = 0;
    std::vector<struct iocb> m_pending_cbs;
    std::vector<struct iocb*> m_pending_ptrs;
    size_t m_pending_count = 0;
    size_t m_submitted_count = 0;
    size_t m_completed_count = 0;
    galay::kernel::Waker m_waker;
    std::vector<ssize_t> m_results;
    std::expected<std::vector<ssize_t>, galay::kernel::IOError> m_result;
    bool m_registered = false;

    int submit_remaining() noexcept {
        while (m_submitted_count < m_pending_count) {
            const long left = static_cast<long>(m_pending_count - m_submitted_count);
            const int ret = io_submit(m_aio_ctx, left, m_pending_ptrs.data() + m_submitted_count);
            if (ret > 0) {
                m_submitted_count += static_cast<size_t>(ret);
                continue;
            }
            if (ret == -EINTR) {
                continue;
            }
            if (ret == -EAGAIN && m_submitted_count > 0) {
                return 0;
            }
            return ret < 0 ? ret : -EAGAIN;
        }
        return 0;
    }

    void cancel_in_flight() noexcept {
        if (m_aio_ctx == nullptr || m_completed_count >= m_submitted_count) {
            return;
        }
        for (size_t i = 0; i < m_submitted_count; ++i) {
            struct io_event ev{};
            (void)io_cancel(m_aio_ctx, &m_pending_cbs[i], &ev);
        }
        struct io_event drain_evs[32];
        timespec zero_ts{0, 0};
        while (io_getevents(m_aio_ctx, 0, 32, drain_evs, &zero_ts) > 0) {
        }
        if (m_event_fd >= 0) {
            uint64_t counter = 0;
            // Best-effort nonblocking drain of stale eventfd notifications after cancellation.
            const ssize_t drained = ::read(m_event_fd, &counter, sizeof(counter));
            (void)drained;
        }
    }

    void unregister_if_needed() noexcept {
        if (!m_registered || m_controller == nullptr) {
            m_registered = false;
            m_waker.reset();
            return;
        }
        m_registered = false;
        if (m_controller->m_awaitable[galay::kernel::IOController::READ] == this) {
            if (m_scheduler != nullptr &&
                m_scheduler->type() == galay::kernel::kIOScheduler &&
                galay::kernel::detail::current_scheduler() == m_scheduler) {
                auto* io_scheduler =
                    static_cast<galay::kernel::IOSchedulerBackend*>(m_scheduler);
                if (io_scheduler->remove(m_controller, galay::kernel::IOController::READ) < 0) {
                    // 后端已记录移除错误；继续清理 awaitable 指针防悬垂。
                }
            }
            m_controller->remove_awaitable(::IOEventType::AIO);
        }
        cancel_in_flight();
        m_waker.reset();
    }
};
/**
 * @brief AIO 文件打开模式
 * @details 基于 `O_DIRECT` 打开文件，要求调用方使用对齐缓冲区。
 */
/**
 * @brief AIO 操作的文件打开模式
 *
 * @details 所有模式均强制使用 O_DIRECT；调用方必须使用对齐缓冲区
 * （参见 alloc_aligned_buffer）。
 */
enum class AioOpenMode : int {
    Read      = O_RDONLY | O_DIRECT,  ///< 只读直通模式
    Write     = O_WRONLY | O_CREAT | O_DIRECT,  ///< 只写直通模式，必要时创建文件
    ReadWrite = O_RDWR | O_CREAT | O_DIRECT,  ///< 读写直通模式，必要时创建文件
};

/**
 * @brief AsyncAio 前向声明
 */
class AsyncAio;

/**
 * @brief AIO 提交结果的可等待对象
 */
struct AioCommitAwaitable {
    /**
     * @brief 构造批量 AIO 提交等待体
     * @param controller 关联的 IO 控制器
     * @param aio_ctx libaio 上下文
     * @param event_fd 用于完成通知的 eventfd
     * @param pending_cbs 本次待提交的 iocb 对象集合，所有权转移到等待体以防挂起期悬垂
     */
    AioCommitAwaitable(galay::kernel::IOController* controller,
                       io_context_t aio_ctx, int event_fd,
                       std::vector<struct iocb>&& pending_cbs);

    AioCommitAwaitable(AioCommitAwaitable&& other) noexcept;
    AioCommitAwaitable& operator=(AioCommitAwaitable&& other) noexcept;
    ~AioCommitAwaitable() noexcept;

private:
    AioCommitAwaitable(const AioCommitAwaitable&) = delete;
    AioCommitAwaitable& operator=(const AioCommitAwaitable&) = delete;

public:
    /**
     * @brief 检查是否可以避免挂起
     * @return 如果没有待提交的操作则返回 true
     */
    bool await_ready() { return !m_state || m_state->m_pending_count == 0; }

    /**
     * @brief 提交所有待处理的 AIO 操作，并可选择挂起协程
     *
     * @details 通过 io_submit 提交 iocb，将 eventfd 注册到 IO 调度器以接收完成通知，
     * 并挂起调用者。
     *
     * @tparam Promise 协程 promise 类型
     * @param handle 当前协程句柄
     * @return 如果协程被挂起则返回 true，如果应立即恢复则返回 false
     */
    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle);

    /**
     * @brief 获取批量 AIO 提交的结果
     * @return 成功时返回每个操作的返回值向量，失败时返回 IOError
     */
    std::expected<std::vector<ssize_t>, galay::kernel::IOError> await_resume();

    std::shared_ptr<AioBatchState> m_state;  ///< 引用计数批次状态，保证挂起协程提前销毁不产生悬垂指针
    galay::kernel::IOController* m_controller = nullptr;  ///< 关联的 IO 控制器
    io_context_t m_aio_ctx = nullptr;  ///< libaio 上下文
    int m_event_fd = -1;  ///< 完成通知用 eventfd
    size_t m_pending_count = 0;  ///< 本次需要提交的操作数
    galay::kernel::Waker m_waker;  ///< 完成后恢复提交协程的唤醒器
    std::expected<std::vector<ssize_t>, galay::kernel::IOError> m_result;  ///< 同步短路结果
};

/**
 * @brief Linux AIO 风格的异步文件操作
 *
 * 使用方式:
 *   AsyncAio file(scheduler);
 *   file.open("test.txt", AioOpenMode::Read);
 *
 *   // 准备多个操作
 *   file.pre_read(buf1, len1, offset1);
 *   file.pre_read(buf2, len2, offset2);
 *
 *   // 批量提交并等待完成
 *   auto results = co_await file.commit();
 */
/**
 * @brief Linux AIO 文件，用于批量异步 I/O 操作
 *
 * @details 通过 pre_read/pre_write 累积读/写操作，然后通过 commit() 单次批量提交。
 * 使用 libaio 和 eventfd 通过 IO 调度器进行完成通知。
 *
 * @note 所有 I/O 操作均需要 O_DIRECT 对齐的缓冲区。
 * @note 仅在使用 USE_EPOLL 编译时可用。
 */
class AsyncAio
{
public:
    /**
     * @brief 构造 AsyncAio，指定 AIO 队列深度
     * @param max_events 最大并发 AIO 事件数（默认 64）
     */
    AsyncAio(int max_events = 64);

    /**
     * @brief 析构函数；关闭文件并销毁 AIO 上下文
     */
    ~AsyncAio();

    AsyncAio(const AsyncAio&) = delete;
    AsyncAio& operator=(const AsyncAio&) = delete;

    /**
     * @brief 移动构造函数；转移所有资源的所有权
     * @param other 被移动的对象；移动后处于无效状态
     */
    AsyncAio(AsyncAio&& other) noexcept;

    /**
     * @brief 移动赋值运算符；先释放当前资源再转移
     * @param other 被移动的对象
     * @return 当前对象的引用
     */
    AsyncAio& operator=(AsyncAio&& other) noexcept;

    /**
     * @brief 以指定模式打开文件（强制使用 O_DIRECT）
     *
     * @param path 目标文件的文件系统路径
     * @param mode 打开模式（Read、Write 或 ReadWrite）
     * @param permissions 文件创建权限（默认 0644）
     * @return 成功返回 void，失败返回 IOError
     *
     * @note 若对象已持有文件，成功打开后会关闭并替换旧 fd；打开失败时保留旧 fd。
     * @note 后续所有 I/O 操作均需要缓冲区对齐
     */
    std::expected<void, galay::kernel::IOError> open(
        const std::string& path,
        AioOpenMode mode,
        int permissions = 0644);

    /**
     * @brief 入队一个异步读操作
     * @param buffer 目标缓冲区；必须 O_DIRECT 对齐
     * @param length 要读取的字节数
     * @param offset 文件偏移量（字节）
     * @return 无返回值
     */
    void pre_read(char* buffer, size_t length, off_t offset);

    /**
     * @brief 入队一个异步写操作
     * @param buffer 源缓冲区；必须 O_DIRECT 对齐
     * @param length 要写入的字节数
     * @param offset 文件偏移量（字节）
     * @return 无返回值
     */
    void pre_write(const char* buffer, size_t length, off_t offset);

    /**
     * @brief 批量入队多个读操作
     * @param reads (buffer, length, offset) 元组向量
     * @return 无返回值
     */
    void pre_read_batch(const std::vector<std::tuple<char*, size_t, off_t>>& reads);

    /**
     * @brief 批量入队多个写操作
     * @param writes (buffer, length, offset) 元组向量
     * @return 无返回值
     */
    void pre_write_batch(const std::vector<std::tuple<const char*, size_t, off_t>>& writes);

    /**
     * @brief 提交所有累积的操作并返回一个可等待对象
     * @return AioCommitAwaitable，会挂起直到所有操作完成
     *
     * @note 待处理 iocb 的所有权转移到可等待对象
     */
    AioCommitAwaitable commit();

    /**
     * @brief 丢弃所有已累积但未提交的操作
     * @return 无返回值
     */
    void clear();

    /**
     * @brief 关闭文件描述符（不销毁 AIO 上下文）
     * @return 无返回值
     */
    void close();

    /**
     * @brief 获取底层文件句柄
     * @return 当前的 GHandle
     */
    GHandle handle() const { return m_handle; }

    /**
     * @brief 检查文件当前是否已打开且有效
     * @return 如果文件描述符有效则返回 true
     */
    bool is_valid() const { return m_handle.fd >= 0; }

    /**
     * @brief 获取当前文件大小
     * @return 成功时返回文件大小（字节），失败时返回 IOError
     */
    std::expected<size_t, galay::kernel::IOError> size() const;

    /**
     * @brief 将文件数据刷入稳定存储
     * @return 成功返回 void，失败返回 IOError
     */
    std::expected<void, galay::kernel::IOError> sync();

    /**
     * @brief 分配 O_DIRECT 操作的对齐缓冲区
     * @param size 缓冲区大小（字节）
     * @param alignment 对齐边界（默认 512）
     * @return 指向对齐缓冲区的指针，失败时返回 nullptr
     */
    static char* alloc_aligned_buffer(size_t size, size_t alignment = 512);

    /**
     * @brief 释放先前由 alloc_aligned_buffer 分配的缓冲区
     * @param buffer 指向待释放缓冲区的指针
     * @return 无返回值
     */
    static void free_aligned_buffer(char* buffer);

    /**
     * @brief 获取内部 IO 控制器（用于高级操作）
     * @return IOController 指针
     */
    galay::kernel::IOController* get_controller() { return m_controller.get(); }

private:
    GHandle m_handle;  ///< 当前文件句柄
    std::unique_ptr<galay::kernel::IOController> m_controller;  ///< 批量提交完成通知使用的 IO 控制器

    io_context_t m_aio_ctx;  ///< libaio 上下文
    int m_event_fd;  ///< 完成通知 eventfd
    int m_max_events;  ///< libaio 队列深度上限

    std::vector<struct iocb> m_pending_cbs;  ///< 待提交操作对象集合
    std::vector<struct iocb*> m_pending_ptrs;  ///< 指向 m_pending_cbs 的提交指针数组
};

} // namespace galay::async

namespace galay::async {

template <typename Promise>
inline bool AioCommitAwaitable::await_suspend(std::coroutine_handle<Promise> handle)
{
    m_waker = galay::kernel::Waker(handle);

    if (!m_state || m_pending_count == 0) {
        m_result = std::vector<ssize_t>{};
        return false;
    }

    auto scheduler = m_waker.get_scheduler();
    if (scheduler == nullptr || scheduler->type() != galay::kernel::kIOScheduler) {
        m_result = std::unexpected(
            galay::kernel::IOError(galay::kernel::kNotRunningOnIOScheduler, 0));
        return false;
    }
    if (m_controller == nullptr || !m_aio_ctx || m_event_fd < 0) {
        m_result = std::unexpected(
            galay::kernel::IOError(galay::kernel::kParamInvalid, EINVAL));
        return false;
    }

    auto* io_scheduler = static_cast<galay::kernel::IOSchedulerBackend*>(scheduler);
    auto batch_state = m_state;
    batch_state->m_controller = m_controller;
    batch_state->m_scheduler = scheduler;
    batch_state->m_waker = m_waker;
    batch_state->m_completed_count = 0;

    m_controller->m_handle.fd = m_event_fd;
    if (!m_controller->fill_awaitable(::IOEventType::AIO, batch_state.get())) {
        batch_state->m_waker.reset();
        m_result = std::unexpected(
            galay::kernel::IOError(galay::kernel::kParamInvalid, EINVAL));
        return false;
    }
    batch_state->m_registered = true;
    const int add_ret = io_scheduler->add_file_read(m_controller);
    if (add_ret < 0) {
        batch_state->unregister_if_needed();
        const uint32_t sys_code = (add_ret != -1)
            ? static_cast<uint32_t>(-add_ret)
            : static_cast<uint32_t>(errno);
        m_result = std::unexpected(
            galay::kernel::IOError(galay::kernel::kReadFailed, sys_code));
        return false;
    }

    const auto rollback_registration = [&]() -> int {
        const int remove_ret = io_scheduler->remove(m_controller, galay::kernel::IOController::READ);
        batch_state->m_registered = false;
        if (m_controller->m_awaitable[galay::kernel::IOController::READ] == batch_state.get()) {
            m_controller->remove_awaitable(::IOEventType::AIO);
        }
        batch_state->m_waker.reset();
        return remove_ret;
    };

    // Purge any stale events left in shared aio_ctx from an earlier cancelled commit.
    {
        struct io_event stale_evs[32];
        timespec zero_ts{0, 0};
        while (io_getevents(m_aio_ctx, 0, 32, stale_evs, &zero_ts) > 0) {
        }
        uint64_t stale_cnt = 0;
        const ssize_t drained = ::read(m_event_fd, &stale_cnt, sizeof(stale_cnt));
        (void)drained;
    }

    batch_state->m_submitted_count = 0;
    batch_state->m_results.assign(batch_state->m_pending_count, 0);
    const int ret = batch_state->submit_remaining();
    if (ret < 0) {
        batch_state->cancel_in_flight();
        const int remove_ret = rollback_registration();
        const uint32_t submit_sys_code = static_cast<uint32_t>(-ret);
        const uint32_t sys_code = (submit_sys_code != 0 || remove_ret >= 0)
            ? submit_sys_code
            : ((remove_ret != -1) ? static_cast<uint32_t>(-remove_ret) : static_cast<uint32_t>(errno));
        m_result = std::unexpected(
            galay::kernel::IOError(galay::kernel::kWriteFailed, sys_code));
        return false;
    }
    return true;
}

} // namespace galay::async

#endif // USE_EPOLL

#endif // GALAY_KERNEL_ASYNC_AIO_H
