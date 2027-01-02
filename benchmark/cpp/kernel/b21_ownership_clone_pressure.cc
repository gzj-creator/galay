/**
 * @file b21_ownership_clone_pressure.cc
 * @brief 压测 kernel move-only ownership 表面的 clone/move 与 awaitable 构造成本。
 */

#include "../common/benchmark_environment.h"

#include <galay/cpp/galay-kernel/async/async_aio.h>
#include <galay/cpp/galay-kernel/common/buffer.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/common/timer_manager.hpp>
#include <galay/cpp/galay-kernel/core/awaitable.h>

#include <chrono>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

using namespace galay::kernel;
using namespace std::chrono_literals;

namespace {

constexpr std::size_t kDefaultIterations = 100000;
constexpr std::size_t kPayloadSize = 4096;
constexpr uint64_t kTickNs = 1'000'000ULL;

struct Sample {
    double elapsed_ms = 0.0;
    double ops_per_sec = 0.0;
};

Sample make_sample(std::size_t iterations, std::chrono::steady_clock::duration elapsed)
{
    const auto elapsed_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
    return {
        .elapsed_ms = static_cast<double>(elapsed_ns) / 1'000'000.0,
        .ops_per_sec = elapsed_ns > 0
            ? static_cast<double>(iterations) * 1'000'000'000.0 / static_cast<double>(elapsed_ns)
            : 0.0,
    };
}

bool parse_iterations(int argc, char** argv, std::size_t& iterations)
{
    if (argc <= 1) {
        iterations = kDefaultIterations;
        return true;
    }

    char* end = nullptr;
    const auto parsed = std::strtoull(argv[1], &end, 10);
    if (end == argv[1] || *end != '\0' || parsed == 0) {
        std::cerr << "[B21] iterations must be a positive integer\n";
        return false;
    }
    iterations = static_cast<std::size_t>(parsed);
    return true;
}

bool bench_buffer_clone(std::size_t iterations, const std::string& payload)
{
    std::size_t bytes = 0;
    unsigned char checksum = 0;
    const auto start = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < iterations; ++i) {
        Buffer source(payload);
        Buffer cloned = source.clone();
        if (cloned.data() == source.data() || cloned.length() != payload.size()) {
            std::cerr << "[B21] Buffer clone did not produce independent storage\n";
            return false;
        }
        source.data()[0] = static_cast<char>('A' + (i % 26));
        checksum ^= static_cast<unsigned char>(cloned.data()[0]);
        bytes += cloned.length();
    }
    const auto sample = make_sample(iterations, std::chrono::steady_clock::now() - start);
    std::cout << "OwnershipBufferClone iterations=" << iterations
              << " bytes=" << bytes
              << " checksum=" << static_cast<unsigned>(checksum)
              << " elapsed_ms=" << std::fixed << std::setprecision(3) << sample.elapsed_ms
              << " ops_per_sec=" << std::setprecision(0) << sample.ops_per_sec << "\n";
    return true;
}

bool bench_buffer_move(std::size_t iterations, const std::string& payload)
{
    std::size_t bytes = 0;
    const auto start = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < iterations; ++i) {
        Buffer source(payload);
        Buffer moved(std::move(source));
        if (source.data() != nullptr || source.length() != 0 || moved.length() != payload.size()) {
            std::cerr << "[B21] Buffer move did not transfer ownership cleanly\n";
            return false;
        }
        bytes += moved.length();
    }
    const auto sample = make_sample(iterations, std::chrono::steady_clock::now() - start);
    std::cout << "OwnershipBufferMove iterations=" << iterations
              << " bytes=" << bytes
              << " elapsed_ms=" << std::fixed << std::setprecision(3) << sample.elapsed_ms
              << " ops_per_sec=" << std::setprecision(0) << sample.ops_per_sec << "\n";
    return true;
}

bool bench_timer_awaitable_construction(std::size_t iterations)
{
#ifdef USE_EPOLL
    galay::async::AsyncAio file;
#endif
    std::size_t constructed = 0;
    const auto start = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < iterations; ++i) {
        TimingWheelTimerManager manager(kTickNs);
        TimingWheelTimerManager moved_manager(std::move(manager));
        if (moved_manager.during() != kTickNs) {
            std::cerr << "[B21] moved TimingWheelTimerManager lost tick duration\n";
            return false;
        }

        SleepAwaitable sleep_awaitable(1ms);
        SleepAwaitable moved_sleep(std::move(sleep_awaitable));
        if (moved_sleep.m_delay_ns != 1'000'000ULL) {
            std::cerr << "[B21] moved SleepAwaitable lost delay state\n";
            return false;
        }

        char buffer = 0;
        IOController controller(GHandle{.fd = -1});
        auto timed_recv = RecvAwaitable(&controller, &buffer, 1).timeout(1ms);
        if (timed_recv.m_inner.m_controller != &controller || timed_recv.m_duration != 1ms) {
            std::cerr << "[B21] WithTimeout<RecvAwaitable> construction lost state\n";
            return false;
        }

#ifdef USE_EPOLL
        auto aio_commit = file.commit();
        galay::async::AioCommitAwaitable moved_aio_commit(std::move(aio_commit));
        if (!moved_aio_commit.await_ready()) {
            std::cerr << "[B21] moved AioCommitAwaitable should remain ready with no pending ops\n";
            return false;
        }
#endif

#ifdef USE_IOURING
        static int dummy_pool = 1;
        ReadyRecvChunk chunk;
        chunk.pool_lease.control = &dummy_pool;
        chunk.pool_lease.recycle_buf_fn = [](void*, uint32_t) noexcept {};
        chunk.buf_token = 7;
        ReadyRecvChunk moved_chunk(std::move(chunk));
        if (!moved_chunk.pool_lease.valid() || chunk.pool_lease.valid() ||
            moved_chunk.buf_token != 7) {
            std::cerr << "[B21] ReadyRecvChunk move should transfer pool_lease\n";
            return false;
        }
#endif

        ++constructed;
    }
    const auto sample = make_sample(constructed, std::chrono::steady_clock::now() - start);
    std::cout << "OwnershipTimerAwaitableConstruction iterations=" << constructed
              << " elapsed_ms=" << std::fixed << std::setprecision(3) << sample.elapsed_ms
              << " ops_per_sec=" << std::setprecision(0) << sample.ops_per_sec << "\n";
    return true;
}

} // namespace

int main(int argc, char** argv)
{
    if (!galay::benchmark::initialize_benchmark_environment()) {
        return 1;
    }

    std::size_t iterations = 0;
    if (!parse_iterations(argc, argv, iterations)) {
        return 1;
    }

    std::string payload(kPayloadSize, 'x');
    payload[0] = 'b';

    bool ok = true;
    ok = bench_buffer_clone(iterations, payload) && ok;
    ok = bench_buffer_move(iterations, payload) && ok;
    ok = bench_timer_awaitable_construction(iterations) && ok;
    if (ok) {
        std::cout << "B21-OwnershipClonePressure PASS\n";
    }
    return ok ? 0 : 1;
}
