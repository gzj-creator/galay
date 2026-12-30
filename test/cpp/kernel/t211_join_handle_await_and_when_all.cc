/**
 * @file t211_join_handle_await_and_when_all.cc
 * @brief 验证非阻塞 co_await JoinHandle<T>（spawn_io/spawn_cpu/spawn_blocking）以及结构化并发 when_all / when_any。
 */

#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-kernel/core/when_all.hpp>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <atomic>
#include <chrono>
#include <iostream>
#include <string>
#include <vector>

using namespace galay::kernel;
using namespace std::chrono_literals;

namespace
{

Task<int> compute_square(int value)
{
    co_return value * value;
}

Task<std::string> delayed_tag(std::string label, std::chrono::milliseconds delay)
{
    if (delay.count() > 0) {
        co_await sleep(delay);
    }
    co_return label;
}

Task<void> touch_counter(std::atomic<int>* counter)
{
    counter->fetch_add(1, std::memory_order_acq_rel);
    co_return;
}

Task<bool> check_await_root(uintptr_t expected)
{
    co_await sleep(1ms);
    const auto* current = detail::current_task_state();
    co_return current != nullptr && current->await_root_id() ==
        (expected != 0 ? expected : reinterpret_cast<uintptr_t>(current));
}

Task<bool> verify_join_handles(Runtime* runtime)
{
    const auto root = detail::current_task_state()->await_root_id();
    auto child = check_await_root(root);
    if (!child.is_valid()) {
        co_return false;
    }
    const size_t other_index = detail::current_scheduler() == runtime->get_io_scheduler(0) ? 1 : 0;
    detail::TaskAccess::task_ref(child).state()->m_scheduler = runtime->get_io_scheduler(other_index);
    auto nested = co_await std::move(child);
    auto spawned = runtime->spawn_io(check_await_root(0));
    if (!nested || !*nested || !spawned) {
        co_return false;
    }
    auto independent = co_await *spawned;
    if (!independent || !*independent) {
        std::cerr << "[T211] JoinHandle must preserve the independent task root\n";
        co_return false;
    }
    std::vector<Task<bool>> batch;
    batch.push_back(check_await_root(root));
    auto all = co_await when_all(std::move(batch));
    std::vector<Task<bool>> race;
    race.push_back(check_await_root(root));
    auto winner = co_await when_any(std::move(race));
    if (all.size() != 1 || !all[0] || !*all[0] || !winner.value || !*winner.value) {
        std::cerr << "[T211] structured child lost its parent task root\n";
        co_return false;
    }

    auto io_handle = runtime->spawn_io(compute_square(9));
    auto cpu_handle = runtime->spawn_cpu(compute_square(12));
    auto blk_handle = runtime->spawn_blocking([]() -> int {
        return 300 + 21;
    });
    auto void_counter = std::atomic<int>{0};
    auto void_handle = runtime->spawn_cpu(touch_counter(&void_counter));
    if (!io_handle || !cpu_handle || !blk_handle || !void_handle) {
        std::cerr << "[T211] spawn failed\n";
        co_return false;
    }

    auto a = co_await *io_handle;
    auto b = co_await *cpu_handle;
    auto c = co_await *blk_handle;
    auto v = co_await *void_handle;

    if (!a || !b || !c || !v || *a != 81 || *b != 144 || *c != 321 ||
        void_counter.load(std::memory_order_acquire) != 1) {
        std::cerr << "[T211] JoinHandle co_await mismatch\n";
        co_return false;
    }
    co_return true;
}

Task<bool> verify_when_all_and_any()
{
    std::atomic<int> side_effects{0};

    // 1. Variadic tuple when_all (mixed value + void tasks)
    auto [sq, tag, void_unit] = co_await when_all(
        compute_square(7),
        delayed_tag("ready", 5ms),
        touch_counter(&side_effects));
    if (!sq || !tag || !void_unit || *sq != 49 || *tag != "ready" ||
        side_effects.load(std::memory_order_acquire) != 1) {
        std::cerr << "[T211] variadic when_all mismatch\n";
        co_return false;
    }

    // 2. Vector when_all<int>
    std::vector<Task<int>> batch;
    batch.reserve(8);
    for (int i = 1; i <= 8; ++i) {
        batch.push_back(compute_square(i));
    }
    auto squares = co_await when_all(std::move(batch));
    if (squares.size() != 8 || !squares[0] || !squares[7] ||
        *squares[0] != 1 || *squares[7] != 64) {
        std::cerr << "[T211] vector when_all<int> mismatch\n";
        co_return false;
    }

    // 3. Vector when_all<void>
    std::vector<Task<void>> void_batch;
    for (int i = 0; i < 4; ++i) {
        void_batch.push_back(touch_counter(&side_effects));
    }
    auto void_res = co_await when_all(std::move(void_batch));
    if (void_res.size() != 4 || side_effects.load(std::memory_order_acquire) != 5) {
        std::cerr << "[T211] vector when_all<void> mismatch\n";
        co_return false;
    }

    // 4. when_any: fast task wins while slower loser safely drains in background without UAF
    std::vector<Task<std::string>> race_tasks;
    race_tasks.push_back(delayed_tag("slow-1", 30ms));
    race_tasks.push_back(delayed_tag("fast-winner", 2ms));
    race_tasks.push_back(delayed_tag("slow-2", 40ms));
    auto winner = co_await when_any(std::move(race_tasks));
    if (winner.index != 1 || !winner.value || *winner.value != "fast-winner") {
        std::cerr << "[T211] when_any winner mismatch: idx=" << winner.index << "\n";
        co_return false;
    }

    // Let losers complete while event loop is still active to verify clean refcounted teardown.
    co_await sleep(60ms);
    co_return true;
}

Task<bool> run_all(Runtime* runtime)
{
    auto ok1 = co_await verify_join_handles(runtime);
    if (!ok1 || !*ok1) {
        co_return false;
    }
    auto ok2 = co_await verify_when_all_and_any();
    if (!ok2 || !*ok2) {
        co_return false;
    }
    co_return true;
}

}  // namespace

int main()
{
    Runtime runtime = RuntimeBuilder().io_scheduler_count(2).parallel_scheduler_count(2).build();
    if (!runtime.start()) {
        return 1;
    }
    auto ok = runtime.block_on_io(run_all(&runtime));
    runtime.stop();
    if (!ok || !*ok) {
        return 1;
    }
    std::cout << "t211_join_handle_await_and_when_all PASSED\n";
    return 0;
}
