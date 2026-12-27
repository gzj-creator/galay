#include <galay/cpp/galay-rpc/kernel/rpc_policy.h>

#include <chrono>
#include <expected>
#include <iostream>

using namespace galay::rpc;

namespace {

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
    RpcGovernancePolicy policy;
    policy.rate_limit.enabled = true;
    policy.rate_limit.capacity = 1;
    policy.rate_limit.refill_per_second = 0.0;
    policy.circuit_breaker.enabled = true;
    policy.circuit_breaker.failure_threshold = 2;
    policy.circuit_breaker.success_threshold = 1;
    policy.circuit_breaker.half_open_max_requests = 1;
    policy.circuit_breaker.reset_timeout = std::chrono::seconds(0);

    RpcGovernanceController controller(policy);

    auto first = controller.try_acquire_permit();
    if (auto rc = expect(first.has_value(), "first limiter permit was rejected")) {
        return rc;
    }
    auto limited = controller.try_acquire_permit();
    if (auto rc = expect(!limited.has_value() &&
                             limited.error().code() == RpcErrorCode::kRateLimited,
                         "limiter rejection did not return RATE_LIMITED")) {
        return rc;
    }

    controller.release(*first);
    auto after_release = controller.try_acquire_permit();
    if (auto rc = expect(after_release.has_value(), "released limiter permit was not reusable")) {
        return rc;
    }

    controller.on_failure(*after_release);
    controller.release(*after_release);

    auto second_fail = controller.try_acquire_permit();
    if (auto rc = expect(second_fail.has_value(), "second permit before tripping breaker failed")) {
        return rc;
    }
    controller.on_failure(*second_fail);
    controller.release(*second_fail);

    auto open = controller.try_acquire_permit();
    if (auto rc = expect(!open.has_value() &&
                             open.error().code() == RpcErrorCode::kCircuitOpen,
                         "open breaker did not return CIRCUIT_OPEN")) {
        return rc;
    }

    auto probe = controller.try_acquire_permit();
    if (auto rc = expect(probe.has_value(), "half-open probe was not allowed after reset timeout")) {
        return rc;
    }
    auto second_probe = controller.try_acquire_permit();
    if (auto rc = expect(!second_probe.has_value() &&
                             second_probe.error().code() == RpcErrorCode::kCircuitOpen,
                         "half-open allowed more than one probe")) {
        return rc;
    }

    controller.on_success(*probe);
    controller.release(*probe);
    auto recovered = controller.try_acquire_permit();
    if (auto rc = expect(recovered.has_value(), "successful half-open probe did not close breaker")) {
        return rc;
    }
    controller.on_success(*recovered);
    controller.release(*recovered);

    // R1-38 regression: While Open cooldown has NOT elapsed, repeated calls must fast-fail with
    // kCircuitOpen BEFORE touching TokenBucketLimiter tokens (so bucket tokens are not drained).
    RpcGovernancePolicy cooldown_policy;
    cooldown_policy.rate_limit.enabled = true;
    cooldown_policy.rate_limit.capacity = 2;
    cooldown_policy.rate_limit.refill_per_second = 0.01;
    cooldown_policy.circuit_breaker.enabled = true;
    cooldown_policy.circuit_breaker.failure_threshold = 1;
    cooldown_policy.circuit_breaker.success_threshold = 1;
    cooldown_policy.circuit_breaker.half_open_max_requests = 1;
    cooldown_policy.circuit_breaker.reset_timeout = std::chrono::seconds(5);

    RpcGovernanceController cooldown_gov(cooldown_policy);
    auto trip_permit = cooldown_gov.try_acquire_permit();
    if (auto rc = expect(trip_permit.has_value(), "initial cooldown permit failed")) {
        return rc;
    }
    cooldown_gov.on_failure(*trip_permit);
    cooldown_gov.release(*trip_permit);

    for (int i = 0; i < 8; ++i) {
        auto blocked = cooldown_gov.try_acquire_permit();
        if (auto rc = expect(!blocked.has_value() &&
                                 blocked.error().code() == RpcErrorCode::kCircuitOpen,
                             "Open cooldown burned token-bucket tokens instead of fast-failing kCircuitOpen")) {
            return rc;
        }
    }

    std::cout << "RPC governance PASS\n";
    return 0;
}
