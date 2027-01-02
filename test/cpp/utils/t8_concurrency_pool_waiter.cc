#include "test_common.hpp"
#include <galay/cpp/galay-utils/algorithm/consistent_hash.hpp>
#include <galay/cpp/galay-utils/encoding/huffman.hpp>
#include <galay/cpp/galay-utils/resilience/circuit_breaker.hpp>
#include <galay/cpp/galay-utils/system/process.hpp>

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
    assert(threadPoolSource.find("m_activeTasks") == std::string::npos);
    assert(threadPoolSource.find("std::make_shared") == std::string::npos);
    assert(threadPoolSource.find("std::bind") == std::string::npos);

    const auto submit = threadPoolSource.find("const bool enqueued = m_tasks.enqueue");
    const auto rollback = threadPoolSource.find("finish_queued_task();", submit);
    const auto release_submitter = threadPoolSource.find("end_submit();", submit);
    assert(submit != std::string::npos && rollback != std::string::npos);
    assert(release_submitter != std::string::npos && rollback < release_submitter);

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

    // Keep the only worker occupied until stop_now has discarded the queued item.
    ThreadPool stopping(1);
    TaskWaiter discarded;
    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};
    assert(stopping.execute([&] {
        entered.store(true);
        entered.notify_one();
        release.wait(false);
    }));
    entered.wait(false);
    assert(discarded.add_task(stopping, [] { std::abort(); }));
    std::thread shutdown([&] { stopping.stop_now(); });
    while (stopping.pending_tasks() != 0) std::this_thread::yield();
    release.store(true);
    release.notify_one();
    shutdown.join();
    assert(discarded.wait_for(std::chrono::milliseconds(100)));
    assert(!discarded.add_task(stopping, [] {}));
    assert(discarded.wait_for(std::chrono::milliseconds(0)));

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

void test_thread_pool_stop_waits_for_slow_and_queued_tasks() {
    // Regression for P0-17: stop() must not signal workers to exit before wait_all() completes.
    for (int round = 0; round < 5; ++round) {
        ThreadPool pool(2);
        std::atomic<int> completed{0};
        // Task 1 sleeps > 20ms (worker wait_dequeue_timed window) before submitting follow-up work
        // or while queued tasks sit behind it.
        assert(pool.execute([&completed]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            ++completed;
        }));
        assert(pool.execute([&completed]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            ++completed;
        }));
        for (int i = 0; i < 8; ++i) {
            assert(pool.execute([&completed]() {
                ++completed;
            }));
        }
        pool.stop();
        assert(pool.is_stopped());
        assert(completed.load() == 10);
    }
}

