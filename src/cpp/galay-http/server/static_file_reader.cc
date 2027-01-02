/**
 * @file static_file_reader.cc
 * @brief Native/fallback implementation of the HTTP static-file reader.
 */

#include "static_file_reader.h"

#include "../../galay-kernel/async/async_waiter.h"
#include "../../galay-kernel/core/runtime.h"

#if defined(USE_IOURING)
// io_uring submits regular-file reads to the kernel asynchronously. The
// kqueue file path is readiness based and performs pread in the scheduler,
// so it intentionally uses the blocking executor below.
#include "../../galay-kernel/async/async_file.h"
#endif

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <functional>
#include <limits>
#include <list>
#include <memory>
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace galay::http
{

namespace
{

StaticFileReadError make_error(StaticFileReadErrorCode code,
                              size_t expected_bytes = 0,
                              size_t actual_bytes = 0,
                              int error_number = 0,
                              int close_error_number = 0) noexcept
{
    return StaticFileReadError{
        .expected_bytes = expected_bytes,
        .actual_bytes = actual_bytes,
        .error_number = error_number,
        .close_error_number = close_error_number,
        .code = code,
    };
}

std::expected<off_t, StaticFileReadError> checked_offset(size_t offset,
                                                        size_t length) noexcept
{
    const auto max_offset = static_cast<uintmax_t>(std::numeric_limits<off_t>::max());
    if (static_cast<uintmax_t>(offset) > max_offset ||
        static_cast<uintmax_t>(length) > max_offset - static_cast<uintmax_t>(offset)) {
        return std::unexpected(make_error(StaticFileReadErrorCode::kInvalidRange,
                                          length,
                                          0,
                                          EOVERFLOW));
    }
    return static_cast<off_t>(offset);
}

#if !defined(USE_IOURING)

std::expected<std::string, StaticFileReadError> read_descriptor_blocking(int fd,
                                                                        size_t offset,
                                                                        size_t length)
{
    if (length == 0) {
        return std::string{};
    }
    if (fd < 0) {
        return std::unexpected(make_error(StaticFileReadErrorCode::kOpenFailed,
                                          length,
                                          0,
                                          EBADF));
    }

    auto offset_result = checked_offset(offset, length);
    if (!offset_result.has_value()) {
        return std::unexpected(offset_result.error());
    }

    std::string content(length, '\0');
    size_t total_read = 0;
    while (total_read < length) {
        const size_t remaining = length - total_read;
        const size_t read_size = std::min(
            remaining,
            static_cast<size_t>(std::numeric_limits<ssize_t>::max()));
        const ssize_t bytes_read = ::pread(fd,
                                           content.data() + total_read,
                                           read_size,
                                           *offset_result + static_cast<off_t>(total_read));
        if (bytes_read < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected(make_error(StaticFileReadErrorCode::kReadFailed,
                                              length,
                                              total_read,
                                              errno));
        }
        if (bytes_read == 0) {
            return std::unexpected(make_error(StaticFileReadErrorCode::kShortRead,
                                              length,
                                              total_read));
        }
        total_read += static_cast<size_t>(bytes_read);
    }
    return content;
}

#endif

template<typename Result>
struct NotifyBlockingOperationOnExit
{
    using Waiter = galay::kernel::AsyncWaiter<Result>;

    explicit NotifyBlockingOperationOnExit(std::shared_ptr<Waiter> waiter) noexcept
        : waiter(std::move(waiter))
    {
    }

    ~NotifyBlockingOperationOnExit() noexcept
    {
        if (!notified &&
            !this->waiter->notify(
                std::unexpected(make_error(StaticFileReadErrorCode::kTaskFailed)))) {
            // Waiter was already completed by another path.
        }
    }

    void notify(Result result)
    {
        if (!waiter->notify(std::move(result))) {
            // Waiter was already completed before worker finished.
        }
        notified = true;
    }

    std::shared_ptr<Waiter> waiter;
    bool notified = false;
};

template<typename F>
galay::kernel::Task<std::invoke_result_t<std::decay_t<F>&>> run_blocking_operation(F&& operation)
{
    using Operation = std::decay_t<F>;
    using Result = std::invoke_result_t<Operation&>;

    auto runtime = galay::kernel::RuntimeHandle::current();
    if (!runtime.has_value()) {
        co_return std::unexpected(make_error(StaticFileReadErrorCode::kRuntimeUnavailable));
    }

    using Waiter = galay::kernel::AsyncWaiter<Result>;
    auto waiter = std::make_shared<Waiter>();
    auto submitted = runtime->spawn_blocking(
        [operation = Operation(std::forward<F>(operation)), waiter]() mutable {
            NotifyBlockingOperationOnExit<Result> notification(waiter);
            auto result = std::invoke(operation);
            notification.notify(std::move(result));
        });
    if (!submitted.has_value() || !submitted->is_valid()) {
        co_return std::unexpected(make_error(StaticFileReadErrorCode::kSubmitFailed));
    }

    auto result = co_await waiter->wait();
    if (!result.has_value()) {
        co_return std::unexpected(make_error(StaticFileReadErrorCode::kTaskFailed));
    }
    co_return std::move(result.value());
}

#if defined(USE_IOURING)

StaticFileReadError from_io_error(const galay::kernel::IOError& error,
                                StaticFileReadErrorCode fallback) noexcept
{
    const uint32_t io_code = static_cast<uint32_t>(error.code() & 0xffffffffu);
    const int system_code = static_cast<int>(error.code() >> 32);
    StaticFileReadErrorCode code = fallback;
    if (io_code == static_cast<uint32_t>(galay::kernel::kOpenFailed)) {
        code = StaticFileReadErrorCode::kOpenFailed;
    } else if (io_code == static_cast<uint32_t>(galay::kernel::kReadFailed)) {
        code = StaticFileReadErrorCode::kReadFailed;
    } else if (io_code == static_cast<uint32_t>(galay::kernel::kDisconnectError)) {
        code = StaticFileReadErrorCode::kCloseFailed;
    }
    return make_error(code, 0, 0, system_code);
}

#endif

} // namespace

const char* static_file_read_error_name(StaticFileReadErrorCode code) noexcept
{
    switch (code) {
        case StaticFileReadErrorCode::kOpenFailed:
            return "open failed";
        case StaticFileReadErrorCode::kReadFailed:
            return "read failed";
        case StaticFileReadErrorCode::kShortRead:
            return "short read";
        case StaticFileReadErrorCode::kCloseFailed:
            return "close failed";
        case StaticFileReadErrorCode::kRuntimeUnavailable:
            return "runtime unavailable";
        case StaticFileReadErrorCode::kSubmitFailed:
            return "blocking submit failed";
        case StaticFileReadErrorCode::kTaskFailed:
            return "blocking task failed";
        case StaticFileReadErrorCode::kInvalidRange:
            return "invalid file range";
        case StaticFileReadErrorCode::kMetadataFailed:
            return "metadata failed";
    }
    return "unknown";
}

namespace
{

StaticFileMetadataResult build_metadata_from_stat(std::string canonical_path,
                                                  const struct stat& metadata)
{
    if (!S_ISREG(metadata.st_mode)) {
        return std::unexpected(make_error(StaticFileReadErrorCode::kMetadataFailed,
                                          0,
                                          0,
                                          EINVAL));
    }
    if (metadata.st_size < 0 ||
        static_cast<uintmax_t>(metadata.st_size) > std::numeric_limits<size_t>::max()) {
        return std::unexpected(make_error(StaticFileReadErrorCode::kMetadataFailed,
                                          0,
                                          0,
                                          EOVERFLOW));
    }

#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    const int64_t mtime_nsec = static_cast<int64_t>(metadata.st_mtimespec.tv_nsec);
    const int64_t ctime_nsec = static_cast<int64_t>(metadata.st_ctimespec.tv_nsec);
#else
    const int64_t mtime_nsec = static_cast<int64_t>(metadata.st_mtim.tv_nsec);
    const int64_t ctime_nsec = static_cast<int64_t>(metadata.st_ctim.tv_nsec);
#endif

    return StaticFileMetadata{
        .canonical_path = std::move(canonical_path),
        .file_size = static_cast<size_t>(metadata.st_size),
        .last_modified = metadata.st_mtime,
        .last_modified_nsec = mtime_nsec,
        .status_changed = metadata.st_ctime,
        .status_changed_nsec = ctime_nsec,
        .inode = static_cast<uint64_t>(metadata.st_ino),
    };
}

StaticFileMetadataResult inspect_blocking(const std::string& filePath)
{
    namespace fs = std::filesystem;
    std::error_code canonical_error;
    const fs::path canonical_path = fs::canonical(filePath, canonical_error);
    if (canonical_error) {
        return std::unexpected(make_error(StaticFileReadErrorCode::kMetadataFailed,
                                          0,
                                          0,
                                          canonical_error.value()));
    }

    struct stat metadata{};
    if (::stat(canonical_path.c_str(), &metadata) != 0) {
        return std::unexpected(make_error(StaticFileReadErrorCode::kMetadataFailed,
                                          0,
                                          0,
                                          errno));
    }
    return build_metadata_from_stat(canonical_path.string(), metadata);
}

StaticFileMetadataResult inspect_canonical_blocking(const std::string& canonicalFilePath)
{
    struct stat metadata{};
    if (::lstat(canonicalFilePath.c_str(), &metadata) != 0) {
        return std::unexpected(make_error(StaticFileReadErrorCode::kMetadataFailed,
                                          0,
                                          0,
                                          errno));
    }
    if (S_ISLNK(metadata.st_mode)) {
        return inspect_blocking(canonicalFilePath);
    }
    return build_metadata_from_stat(canonicalFilePath, metadata);
}

#if !defined(USE_IOURING)
StaticFileReadResult open_and_read_blocking(const std::string& filePath,
                                            size_t offset,
                                            size_t length)
{
    if (length == 0) {
        return std::string{};
    }
    auto offset_result = checked_offset(offset, length);
    if (!offset_result.has_value()) {
        return std::unexpected(offset_result.error());
    }

    galay::kernel::FileDescriptor descriptor;
    auto opened = descriptor.open(filePath.c_str(), O_RDONLY | O_CLOEXEC);
    if (!opened.has_value()) {
        return std::unexpected(make_error(StaticFileReadErrorCode::kOpenFailed,
                                          length,
                                          0,
                                          static_cast<int>(opened.error().code() >> 32)));
    }
    return read_descriptor_blocking(descriptor.get(), offset, length);
}
#endif

// Bounded per-IO-thread small-file body cache, strictly validated against fresh stat metadata
// (inode + file_size + mtime sec/nsec + ctime sec/nsec) so updates are immediately reflected.
struct SmallFileCacheEntry
{
    std::string key;
    std::string content;
    uint64_t inode = 0;
    size_t file_size = 0;
    std::time_t mtime_sec = 0;
    int64_t mtime_nsec = 0;
    std::time_t ctime_sec = 0;
    int64_t ctime_nsec = 0;
};

class ThreadLocalSmallFileCache
{
public:
    static constexpr size_t kMaxFileSize = 64 * 1024;
    static constexpr size_t kMaxEntries = 256;
    static constexpr size_t kMaxTotalBytes = 8 * 1024 * 1024;

    const std::string* find_valid(const std::string& path,
                                  size_t file_size,
                                  uint64_t inode,
                                  std::time_t mtime_sec,
                                  int64_t mtime_nsec,
                                  std::time_t ctime_sec,
                                  int64_t ctime_nsec) noexcept
    {
        auto it = m_index.find(path);
        if (it == m_index.end()) {
            return nullptr;
        }
        auto list_it = it->second;
        if (list_it->inode != inode ||
            list_it->file_size != file_size ||
            list_it->mtime_sec != mtime_sec ||
            list_it->mtime_nsec != mtime_nsec ||
            list_it->ctime_sec != ctime_sec ||
            list_it->ctime_nsec != ctime_nsec) {
            m_total_bytes -= list_it->content.size();
            m_lru.erase(list_it);
            m_index.erase(it);
            return nullptr;
        }
        if (list_it != m_lru.begin()) {
            m_lru.splice(m_lru.begin(), m_lru, list_it);
        }
        return &list_it->content;
    }

    void put(const std::string& path,
             const std::string& content,
             uint64_t inode,
             std::time_t mtime_sec,
             int64_t mtime_nsec,
             std::time_t ctime_sec,
             int64_t ctime_nsec) noexcept
    {
        if (content.size() > kMaxFileSize) {
            return;
        }
        if (auto it = m_index.find(path); it != m_index.end()) {
            m_total_bytes -= it->second->content.size();
            m_lru.erase(it->second);
            m_index.erase(it);
        }
        while (!m_lru.empty() &&
               (m_lru.size() >= kMaxEntries || m_total_bytes + content.size() > kMaxTotalBytes)) {
            const auto& back = m_lru.back();
            m_total_bytes -= back.content.size();
            m_index.erase(back.key);
            m_lru.pop_back();
        }
        bool pushed = false;
        try {
            m_lru.push_front(SmallFileCacheEntry{
                .key = path,
                .content = content,
                .inode = inode,
                .file_size = content.size(),
                .mtime_sec = mtime_sec,
                .mtime_nsec = mtime_nsec,
                .ctime_sec = ctime_sec,
                .ctime_nsec = ctime_nsec,
            });
            pushed = true;
            m_index.emplace(m_lru.front().key, m_lru.begin());
            m_total_bytes += content.size();
        } catch (...) {
            if (pushed) {
                m_lru.pop_front();
            }
        }
    }

private:
    std::list<SmallFileCacheEntry> m_lru;
    std::unordered_map<std::string, std::list<SmallFileCacheEntry>::iterator> m_index;
    size_t m_total_bytes = 0;
};

ThreadLocalSmallFileCache& small_file_cache() noexcept
{
    thread_local ThreadLocalSmallFileCache cache;
    return cache;
}

StaticFileDescriptorResult open_for_sendfile_blocking(const std::string& filePath)
{
    galay::kernel::FileDescriptor descriptor;
    auto opened = descriptor.open(filePath.c_str(), O_RDONLY | O_CLOEXEC);
    if (!opened.has_value()) {
        return std::unexpected(make_error(StaticFileReadErrorCode::kOpenFailed,
                                          0,
                                          0,
                                          static_cast<int>(opened.error().code() >> 32)));
    }
    return descriptor;
}

} // namespace

galay::kernel::Task<StaticFileMetadataResult> StaticFileReader::inspect(const std::string& filePath)
{
    auto result = co_await run_blocking_operation([filePath]() {
        return inspect_blocking(filePath);
    });
    if (!result.has_value()) {
        co_return std::unexpected(make_error(StaticFileReadErrorCode::kTaskFailed));
    }
    co_return std::move(result.value());
}

galay::kernel::Task<StaticFileMetadataResult> StaticFileReader::inspect_canonical(
    const std::string& canonicalFilePath)
{
    auto result = co_await run_blocking_operation([canonicalFilePath]() {
        return inspect_canonical_blocking(canonicalFilePath);
    });
    if (!result.has_value()) {
        co_return std::unexpected(make_error(StaticFileReadErrorCode::kTaskFailed));
    }
    co_return std::move(result.value());
}

galay::kernel::Task<StaticFileDescriptorResult> StaticFileReader::open_for_sendfile(
    const std::string& filePath)
{
    auto result = co_await run_blocking_operation([filePath]() {
        return open_for_sendfile_blocking(filePath);
    });
    if (!result.has_value()) {
        co_return std::unexpected(make_error(StaticFileReadErrorCode::kTaskFailed));
    }
    co_return std::move(result.value());
}

galay::kernel::Task<StaticFileSessionResult> StaticFileReader::open(
    const std::string& filePath)
{
    auto result = co_await run_blocking_operation([filePath]() {
        return open_for_sendfile_blocking(filePath);
    });
    if (!result.has_value()) {
        co_return std::unexpected(make_error(StaticFileReadErrorCode::kTaskFailed));
    }
    StaticFileDescriptorResult descriptor_result = std::move(result.value());
    if (!descriptor_result.has_value()) {
        co_return std::unexpected(descriptor_result.error());
    }

    StaticFileSession session;
#if defined(USE_IOURING)
    session.m_file.adopt(descriptor_result.value().release());
#else
    session.m_file = std::make_shared<galay::kernel::FileDescriptor>(
        std::move(descriptor_result.value()));
#endif
    co_return std::move(session);
}

galay::kernel::Task<StaticFileReadResult> StaticFileReader::read_all(
    const std::string& filePath,
    size_t fileSize,
    uint64_t inode,
    std::time_t lastModified,
    int64_t lastModifiedNsec,
    std::time_t statusChanged,
    int64_t statusChangedNsec)
{
    if (fileSize == 0) {
        co_return std::string{};
    }

    const bool cacheable = (inode != 0 && fileSize <= ThreadLocalSmallFileCache::kMaxFileSize);
    if (cacheable) {
        if (const std::string* hit = small_file_cache().find_valid(
                filePath, fileSize, inode, lastModified, lastModifiedNsec, statusChanged, statusChangedNsec);
            hit != nullptr) {
            co_return *hit;
        }
    }

    auto read_task = co_await read_at(filePath, 0, fileSize);
    if (!read_task.has_value()) {
        co_return std::unexpected(make_error(StaticFileReadErrorCode::kTaskFailed, fileSize));
    }
    StaticFileReadResult result = std::move(read_task.value());
    if (cacheable && result.has_value()) {
        small_file_cache().put(filePath,
                               result.value(),
                               inode,
                               lastModified,
                               lastModifiedNsec,
                               statusChanged,
                               statusChangedNsec);
    }
    co_return std::move(result);
}

galay::kernel::Task<StaticFileReadResult> StaticFileReader::read_at(
    const std::string& filePath,
    size_t offset,
    size_t length)
{
    if (length == 0) {
        co_return std::string{};
    }
    auto offset_result = checked_offset(offset, length);
    if (!offset_result.has_value()) {
        co_return std::unexpected(offset_result.error());
    }

#if !defined(USE_IOURING)
    auto result = co_await run_blocking_operation([filePath, offset, length]() {
        return open_and_read_blocking(filePath, offset, length);
    });
    if (!result.has_value()) {
        co_return std::unexpected(make_error(StaticFileReadErrorCode::kTaskFailed,
                                            length));
    }
    co_return std::move(result.value());
#else
    auto opened = co_await open(filePath);
    if (!opened.has_value()) {
        co_return std::unexpected(make_error(StaticFileReadErrorCode::kTaskFailed,
                                            length));
    }
    StaticFileSessionResult session_result = std::move(opened.value());
    if (!session_result.has_value()) {
        co_return std::unexpected(session_result.error());
    }

    StaticFileSession session = std::move(session_result.value());
    auto result = co_await session.read_at(offset, length);
    if (!result.has_value()) {
        co_return std::unexpected(make_error(StaticFileReadErrorCode::kTaskFailed,
                                            length));
    }
    co_return std::move(result.value());
#endif
}

galay::kernel::Task<StaticFileReadResult> StaticFileSession::read_at(size_t offset,
                                                                     size_t length)
{
    if (length == 0) {
        co_return std::string{};
    }

    auto offset_result = checked_offset(offset, length);
    if (!offset_result.has_value()) {
        co_return std::unexpected(offset_result.error());
    }

#if defined(USE_IOURING)
    std::string content(length, '\0');
    size_t total_read = 0;
    while (total_read < length) {
        const size_t remaining = length - total_read;
        const size_t read_length = std::min(
            remaining,
            static_cast<size_t>(std::numeric_limits<unsigned>::max()));
        auto read_result = co_await m_file.read(content.data() + total_read,
                                               read_length,
                                               *offset_result + static_cast<off_t>(total_read));
        if (!read_result.has_value()) {
            const auto read_error = from_io_error(read_result.error(),
                                                StaticFileReadErrorCode::kReadFailed);
            auto close_result = co_await m_file.close();
            if (!close_result.has_value()) {
                co_return std::unexpected(make_error(StaticFileReadErrorCode::kCloseFailed,
                                                    length,
                                                    total_read,
                                                    read_error.error_number,
                                                    static_cast<int>(close_result.error().code() >> 32)));
            }
            co_return std::unexpected(make_error(read_error.code,
                                                length,
                                                total_read,
                                                read_error.error_number));
        }
        if (read_result.value() == 0) {
            auto close_result = co_await m_file.close();
            const int close_error = close_result.has_value()
                ? 0
                : static_cast<int>(close_result.error().code() >> 32);
            co_return std::unexpected(make_error(StaticFileReadErrorCode::kShortRead,
                                                length,
                                                total_read,
                                                0,
                                                close_error));
        }
        total_read += read_result.value();
    }

    co_return content;
#else
    auto file = m_file;
    if (!file || !file->valid()) {
        co_return std::unexpected(make_error(StaticFileReadErrorCode::kOpenFailed,
                                            length,
                                            0,
                                            EBADF));
    }
    auto result = co_await run_blocking_operation([file = std::move(file), offset, length]() {
        return read_descriptor_blocking(file->get(), offset, length);
    });
    if (!result.has_value()) {
        co_return std::unexpected(make_error(StaticFileReadErrorCode::kTaskFailed,
                                            length));
    }
    co_return std::move(result.value());
#endif
}

} // namespace galay::http
