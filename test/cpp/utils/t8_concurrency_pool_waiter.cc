#include "test_common.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>

void test_concurrency_header_layout() {
    const auto sourceRoot = std::filesystem::path(GALAY_UTILS_SOURCE_DIR);
    assert(!std::filesystem::exists(sourceRoot / "galay-utils/tool"));
    assert(std::filesystem::exists(sourceRoot / "galay-utils/common/pool.hpp"));
    assert(std::filesystem::exists(sourceRoot / "galay-utils/thread/thread.hpp"));
}

void test_pool() {
    std::cout << "=== Testing Pool ===" << std::endl;

    // Basic object pool
    ObjectPool<std::string> pool(5, 10);
    assert(pool.size() == 5);

    {
        auto obj1 = pool.acquire();
        *obj1 = "test";
        assert(pool.size() == 4);

        auto obj2 = pool.acquire();
        assert(pool.size() == 3);
    }
    // Objects returned to pool
    assert(pool.size() == 5);

    // Blocking pool
    BlockingObjectPool<int> blockingPool(3);
    assert(blockingPool.available() == 3);

    {
        auto obj = blockingPool.acquire();
        assert(blockingPool.available() == 2);
    }
    assert(blockingPool.available() == 3);

    std::cout << "Pool tests passed!" << std::endl;
}

// ==================== Thread Tests ====================

void test_thread_pool_uses_concurrent_queue_without_mutex() {
    std::ifstream input(std::string(GALAY_UTILS_SOURCE_DIR) + "/galay-utils/thread/thread.hpp");
    assert(input.good());

    std::ostringstream buffer;
    buffer << input.rdbuf();
    const std::string source = buffer.str();

    const auto threadPoolStart = source.find("class ThreadPool");
    const auto waiterStart = source.find("class TaskWaiter");
    const auto removedListNode = source.find("struct ListNode");
    const auto removedThreadSafeList = source.find("class ThreadSafeList");
    assert(threadPoolStart != std::string::npos);
    assert(waiterStart != std::string::npos);
    assert(removedListNode == std::string::npos);
    assert(removedThreadSafeList == std::string::npos);

    const std::string threadPoolSource = source.substr(threadPoolStart, waiterStart - threadPoolStart);
    const std::string waiterSource = source.substr(waiterStart);

    assert(threadPoolSource.find("moodycamel::BlockingConcurrentQueue") != std::string::npos);
    assert(threadPoolSource.find("std::mutex") == std::string::npos);
    assert(threadPoolSource.find("std::condition_variable") == std::string::npos);
    assert(threadPoolSource.find("lock_guard") == std::string::npos);
    assert(threadPoolSource.find("unique_lock") == std::string::npos);

    assert(waiterSource.find("std::mutex") == std::string::npos);
    assert(waiterSource.find("std::condition_variable") == std::string::npos);
    assert(waiterSource.find("lock_guard") == std::string::npos);
    assert(waiterSource.find("unique_lock") == std::string::npos);
}

