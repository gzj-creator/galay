/**
 * @file b13_sendfile.cc
 * @brief 用途：对比 `sendfile` 与传统 `read+send` 路径的文件传输性能差异。
 * 关键覆盖点：文件准备、两种传输路径、不同文件尺寸下的吞吐与耗时对比。
 * 通过条件：两类传输基准都能完成并输出对比数据，进程返回 0。
 */

#include "../common/benchmark_environment.h"

#include <iostream>
#include <cerrno>
#include <cstdlib>
#include <cstdio>
#include <atomic>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <unistd.h>
#include <thread>
#include <chrono>
#include <vector>
#include "benchmark/cpp/common/benchmark_sync.h"
#include <galay/cpp/galay-kernel/async/async_tcp.h>
#include <galay/cpp/galay-kernel/core/task.h>
#include "test/cpp/common/stdout_log.h"
#include "test/cpp/common/result_writer.h"

#ifdef USE_KQUEUE
#include <galay/cpp/galay-kernel/core/kqueue_scheduler.h>
using IOSchedulerType = galay::kernel::KqueueScheduler;
#endif

#ifdef USE_EPOLL
#include <galay/cpp/galay-kernel/core/epoll_scheduler.h>
using IOSchedulerType = galay::kernel::EpollScheduler;
#endif

#ifdef USE_IOURING
#include <galay/cpp/galay-kernel/core/uring_scheduler.h>
using IOSchedulerType = galay::kernel::IOUringScheduler;
#endif

using namespace galay::async;
using namespace galay::kernel;
using namespace std::chrono;

std::string test_file;
const uint16_t TEST_PORT = 9091;

galay::benchmark::CompletionLatch completion;
std::atomic<size_t> g_bytes_received{0};
std::atomic<bool> server_ok{false};

constexpr auto SERVER_ACCEPT_TIMEOUT = std::chrono::seconds(5);
constexpr auto BENCHMARK_COMPLETION_TIMEOUT = std::chrono::seconds(30);

struct BenchmarkResult {
    std::string method;
    size_t file_size;
    double duration_ms;
    double throughput_mbps;
    double cpu_usage;
};

std::vector<BenchmarkResult> g_results;

// 创建测试文件
bool create_benchmark_file(size_t size) {
    test_file = "/tmp/galay_sendfile_XXXXXX";
    int fd = ::mkstemp(test_file.data());
    if (fd < 0) {
        const int error = errno;
        LogError("Failed to create test file", std::strerror(error));
        return false;
    }

    char buffer[4096];
    std::memset(buffer, 'A', sizeof(buffer));

    size_t written = 0;
    while (written < size) {
        size_t to_write = std::min(sizeof(buffer), size - written);
        ssize_t n = write(fd, buffer, to_write);
        if (n <= 0) {
            const int error = n < 0 ? errno : EIO;
            LogError("Failed to write test file", std::strerror(error));
            break;
        }
        written += n;
    }

    const int close_error = ::close(fd) != 0 ? errno : 0;
    if (close_error) LogError("Failed to close test file", std::strerror(close_error));
    if (close_error || written != size) {
        if (std::remove(test_file.c_str()) != 0) {
            const int error = errno;
            LogError("Failed to remove test file", std::strerror(error));
        }
        return false;
    }
    LogInfo(std::format("Created benchmark file: {} bytes", size));
    return true;
}

Task<bool> server_send_file(AsyncTcpSocket& client, int fd, size_t file_size) {
    size_t total = 0;
    while (total < file_size) {
        const auto chunk = std::min(file_size - total, size_t(1024 * 1024));
        const auto sent = co_await client.sendfile(fd, total, chunk);
        if (!sent || *sent == 0) {
            LogError("sendfile failed", sent ? "unexpected EOF" : sent.error().message());
            co_return false;
        }
        total += *sent;
    }
    co_return total == file_size;
}

