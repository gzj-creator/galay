#include <galay/cpp/galay-etcd/async/client.h>
#include "integration_config.h"

#include <galay/cpp/galay-kernel/async/async_waiter.h>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

using galay::etcd::AsyncEtcdClient;
using galay::etcd::EtcdConfig;
using galay::kernel::IOScheduler;
using galay::kernel::Runtime;
using galay::kernel::RuntimeBuilder;
using galay::kernel::Task;

namespace
{

std::string now_suffix()
{
    const auto now = std::chrono::high_resolution_clock::now().time_since_epoch();
    return std::to_string(std::chrono::duration_cast<std::chrono::microseconds>(now).count());
}

int fail(const std::string& message)
{
    std::cerr << "[FAIL] " << message << '\n';
    return 1;
}

struct TaskWatchState {
    galay::kernel::AsyncWaiter<void> created;
    galay::kernel::AsyncWaiter<std::string> observed;
};

Task<void> observe_watch(std::shared_ptr<TaskWatchState> state,
                         galay::etcd::EtcdWatchResponse response)
{
    if (response.created) {
        // A reconnect may repeat the creation acknowledgement.
        (void)state->created.notify();
    }
    if (!response.events.empty()) {
        // Only the first value is needed for this one-shot observation.
        (void)state->observed.notify(std::move(response.events.front().kv.value));
    }
    co_return;
}

Task<void> run_task_watch(IOScheduler* scheduler,
                        std::string endpoint,
                        std::atomic<bool>* done,
                        int* exit_code)
{
    auto finish = [&](int code) {
        *exit_code = code;
        done->store(true, std::memory_order_release);
    };

    EtcdConfig config;
    config.endpoint = endpoint;
    config.api_prefix = "/v3";

    auto client = galay::etcd::AsyncEtcdClientBuilder().scheduler(scheduler).config(config).build();

    auto conn = co_await client.connect();
    if (!conn.has_value()) {
        finish(fail("connect failed: " + conn.error().message()));
        co_return;
    }

    const std::string key = "/galay-etcd/async-task-watch/" + now_suffix();
    const std::string value = "watch-value-" + now_suffix();
    auto watch_state = std::make_shared<TaskWatchState>();

    auto watch_started = client.watch(
        key,
        AsyncEtcdClient::WatchTaskHandler(
            [watch_state](galay::etcd::EtcdWatchResponse response) {
                return observe_watch(watch_state, std::move(response));
            }));
    if (!watch_started.has_value()) {
        finish(fail("task watch start failed: " + watch_started.error().message()));
        co_return;
    }

    if (!co_await watch_state->created.wait().timeout(std::chrono::seconds(3))) {
        finish(fail("server did not acknowledge task watch creation"));
        co_return;
    }
    auto put = co_await client.put(key, value);
    if (!put.has_value()) {
        finish(fail("put failed: " + put.error().message()));
        co_return;
    }

    auto observed = co_await watch_state->observed.wait().timeout(std::chrono::seconds(3));
    if (!observed) {
        finish(fail("task watch did not observe put"));
        co_return;
    }
    if (*observed != value) {
        finish(fail("task watch value mismatch"));
        co_return;
    }

    auto close = co_await client.close();
    if (!close.has_value()) {
        finish(fail("close failed: " + close.error().message()));
        co_return;
    }

    std::cout << "ASYNC TASK WATCH TEST PASSED\n";
    finish(0);
}

} // namespace

int main(int argc, char** argv)
{
    if (const int skip_code = etcd_test::require_integration_enabled_or_skip("etcd.task_watch");
        skip_code != 0) {
        return skip_code;
    }

    const std::string endpoint = argc > 1 ? argv[1] : "http://127.0.0.1:2379";

    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    runtime.start();

    auto* scheduler = runtime.get_next_io_scheduler();
    if (scheduler == nullptr) {
        runtime.stop();
        return fail("failed to get io scheduler");
    }

    std::atomic<bool> done{false};
    int exit_code = 1;
    if (!galay::kernel::schedule_task(scheduler, run_task_watch(scheduler, endpoint, &done, &exit_code))) {
        runtime.stop();
        return fail("failed to schedule async task watch test");
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
    while (!done.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    if (!done.load(std::memory_order_acquire)) {
        exit_code = fail("async task watch test timeout");
    }

    runtime.stop();
    return exit_code;
}