void test_thread() {
    std::cout << "=== Testing Thread ===" << std::endl;

    ThreadPool pool(4);
    assert(pool.thread_count() == 4);

    // Add tasks with futures
    std::vector<std::future<int>> futures;
    for (int i = 0; i < 10; ++i) {
        auto fut = pool.add_task([i]() {
            return i * i;
        });
        assert(fut.has_value());
        futures.push_back(std::move(*fut));
    }

    // Check results
    for (int i = 0; i < 10; ++i) {
        assert(futures[i].get() == i * i);
    }

    // Task waiter
    TaskWaiter waiter;
    std::atomic<int> counter{0};

    for (int i = 0; i < 5; ++i) {
        auto submitted = waiter.add_task(pool, [&counter]() {
            ++counter;
        });
        assert(submitted.has_value());
    }

    waiter.wait();
    assert(counter == 5);

    // TaskWaiter wait_for timeout + early destruction safety (no UAF when worker finishes later)
    std::atomic<bool> release_slow_task{false};
    std::atomic<bool> slow_task_done{false};
    {
        TaskWaiter transient_waiter;
        auto submitted = transient_waiter.add_task(pool, [&]() {
            while (!release_slow_task.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            slow_task_done.store(true, std::memory_order_release);
        });
        assert(submitted.has_value());
        assert(!transient_waiter.wait_for(std::chrono::milliseconds(2)));
    }
    release_slow_task.store(true, std::memory_order_release);
    pool.wait_all();
    assert(slow_task_done.load(std::memory_order_acquire));

    // Edge cases for thread pool
    // Zero thread pool
    ThreadPool zeroPool(0);
    assert(zeroPool.thread_count() > 0); // Should default to hardware concurrency

    // Empty task list
    TaskWaiter emptyWaiter;
    emptyWaiter.wait(); // Should not hang
    assert(emptyWaiter.wait_for(std::chrono::milliseconds(1)));

    ThreadPool stoppedPool(1);
    stoppedPool.stop();

    auto rejected = stoppedPool.add_task([] { return 1; });
    assert(!rejected.has_value());
    assert(rejected.error() == ThreadPoolError::kStopped);

    std::atomic<int> ignored{0};
    assert(!stoppedPool.execute([&ignored] {
        ++ignored;
    }));
    assert(ignored == 0);

    std::cout << "Thread tests passed!" << std::endl;
}

// ==================== RateLimiter Tests ====================

void test_stress_pool() {
    std::cout << "=== Stress Testing Pool ===" << std::endl;

    BlockingObjectPool<int> pool(32);
    const int numThreads = 4;
    const int opsPerThread = 2000;
    std::atomic<int> acquired{0};

    auto start = std::chrono::high_resolution_clock::now();

    std::vector<std::thread> threads;
    for (int t = 0; t < numThreads; ++t) {
        threads.emplace_back([&]() {
            for (int i = 0; i < opsPerThread; ++i) {
                auto obj = pool.try_acquire_for(std::chrono::microseconds(1));
                if (obj) {
                    ++acquired;
                    *obj = i;
                }
            }
        });
    }

    for (auto& t : threads) {
        t.join();
    }

    auto end = std::chrono::high_resolution_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();

    int totalOps = numThreads * opsPerThread;
    double opsPerSec = (totalOps * 1000.0) / duration;

    std::cout << "  Threads: " << numThreads << std::endl;
    std::cout << "  Total ops: " << totalOps << std::endl;
    std::cout << "  Duration: " << duration << "ms" << std::endl;
    std::cout << "  Throughput: " << std::fixed << std::setprecision(0) << opsPerSec << " ops/sec" << std::endl;
    std::cout << "  Acquired: " << acquired << std::endl;
    std::cout << "  Pool available: " << pool.available() << std::endl;

    assert(pool.available() == 32);

    std::cout << "Pool stress test passed!" << std::endl;
}

void test_stress_thread_pool() {
    std::cout << "=== Stress Testing ThreadPool ===" << std::endl;

    ThreadPool pool(4);
    const int numTasks = 4096;
    std::atomic<int> completed{0};

    auto start = std::chrono::high_resolution_clock::now();

    for (int i = 0; i < numTasks; ++i) {
        assert(pool.execute([&completed]() {
            ++completed;
        }));
    }

    pool.wait_all();

    auto end = std::chrono::high_resolution_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();

    double tasksPerSec = (numTasks * 1000.0) / duration;

    std::cout << "  Thread count: " << pool.thread_count() << std::endl;
    std::cout << "  Total tasks: " << numTasks << std::endl;
    std::cout << "  Duration: " << duration << "ms" << std::endl;
    std::cout << "  Throughput: " << std::fixed << std::setprecision(0) << tasksPerSec << " tasks/sec" << std::endl;
    std::cout << "  Completed: " << completed << std::endl;

    assert(completed == numTasks);

    std::cout << "ThreadPool stress test passed!" << std::endl;
}

// ==================== Main ====================

int main() {
    std::cout << "\n=== concurrency_test ===" << std::endl;
    try {
        test_concurrency_header_layout();
        test_pool();
        test_thread_pool_uses_concurrent_queue_without_mutex();
        test_thread();
        test_stress_pool();
        test_stress_thread_pool();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Test failed with exception: " << e.what() << std::endl;
        return 1;
    }
}
