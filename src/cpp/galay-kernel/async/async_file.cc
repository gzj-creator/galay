/**
 * @file async_file.cc
 * @brief 协程友好的异步文件操作实现（kqueue/io_uring）
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 包含 AsyncFile 的具体实现，包括 open、read、write、close、size 和 sync。
 * 将实际的异步行为委托给 IO 调度器的可等待类型。
 */

#include "../common/defn.hpp"
#include "async_file.h"

#if defined(USE_KQUEUE) || defined(USE_IOURING)

#include "../common/log_macro.h"
#include <unistd.h>
#include <sys/stat.h>
#include <cerrno>
#include <new>
#include <utility>

namespace galay::async
{

using namespace galay::kernel;

/**
 * @brief 默认构造函数；以无效句柄初始化 IO 控制器
 */
AsyncFile::AsyncFile()
{
    try {
        m_controller = std::make_unique<IOController>(GHandle::invalid());
    } catch (const std::bad_alloc&) {
        m_controller.reset();
    }
}

/**
 * @brief 析构函数；关闭仍由对象持有的文件
 */
AsyncFile::~AsyncFile()
{
    release_owned_handle();
}

void AsyncFile::release_owned_handle() noexcept
{
    if (m_controller && m_controller->m_handle != GHandle::invalid()) {
        const int fd = std::exchange(m_controller->m_handle, GHandle::invalid()).fd;
        if (galay_close(fd) != 0) {
            const int close_error = errno;
            GALAY_KERNEL_LOG_ERROR("[kernel] [async_file] [close]",
                                   "fd={} errno={}", fd, close_error);
        }
    }
}

/**
 * @brief 移动构造函数；转移 IO 控制器
 * @param other 被移动的对象
 */
AsyncFile::AsyncFile(AsyncFile&& other) noexcept
    : m_controller(std::move(other.m_controller))
{
}

/**
 * @brief 移动赋值运算符；关闭当前句柄后再转移
 * @param other 被移动的对象
 * @return 当前对象的引用
 */
AsyncFile& AsyncFile::operator=(AsyncFile&& other) noexcept
{
    if (this != &other) {
        release_owned_handle();
        m_controller = std::move(other.m_controller);
    }
    return *this;
}

/**
 * @brief 以指定模式和给定路径打开文件
 *
 * @param path 文件系统路径
 * @param mode 从 FileOpenMode 派生的打开模式
 * @param permissions 文件创建权限
 * @return 成功返回 void；已持有打开的 fd 时返回 kAlreadyOpen，
 *         打开失败返回带 kOpenFailed 的 IOError，两种失败均不改动现有 fd
 */
std::expected<void, IOError> AsyncFile::open(const std::string& path, FileOpenMode mode, int permissions)
{
    if (handle() != GHandle::invalid()) {
        return std::unexpected(IOError(kAlreadyOpen, 0));
    }
    if (!m_controller) {
        try {
            m_controller = std::make_unique<IOController>(GHandle::invalid());
        } catch (const std::bad_alloc&) {
            return std::unexpected(IOError(kOpenFailed, ENOMEM));
        }
    }
    int flags = static_cast<int>(mode);
    int fd = ::open(path.c_str(), flags, permissions);
    if (fd < 0) {
        return std::unexpected(IOError(kOpenFailed, errno));
    }
    m_controller->m_handle.fd = fd;
    return {};
}

void AsyncFile::adopt(int fd) noexcept
{
    if (!m_controller) {
        auto* ctrl = new (std::nothrow) IOController(GHandle::invalid());
        if (ctrl == nullptr) {
            if (fd >= 0) {
                (void)galay_close(fd);
            }
            return;
        }
        m_controller.reset(ctrl);
    }
    release_owned_handle();
    m_controller->m_handle.fd = fd;
}

/**
 * @brief 创建用于异步文件读取的 FileReadAwaitable
 * @param buffer 读取数据的目标缓冲区
 * @param length 要读取的字节数
 * @param offset 起始文件偏移量
 * @return 绑定到该文件 IO 控制器的 FileReadAwaitable
 */
FileReadAwaitable AsyncFile::read(char* buffer, size_t length, off_t offset)
{
    return FileReadAwaitable(m_controller.get(), buffer, length, offset);
}

/**
 * @brief 创建用于异步文件写入的 FileWriteAwaitable
 * @param buffer 源数据缓冲区
 * @param length 要写入的字节数
 * @param offset 起始文件偏移量
 * @return 绑定到该文件 IO 控制器的 FileWriteAwaitable
 */
FileWriteAwaitable AsyncFile::write(const char* buffer, size_t length, off_t offset)
{
    return FileWriteAwaitable(m_controller.get(), buffer, length, offset);
}

/**
 * @brief 创建用于异步文件关闭的 CloseAwaitable
 * @return 绑定到该文件 IO 控制器的 CloseAwaitable
 */
CloseAwaitable AsyncFile::close()
{
    return CloseAwaitable(m_controller.get());
}

/**
 * @brief 通过 fstat 查询当前文件大小
 * @return 成功时返回文件大小（字节），失败时返回带 kStatFailed 的 IOError
 */
std::expected<size_t, IOError> AsyncFile::size() const
{
    if (handle() == GHandle::invalid()) {
        return std::unexpected(IOError(kClosed, 0));
    }
    struct stat st;
    if (fstat(m_controller->m_handle.fd, &st) < 0) {
        return std::unexpected(IOError(kStatFailed, errno));
    }
    return static_cast<size_t>(st.st_size);
}

/**
 * @brief 通过 fsync 将文件数据刷入稳定存储
 * @return 成功返回 void，失败返回带 kSyncFailed 的 IOError
 */
std::expected<void, IOError> AsyncFile::sync()
{
    if (handle() == GHandle::invalid()) {
        return std::unexpected(IOError(kClosed, 0));
    }
    if (fsync(m_controller->m_handle.fd) < 0) {
        return std::unexpected(IOError(kSyncFailed, errno));
    }
    return {};
}

} // namespace galay::async

#endif // USE_KQUEUE || USE_IOURING
