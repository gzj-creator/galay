#include <galay/cpp/galay-rpc/kernel/rpc_policy.h>

#include <chrono>
#include <expected>
#include <iostream>
#include <atomic>
#include <optional>
#include <thread>
#include <vector>

using namespace galay::rpc;

namespace {

using RetryResult = std::expected<int, RpcError>;

int expect(bool condition, const char* message)
{
    if (!condition) {
        std::cerr << message << "\n";
        return 1;
    }
    return 0;
}

} // namespace

int main()
{
    RpcRetryPolicy policy;
    policy.max_attempts = 3;
    policy.initial_backoff = std::chrono::milliseconds(0);
    policy.max_backoff = std::chrono::milliseconds(0);
    policy.jitter_ratio = 0.0;
    policy.retryable_errors = {RpcErrorCode::kUnavailable};

    RpcCallOptions idempotent;
    idempotent.idempotent(true);

    int attempts = 0;
    auto succeeds_on_second = RpcRetryController::run_sync<RetryResult>(
        policy,
        idempotent,
        [&]() -> RetryResult {
            ++attempts;
            if (attempts == 1) {
                return std::unexpected(RpcError(RpcErrorCode::kUnavailable, "temporary"));
            }
            return 42;
        });
    if (auto rc = expect(succeeds_on_second.has_value() && succeeds_on_second.value() == 42,
                         "retryable unavailable did not succeed on second attempt")) {
        return rc;
    }
    if (auto rc = expect(attempts == 2, "retry attempt count was not exact for success path")) {
        return rc;
    }

    RpcCallOptions non_idempotent;
    attempts = 0;
    auto non_idempotent_result = RpcRetryController::run_sync<RetryResult>(
        policy,
        non_idempotent,
        [&]() -> RetryResult {
            ++attempts;
            return std::unexpected(RpcError(RpcErrorCode::kUnavailable, "temporary"));
        });
    if (auto rc = expect(!non_idempotent_result.has_value() &&
                             non_idempotent_result.error().code() == RpcErrorCode::kUnavailable,
                         "non-idempotent retry returned wrong error")) {
        return rc;
    }
    if (auto rc = expect(attempts == 1, "non-idempotent call retried by default")) {
        return rc;
    }

    RpcCallOptions deadline_options;
    deadline_options.idempotent(true).deadline(RpcClock::now());
    attempts = 0;
    auto deadline_result = RpcRetryController::run_sync<RetryResult>(
        policy,
        deadline_options,
        [&]() -> RetryResult {
            ++attempts;
            return std::unexpected(RpcError(RpcErrorCode::kUnavailable, "temporary"));
        });
    if (auto rc = expect(!deadline_result.has_value() &&
                             deadline_result.error().code() == RpcErrorCode::kDeadlineExceeded,
                         "expired deadline did not stop retry loop")) {
        return rc;
    }
    if (auto rc = expect(attempts == 0, "operation ran despite expired deadline")) {
        return rc;
    }

    RpcCallOptions override_attempts;
    override_attempts.idempotent(true).max_attempts(2);
    attempts = 0;
    auto exact_attempts = RpcRetryController::run_sync<RetryResult>(
        policy,
        override_attempts,
        [&]() -> RetryResult {
            ++attempts;
            return std::unexpected(RpcError(RpcErrorCode::kUnavailable, "temporary"));
        });
    if (auto rc = expect(!exact_attempts.has_value() &&
                             exact_attempts.error().code() == RpcErrorCode::kUnavailable,
                         "retry exhaustion returned wrong error")) {
        return rc;
    }
    if (auto rc = expect(attempts == 2, "max attempts override was not exact")) {
        return rc;
    }

    // RPC-009: Multithreaded compute_backoff with jitter must use noexcept seed init and stay in bounds.
    {
        RpcRetryPolicy jitter_policy;
        jitter_policy.initial_backoff = std::chrono::milliseconds(10);
        jitter_policy.max_backoff = std::chrono::milliseconds(100);
        jitter_policy.jitter_ratio = 0.5;

        std::atomic<bool> bounds_ok{true};
        std::vector<std::thread> workers;
        workers.reserve(4);
        for (int t = 0; t < 4; ++t) {
            workers.emplace_back([&]() {
                for (uint32_t i = 1; i <= 200; ++i) {
                    const uint32_t attempt = (i % 6) + 1;
                    const auto backoff = RpcRetryController::compute_backoff(jitter_policy, attempt);
                    if (backoff < std::chrono::milliseconds(0) ||
                        backoff > std::chrono::milliseconds(150)) {
                        bounds_ok.store(false, std::memory_order_release);
                    }
                }
            });
        }
        for (auto& w : workers) {
            w.join();
        }
        if (auto rc = expect(bounds_ok.load(std::memory_order_acquire),
                             "RPC-009 compute_backoff jitter returned out-of-range duration")) {
            return rc;
        }
    }

    std::cout << "RPC retry policy PASS\n";
    return 0;
}
