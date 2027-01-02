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

#include "../common/kernel_config.h"

#ifdef USE_EPOLL

#include "../core/io_scheduler.hpp"
#include "../core/waker.h"
#include "../common/error.h"
#include "../common/file_descriptor.h"
#include <atomic>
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

// The eventfd and libaio queue have a single consumer. Committed batches
// keep both resources alive independently of the AsyncAio facade.
struct AioContext {
    explicit AioContext(int max_events);
    ~AioContext();
    void reset_queue() noexcept;

    galay::kernel::IOController controller{GHandle::invalid()};
    io_context_t queue = nullptr;
    int setup_error = 0;
    int capacity;
    std::atomic<bool> busy{false};
};

struct AioBatchState {
    std::shared_ptr<AioContext> m_context;
    std::shared_ptr<galay::kernel::FileDescriptor> m_file;
    // Only the IO owner publishes and consumes this registration reference.
    // Foreign destructors may abandon the result but cannot deregister IO.
    std::shared_ptr<AioBatchState> m_registration;
    std::atomic<bool> m_abandoned{false};
    io_context_t m_aio_ctx = nullptr;
    uint32_t m_batch_gen = 0;
    std::vector<struct iocb> m_pending_cbs;
    std::vector<struct iocb*> m_pending_ptrs;
    size_t m_pending_count = 0;
    size_t m_submitted_count = 0;
    size_t m_completed_count = 0;
    galay::kernel::Waker m_waker;
    std::vector<ssize_t> m_results;
    std::expected<std::vector<ssize_t>, galay::kernel::IOError> m_result;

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
            if (ret == -EAGAIN && m_submitted_count > m_completed_count) {
                return 0;
            }
            return ret < 0 ? ret : -EAGAIN;
        }
        return 0;
    }
};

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

private:
    friend class AsyncAio;
    explicit AioCommitAwaitable(uint32_t init_errno) noexcept
        : m_init_errno(init_errno) {}
    AioCommitAwaitable(std::shared_ptr<AioContext> context,
                       std::shared_ptr<galay::kernel::FileDescriptor> file,
                       std::vector<struct iocb>&& pending_cbs);

    std::shared_ptr<AioBatchState> m_state;
    uint32_t m_init_errno = 0;
};

/**
 * @brief Linux AIO 风格的异步文件操作
 *
 * 使用方式:
 *   AsyncAio file;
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
    ~AsyncAio() = default;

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
     * @note 若已打开文件则返回 kAlreadyOpen，保持原文件不变。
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
     * @note 等待体持有文件和队列。缓冲区由调用方持有至 IO 完成；同一队列只允许一个在途批次。
     */
    AioCommitAwaitable commit();

    /**
     * @brief 丢弃所有已累积但未提交的操作
     * @return 无返回值
     */
    void clear();

    /**
     * @brief 丢弃未提交操作并释放文件，已提交批次独立持有文件至完成
     * @return 无返回值
     */
    void close();

    /**
     * @brief 获取底层文件句柄
     * @return 当前的 GHandle
     */
    GHandle handle() const { return m_file ? GHandle{.fd = m_file->get()} : GHandle::invalid(); }

    /**
     * @brief 检查文件当前是否已打开且有效
     * @return 如果文件描述符有效则返回 true
     */
    bool is_valid() const { return m_file && m_file->valid(); }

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
    galay::kernel::IOController* get_controller() { return m_context ? &m_context->controller : nullptr; }

private:
    std::shared_ptr<AioContext> m_context;
    std::shared_ptr<galay::kernel::FileDescriptor> m_file;
    std::vector<struct iocb> m_pending_cbs;
    uint32_t m_pending_error = 0;
};

} // namespace galay::async

namespace galay::async {

template <typename Promise>
inline bool AioCommitAwaitable::await_suspend(std::coroutine_handle<Promise> handle)
{
    if (await_ready()) return false;
    auto& state = *m_state;
    auto fail = [&](galay::kernel::IOError error) {
        state.m_result = std::unexpected(error);
        return false;
    };
    galay::kernel::Waker waker(handle);
    auto* scheduler = waker.get_scheduler();
    if (scheduler == nullptr || scheduler->type() != galay::kernel::kIOScheduler ||
        galay::kernel::detail::current_scheduler() != scheduler) {
        return fail(galay::kernel::IOError(galay::kernel::kNotRunningOnIOScheduler, 0));
    }
    if (!state.m_context || !state.m_file) {
        return fail(galay::kernel::IOError(galay::kernel::kClosed, EBADF));
    }
    auto& context = *state.m_context;
    if (context.busy.exchange(true, std::memory_order_acquire)) {
        return fail(galay::kernel::IOError(galay::kernel::kNotReady, EBUSY));
    }
    if (!context.queue || context.controller.m_handle.fd < 0) {
        const auto error = context.setup_error;
        context.busy.store(false, std::memory_order_release);
        return fail(galay::kernel::IOError(galay::kernel::kNotReady, error));
    }

    auto* owner = static_cast<galay::kernel::IOSchedulerBackend*>(scheduler);
    state.m_aio_ctx = context.queue;
    state.m_waker = std::move(waker);
    state.m_registration = m_state;
    const int registered = owner->add_aio(&context.controller, &state);
    if (registered < 0) {
        state.m_registration.reset();
        state.m_waker.reset();
        context.busy.store(false, std::memory_order_release);
        return fail(galay::kernel::IOError(galay::kernel::kReadFailed, -registered));
    }
    const int submitted = state.submit_remaining();
    if (submitted < 0) {
        state.m_result = std::unexpected(galay::kernel::IOError(galay::kernel::kWriteFailed, -submitted));
        // Finish any partial submission before returning the borrowed buffers.
        if (state.m_submitted_count == 0) {
            owner->detach_aio(&context.controller).reset();
            return false;
        }
    }
    return true;
}

} // namespace galay::async

#endif // USE_EPOLL

#endif // GALAY_KERNEL_ASYNC_AIO_H
