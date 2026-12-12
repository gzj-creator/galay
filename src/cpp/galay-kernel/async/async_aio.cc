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

#include "../core/epoll_scheduler.h"
#include <unistd.h>
#include <sys/stat.h>
#include <sys/eventfd.h>
#include <cerrno>
#include <cstdlib>
#include <cstring>

namespace galay::async
{

using namespace galay::kernel;

// ============================================================================
// AioCommitAwaitable 实现
// ============================================================================

/**
 * @brief 构造批量 AIO 提交等待体
 *
 * @param controller 用于事件注册的 IO 控制器
 * @param aio_ctx libaio 上下文句柄
 * @param event_fd 用于完成通知的 eventfd
 * @param pending_ptrs 所有权转移的待提交 iocb 指针集合
 * @param pending_count 实际提交的操作数
 */
AioCommitAwaitable::AioCommitAwaitable(IOController* controller,
                                       io_context_t aio_ctx, int event_fd,
                                       std::vector<struct iocb>&& pending_cbs)
    : m_state(std::make_shared<AioBatchState>())
    , m_controller(controller)
    , m_aio_ctx(aio_ctx)
    , m_event_fd(event_fd)
    , m_pending_count(pending_cbs.size())
{
    static std::atomic<uint32_t> s_next_batch_gen{1};
    uint32_t batch_gen = s_next_batch_gen.fetch_add(1, std::memory_order_relaxed);
    if (batch_gen == 0) {
        batch_gen = s_next_batch_gen.fetch_add(1, std::memory_order_relaxed);
    }
    m_state->m_controller = controller;
    m_state->m_aio_ctx = aio_ctx;
    m_state->m_event_fd = event_fd;
    m_state->m_batch_gen = batch_gen;
    m_state->m_pending_cbs = std::move(pending_cbs);
    m_state->m_pending_count = m_state->m_pending_cbs.size();
    m_state->m_pending_ptrs.reserve(m_state->m_pending_count);
    for (size_t i = 0; i < m_state->m_pending_count; ++i) {
        auto& cb = m_state->m_pending_cbs[i];
        cb.data = reinterpret_cast<void*>(
            (static_cast<uintptr_t>(batch_gen) << 32) | static_cast<uintptr_t>(i));
        m_state->m_pending_ptrs.push_back(&cb);
    }
}

AioCommitAwaitable::AioCommitAwaitable(AioCommitAwaitable&& other) noexcept
    : m_state(std::move(other.m_state))
    , m_controller(std::exchange(other.m_controller, nullptr))
    , m_aio_ctx(std::exchange(other.m_aio_ctx, nullptr))
    , m_event_fd(std::exchange(other.m_event_fd, -1))
    , m_pending_count(std::exchange(other.m_pending_count, 0))
    , m_waker(std::move(other.m_waker))
    , m_result(std::move(other.m_result))
{
}

AioCommitAwaitable& AioCommitAwaitable::operator=(AioCommitAwaitable&& other) noexcept
{
    if (this != &other) {
        if (m_state) {
            m_state->unregister_if_needed();
        }
        m_state = std::move(other.m_state);
        m_controller = std::exchange(other.m_controller, nullptr);
        m_aio_ctx = std::exchange(other.m_aio_ctx, nullptr);
        m_event_fd = std::exchange(other.m_event_fd, -1);
        m_pending_count = std::exchange(other.m_pending_count, 0);
        m_waker = std::move(other.m_waker);
        m_result = std::move(other.m_result);
    }
    return *this;
}

AioCommitAwaitable::~AioCommitAwaitable() noexcept
{
    if (m_state) {
        m_state->unregister_if_needed();
    }
}

/**
 * @brief 将聚合提交结果返回给等待的协程
 * @return 成功时返回每个操作的结果向量，失败时返回 IOError
 */
std::expected<std::vector<ssize_t>, IOError> AioCommitAwaitable::await_resume()
{
    if (m_state) {
        m_state->unregister_if_needed();
        if (m_state->m_completed_count > 0 || !m_state->m_result.has_value()) {
            return std::move(m_state->m_result);
        }
        if (m_pending_count == 0) {
            return std::vector<ssize_t>{};
        }
    }
    return std::move(m_result);
}

// ============================================================================
// AsyncAio 实现
// ============================================================================

/**
 * @brief 构造 AsyncAio 并初始化 libaio 上下文和 eventfd
 * @param max_events 最大并发 AIO 事件数
 */
AsyncAio::AsyncAio(int max_events)
    : m_handle(GHandle::invalid())
    , m_controller(std::make_unique<IOController>(GHandle::invalid()))
    , m_aio_ctx(0)
    , m_event_fd(-1)
    , m_max_events(max_events)
{
    // 创建 AIO context
    if (io_setup(max_events, &m_aio_ctx) < 0) {
        m_aio_ctx = 0;
    }

    // 创建 eventfd 用于通知
    m_event_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
}

/**
 * @brief 析构函数；关闭文件、销毁 AIO 上下文并关闭 eventfd
 */
AsyncAio::~AsyncAio()
{
    close();
    if (m_aio_ctx) {
        io_destroy(m_aio_ctx);
    }
    if (m_event_fd >= 0) {
        ::close(m_event_fd);
    }
}

/**
 * @brief 移动构造函数；转移所有资源，使源对象无效
 * @param other 被移动的对象
 */
AsyncAio::AsyncAio(AsyncAio&& other) noexcept
    : m_handle(other.m_handle)
    , m_controller(std::move(other.m_controller))
    , m_aio_ctx(other.m_aio_ctx)
    , m_event_fd(other.m_event_fd)
    , m_max_events(other.m_max_events)
    , m_pending_cbs(std::move(other.m_pending_cbs))
    , m_pending_ptrs(std::move(other.m_pending_ptrs))
{
    other.m_handle = GHandle::invalid();
    other.m_aio_ctx = 0;
    other.m_event_fd = -1;
    // FIX: 创建新的 controller 给 moved-from 对象
    other.m_controller = std::make_unique<IOController>(GHandle::invalid());
}

/**
 * @brief 移动赋值运算符；先释放当前资源再转移
 * @param other 被移动的对象
 * @return 当前对象的引用
 */
AsyncAio& AsyncAio::operator=(AsyncAio&& other) noexcept
{
    if (this != &other) {
        close();
        if (m_aio_ctx) {
            io_destroy(m_aio_ctx);
        }
        if (m_event_fd >= 0) {
            ::close(m_event_fd);
        }

        m_handle = other.m_handle;
        m_controller = std::move(other.m_controller);
        m_aio_ctx = other.m_aio_ctx;
        m_event_fd = other.m_event_fd;
        m_max_events = other.m_max_events;
        m_pending_cbs = std::move(other.m_pending_cbs);
        m_pending_ptrs = std::move(other.m_pending_ptrs);

        other.m_handle = GHandle::invalid();
        other.m_aio_ctx = 0;
        other.m_event_fd = -1;
        // FIX: 创建新的 controller 给 moved-from 对象
        other.m_controller = std::make_unique<IOController>(GHandle::invalid());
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
    if (m_handle.fd >= 0) {
        return std::unexpected(IOError(kAlreadyOpen, 0));
    }
    int flags = static_cast<int>(mode);
    int fd = ::open(path.c_str(), flags, permissions);
    if (fd < 0) {
        return std::unexpected(IOError(kOpenFailed, errno));
    }
    m_handle.fd = fd;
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
    struct iocb cb;
    std::memset(&cb, 0, sizeof(cb));
    io_prep_pread(&cb, m_handle.fd, buffer, length, offset);
    io_set_eventfd(&cb, m_event_fd);

    m_pending_cbs.push_back(cb);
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
    struct iocb cb;
    std::memset(&cb, 0, sizeof(cb));
    io_prep_pwrite(&cb, m_handle.fd, const_cast<char*>(buffer), length, offset);
    io_set_eventfd(&cb, m_event_fd);

    m_pending_cbs.push_back(cb);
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
    m_pending_ptrs.clear();
    std::vector<struct iocb> committed_cbs = std::move(m_pending_cbs);
    m_pending_cbs.clear();
    return AioCommitAwaitable(m_controller.get(), m_aio_ctx, m_event_fd, std::move(committed_cbs));
}

/**
 * @brief 丢弃所有待处理但未提交的 iocb 和指针
 * @return 无返回值
 */
void AsyncAio::clear()
{
    m_pending_cbs.clear();
    m_pending_ptrs.clear();
}

/**
 * @brief 如果文件描述符当前处于打开状态则关闭它
 * @return 无返回值
 */
void AsyncAio::close()
{
    if (m_handle.fd >= 0) {
        ::close(m_handle.fd);
        m_handle = GHandle::invalid();
    }
}

/**
 * @brief 通过 fstat 查询当前文件大小
 * @return 成功时返回文件大小（字节），失败时返回带 kStatFailed 的 IOError
 */
std::expected<size_t, IOError> AsyncAio::size() const
{
    if (m_handle == GHandle::invalid()) {
        return std::unexpected(IOError(kClosed, 0));
    }
    struct stat st;
    if (fstat(m_handle.fd, &st) < 0) {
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
    if (m_handle == GHandle::invalid()) {
        return std::unexpected(IOError(kClosed, 0));
    }
    if (fsync(m_handle.fd) < 0) {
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
