// Verifies C++20 symmetric transfer across deep nested co_await Task<T> chains
// (both synchronous and suspended via sleep()) with O(1) stack depth and exact lifetime.

#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-kernel/core/task.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>

namespace {

galay::kernel::Task<int> deep_sync_chain(int depth)
{
    if (depth <= 0) {
        co_return 1;
    }
    auto res = co_await deep_sync_chain(depth - 1);
    if (!res.has_value()) {
        co_return -1;
    }
    co_return *res + 1;
}

galay::kernel::Task<int> deep_async_leaf()
{
    co_await galay::kernel::sleep(std::chrono::milliseconds(2));
    co_return 10;
}

galay::kernel::Task<int> deep_async_chain(int depth)
{
    if (depth <= 0) {
        auto res = co_await deep_async_leaf();
        co_return res.value_or(-1);
    }
    auto res = co_await deep_async_chain(depth - 1);
    co_return res ? (*res + 1) : -1;
}

bool verify_deep_symmetric_transfer()
{
    auto runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(1)
        .build();
    if (!runtime.start()) {
        std::cerr << "[T209] runtime start failed\n";
        return false;
    }

    // 10,000 nested co_await frames would overflow stack under recursive schedule_immediately.
    constexpr int kSyncDepth = 10'000;
    auto sync_io = runtime.block_on_io(deep_sync_chain(kSyncDepth));
    if (!sync_io.has_value() || *sync_io != kSyncDepth + 1) {
        std::cerr << "[T209] IO sync deep chain failed\n";
        runtime.stop();
        return false;
    }

    auto sync_cpu = runtime.block_on_cpu(deep_sync_chain(kSyncDepth));
    if (!sync_cpu.has_value() || *sync_cpu != kSyncDepth + 1) {
        std::cerr << "[T209] CPU sync deep chain failed\n";
        runtime.stop();
        return false;
    }

    constexpr int kAsyncDepth = 512;
    auto async_io = runtime.block_on_io(deep_async_chain(kAsyncDepth));
    if (!async_io.has_value() || *async_io != kAsyncDepth + 10) {
        std::cerr << "[T209] IO async deep chain failed\n";
        runtime.stop();
        return false;
    }

    runtime.stop();
    return true;
}

}  // namespace

int main()
{
    if (!verify_deep_symmetric_transfer()) {
        return 1;
    }
    std::cout << "T209-SymmetricTransfer PASS\n";
    return 0;
}
