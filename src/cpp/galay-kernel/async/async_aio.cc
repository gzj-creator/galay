/**
 * @file async_aio.cc
 * @brief 基于 Linux AIO (libaio) 的异步文件操作实现
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 包含 AsyncAio 和 AioCommitAwaitable 的具体实现。
 * 管理 libaio 上下文生命周期、基于 eventfd 的完成通知，
 * 以及通过 posix_memalign 进行对齐缓冲区分配。
 */

#include "async_aio.h"

#ifdef USE_EPOLL

#include "../common/log_macro.h"
#include <unistd.h>
#include <sys/stat.h>
#include <sys/eventfd.h>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <new>
#include <utility>

namespace galay::async
{

using namespace galay::kernel;

// ============================================================================
// AioCommitAwaitable 实现
// ============================================================================

AioContext::AioContext(int max_events)
    : capacity(max_events)
{
    controller.m_handle.fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (controller.m_handle.fd < 0) {
        setup_error = errno;
        return;
    }
    if (const int result = io_setup(capacity, &queue); result < 0) {
        setup_error = -result;
    }
}

AioContext::~AioContext()
{
    if (queue) {
        if (const int result = io_destroy(queue); result < 0) {
            GALAY_KERNEL_LOG_WARN("[aio] [destroy]", "errno={}", -result);
        }
    }
    if (controller.m_handle.fd >= 0 && ::close(controller.m_handle.fd) < 0) {
        GALAY_KERNEL_LOG_WARN("[aio] [eventfd-close]", "errno={}", errno);
    }
}

void AioContext::reset_queue() noexcept
{
    // Only for an interrupted batch. io_destroy fences even uncancellable IO
    // before a stopped/error waiter may release its borrowed buffers.
    if (const int result = io_destroy(std::exchange(queue, nullptr)); result < 0) {
        setup_error = -result;
        GALAY_KERNEL_LOG_WARN("[aio] [abort]", "errno={}", setup_error);
        return;
    }
    const int result = io_setup(capacity, &queue);
    setup_error = result < 0 ? -result : 0;
}

AioCommitAwaitable::AioCommitAwaitable(std::shared_ptr<AioContext> context,
                                       std::shared_ptr<FileDescriptor> file,
                                       std::vector<struct iocb>&& pending_cbs)
{
    try {
        m_state = std::make_shared<AioBatchState>();
        static std::atomic<uint32_t> s_next_batch_gen{1};
        uint32_t batch_gen = s_next_batch_gen.fetch_add(1, std::memory_order_relaxed);
        if (batch_gen == 0) {
            batch_gen = s_next_batch_gen.fetch_add(1, std::memory_order_relaxed);
        }
        m_state->m_context = std::move(context);
        m_state->m_file = std::move(file);
        m_state->m_batch_gen = batch_gen;
        m_state->m_pending_cbs = std::move(pending_cbs);
        m_state->m_pending_count = m_state->m_pending_cbs.size();
        m_state->m_results.resize(m_state->m_pending_count);
        m_state->m_pending_ptrs.reserve(m_state->m_pending_count);
        for (size_t i = 0; i < m_state->m_pending_count; ++i) {
            auto& cb = m_state->m_pending_cbs[i];
            cb.data = reinterpret_cast<void*>(
                (static_cast<uintptr_t>(batch_gen) << 32) | static_cast<uintptr_t>(i));
            m_state->m_pending_ptrs.push_back(&cb);
        }
    } catch (const std::bad_alloc&) {
        m_state.reset();
        m_init_errno = ENOMEM;
    }
}

AioCommitAwaitable::AioCommitAwaitable(AioCommitAwaitable&& other) noexcept
    : m_state(std::move(other.m_state))
    , m_init_errno(std::exchange(other.m_init_errno, 0))
{
}

AioCommitAwaitable& AioCommitAwaitable::operator=(AioCommitAwaitable&& other) noexcept
{
    if (this != &other) {
        if (m_state) m_state->m_abandoned.store(true, std::memory_order_release);
        m_state = std::move(other.m_state);
        m_init_errno = std::exchange(other.m_init_errno, 0);
    }
    return *this;
}

AioCommitAwaitable::~AioCommitAwaitable() noexcept
{
    if (m_state) m_state->m_abandoned.store(true, std::memory_order_release);
}

std::expected<std::vector<ssize_t>, IOError> AioCommitAwaitable::await_resume()
{
    if (m_init_errno != 0) {
        const uint32_t err = std::exchange(m_init_errno, 0);
        m_state.reset();
        return std::unexpected(IOError(kNotReady, err));
    }
    auto state = std::move(m_state);
    if (!state) return std::vector<ssize_t>{};
    return std::move(state->m_result);
}

AsyncAio::AsyncAio(int max_events)
{
    try {
        m_context = std::make_shared<AioContext>(max_events);
    } catch (const std::bad_alloc&) {
        m_context.reset();
    }
}

AsyncAio::AsyncAio(AsyncAio&& other) noexcept
    : m_context(std::move(other.m_context))
    , m_file(std::move(other.m_file))
    , m_pending_cbs(std::move(other.m_pending_cbs))
    , m_pending_error(std::exchange(other.m_pending_error, 0))
{
}

AsyncAio& AsyncAio::operator=(AsyncAio&& other) noexcept
{
    if (this != &other) {
        m_context = std::move(other.m_context);
        m_file = std::move(other.m_file);
        m_pending_cbs = std::move(other.m_pending_cbs);
        m_pending_error = std::exchange(other.m_pending_error, 0);
    }
    return *this;
}

/**
 * @brief 以从指定模式派生的 O_DIRECT 标志打开文件
 *
 * @param path 文件系统路径
 * @param mode 期望的打开模式（Read、Write、ReadWrite）
 * @param permissions 文件创建权限（默认 0644）
 * @return 成功返回 void；已持有打开的 fd 时返回 kAlreadyOpen，
 *         打开失败返回带 kOpenFailed 的 IOError，两种失败均不改动现有 fd
 */
std::expected<void, IOError> AsyncAio::open(const std::string& path, AioOpenMode mode, int permissions)
{
    if (is_valid()) return std::unexpected(IOError(kAlreadyOpen, 0));
    if (!m_context) return std::unexpected(IOError(kClosed, EBADF));
    std::shared_ptr<FileDescriptor> file;
    try {
        file = std::make_shared<FileDescriptor>();
    } catch (const std::bad_alloc&) {
        return std::unexpected(IOError(kOpenFailed, ENOMEM));
    }
    if (auto opened = file->open(path.c_str(), static_cast<int>(mode), permissions); !opened) {
        return std::unexpected(opened.error());
    }
    m_file = std::move(file);
    return {};
}

/**
 * @brief 准备并入队一个异步读 iocb
 * @param buffer 对齐的目标缓冲区
 * @param length 要读取的字节数
 * @param offset 起始文件偏移量
 * @return 无返回值
 */
void AsyncAio::pre_read(char* buffer, size_t length, off_t offset)
{
    if (m_pending_error != 0) {
        return;
    }
    struct iocb cb;
    std::memset(&cb, 0, sizeof(cb));
    io_prep_pread(&cb, handle().fd, buffer, length, offset);
    if (m_context) io_set_eventfd(&cb, m_context->controller.m_handle.fd);

    try {
        m_pending_cbs.push_back(cb);
    } catch (const std::bad_alloc&) {
        m_pending_error = ENOMEM;
    }
}

/**
 * @brief 准备并入队一个异步写 iocb
 * @param buffer 对齐的源缓冲区
 * @param length 要写入的字节数
 * @param offset 起始文件偏移量
 * @return 无返回值
 */
void AsyncAio::pre_write(const char* buffer, size_t length, off_t offset)
{
    if (m_pending_error != 0) {
        return;
    }
    struct iocb cb;
    std::memset(&cb, 0, sizeof(cb));
    io_prep_pwrite(&cb, handle().fd, const_cast<char*>(buffer), length, offset);
    if (m_context) io_set_eventfd(&cb, m_context->controller.m_handle.fd);

    try {
        m_pending_cbs.push_back(cb);
    } catch (const std::bad_alloc&) {
        m_pending_error = ENOMEM;
    }
}

/**
 * @brief 将多个读操作批量入队，每个转发到 pre_read
 * @param reads (buffer, length, offset) 元组向量
 * @return 无返回值
 */
void AsyncAio::pre_read_batch(const std::vector<std::tuple<char*, size_t, off_t>>& reads)
{
    for (const auto& [buffer, length, offset] : reads) {
        pre_read(buffer, length, offset);
    }
}

/**
 * @brief 将多个写操作批量入队，每个转发到 pre_write
 * @param writes (buffer, length, offset) 元组向量
 * @return 无返回值
 */
void AsyncAio::pre_write_batch(const std::vector<std::tuple<const char*, size_t, off_t>>& writes)
{
    for (const auto& [buffer, length, offset] : writes) {
        pre_write(buffer, length, offset);
    }
}

/**
 * @brief 从累积的 iocb 构建指针数组并返回提交等待体
 *
 * @details 待处理 iocb 指针的所有权转移到返回的等待体，
 * 以确保在协程挂起期间它们保持有效。
 *
 * @return AioCommitAwaitable，将提交并等待所有待处理的操作
 */
AioCommitAwaitable AsyncAio::commit()
{
    if (m_pending_error != 0) {
        const uint32_t pending_error = std::exchange(m_pending_error, 0);
        m_pending_cbs.clear();
        return AioCommitAwaitable(pending_error);
    }
    std::vector<struct iocb> committed_cbs = std::move(m_pending_cbs);
    m_pending_cbs.clear();
    return AioCommitAwaitable(m_context, m_file, std::move(committed_cbs));
}

/**
 * @brief 丢弃所有待处理但未提交的 iocb 和指针
 * @return 无返回值
 */
void AsyncAio::clear()
{
    m_pending_cbs.clear();
    m_pending_error = 0;
}

/**
 * @brief 如果文件描述符当前处于打开状态则关闭它
 * @return 无返回值
 */
void AsyncAio::close()
{
    clear();
    m_file.reset();
}

/**
 * @brief 通过 fstat 查询当前文件大小
 * @return 成功时返回文件大小（字节），失败时返回带 kStatFailed 的 IOError
 */
std::expected<size_t, IOError> AsyncAio::size() const
{
    if (!is_valid()) {
        return std::unexpected(IOError(kClosed, 0));
    }
    struct stat st;
    if (fstat(handle().fd, &st) < 0) {
        return std::unexpected(IOError(kStatFailed, errno));
    }
    return static_cast<size_t>(st.st_size);
}

/**
 * @brief 通过 fsync 将文件数据刷入稳定存储
 * @return 成功返回 void，失败返回带 kSyncFailed 的 IOError
 */
std::expected<void, IOError> AsyncAio::sync()
{
    if (!is_valid()) {
        return std::unexpected(IOError(kClosed, 0));
    }
    if (fsync(handle().fd) < 0) {
        return std::unexpected(IOError(kSyncFailed, errno));
    }
    return {};
}

/**
 * @brief 使用 posix_memalign 分配 O_DIRECT 兼容的对齐缓冲区
 *
 * @param size 缓冲区大小（字节）
 * @param alignment 对齐边界（字节，默认 512）
 * @return 指向对齐缓冲区的指针，分配失败时返回 nullptr
 */
char* AsyncAio::alloc_aligned_buffer(size_t size, size_t alignment)
{
    void* ptr = nullptr;
    if (posix_memalign(&ptr, alignment, size) != 0) {
        return nullptr;
    }
    return static_cast<char*>(ptr);
}

/**
 * @brief 释放先前由 alloc_aligned_buffer 分配的缓冲区
 * @param buffer 指向待释放缓冲区的指针
 * @return 无返回值
 */
void AsyncAio::free_aligned_buffer(char* buffer)
{
    free(buffer);
}

} // namespace galay::async

#endif // USE_EPOLL
