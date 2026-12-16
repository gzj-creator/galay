#include <string>
#include <expected>
#include <coroutine>
#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>

#include <galay/cpp/galay-kernel/core/runtime.h>

#include "../common/async_result.h"
#include "../common/config.h"

import galay.mongo;

using namespace galay::kernel;
using namespace galay::mongo;

struct RunState
{
    std::atomic<bool> done{false};
    std::atomic<bool> ok{true};
    std::string error;
};

struct AsyncClientConfig
{
    MongoConfig mongo;
    AsyncMongoConfig async;
};

Task<void> run(IOScheduler* scheduler,
               RunState* state,
               AsyncClientConfig cfg)
{
    auto client = AsyncMongoClientBuilder().scheduler(scheduler).config(cfg.async).build();

    const std::expected<bool, MongoError> conn_result =
        mongo_example::unwrap_mongo_task_result(co_await client.connect(cfg.mongo),
                                             MongoErrorType::kConnection);
    if (!conn_result) {
        state->ok.store(false, std::memory_order_relaxed);
        state->error = conn_result.error().message();
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    const std::expected<MongoReply, MongoError> ping_result =
        mongo_example::unwrap_mongo_task_result(co_await client.ping(cfg.mongo.database),
                                             MongoErrorType::kCommand);
    if (!ping_result) {
        state->ok.store(false, std::memory_order_relaxed);
        state->error = ping_result.error().message();
        state->done.store(true, std::memory_order_release);
        co_return;
    }

    co_await client.close();
    state->done.store(true, std::memory_order_release);
}

int main()
{
    const auto mongo_cfg = mongo_example::load_mongo_config_from_env();
    const auto async_cfg = mongo_example::load_async_mongo_config_from_env();

    Runtime runtime;
    runtime.start();

    auto* scheduler = runtime.get_next_io_scheduler();
    if (!scheduler) {
        std::cerr << "No scheduler available" << std::endl;
        runtime.stop();
        return 1;
    }

    RunState state;
    if (!schedule_task(scheduler, run(scheduler, &state, AsyncClientConfig{mongo_cfg, async_cfg}))) {
        std::cerr << "Failed to schedule async ping task" << std::endl;
        runtime.stop();
        return 1;
    }

    using namespace std::chrono_literals;
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!state.done.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(50ms);
    }

    runtime.stop();

    if (!state.done.load(std::memory_order_acquire)) {
        std::cerr << "Async ping timeout" << std::endl;
        return 1;
    }

    if (!state.ok.load(std::memory_order_relaxed)) {
        std::cerr << "Async ping failed: " << state.error << std::endl;
        return 1;
    }

    std::cout << "Async Mongo ping OK" << std::endl;
    return 0;
}
