/**
 * @file t90_static_file_reader.cc
 * @brief Exercises the unified static-file reader through a live runtime.
 */

#include <galay/cpp/galay-http/server/static_file_reader.h>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <new>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

namespace
{

constexpr std::size_t kLargeAllocThreshold = 65536;

std::atomic<bool> g_oom_active{false};
std::atomic<uint64_t> g_oom_generation{0};
std::atomic<int> g_large_alloc_seen{0};
std::atomic<int> g_fail_on_large_alloc{0};
std::atomic<int> g_arm_after_large_alloc{0};
std::atomic<int> g_post_large_countdown{0};
std::atomic<int> g_faults_triggered{0};

thread_local uint64_t t_armed_generation = 0;
thread_local int t_post_large_fail_countdown = 0;

} // namespace

void* operator new(std::size_t size)
{
    if (g_oom_active.load(std::memory_order_acquire)) {
        const uint64_t current_gen = g_oom_generation.load(std::memory_order_acquire);
        if (t_armed_generation == current_gen && t_post_large_fail_countdown > 0) {
            if (--t_post_large_fail_countdown == 0) {
                g_faults_triggered.fetch_add(1, std::memory_order_acq_rel);
                throw std::bad_alloc();
            }
        } else if (size >= kLargeAllocThreshold) {
            const int seen = g_large_alloc_seen.fetch_add(1, std::memory_order_acq_rel) + 1;
            if (seen == g_fail_on_large_alloc.load(std::memory_order_acquire)) {
                g_faults_triggered.fetch_add(1, std::memory_order_acq_rel);
                throw std::bad_alloc();
            }
            if (seen == g_arm_after_large_alloc.load(std::memory_order_acquire)) {
                t_armed_generation = current_gen;
                t_post_large_fail_countdown = g_post_large_countdown.load(std::memory_order_acquire);
            }
        }
    }
    if (size == 0) {
        size = 1;
    }
    if (void* ptr = std::malloc(size)) {
        return ptr;
    }
    throw std::bad_alloc();
}

void operator delete(void* ptr) noexcept
{
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t) noexcept
{
    std::free(ptr);
}

namespace
{

class OomInjectionScope
{
public:
    OomInjectionScope(int fail_on_large, int arm_after_large, int post_large_countdown)
    {
        g_oom_active.store(false, std::memory_order_release);
        g_oom_generation.fetch_add(1, std::memory_order_acq_rel);
        g_large_alloc_seen.store(0, std::memory_order_release);
        g_faults_triggered.store(0, std::memory_order_release);
        g_fail_on_large_alloc.store(fail_on_large, std::memory_order_release);
        g_arm_after_large_alloc.store(arm_after_large, std::memory_order_release);
        g_post_large_countdown.store(post_large_countdown, std::memory_order_release);
        g_oom_active.store(true, std::memory_order_release);
    }

    ~OomInjectionScope()
    {
        disarm();
    }

    void disarm() noexcept
    {
        g_oom_active.store(false, std::memory_order_release);
        g_fail_on_large_alloc.store(0, std::memory_order_release);
        g_arm_after_large_alloc.store(0, std::memory_order_release);
        g_post_large_countdown.store(0, std::memory_order_release);
    }

    OomInjectionScope(const OomInjectionScope&) = delete;
    OomInjectionScope& operator=(const OomInjectionScope&) = delete;
};

class TempDirGuard
{
public:
    explicit TempDirGuard(std::filesystem::path dir)
        : m_dir(std::move(dir)) {}