Task<bool> server_read_send(AsyncTcpSocket& client, int fd, size_t file_size) {
    char buffer[8192];
    size_t total = 0;
    while (total < file_size) {
        const ssize_t n = ::read(fd, buffer, sizeof(buffer));
        if (n <= 0) {
            const int error = n < 0 ? errno : EIO;
            LogError("read failed", std::strerror(error));
            co_return false;
        }
        size_t sent = 0;
        while (sent < static_cast<size_t>(n)) {
            const auto result = co_await client.send(buffer + sent, n - sent);
            if (!result || *result == 0) {
                LogError("send failed", result ? "no progress" : result.error().message());
                co_return false;
            }
            sent += *result;
        }
        total += sent;
    }
    co_return total == file_size;
}

// 两端在同一调度线程运行，完成信号由各自的协程退出路径发出。
Task<void> benchmark_server(AsyncTcpSocket listener, bool use_sendfile, size_t file_size) {
    Host clientHost;
    auto acceptResult = co_await listener.accept(&clientHost).timeout(SERVER_ACCEPT_TIMEOUT);
    if (!acceptResult) {
        LogError("Accept failed", acceptResult.error().message());
        completion.arrive();
        co_return;
    }

    AsyncTcpSocket client(acceptResult.value());
    if (const auto result = client.option().handle_non_block(); !result) {
        LogError("Failed to configure accepted socket", result.error().message());
        completion.arrive();
        co_return;
    }

    const int fd = ::open(test_file.c_str(), O_RDONLY);
    if (fd < 0) {
        const int error = errno;
        LogError("Open failed", std::strerror(error));
        completion.arrive();
        co_return;
    }
    auto transfer = use_sendfile ? server_send_file(client, fd, file_size)
                                 : server_read_send(client, fd, file_size);
    const auto result = co_await std::move(transfer);
    bool ok = result && *result;
    if (!result) LogError("Transfer failed", result.error().message());
    if (::close(fd) != 0) {
        const int error = errno;
        LogError("File close failed", std::strerror(error));
        ok = false;
    }
    if (const auto closed = co_await client.close(); !closed) {
        LogError("Peer close failed", closed.error().message());
        ok = false;
    }
    if (const auto closed = co_await listener.close(); !closed) {
        LogError("Listener close failed", closed.error().message());
        ok = false;
    }
    server_ok = ok;
    completion.arrive();
}

// 客户端
Task<void> benchmark_client(AsyncTcpSocket socket, size_t file_size) {
    Host serverHost(IPType::IPV4, "127.0.0.1", TEST_PORT);
    auto connectResult = co_await socket.connect(serverHost);
    if (!connectResult) {
        LogError("Client failed to connect to benchmark server", connectResult.error().message());
        completion.arrive();
        co_return;
    }

    char buffer[8192];
    size_t total_received = 0;

    while (total_received < file_size) {
        auto result = co_await socket.recv(buffer, sizeof(buffer));
        if (!result || result.value() == 0) break;
        total_received += result.value();
    }

    if (const auto closed = co_await socket.close(); !closed) {
        LogError("Client close failed", closed.error().message());
    } else {
        g_bytes_received = total_received;
    }
    completion.arrive();
}

