#include <galay/cpp/galay-redis/async/client.h>

#include <galay/cpp/galay-kernel/core/runtime.h>
#include "integration_config.h"

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>

using namespace galay::redis;
using namespace galay::kernel;
using namespace std::chrono_literals;

namespace {

struct TestState {
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    bool success = false;
    std::string message;
};

void finish(TestState& state, bool success, std::string message)
{
    std::lock_guard<std::mutex> lock(state.mutex);
    state.done = true;
    state.success = success;
    state.message = std::move(message);
    state.cv.notify_one();
}

std::optional<bool> parse_bool_env(const char* value)
{
    if (value == nullptr) return std::nullopt;
    std::string text(value);
    if (text == "1" || text == "true" || text == "TRUE") return true;
    if (text == "0" || text == "false" || text == "FALSE") return false;
    return std::nullopt;
}

Task<void> run_localhost_rediss_smoke(IOScheduler* scheduler, TestState* state, const char* url)
{
    RedissClientConfig tls_config;
    if (const char* ca_path = std::getenv("GALAY_REDIS_TLS_CA")) {
        tls_config.ca_path = ca_path;
    }
    if (const auto verify_peer = parse_bool_env(std::getenv("GALAY_REDIS_TLS_VERIFY_PEER"))) {
        tls_config.verify_peer = *verify_peer;
    }
    if (const char* server_name = std::getenv("GALAY_REDIS_TLS_SERVER_NAME")) {
        tls_config.server_name = server_name;
    }

    auto client = RedissClientBuilder()
                      .scheduler(scheduler)
                      .tls_config(tls_config)
                      .build();

    RedisCommandBuilder builder;

    auto connect_result = co_await client.connect(url).timeout(5s);
    if (!connect_result) {
        finish(*state, false, "connect failed: " + connect_result.error().message());
        co_return;
    }

    auto ping_result = co_await client.command(builder.ping()).timeout(5s);
    if (!ping_result) {
        finish(*state, false, "ping failed: " + ping_result.error().message());
        co_return;
    }
    if (!ping_result.value().has_value()) {
        finish(*state, false, "ping returned empty response");
        co_return;
    }

    auto close_result = co_await client.close();
    if (!close_result) {
        finish(*state, false, "close failed: " + close_result.error().message());
        co_return;
    }

    finish(*state, true, "PASS");
}

} // namespace

int main()
{
    if (const int status = redis_test::require_integration_enabled_or_skip("redis.t13.url")) {
        return status;
    }
    const char* url = std::getenv("GALAY_REDIS_TLS_LOCALHOST_URL");
    if (!url || !*url) {
        std::cout << "[SKIP] GALAY_REDIS_TLS_LOCALHOST_URL not set\n";
        return redis_test::kRedisTestSkippedExitCode;
    }

    Runtime runtime = RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(1)
        .build();
    if (!runtime.start()) return 1;

    auto* scheduler = runtime.get_next_io_scheduler();
    if (!scheduler) {
        std::cerr << "Failed to get IO scheduler\n";
        runtime.stop();
        return 1;
    }

    TestState state;
    if (!schedule_task(scheduler, run_localhost_rediss_smoke(scheduler, &state, url))) {
        runtime.stop();
        return 1;
    }

    std::unique_lock<std::mutex> lock(state.mutex);
    const bool done = state.cv.wait_for(lock, 10s, [&state]() { return state.done; });
    lock.unlock();
    runtime.stop();

    if (!done) {
        std::cerr << "T18 timed out\n";
        return 1;
    }

    std::cout << state.message << "\n";
    return state.success ? 0 : 1;
}
