/**
 * @file b7_file_io_throughput.cc
 * @brief 每个 worker 在独立文件上交替写入、回读，只有全部完成才报告吞吐。
 */

#include "../common/benchmark_environment.h"
#include "test/cpp/common/stdout_log.h"
#include <galay/cpp/galay-kernel/core/runtime.h>
#ifdef USE_EPOLL
#include <galay/cpp/galay-kernel/async/async_aio.h>
#else
#include <galay/cpp/galay-kernel/async/async_file.h>
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

using namespace galay::kernel;

namespace {

#ifdef USE_EPOLL
using File = galay::async::AsyncAio;
using OpenMode = galay::async::AioOpenMode;
#else
using File = galay::async::AsyncFile;
using OpenMode = galay::async::FileOpenMode;
#endif

std::atomic_flag interrupted{};

void signal_handler(int) {
    interrupted.test_and_set(std::memory_order_relaxed);
}

struct BenchConfig {
    size_t num_workers = 4;
    size_t operations_per_worker = 1000;
    size_t block_size = 4096;
    size_t batch_size = 1;
    std::string test_dir = "/tmp";
};

#ifdef USE_EPOLL
bool batch_complete(const std::expected<std::vector<ssize_t>, IOError>& result,
                    size_t count, size_t block_size) {
    if (!result) {
        LogError("AIO commit failed", result.error().message());
        return false;
    }
    if (result->size() != count) {
        LogError("Unexpected completion count", result->size(), count);
        return false;
    }
    for (const auto bytes : *result) {
        if (bytes != static_cast<ssize_t>(block_size)) {
            LogError("Unexpected AIO result", bytes, "expected", block_size);
            return false;
        }
    }
    return true;
}
#endif

Task<bool> benchmark_worker(File& file, const BenchConfig& config) {
    const size_t block = config.block_size;
#ifdef USE_EPOLL
    const size_t capacity = std::min(config.operations_per_worker, config.batch_size);
    using Buffer = std::unique_ptr<char[], decltype(&File::free_aligned_buffer)>;
    Buffer read_buffer(File::alloc_aligned_buffer(block * capacity, 4096), File::free_aligned_buffer);
    Buffer write_buffer(File::alloc_aligned_buffer(block * capacity, 4096), File::free_aligned_buffer);
    if (!read_buffer || !write_buffer) {
        LogError("Failed to allocate aligned buffers");
        co_return false;
    }
#else
    constexpr size_t capacity = 1;
    auto read_buffer = std::make_unique_for_overwrite<char[]>(block);
    auto write_buffer = std::make_unique_for_overwrite<char[]>(block);
#endif
    for (size_t i = 0; i < block * capacity; ++i) {
        write_buffer[i] = static_cast<char>('A' + i % 26);
    }
    for (size_t ops = 0; ops < config.operations_per_worker;) {
        if (interrupted.test(std::memory_order_relaxed)) co_return false;
        const size_t count = std::min(capacity, config.operations_per_worker - ops);
        const auto offset = static_cast<off_t>(ops * block);
#ifdef USE_EPOLL
        for (size_t i = 0; i < count; ++i) {
            file.pre_write(write_buffer.get() + i * block, block, offset + i * block);
        }
        const auto written = co_await file.commit();
        if (!batch_complete(written, count, block)) co_return false;
        for (size_t i = 0; i < count; ++i) {
            file.pre_read(read_buffer.get() + i * block, block, offset + i * block);
        }
        const auto read = co_await file.commit();
        if (!batch_complete(read, count, block)) co_return false;
#else
        const auto written = co_await file.write(write_buffer.get(), block, offset);
        if (!written || *written != block) {
            LogError("File write failed", written ? std::to_string(*written) : written.error().message());
            co_return false;
        }
        const auto read = co_await file.read(read_buffer.get(), block, offset);
        if (!read || *read != block) {
            LogError("File read failed", read ? std::to_string(*read) : read.error().message());
            co_return false;
        }
#endif
        if (std::memcmp(read_buffer.get(), write_buffer.get(), count * block) != 0) {
            LogError("File readback mismatch at offset", offset);
            co_return false;
        }
        ops += count;
    }
    co_return true;
}

bool run_benchmark(const BenchConfig& config) {
    auto runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    const auto started = runtime.start();
    if (!started) {
        LogError("Runtime start failed", started.error().message());
        return false;
    }

    // 独立目录避免覆盖已有文件。打开后立即 unlink，描述符由 File 持有。
    std::string dir = config.test_dir + "/galay_bench_XXXXXX";
    if (!::mkdtemp(dir.data())) {
        const int error = errno;
        LogError("Failed to create temporary directory", dir, std::strerror(error));
        return false;
    }
    std::vector<File> files(config.num_workers);
    bool ok = true;
    for (size_t i = 0; i < files.size(); ++i) {
        const std::string path = dir + "/" + std::to_string(i);
        const auto opened = files[i].open(path, OpenMode::ReadWrite);
        if (!opened) {
            LogError("Failed to open file", path, opened.error().message());
            ok = false;
            break;
        }
        if (::unlink(path.c_str()) != 0) {
            const int error = errno;
            LogError("Failed to remove file", path, std::strerror(error));
            ok = false;
            break;
        }
    }
    if (::rmdir(dir.c_str()) != 0) {
        const int error = errno;
        LogError("Failed to remove directory", dir, std::strerror(error));
        return false;
    }
    if (!ok) return false;

    std::vector<JoinHandle<bool>> workers;
    workers.reserve(files.size());
    const auto start = std::chrono::steady_clock::now();
    for (auto& file : files) {
        auto handle = runtime.spawn_io(benchmark_worker(file, config));
        if (!handle) {
            LogError("Worker submission failed", handle.error().message());
            ok = false;
            break;
        }
        workers.push_back(std::move(*handle));
    }
    // 失败时同样等已投递的 worker 结束，避免释放仍被借用的文件与缓冲区。
    for (auto& worker : workers) {
        const auto result = worker.join();
        if (!result) {
            LogError("Worker join failed", result.error().message());
            ok = false;
        } else if (!*result) {
            ok = false;
        }
    }
    const double seconds = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - start).count();
    runtime.stop();
    if (!ok || seconds <= 0 || interrupted.test(std::memory_order_relaxed)) return false;