void test_blocking_object_pool_destroy_while_waiting() {
    // Regression for P0-18: destroying BlockingObjectPool while threads block in acquire()/try_acquire_for()
    // must keep shared State alive until waiters return nullptr without UAF.
    for (int round = 0; round < 10; ++round) {
        auto pool = std::make_unique<BlockingObjectPool<int>>(1);
        auto held = pool->acquire();
        assert(held != nullptr);

        std::atomic<int> returned_null{0};
        std::thread t1([raw = pool.get(), &returned_null]() {
            if (!raw->acquire()) {
                returned_null.fetch_add(1, std::memory_order_relaxed);
            }
        });
        std::thread t2([raw = pool.get(), &returned_null]() {
            if (!raw->try_acquire_for(std::chrono::seconds(5))) {
                returned_null.fetch_add(1, std::memory_order_relaxed);
            }
        });

        // The pool, the lease and both blocked calls must each hold the shared state.
        const auto& state = held.get_deleter().state;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (state.use_count() < 4 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
        assert(state.use_count() == 4);
        pool.reset();

        t1.join();
        t2.join();
        assert(returned_null.load() == 2);
        held.reset();
    }
}

void test_p1_utils_regressions() {
    // 1. P1-11 & P1-12: BasicCircuitBreaker epoch isolation for Closed-origin requests + non-starving Open timeout
    ManualClock::reset();
    CircuitBreakerConfig cb_cfg;
    cb_cfg.failureThreshold = 2;
    cb_cfg.successThreshold = 2;
    cb_cfg.halfOpenMaxRequests = 1;
    cb_cfg.resetTimeout = std::chrono::seconds(10);
    BasicCircuitBreaker<ManualClock> cb(cb_cfg);

    struct CbErr {
        CircuitBreakerError code = CircuitBreakerError::kOpen;
        CbErr() = default;
        explicit CbErr(CircuitBreakerError c) : code(c) {}
    };
    using CbRes = std::expected<int, CbErr>;

    // Start a request while Closed(epoch 0); inside the operation, concurrent failures trip Closed -> Open -> HalfOpen!
    auto stale_closed_fail = cb.execute([&]() -> CbRes {
        cb.on_failure();
        cb.on_failure();
        assert(cb.state() == CircuitState::Open);

        // P1-12: Late failures arriving at t=8s while already Open MUST NOT refresh m_lastFailureTimeNs!
        ManualClock::advance(std::chrono::seconds(8));
        cb.on_failure();

        // Advance to t=10s: resetTimeout(10s) from t=0 has elapsed -> must transition to HalfOpen!
        ManualClock::advance(std::chrono::seconds(2));
        assert(cb.allow_request()); // Acquires single HalfOpen probe slot (in_flight=1)
        assert(cb.state() == CircuitState::HalfOpen);
        return std::unexpected(CbErr{});
    });
    assert(!stale_closed_fail.has_value());
    // P1-11: Stale Closed(epoch 0) failure MUST NOT kick new HalfOpen back to Open!
    assert(cb.state() == CircuitState::HalfOpen);

    // Reset and test stale Closed(epoch) SUCCESS not corrupting HalfOpen success_count or in_flight
    cb.reset();
    auto stale_closed_ok = cb.execute([&]() -> CbRes {
        cb.force_open();
        ManualClock::advance(std::chrono::seconds(11));
        assert(cb.allow_request()); // HalfOpen with in_flight=1, halfOpenMaxRequests=1
        assert(cb.state() == CircuitState::HalfOpen);
        return 42;
    });
    assert(stale_closed_ok.has_value() && *stale_closed_ok == 42);
    assert(cb.state() == CircuitState::HalfOpen);
    assert(cb.success_count() == 0);
    assert(!cb.allow_request()); // in_flight is still 1 (not decremented by stale Closed request!)

    // 2. P1-13: ConsistentHash add/remove/clear dynamic snapshot reclamation under concurrent reads & reentrant hash_func
    {
        ConsistentHash ring(32);
        ring.add_node(NodeConfig{"n1", "127.0.0.1:8001", 1});
        ring.add_node(NodeConfig{"n2", "127.0.0.1:8002", 1});

        std::atomic<bool> stop_readers{false};
        std::atomic<size_t> completed_lookups{0};
        std::vector<std::thread> readers;
        for (int t = 0; t < 4; ++t) {
            readers.emplace_back([&ring, &stop_readers, &completed_lookups, t]() {
                int iter = 0;
                while (!stop_readers.load(std::memory_order_acquire)) {
                    auto picked = ring.get_node("key-" + std::to_string(t) + "-" + std::to_string(iter++));
                    assert(picked.has_value());
                    auto healthy = ring.get_healthy_node("hkey-" + std::to_string(iter));
                    assert(healthy.has_value());
                    // Only progress matters here; the previous count is unused.
                    [[maybe_unused]] const size_t previous =
                        completed_lookups.fetch_add(2, std::memory_order_relaxed);
                }
            });
        }
        for (int i = 0; i < 60; ++i) {
            ring.add_node(NodeConfig{"n3", "127.0.0.1:" + std::to_string(8100 + i), 1});
            ring.remove_node("n3");
        }
        stop_readers.store(true, std::memory_order_release);
        for (auto& r : readers) {
            r.join();
        }
        assert(completed_lookups.load(std::memory_order_relaxed) > 0);
        ring.clear();
        assert(ring.empty());

        // Reentrancy regression: user HashFunc querying/mutating another or the same ConsistentHash must not UAF
        ConsistentHash* self_ptr = nullptr;
        std::atomic<int> reentrant_depth{0};
        ConsistentHash reentrant_ring(8, [&](const std::string& key) -> uint32_t {
            if (self_ptr != nullptr && reentrant_depth.fetch_add(1, std::memory_order_relaxed) == 0) {
                self_ptr->add_node(NodeConfig{"reentrant-extra", "127.0.0.1:9900", 1});
                (void)self_ptr->node_count();
                self_ptr->remove_node("reentrant-extra");
            }
            reentrant_depth.fetch_sub(1, std::memory_order_relaxed);
            return MurmurHash3Util::hash32(key);
        });
        reentrant_ring.add_node(NodeConfig{"base", "127.0.0.1:9000", 1});
        self_ptr = &reentrant_ring;
        auto reentrant_pick = reentrant_ring.get_node("probe-reentrant");
        assert(reentrant_pick.has_value() && reentrant_pick->id == "base");
        self_ptr = nullptr;
    }

    // 3. P1-14: ThreadPool submitting empty callables / move-only callables must not crash or deadlock
    {
        ThreadPool pool(2);
        std::function<void()> empty_fn;
        assert(pool.execute(empty_fn));
        auto sub_res = pool.submit(std::function<void()>{});
        assert(sub_res.has_value());

        void (*null_fp)() = nullptr;
        assert(pool.submit(null_fp).has_value());
        assert(pool.submit(std::packaged_task<void()>{}).has_value());

        std::atomic<int> move_only_sum{0};
        auto small_ptr = std::make_unique<int>(19);
        assert(pool.submit([p = std::move(small_ptr), &move_only_sum]() {
            move_only_sum.fetch_add(*p, std::memory_order_relaxed);
        }).has_value());

        std::array<uint64_t, 16> big_payload{1, 2, 3, 4, 5, 6, 7, 8};
        auto big_ptr = std::make_unique<int>(23);
        assert(pool.submit([p = std::move(big_ptr), big_payload, &move_only_sum]() {
            move_only_sum.fetch_add(*p + static_cast<int>(big_payload[0]), std::memory_order_relaxed);
        }).has_value());

        // R1-97: add_task supports move-only callables & move-only arguments without make_shared/bind,
        // and non-throwing heap fallback surfaces ThreadPoolError::kEnqueueFailed on allocation failure.
        auto move_only_closure_fut = pool.add_task([p = std::make_unique<int>(31)]() {
            return *p + 11;
        });
        assert(move_only_closure_fut.has_value());
        assert(move_only_closure_fut->get() == 42);

        auto move_only_arg_fut = pool.add_task(
            [](std::unique_ptr<int> p, int extra) { return *p + extra; },
            std::make_unique<int>(50),
            8);
        assert(move_only_arg_fut.has_value());
        assert(move_only_arg_fut->get() == 58);

        struct FailingHeapCallable {
            std::array<uint64_t, 16> payload{};
            void operator()() const noexcept {}
            static void* operator new(std::size_t, const std::nothrow_t&) noexcept {
                return nullptr;
            }
            static void operator delete(void*) noexcept {}
            static void operator delete(void*, const std::nothrow_t&) noexcept {}
        };
        const auto alloc_fail = pool.submit(FailingHeapCallable{});
        assert(!alloc_fail.has_value());
        assert(alloc_fail.error() == ThreadPoolError::kEnqueueFailed);

        pool.wait_all();
        assert(move_only_sum.load(std::memory_order_acquire) == 43);
        assert(pool.pending_tasks() == 0);
        pool.stop();
    }

    // 4. P1-15: TaskWaiter reuse after timeout/cancel cycles without semaphore permit leakage
    {
        ThreadPool pool(2);
        TaskWaiter waiter;
        for (int round = 0; round < 16; ++round) {
            std::atomic<bool> release_flag{false};
            auto sub = waiter.add_task(pool, [&release_flag]() {
                while (!release_flag.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
            });
            assert(sub.has_value());
            (void)waiter.wait_for(std::chrono::microseconds(100));
            release_flag.store(true, std::memory_order_release);
            waiter.wait();
        }
        std::atomic<bool> block_second{true};
        assert(waiter.add_task(pool, [&block_second]() {
            while (block_second.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }).has_value());
        assert(!waiter.wait_for(std::chrono::milliseconds(2)));
        block_second.store(false, std::memory_order_release);
        waiter.wait();
    }

    // 5. P1-16: Process::spawn async-signal-safe pre-fork argv preparation
    {
        const auto pid = Process::spawn("/usr/bin/true", {"arg1", "arg2"});
        assert(pid > 0);
        const auto status = Process::wait(pid);
        assert(status.has_value() && status->code == 0 && !status->signaled);
    }

    // 6. P1-17: HuffmanDecoder::decode_bits must cap reserve() by valid_bits / m_minCodeLen
    {
        HuffmanTable<char> table;
        assert(table.add_code('A', 0b0, 1).has_value());
        assert(table.add_code('B', 0b1, 1).has_value());
        HuffmanDecoder<char> decoder(table, 1, 1);

        // Huge anti-bomb max_symbols (1 Gi elements) with empty and 4-bit input must not OOM!
        constexpr size_t kHugeCap = static_cast<size_t>(1ULL << 30);
        auto empty_dec = decoder.decode_bits({}, 0, kHugeCap);
        assert(empty_dec.has_value() && empty_dec->empty() && empty_dec->capacity() == 0);

        const uint8_t one_byte = 0b01010000;
        auto short_dec = decoder.decode_bits(std::span<const uint8_t>(&one_byte, 1), 4, kHugeCap);
        assert(short_dec.has_value() && short_dec->size() == 4);
        assert(short_dec->capacity() <= 16);
    }

    // 7. ObjectPool Deleter 在池满且 destroyer 抛异常时不得二次调用 destroyer
    {
        std::atomic<int> destroy_calls{0};
        ObjectPool<int> pool(
            0,
            1,
            []() { return new int(42); },
            [&destroy_calls](int* p) {
                destroy_calls.fetch_add(1, std::memory_order_relaxed);
                delete p;
                throw std::runtime_error("destroyer failure");
            });

        auto first = pool.acquire();
        auto second = pool.acquire();
        assert(first != nullptr && second != nullptr);
        first.reset();   // 归还到池中 (pool.size() == maxSize == 1)
        second.reset();  // 池已满，仅调用一次 destroyer，不得因异常触发 double-destroy
        assert(destroy_calls.load(std::memory_order_relaxed) == 1);
    }

    // 8. UTILS-R2-003: ObjectPool::shrink() 在 destroyer 抛异常时不逃逸且完整销毁所有已摘除对象
    {
        std::atomic<int> destroy_calls{0};
        {
            ObjectPool<int> pool(
                5,
                5,
                []() { return new int(7); },
                [&destroy_calls](int* p) {
                    destroy_calls.fetch_add(1, std::memory_order_relaxed);
                    delete p;
                    throw std::runtime_error("shrink destroyer failure");
                });
            assert(pool.size() == 5);
            pool.shrink(1);
            assert(pool.size() == 1);
            assert(destroy_calls.load(std::memory_order_relaxed) == 4);
        }
        assert(destroy_calls.load(std::memory_order_relaxed) == 5);
    }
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
        test_thread_pool_stop_waits_for_slow_and_queued_tasks();
        test_blocking_object_pool_destroy_while_waiting();
        test_p1_utils_regressions();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Test failed with exception: " << e.what() << std::endl;
        return 1;
    }
}