    ~TempDirGuard()
    {
        std::error_code ec;
        std::filesystem::remove_all(m_dir, ec);
    }

private:
    std::filesystem::path m_dir;
};

bool check(bool condition, const char* message)
{
    if (!condition) {
        std::cerr << message << "\n";
    }
    return condition;
}

bool write_file_bytes(const std::filesystem::path& file_path, const std::string& data)
{
    std::ofstream output(file_path, std::ios::binary | std::ios::trunc);
    if (!output.good()) {
        return false;
    }
    output.write(data.data(), static_cast<std::streamsize>(data.size()));
    return output.good();
}

bool test_small_file_cache_oom_and_eviction_invariants(galay::kernel::Runtime& runtime)
{
    namespace fs = std::filesystem;

    const fs::path temp_dir =
        fs::temp_directory_path() /
        ("galay-static-reader-oom-" + std::to_string(static_cast<long long>(::getpid())));
    std::error_code ec;
    fs::remove_all(temp_dir, ec);
    ec.clear();
    if (!check(fs::create_directories(temp_dir, ec) && !ec,
               "failed to create OOM regression temp directory")) {
        return false;
    }
    TempDirGuard dir_guard(temp_dir);

    const std::string large_content(kLargeAllocThreshold, 'X');
    const fs::path backing_path = temp_dir / "backing_64k.bin";
    if (!check(write_file_bytes(backing_path, large_content),
               "failed to write 64KiB OOM fixture")) {
        return false;
    }

    auto meta_task = runtime.block_on_io(
        galay::http::StaticFileReader::inspect(backing_path.string()));
    if (!check(meta_task.has_value() && meta_task->has_value(),
               "failed to inspect 64KiB OOM fixture")) {
        return false;
    }
    const auto base_meta = meta_task->value();
    if (!check(base_meta.file_size == kLargeAllocThreshold && base_meta.inode != 0,
               "unexpected metadata for 64KiB OOM fixture")) {
        return false;
    }

    // (1) Fail the 2nd >=65536-byte allocation during read_all()
    // (SmallFileCacheEntry::content copy inside m_lru.push_front).
    {
        const fs::path link_path = temp_dir / "oom_content_copy_link.bin";
        fs::create_hard_link(backing_path, link_path, ec);
        if (!check(!ec, "failed to create hardlink for content-copy OOM test")) {
            return false;
        }
        const std::string key = fs::canonical(link_path).string();
        OomInjectionScope scope(/*fail_on_large=*/2, /*arm_after_large=*/0, /*post_large_countdown=*/0);
        auto read_task = runtime.block_on_io(
            galay::http::StaticFileReader::read_all(key,
                                                    base_meta.file_size,
                                                    base_meta.inode,
                                                    base_meta.last_modified,
                                                    base_meta.last_modified_nsec,
                                                    base_meta.status_changed,
                                                    base_meta.status_changed_nsec));
        const int faults = g_faults_triggered.load(std::memory_order_acquire);
        scope.disarm();
        if (!check(faults == 1, "expected 1 OOM fault on SmallFileCacheEntry::content copy") ||
            !check(read_task.has_value() && read_task->has_value(),
                   "read_all failed when cache content copy threw bad_alloc") ||
            !check(read_task->value() == large_content,
                   "read_all content mismatch after content-copy OOM")) {
            return false;
        }
    }

    // (2) Arm same-thread post-content-copy allocation countdown k=1..3 to fail
    // both the std::list node allocation and m_index.emplace() after m_lru.push_front().
    int total_post_copy_faults = 0;
    for (int k = 1; k <= 3; ++k) {
        const fs::path link_path =
            temp_dir / ("oom_post_copy_countdown_k" + std::to_string(k) + ".bin");
        fs::create_hard_link(backing_path, link_path, ec);
        if (!check(!ec, "failed to create hardlink for post-copy countdown OOM test")) {
            return false;
        }
        const std::string key = fs::canonical(link_path).string();
        OomInjectionScope scope(/*fail_on_large=*/0, /*arm_after_large=*/2, /*post_large_countdown=*/k);
        auto read_task = runtime.block_on_io(
            galay::http::StaticFileReader::read_all(key,
                                                    base_meta.file_size,
                                                    base_meta.inode,
                                                    base_meta.last_modified,
                                                    base_meta.last_modified_nsec,
                                                    base_meta.status_changed,
                                                    base_meta.status_changed_nsec));
        const int faults = g_faults_triggered.load(std::memory_order_acquire);
        scope.disarm();
        total_post_copy_faults += faults;
        if (!check(read_task.has_value() && read_task->has_value(),
                   "read_all failed during post-content-copy OOM countdown") ||
            !check(read_task->value() == large_content,
                   "read_all content mismatch during post-content-copy OOM countdown")) {
            return false;
        }
    }
    if (!check(total_post_copy_faults >= 2,
               "expected post-content-copy OOM countdown to trigger list node and index emplace faults")) {
        return false;
    }

    // (3) Populate 129 hardlinked 65536-byte entries (> 8 MiB kMaxTotalBytes) to force
    // eviction of any orphaned m_lru entry, then truncate backing file to 64 bytes with
    // updated mtime and re-read all 129 keys to invalidate every entry (which would
    // underflow m_total_bytes if an orphan existed).
    constexpr std::size_t kEvictionEntries = 129;
    std::vector<std::string> eviction_keys;
    eviction_keys.reserve(kEvictionEntries);
    for (std::size_t i = 0; i < kEvictionEntries; ++i) {
        const fs::path link_path =
            temp_dir / ("eviction_entry_" + std::to_string(i) + ".bin");
        fs::create_hard_link(backing_path, link_path, ec);
        if (!check(!ec, "failed to create eviction hardlink")) {
            return false;
        }
        eviction_keys.push_back(fs::canonical(link_path).string());
        auto read_task = runtime.block_on_io(
            galay::http::StaticFileReader::read_all(eviction_keys.back(),
                                                    base_meta.file_size,
                                                    base_meta.inode,
                                                    base_meta.last_modified,
                                                    base_meta.last_modified_nsec,
                                                    base_meta.status_changed,
                                                    base_meta.status_changed_nsec));
        if (!check(read_task.has_value() && read_task->has_value() &&
                   read_task->value().size() == kLargeAllocThreshold,
                   "failed to populate 64KiB eviction entry")) {
            return false;
        }
    }

    const std::string truncated_content(64, 'T');
    if (!check(write_file_bytes(backing_path, truncated_content),
               "failed to truncate backing file to 64 bytes")) {
        return false;
    }
    const auto old_write_time = fs::last_write_time(backing_path, ec);
    if (!check(!ec, "failed to read backing file mtime")) {
        return false;
    }
    fs::last_write_time(backing_path, old_write_time + std::chrono::seconds(2), ec);
    if (!check(!ec, "failed to advance backing file mtime")) {
        return false;
    }

    auto truncated_meta_task = runtime.block_on_io(
        galay::http::StaticFileReader::inspect(backing_path.string()));
    if (!check(truncated_meta_task.has_value() && truncated_meta_task->has_value(),
               "failed to inspect truncated backing file")) {
        return false;
    }
    const auto truncated_meta = truncated_meta_task->value();
    if (!check(truncated_meta.file_size == truncated_content.size(),
               "truncated backing file size mismatch")) {
        return false;
    }

    for (const std::string& key : eviction_keys) {
        auto read_task = runtime.block_on_io(
            galay::http::StaticFileReader::read_all(key,
                                                    truncated_meta.file_size,
                                                    truncated_meta.inode,
                                                    truncated_meta.last_modified,
                                                    truncated_meta.last_modified_nsec,
                                                    truncated_meta.status_changed,
                                                    truncated_meta.status_changed_nsec));
        if (!check(read_task.has_value() && read_task->has_value() &&
                   read_task->value() == truncated_content,
                   "failed to re-read invalidated eviction entry")) {
            return false;
        }
    }

    // Cache two 64-byte canary files, unlink the first canary, and verify it still hits cache.
    const std::string canary1_content(64, 'A');
    const std::string canary2_content(64, 'B');
    const fs::path canary1_path = temp_dir / "canary_1.bin";
    const fs::path canary2_path = temp_dir / "canary_2.bin";
    if (!check(write_file_bytes(canary1_path, canary1_content), "failed to write canary1") ||
        !check(write_file_bytes(canary2_path, canary2_content), "failed to write canary2")) {
        return false;
    }

    auto canary1_meta_task = runtime.block_on_io(
        galay::http::StaticFileReader::inspect(canary1_path.string()));
    auto canary2_meta_task = runtime.block_on_io(
        galay::http::StaticFileReader::inspect(canary2_path.string()));
    if (!check(canary1_meta_task.has_value() && canary1_meta_task->has_value(),
               "failed to inspect canary1") ||
        !check(canary2_meta_task.has_value() && canary2_meta_task->has_value(),
               "failed to inspect canary2")) {
        return false;
    }
    const auto canary1_meta = canary1_meta_task->value();
    const auto canary2_meta = canary2_meta_task->value();

    auto canary1_populate = runtime.block_on_io(
        galay::http::StaticFileReader::read_all(canary1_meta.canonical_path,
                                                canary1_meta.file_size,
                                                canary1_meta.inode,
                                                canary1_meta.last_modified,
                                                canary1_meta.last_modified_nsec,
                                                canary1_meta.status_changed,
                                                canary1_meta.status_changed_nsec));
    auto canary2_populate = runtime.block_on_io(
        galay::http::StaticFileReader::read_all(canary2_meta.canonical_path,
                                                canary2_meta.file_size,
                                                canary2_meta.inode,
                                                canary2_meta.last_modified,
                                                canary2_meta.last_modified_nsec,
                                                canary2_meta.status_changed,
                                                canary2_meta.status_changed_nsec));
    if (!check(canary1_populate.has_value() && canary1_populate->has_value() &&
               canary1_populate->value() == canary1_content,
               "failed to populate canary1 in cache") ||
        !check(canary2_populate.has_value() && canary2_populate->has_value() &&
               canary2_populate->value() == canary2_content,
               "failed to populate canary2 in cache")) {
        return false;
    }

    fs::remove(canary1_path, ec);
    if (!check(!ec, "failed to unlink canary1")) {
        return false;
    }

    auto canary1_hit = runtime.block_on_io(
        galay::http::StaticFileReader::read_all(canary1_meta.canonical_path,
                                                canary1_meta.file_size,
                                                canary1_meta.inode,
                                                canary1_meta.last_modified,
                                                canary1_meta.last_modified_nsec,
                                                canary1_meta.status_changed,
                                                canary1_meta.status_changed_nsec));
    if (!check(canary1_hit.has_value() && canary1_hit->has_value() &&
               canary1_hit->value() == canary1_content,
               "unlinked canary1 unexpectedly missed cache (m_total_bytes underflow suspected)")) {
        return false;
    }

    return true;
}

} // namespace