    const size_t operations = config.num_workers * config.operations_per_worker;
    const double mib = operations * config.block_size / 1048576.0;
    const double iops = operations / seconds;
    LogInfo("=== Benchmark Results ===");
    LogInfo(std::format("Duration: {:.2f} seconds", seconds));
    LogInfo(std::format("Total Reads: {}, Total Writes: {}", operations, operations));
    LogInfo(std::format("Total Bytes Read: {:.2f} MB, Total Bytes Written: {:.2f} MB", mib, mib));
    LogInfo(std::format("Read IOPS: {:.2f}, Write IOPS: {:.2f}", iops, iops));
    LogInfo(std::format("Read Throughput: {:.2f} MB/s, Write Throughput: {:.2f} MB/s",
                        mib / seconds, mib / seconds));
    LogInfo(std::format("Total Errors: {}", 0));
    return true;
}

} // namespace

int main(int argc, char* argv[]) {
    if (!galay::benchmark::initialize_benchmark_environment()) return 1;
    if (std::signal(SIGINT, signal_handler) == SIG_ERR ||
        std::signal(SIGTERM, signal_handler) == SIG_ERR) {
        const int error = errno;
        LogError("Failed to register signal handler", std::strerror(error));
        return 1;
    }

    BenchConfig config;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            std::cout << "Usage: " << argv[0]
                      << " [-w workers] [-n blocks-per-worker] [-b block-bytes]"
                         " [-batch AIO-batch-size] [-d directory]\n";
            return 0;
        }
        if (++i >= argc) return 2;
        if (arg == "-d") {
            config.test_dir = argv[i];
            continue;
        }
        const std::string_view text = argv[i];
        size_t value = 0;
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
        if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || !value) {
            LogError("Expected a positive integer for", arg);
            return 2;
        }
        if (arg == "-w") config.num_workers = value;
        else if (arg == "-n") config.operations_per_worker = value;
        else if (arg == "-b") config.block_size = value;
        else if (arg == "-batch") config.batch_size = value;
        else return 2;
    }
    if (config.operations_per_worker > std::numeric_limits<off_t>::max() / config.block_size ||
        config.num_workers > std::numeric_limits<size_t>::max() /
            config.operations_per_worker / config.block_size) {
        LogError("File size or byte count overflow");
        return 2;
    }
    LogInfo(std::format("Workers: {}, Operations per worker: {}, Block size: {}, AIO batch size: {}",
                        config.num_workers, config.operations_per_worker, config.block_size, config.batch_size));
    return run_benchmark(config) ? 0 : 1;
}
