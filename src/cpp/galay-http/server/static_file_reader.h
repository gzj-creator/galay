/**
 * @file static_file_reader.h
 * @brief Unified asynchronous static-file reads for the HTTP server.
 *
 * The reader selects the native AsyncFile backend when the IO backend provides
 * asynchronous regular-file operations. Backends without that guarantee move
 * the complete blocking operation to Runtime's blocking executor instead.
 */

#ifndef GALAY_HTTP_STATIC_FILE_READER_H
#define GALAY_HTTP_STATIC_FILE_READER_H

#include "../../galay-kernel/core/task.h"
#include "../../galay-kernel/common/file_descriptor.h"

#if defined(USE_IOURING)
#include "../../galay-kernel/async/async_file.h"
#endif

#include <cstddef>
#include <cstdint>
#include <ctime>
#include <expected>
#include <memory>
#include <string>

namespace galay::http
{

enum class StaticFileReadErrorCode : uint8_t
{
    kOpenFailed,
    kReadFailed,
    kShortRead,
    kCloseFailed,
    kRuntimeUnavailable,
    kSubmitFailed,
    kTaskFailed,
    kInvalidRange,
    kMetadataFailed,
};

struct StaticFileReadError
{
    size_t expected_bytes = 0;
    size_t actual_bytes = 0;
    int error_number = 0;
    int close_error_number = 0;
    StaticFileReadErrorCode code = StaticFileReadErrorCode::kReadFailed;
};

using StaticFileReadResult = std::expected<std::string, StaticFileReadError>;

struct StaticFileMetadata
{
    std::string canonical_path;
    size_t file_size = 0;
    std::time_t last_modified = 0;
    int64_t last_modified_nsec = 0;
    std::time_t status_changed = 0;
    int64_t status_changed_nsec = 0;
    uint64_t inode = 0;
};

using StaticFileMetadataResult = std::expected<StaticFileMetadata, StaticFileReadError>;
using StaticFileDescriptorResult = std::expected<galay::kernel::FileDescriptor,
                                                 StaticFileReadError>;

class StaticFileSession
{
public:
    StaticFileSession() noexcept = default;
    ~StaticFileSession() = default;

    StaticFileSession(const StaticFileSession&) = delete;
    StaticFileSession& operator=(const StaticFileSession&) = delete;
    StaticFileSession(StaticFileSession&&) noexcept = default;
    StaticFileSession& operator=(StaticFileSession&&) noexcept = default;

    /**
     * Read exactly length bytes at the supplied offset.
     * @param offset 起始偏移量
     * @param length 缓冲区字节数
     * @return 协程任务，完成后返回 StaticFileReadResult 结果
     */
    galay::kernel::Task<StaticFileReadResult> read_at(size_t offset, size_t length);

private:
    friend class StaticFileReader;

#if defined(USE_IOURING)
    galay::async::AsyncFile m_file;
#else
    std::shared_ptr<galay::kernel::FileDescriptor> m_file;
#endif
};

using StaticFileSessionResult = std::expected<StaticFileSession, StaticFileReadError>;

const char* static_file_read_error_name(StaticFileReadErrorCode code) noexcept;

/**
 * @brief Coroutine-facing static-file reader.
 *
 * Every operation is offset based, so chunked and range responses share the
 * same implementation and never perform a synchronous read on the scheduler
 * thread. The returned string owns its bytes until the caller finishes sending
 * them.
 */
class StaticFileReader
{
public:
    /**
     * Open one reusable session without blocking the scheduler.
     * @param filePath 文件路径
     * @return 协程任务，完成后返回 StaticFileSessionResult 结果
     */
    static galay::kernel::Task<StaticFileSessionResult> open(const std::string& filePath);

    /**
     * Read exactly file_size bytes starting at offset zero.
     * When `inode != 0`, uses a bounded thread-local small-file cache validated
     * against `(inode, fileSize, lastModified, lastModifiedNsec, statusChanged, statusChangedNsec)`.
     * @param filePath 文件路径
     * @param fileSize 文件字节数
     * @param inode 可选文件 inode（来自 StaticFileReader::inspect）
     * @param lastModified 可选文件修改时间秒
     * @param lastModifiedNsec 可选文件修改时间纳秒
     * @param statusChanged 可选文件状态变更时间秒
     * @param statusChangedNsec 可选文件状态变更时间纳秒
     * @return 协程任务，完成后返回 StaticFileReadResult 结果
     */
    static galay::kernel::Task<StaticFileReadResult> read_all(const std::string& filePath,
                                                             size_t fileSize,
                                                             uint64_t inode = 0,
                                                             std::time_t lastModified = 0,
                                                             int64_t lastModifiedNsec = 0,
                                                             std::time_t statusChanged = 0,
                                                             int64_t statusChangedNsec = 0);

    /**
     * Read exactly length bytes at the supplied file offset.
     * @param filePath 文件路径
     * @param offset 起始偏移量
     * @param length 缓冲区字节数
     * @return 协程任务，完成后返回 StaticFileReadResult 结果
     */
    static galay::kernel::Task<StaticFileReadResult> read_at(const std::string& filePath,
                                                            size_t offset,
                                                            size_t length);

    /**
     * Resolve and stat a path on the blocking executor.
     * @param filePath 文件路径
     * @return 协程任务，完成后返回 StaticFileMetadataResult 结果
     */
    static galay::kernel::Task<StaticFileMetadataResult> inspect(const std::string& filePath);

    /**
     * Stat a pre-canonicalized path on the blocking executor without calling realpath
     * unless the path has become a symlink.
     * @param canonicalFilePath 预规范化文件路径
     * @return 协程任务，完成后返回 StaticFileMetadataResult 结果
     */
    static galay::kernel::Task<StaticFileMetadataResult> inspect_canonical(
        const std::string& canonicalFilePath);

    /**
     * Open a descriptor for zero-copy sendfile without blocking the scheduler.
     * @param filePath 文件路径
     * @return 协程任务，完成后返回 StaticFileDescriptorResult 结果
     */
    static galay::kernel::Task<StaticFileDescriptorResult> open_for_sendfile(
        const std::string& filePath);
};

} // namespace galay::http

#endif // GALAY_HTTP_STATIC_FILE_READER_H