int main()
{
    const std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        ("galay-static-reader-" + std::to_string(static_cast<long long>(::getpid())) + ".txt");
    const std::string content = "0123456789abcdefghijklmnopqrstuvwxyz";
    {
        std::ofstream output(path, std::ios::binary);
        if (!check(output.good(), "failed to create static reader fixture")) {
            return 1;
        }
        output << content;
    }

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    auto started = runtime.start();
    if (!check(started.has_value(), "failed to start runtime")) {
        std::filesystem::remove(path);
        return 1;
    }

    auto metadata_task = runtime.block_on_io(galay::http::StaticFileReader::inspect(path.string()));
    if (!check(metadata_task.has_value(), "metadata task failed")) {
        runtime.stop();
        std::filesystem::remove(path);
        return 1;
    }
    auto metadata = std::move(metadata_task.value());
    if (!check(metadata.has_value(), "metadata result failed") ||
        !check(metadata->file_size == content.size(), "metadata size mismatch") ||
        !check(metadata->inode != 0, "metadata inode should be populated") ||
        !check(metadata->canonical_path == std::filesystem::canonical(path).string(),
               "metadata canonical path mismatch")) {
        runtime.stop();
        std::filesystem::remove(path);
        return 1;
    }

    // Exercise metadata-validated small-file cache (miss -> populate -> hit)
    auto cached_miss_task = runtime.block_on_io(
        galay::http::StaticFileReader::read_all(metadata->canonical_path,
                                                metadata->file_size,
                                                metadata->inode,
                                                metadata->last_modified,
                                                metadata->last_modified_nsec,
                                                metadata->status_changed,
                                                metadata->status_changed_nsec));
    auto cached_hit_task = runtime.block_on_io(
        galay::http::StaticFileReader::read_all(metadata->canonical_path,
                                                metadata->file_size,
                                                metadata->inode,
                                                metadata->last_modified,
                                                metadata->last_modified_nsec,
                                                metadata->status_changed,
                                                metadata->status_changed_nsec));
    if (!check(cached_miss_task.has_value() && cached_miss_task->has_value() &&
               cached_miss_task->value() == content, "cached miss readAll content mismatch") ||
        !check(cached_hit_task.has_value() && cached_hit_task->has_value() &&
               cached_hit_task->value() == content, "cached hit readAll content mismatch")) {
        runtime.stop();
        std::filesystem::remove(path);
        return 1;
    }

    auto all_task = runtime.block_on_io(
        galay::http::StaticFileReader::read_all(path.string(), content.size()));
    if (!check(all_task.has_value(), "readAll task failed")) {
        runtime.stop();
        std::filesystem::remove(path);
        return 1;
    }
    auto all = std::move(all_task.value());
    if (!check(all.has_value(), "readAll result failed") ||
        !check(all.value() == content, "readAll content mismatch")) {
        runtime.stop();
        std::filesystem::remove(path);
        return 1;
    }

    auto range_task = runtime.block_on_io(
        galay::http::StaticFileReader::read_at(path.string(), 7, 11));
    if (!check(range_task.has_value(), "readAt task failed")) {
        runtime.stop();
        std::filesystem::remove(path);
        return 1;
    }
    auto range = std::move(range_task.value());
    if (!check(range.has_value(), "readAt result failed") ||
        !check(range.value() == content.substr(7, 11), "readAt content mismatch")) {
        runtime.stop();
        std::filesystem::remove(path);
        return 1;
    }

    auto invalid_task = runtime.block_on_io(
        galay::http::StaticFileReader::read_at(
            path.string(), std::numeric_limits<size_t>::max(), 1));
    if (!check(invalid_task.has_value(), "invalid readAt task failed")) {
        runtime.stop();
        std::filesystem::remove(path);
        return 1;
    }
    auto invalid = std::move(invalid_task.value());
    if (!check(!invalid.has_value(), "invalid readAt unexpectedly succeeded") ||
        !check(invalid.error().code == galay::http::StaticFileReadErrorCode::kInvalidRange,
               "invalid readAt returned the wrong error")) {
        runtime.stop();
        std::filesystem::remove(path);
        return 1;
    }

    auto session_task = runtime.block_on_io(galay::http::StaticFileReader::open(path.string()));
    if (!check(session_task.has_value(), "open session task failed")) {
        runtime.stop();
        std::filesystem::remove(path);
        return 1;
    }
    auto session_result = std::move(session_task.value());
    if (!check(session_result.has_value(), "open session result failed")) {
        runtime.stop();
        std::filesystem::remove(path);
        return 1;
    }
    auto session = std::move(session_result.value());
    auto session_read_task = runtime.block_on_io(session.read_at(19, 6));
    if (!check(session_read_task.has_value(), "session read task failed")) {
        runtime.stop();
        std::filesystem::remove(path);
        return 1;
    }
    auto session_read = std::move(session_read_task.value());
    if (!check(session_read.has_value(), "session read result failed") ||
        !check(session_read.value() == content.substr(19, 6), "session read content mismatch")) {
        runtime.stop();
        std::filesystem::remove(path);
        return 1;
    }

    auto descriptor_task = runtime.block_on_io(
        galay::http::StaticFileReader::open_for_sendfile(path.string()));
    if (!check(descriptor_task.has_value(), "openForSendfile task failed")) {
        runtime.stop();
        std::filesystem::remove(path);
        return 1;
    }
    auto descriptor = std::move(descriptor_task.value());
    if (!check(descriptor.has_value() && descriptor->valid(),
               "openForSendfile result failed")) {
        runtime.stop();
        std::filesystem::remove(path);
        return 1;
    }

    auto missing_task = runtime.block_on_io(
        galay::http::StaticFileReader::inspect(path.string() + ".missing"));
    if (!check(missing_task.has_value(), "missing metadata task failed") ||
        !check(!missing_task.value().has_value(), "missing metadata unexpectedly succeeded")) {
        runtime.stop();
        std::filesystem::remove(path);
        return 1;
    }

    if (!check(test_small_file_cache_oom_and_eviction_invariants(runtime),
               "small-file cache OOM and eviction invariant regression failed")) {
        descriptor->close();
        runtime.stop();
        std::filesystem::remove(path);
        return 1;
    }

    descriptor->close();
    runtime.stop();
    std::filesystem::remove(path);
    std::cout << "T90-StaticFileReader PASS\n";
    return 0;
}
