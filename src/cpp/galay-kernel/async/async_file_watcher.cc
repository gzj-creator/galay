/**
 * @file async_file_watcher.cc
 * @brief 异步文件和目录变更监控实现
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details AsyncFileWatcher 的平台特定实现：
 * - Linux (io_uring/epoll)：使用 inotify 进行事件监控
 * - macOS (kqueue)：使用文件描述符和 EVFILT_VNODE
 *
 * 包含在 Linux 上将通用 FileWatchEvent 位掩码转换为平台原生 inotify 掩码的辅助函数。
 */

#include "async_file_watcher.h"
#include "../common/defn.hpp"

#if defined(USE_IOURING) || defined(USE_EPOLL) || defined(USE_KQUEUE)

#include <unistd.h>
#include <fcntl.h>
#include <cerrno>
#include <new>

#if defined(USE_IOURING) || defined(USE_EPOLL)
#include <sys/inotify.h>
#elif defined(USE_KQUEUE)
#include "../core/io_engine.h"
#endif

namespace galay::async
{

using namespace galay::kernel;

/**
 * @brief 将通用 FileWatchEvent 位掩码转换为 Linux inotify 掩码
 * @param events FileWatchEvent 值的位掩码
 * @return 对应的 inotify 事件掩码
 */
#if defined(USE_IOURING) || defined(USE_EPOLL)
static uint32_t to_inotify_mask(FileWatchEvent events)
{
    uint32_t mask = 0;
    uint32_t e = static_cast<uint32_t>(events);
    if (e & static_cast<uint32_t>(FileWatchEvent::Access))       mask |= IN_ACCESS;
    if (e & static_cast<uint32_t>(FileWatchEvent::Modify))       mask |= IN_MODIFY;
    if (e & static_cast<uint32_t>(FileWatchEvent::Attrib))       mask |= IN_ATTRIB;
    if (e & static_cast<uint32_t>(FileWatchEvent::CloseWrite))   mask |= IN_CLOSE_WRITE;
    if (e & static_cast<uint32_t>(FileWatchEvent::CloseNoWrite)) mask |= IN_CLOSE_NOWRITE;
    if (e & static_cast<uint32_t>(FileWatchEvent::Open))         mask |= IN_OPEN;
    if (e & static_cast<uint32_t>(FileWatchEvent::MovedFrom))    mask |= IN_MOVED_FROM;
    if (e & static_cast<uint32_t>(FileWatchEvent::MovedTo))      mask |= IN_MOVED_TO;
    if (e & static_cast<uint32_t>(FileWatchEvent::Create))       mask |= IN_CREATE;
    if (e & static_cast<uint32_t>(FileWatchEvent::Delete))       mask |= IN_DELETE;
    if (e & static_cast<uint32_t>(FileWatchEvent::DeleteSelf))   mask |= IN_DELETE_SELF;
    if (e & static_cast<uint32_t>(FileWatchEvent::MoveSelf))     mask |= IN_MOVE_SELF;
    return mask;
}
#endif

#ifdef USE_KQUEUE
void AsyncFileWatcher::sync_vnode_controller() noexcept
{
    m_vnode_state.ready_events = m_ready_events ? &(*m_ready_events) : nullptr;
    m_vnode_state.watch_events = &m_watch_events;
    m_vnode_state.watch_paths = &m_watches;
    if (m_controller) {
        m_controller->m_vnode_watch = &m_vnode_state;
    }
}
#endif

/**
 * @brief 构造 AsyncFileWatcher；在 Linux 上初始化 inotify，在 macOS 上延迟初始化
 */
AsyncFileWatcher::AsyncFileWatcher()
    : m_watch_fd(-1)
{
    try {
        m_controller = std::make_unique<IOController>(GHandle::invalid());
        m_ready_events.emplace();
    } catch (const std::bad_alloc&) {
        m_ready_events.reset();
        m_controller.reset();
    }
#if defined(USE_IOURING) || defined(USE_EPOLL)
    if (m_controller) {
        m_controller->m_handle.fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        m_watch_fd = m_controller->m_handle.fd;
    }
#else
    sync_vnode_controller();
#endif
    // macOS: m_controller 在 add_watch 时设置为第一个监控的文件 fd
}

/**
 * @brief 析构函数；移除所有监控并关闭所有文件描述符
 */
AsyncFileWatcher::~AsyncFileWatcher()
{
#if defined(USE_IOURING) || defined(USE_EPOLL)
    if (m_controller && m_controller->m_handle.fd >= 0) {
        for (const auto& [wd, path] : m_watches) {
            (void)inotify_rm_watch(m_controller->m_handle.fd, wd);
        }
        (void)close(m_controller->m_handle.fd);
    }
#else
    if (m_controller) {
        if (m_vnode_state.armed_engine != nullptr &&
            detail::current_scheduler() == m_vnode_state.armed_scheduler) {
            m_vnode_state.armed_engine->unbind_all_vnode_watches(m_controller.get());
        } else if (m_vnode_state.armed_scheduler == nullptr) {
            m_controller->release_registration_owner_slot();
        }
        m_controller->m_vnode_watch = nullptr;
        m_controller->m_handle = GHandle::invalid();
    }
    m_vnode_state = KqueueVnodeWatchState{};
    // macOS: 关闭所有打开的文件描述符
    for (const auto& [fd, path] : m_watches) {
        (void)close(fd);
    }
#endif
}

/**
 * @brief 移动构造函数；从 other 转移监控状态
 * @param other 被移动的对象
 */
AsyncFileWatcher::AsyncFileWatcher(AsyncFileWatcher&& other) noexcept
    : m_controller(std::move(other.m_controller))
    , m_ready_events(std::move(other.m_ready_events))
    , m_watches(std::move(other.m_watches))
    , m_watch_fd(other.m_watch_fd)
#ifdef USE_KQUEUE
    , m_watch_events(std::move(other.m_watch_events))
    , m_vnode_state(std::move(other.m_vnode_state))
#endif
{
    other.m_watch_fd = -1;
#ifdef USE_KQUEUE
    other.m_vnode_state = KqueueVnodeWatchState{};
    sync_vnode_controller();
#endif
}

/**
 * @brief 移动赋值运算符；清理当前状态后再转移
 * @param other 被移动的对象
 * @return 当前对象的引用
 */
AsyncFileWatcher& AsyncFileWatcher::operator=(AsyncFileWatcher&& other) noexcept
{
    if (this != &other) {
        // 清理当前资源
#if defined(USE_IOURING) || defined(USE_EPOLL)
        if (m_controller && m_controller->m_handle.fd >= 0) {
            for (const auto& [wd, path] : m_watches) {
                (void)inotify_rm_watch(m_controller->m_handle.fd, wd);
            }
            (void)close(m_controller->m_handle.fd);
        }
#else
        if (m_controller) {
            if (m_vnode_state.armed_engine != nullptr &&
                detail::current_scheduler() == m_vnode_state.armed_scheduler) {
                m_vnode_state.armed_engine->unbind_all_vnode_watches(m_controller.get());
            } else if (m_vnode_state.armed_scheduler == nullptr) {
                m_controller->release_registration_owner_slot();
            }
            m_controller->m_vnode_watch = nullptr;
            m_controller->m_handle = GHandle::invalid();
        }
        m_vnode_state = KqueueVnodeWatchState{};
        for (const auto& [fd, path] : m_watches) {
            (void)close(fd);
        }
#endif

        // 移动资源
        m_controller = std::move(other.m_controller);
        m_ready_events = std::move(other.m_ready_events);
        m_watches = std::move(other.m_watches);
        m_watch_fd = other.m_watch_fd;
        other.m_watch_fd = -1;
#ifdef USE_KQUEUE
        m_watch_events = std::move(other.m_watch_events);
        m_vnode_state = std::move(other.m_vnode_state);
        other.m_vnode_state = KqueueVnodeWatchState{};
        sync_vnode_controller();
#endif
    }
    return *this;
}

/**
 * @brief 注册路径以进行监控
 *
 * @details 在 Linux 上使用 inotify_add_watch。在 macOS 上以 O_EVTONLY 打开文件，
 * 并存储 fd 用于 kqueue EVFILT_VNODE 监控。
 *
 * @param path 要监控的文件或目录路径
 * @param events 要监控的事件类型
 * @return 监控描述符（Linux：inotify wd，macOS：文件 fd），或 IOError
 */
std::expected<int, IOError> AsyncFileWatcher::add_watch(const std::string& path, FileWatchEvent events)
{
    if (!m_controller) {
        return std::unexpected(IOError(kOpenFailed, EBADF));
    }
#if defined(USE_IOURING) || defined(USE_EPOLL)
    if (m_controller->m_handle.fd < 0) {
        return std::unexpected(IOError(kOpenFailed, EBADF));
    }

    uint32_t mask = to_inotify_mask(events);
    int wd = inotify_add_watch(m_controller->m_handle.fd, path.c_str(), mask);
    if (wd < 0) {
        return std::unexpected(IOError(kOpenFailed, errno));
    }

    const bool existed = (m_watches.find(wd) != m_watches.end());
    try {
        m_watches.insert_or_assign(wd, path);
    } catch (const std::bad_alloc&) {
        if (!existed) {
            (void)inotify_rm_watch(m_controller->m_handle.fd, wd);
        }
        return std::unexpected(IOError(kOpenFailed, ENOMEM));
    }
    return wd;
#else
    // macOS: 打开文件获取 fd，用于 kqueue EVFILT_VNODE（附带 O_CLOEXEC 防止跨 exec 泄漏）
    int fd = open(path.c_str(), O_RDONLY | O_EVTONLY | O_CLOEXEC);
    if (fd < 0) {
        return std::unexpected(IOError(kOpenFailed, errno));
    }

    try {
        m_watches.emplace(fd, path);
        m_watch_events.emplace(fd, events);
    } catch (const std::bad_alloc&) {
        m_watches.erase(fd);
        (void)::close(fd);
        return std::unexpected(IOError(kOpenFailed, ENOMEM));
    }

    // 设置第一个监控的 fd 作为主锚点 watch_fd
    if (m_controller->m_handle.fd < 0) {
        m_controller->m_handle.fd = fd;
        m_watch_fd = fd;
    }

    return fd;
#endif
}

/**
 * @brief 通过描述符移除先前注册的监控
 *
 * @details 在 Linux 上调用 inotify_rm_watch。在 macOS 上先解绑旧注册槽位并关闭文件描述符，
 * 如果被移除的 fd 是主锚点 fd 则切换到剩余监控 fd。
 *
 * @param wd 要移除的监控描述符
 * @return 成功返回 void，描述符无效或移除失败时返回 IOError
 */
std::expected<void, IOError> AsyncFileWatcher::remove_watch(int wd)
{
    if (!m_controller) {
        return std::unexpected(IOError(kOpenFailed, EBADF));
    }
#if defined(USE_IOURING) || defined(USE_EPOLL)
    if (m_controller->m_handle.fd < 0) {
        return std::unexpected(IOError(kOpenFailed, EBADF));
    }

    auto it = m_watches.find(wd);
    if (it == m_watches.end()) {
        return std::unexpected(IOError(kOpenFailed, EINVAL));
    }

    if (inotify_rm_watch(m_controller->m_handle.fd, wd) < 0) {
        return std::unexpected(IOError(kOpenFailed, errno));
    }

    m_watches.erase(it);
    return {};
#else
    // macOS: 解绑旧注册槽位并关闭文件描述符（close 自动从 kqueue 移除该 fd 的 EVFILT_VNODE）
    auto it = m_watches.find(wd);
    if (it == m_watches.end()) {
        return std::unexpected(IOError(kOpenFailed, EINVAL));
    }

    const bool removed_anchor = (wd == m_controller->m_handle.fd);
    if (m_vnode_state.armed_engine != nullptr &&
        detail::current_scheduler() == m_vnode_state.armed_scheduler) {
        m_vnode_state.armed_engine->unbind_vnode_watch_fd(m_controller.get(), wd);
    }
    if (removed_anchor && (m_vnode_state.armed_scheduler == nullptr ||
                           detail::current_scheduler() == m_vnode_state.armed_scheduler)) {
        m_controller->release_registration_owner_slot();
    }

    const int close_rc = close(wd);
    const int close_err = errno;
    m_watches.erase(it);
    m_watch_events.erase(wd);

    int rebind_rc = 0;
    // 如果删除的是当前主锚点 watch_fd，更新为下一个并重绑已挂载的 EVFILT_VNODE udata
    if (removed_anchor) {
        if (!m_watches.empty()) {
            m_controller->m_handle.fd = m_watches.begin()->first;
            m_watch_fd = m_controller->m_handle.fd;
            if (m_vnode_state.armed_engine != nullptr) {
                if (detail::current_scheduler() == m_vnode_state.armed_scheduler) {
                    rebind_rc = m_vnode_state.armed_engine->rebind_vnode_watches(m_controller.get());
                } else {
                    m_vnode_state.armed_engine = nullptr;
                    m_vnode_state.armed_scheduler = nullptr;
                }
            }
        } else {
            m_controller->m_handle.fd = -1;
            m_watch_fd = -1;
            m_vnode_state.armed_engine = nullptr;
            m_vnode_state.armed_scheduler = nullptr;
        }
    }

    if (close_rc < 0) {
        return std::unexpected(IOError(kDisconnectError, static_cast<uint32_t>(close_err)));
    }
    if (rebind_rc < 0) {
        return std::unexpected(IOError(kReadFailed, static_cast<uint32_t>(-rebind_rc)));
    }
    return {};
#endif
}

/**
 * @brief 创建一个可等待对象，挂起直到文件系统事件到达
 *
 * @details 在 macOS 上，将每个监控 fd 的独立事件掩码映射传递给可等待对象用于 kqueue EVFILT_VNODE 过滤器设置。
 * 在 Linux 上，直接使用 inotify fd。
 *
 * @return 绑定到该监控器控制器的 FileWatchAwaitable
 */
FileWatchAwaitable AsyncFileWatcher::watch()
{
#ifdef USE_KQUEUE
    FileWatchEvent primary_events = FileWatchEvent::None;
    if (auto it = m_watch_events.find(m_watch_fd); it != m_watch_events.end()) {
        primary_events = it->second;
    } else if (!m_watch_events.empty()) {
        primary_events = m_watch_events.begin()->second;
    }
    return FileWatchAwaitable(m_controller.get(),
                              m_buffer,
                              BUFFER_SIZE,
                              primary_events,
                              m_ready_events ? &(*m_ready_events) : nullptr,
                              &m_watch_events,
                              &m_watches);
#else
    return FileWatchAwaitable(m_controller.get(),
                              m_buffer,
                              BUFFER_SIZE,
                              m_ready_events ? &(*m_ready_events) : nullptr);
#endif
}

/**
 * @brief 查找与监控描述符关联的路径
 * @param wd 监控描述符
 * @return 注册的路径字符串，未找到时返回空字符串
 */
std::string AsyncFileWatcher::get_path(int wd) const
{
    auto it = m_watches.find(wd);
    if (it != m_watches.end()) {
        return it->second;
    }
    return {};
}

} // namespace galay::async

#endif // USE_IOURING || USE_EPOLL || USE_KQUEUE