// 运行基准测试
BenchmarkResult run_benchmark(bool use_sendfile, size_t file_size, const char* method_name) {
    LogInfo(std::format("\n=== Benchmark: {} ({:.2f} MB) ===", method_name, file_size / (1024.0 * 1024.0)));

    completion.reset(2);
    g_bytes_received = 0;
    server_ok = false;

    auto listener = AsyncTcpSocket::create();
    auto client = AsyncTcpSocket::create();
    if (!listener || !client) {
        LogError("Socket creation failed", (!listener ? listener.error() : client.error()).message());
        return {};
    }
    // 服务端先发数据，TCP_DEFER_ACCEPT 在这里会等到超时才交付连接。
    const Host endpoint(IPType::IPV4, "127.0.0.1", TEST_PORT);
    auto ready = listener->option().handle_reuse_addr();
    if (ready) ready = listener->bind(endpoint);
    if (ready) ready = listener->listen(128);
    if (!ready) {
        LogError("Server setup failed", ready.error().message());
        return {};
    }
    IOSchedulerType scheduler;
    if (const auto started = scheduler.start(); !started) {
        LogError("Scheduler start failed", started.error().message());
        return {};
    }
    const auto start_time = steady_clock::now();
    const bool submitted = schedule_task(scheduler, benchmark_server(std::move(*listener), use_sendfile, file_size)) &&
                           schedule_task(scheduler, benchmark_client(std::move(*client), file_size));
    const bool completed = submitted && completion.wait_for(BENCHMARK_COMPLETION_TIMEOUT);
    const auto end_time = steady_clock::now();
    scheduler.stop();
    if (!completed || !server_ok.load() || g_bytes_received.load() != file_size) {
        LogError("Transfer incomplete", method_name, submitted, completed, g_bytes_received.load(), file_size);
        return {};
    }

    const double duration_ms = duration<double, std::milli>(end_time - start_time).count();
    if (duration_ms <= 0) return {};
    const double throughput_mbps = (file_size / (1024.0 * 1024.0)) / (duration_ms / 1000.0);

    BenchmarkResult result;
    result.method = method_name;
    result.file_size = file_size;
    result.duration_ms = duration_ms;
    result.throughput_mbps = throughput_mbps;
    result.cpu_usage = 0.0; // TODO: 实现 CPU 使用率监控

    LogInfo(std::format("Duration: {:.2f} ms", duration_ms));
    LogInfo(std::format("Throughput: {:.2f} MB/s", throughput_mbps));
    LogInfo(std::format("Bytes received: {}", g_bytes_received.load()));

    return result;
}

// 打印结果表格
void print_results() {
    LogInfo("\n========================================");
    LogInfo("Performance Comparison Results");
    LogInfo("========================================");
    LogInfo(std::format("{:<20} {:<15} {:<15} {:<15}", "Method", "File Size", "Duration(ms)", "Throughput(MB/s)"));
    LogInfo("------------------------------------------------------------------------");

    for (const auto& result : g_results) {
        LogInfo(std::format("{:<20} {:<15.2f} {:<15.2f} {:<15.2f}",
                            result.method,
                            result.file_size / (1024.0 * 1024.0),
                            result.duration_ms,
                            result.throughput_mbps));
    }

    LogInfo("========================================\n");

    // 计算性能提升
    if (g_results.size() >= 2) {
        for (size_t i = 0; i < g_results.size(); i += 2) {
            if (i + 1 < g_results.size()) {
                double improvement = (g_results[i].throughput_mbps / g_results[i + 1].throughput_mbps - 1.0) * 100.0;
                LogInfo(std::format("sendfile vs read+send ({:.0f}MB): {:.1f}% faster",
                                    g_results[i].file_size / (1024.0 * 1024.0),
                                    improvement));
            }
        }
    }
}

int main() {
    if (!galay::benchmark::initialize_benchmark_environment()) {
        return 1;
    }

    LogInfo("=== SendFile Performance Benchmark ===\n");

    std::vector<size_t> test_sizes = {
        1 * 1024 * 1024,      // 1MB
        10 * 1024 * 1024,     // 10MB
        50 * 1024 * 1024,     // 50MB
        100 * 1024 * 1024     // 100MB
    };

    for (size_t size : test_sizes) {
        if (!create_benchmark_file(size)) return 1;

        // 测试 sendfile
        auto result1 = run_benchmark(true, size, "sendfile");
        g_results.push_back(result1);

        std::this_thread::sleep_for(std::chrono::milliseconds(500));

        // 测试 read+send
        auto result2 = run_benchmark(false, size, "read+send");
        g_results.push_back(result2);
        if (std::remove(test_file.c_str()) != 0) {
            const int error = errno;
            LogError("Failed to remove test file", std::strerror(error));
            return 1;
        }
        if (result1.file_size != size || result2.file_size != size) return 1;

        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }

    print_results();

    galay::test::TestResultWriter writer("test_sendfile_benchmark");
    for (size_t i = 0; i < g_results.size(); ++i) {
        writer.add_test();
        writer.add_passed();
    }
    writer.write_result();

    return 0;
}
