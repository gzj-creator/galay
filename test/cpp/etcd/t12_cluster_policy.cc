/**
 * @file t12_cluster_policy.cc
 * @brief 用途：锁定 ETCD cluster policy、health snapshot 与 retry/backoff 的离线行为。
 */

#include <galay/cpp/galay-etcd/cluster/etcd_cluster_client.h>

#include <chrono>
#include <iostream>
#include <string>

using galay::etcd::EtcdClientStats;
using galay::etcd::EtcdClusterState;
using galay::etcd::EtcdEndpointHealthState;
using galay::etcd::EtcdEndpointPolicy;
using galay::etcd::EtcdError;
using galay::etcd::EtcdErrorType;
using galay::etcd::EtcdProductionConfig;
using galay::etcd::EtcdRetryDecision;

namespace
{

int fail(const std::string& message)
{
    std::cerr << "[FAIL] " << message << '\n';
    return 1;
}

} // namespace

int main()
{
    EtcdProductionConfig production;
    production.endpoints = {
        "http://127.0.0.1:2379",
        "http://127.0.0.1:22379",
        "http://127.0.0.1:32379",
    };
    production.endpoint_policy = EtcdEndpointPolicy::RoundRobin;
    production.retry.attempts = 4;
    production.retry.initial_backoff = std::chrono::milliseconds(10);
    production.retry.max_backoff = std::chrono::milliseconds(40);

    EtcdClusterState state(production);

    const auto first = state.select_endpoint();
    const auto second = state.select_endpoint();
    const auto third = state.select_endpoint();
    if (!first.has_value() || !second.has_value() || !third.has_value()) {
        return fail("selectEndpoint should return valid indexes");
    }
    if (*first != 0 || *second != 1 || *third != 2) {
        return fail("round robin selection order mismatch");
    }

    state.mark_failure(
        0,
        EtcdError(EtcdErrorType::kConnection, "dial failed"),
        true,
        std::chrono::system_clock::time_point(std::chrono::seconds(0)));
    const auto fourth = state.select_endpoint();
    if (!fourth.has_value() || *fourth != 1) {
        return fail("unhealthy endpoint should be skipped by round robin");
    }

    state.mark_success(1, std::chrono::system_clock::time_point(std::chrono::seconds(123)));
    const auto& snapshots = state.get_endpoint_snapshots();
    if (snapshots.size() != 3) {
        return fail("snapshot size mismatch");
    }
    if (snapshots[0].state != EtcdEndpointHealthState::Unhealthy ||
        !snapshots[0].last_error.has_value() ||
        snapshots[0].last_error->type() != EtcdErrorType::kConnection) {
        return fail("failure snapshot mismatch");
    }
    if (snapshots[1].state != EtcdEndpointHealthState::Healthy ||
        !snapshots[1].last_success_time.has_value()) {
        return fail("success snapshot mismatch");
    }
    if (snapshots[0].last_probe_time.has_value()) {
        return fail("passive request failure should not create probe timestamp");
    }

    if (state.classify_retry(EtcdError(EtcdErrorType::kConnection, "dial failed"), 0) !=
        EtcdRetryDecision::RetryNextEndpoint) {
        return fail("connection error should retry next endpoint");
    }
    if (state.classify_retry(EtcdError(EtcdErrorType::kServer, "server unavailable"), 1) !=
        EtcdRetryDecision::RetrySameEndpoint) {
        return fail("server error should retry same endpoint before limit");
    }
    if (state.classify_retry(EtcdError(EtcdErrorType::kInvalidParam, "bad key"), 0) !=
        EtcdRetryDecision::FailFast) {
        return fail("invalid param should fail fast");
    }
    if (state.classify_retry(EtcdError(EtcdErrorType::kTimeout, "timeout"), 4) !=
        EtcdRetryDecision::FailFast) {
        return fail("attempts beyond retry limit should fail fast");
    }

    if (state.backoff_for_attempt(0) != std::chrono::milliseconds(10) ||
        state.backoff_for_attempt(1) != std::chrono::milliseconds(20) ||
        state.backoff_for_attempt(2) != std::chrono::milliseconds(40) ||
        state.backoff_for_attempt(3) != std::chrono::milliseconds(40)) {
        return fail("backoff bounds mismatch");
    }

    auto large = production;
    large.retry.max_backoff = std::chrono::milliseconds::max();
    large.retry.initial_backoff = large.retry.max_backoff / 2 + std::chrono::milliseconds(1);
    const EtcdClusterState capped(large);
    if (capped.backoff_for_attempt(0) != large.retry.initial_backoff ||
        capped.backoff_for_attempt(1) != large.retry.max_backoff ||
        capped.backoff_for_attempt(70) != large.retry.max_backoff) {
        return fail("retry delay must saturate before doubling overflows");
    }

    const EtcdClientStats stats = state.get_stats();
    if (stats.request_failures != 1 || stats.endpoint_switches != 1) {
        return fail("stats should track failure and endpoint switch");
    }

    const auto probe_before_interval = state.collect_due_probes(
        std::chrono::system_clock::time_point(std::chrono::seconds(4)));
    if (!probe_before_interval.empty()) {
        return fail("probe should not fire before health interval");
    }

    const auto probe_after_interval = state.collect_due_probes(
        std::chrono::system_clock::time_point(std::chrono::seconds(5)));
    if (probe_after_interval.size() != 1 || probe_after_interval.front() != 0) {
        return fail("probe should target unhealthy endpoint after health interval");
    }

    const auto probe_duplicate = state.collect_due_probes(
        std::chrono::system_clock::time_point(std::chrono::seconds(6)));
    if (!probe_duplicate.empty()) {
        return fail("probe should not repeat before next interval window");
    }

    state.mark_probe_failure(
        0,
        EtcdError(EtcdErrorType::kTimeout, "probe timeout"),
        std::chrono::system_clock::time_point(std::chrono::seconds(7)));
    if (!snapshots[0].last_probe_time.has_value() ||
        *snapshots[0].last_probe_time != std::chrono::system_clock::time_point(std::chrono::seconds(7)) ||
        !snapshots[0].last_error.has_value() ||
        snapshots[0].last_error->type() != EtcdErrorType::kTimeout) {
        return fail("probe failure should refresh probe timestamp and last error");
    }

    const auto probe_after_failure = state.collect_due_probes(
        std::chrono::system_clock::time_point(std::chrono::seconds(12)));
    if (probe_after_failure.size() != 1 || probe_after_failure.front() != 0) {
        return fail("probe failure should schedule another probe after interval");
    }

    state.mark_probe_success(
        0,
        std::chrono::system_clock::time_point(std::chrono::seconds(13)));
    if (snapshots[0].state != EtcdEndpointHealthState::Healthy ||
        !snapshots[0].last_success_time.has_value() ||
        *snapshots[0].last_success_time != std::chrono::system_clock::time_point(std::chrono::seconds(13)) ||
        !snapshots[0].last_probe_time.has_value() ||
        *snapshots[0].last_probe_time != std::chrono::system_clock::time_point(std::chrono::seconds(13)) ||
        snapshots[0].last_error.has_value()) {
        return fail("probe success should restore healthy snapshot");
    }

    state.mark_failure(
        0,
        EtcdError(EtcdErrorType::kConnection, "down again"),
        true,
        std::chrono::system_clock::time_point(std::chrono::seconds(30)));
    const auto probe_immediate_after_recovery_failure = state.collect_due_probes(
        std::chrono::system_clock::time_point(std::chrono::seconds(30)));
    if (!probe_immediate_after_recovery_failure.empty()) {
        return fail("probe should be throttled immediately after post-recovery failure");
    }

    const auto probe_before_post_recovery_interval = state.collect_due_probes(
        std::chrono::system_clock::time_point(std::chrono::seconds(34)));
    if (!probe_before_post_recovery_interval.empty()) {
        return fail("probe should wait full health interval after post-recovery failure");
    }

    const auto probe_after_post_recovery_interval = state.collect_due_probes(
        std::chrono::system_clock::time_point(std::chrono::seconds(35)));
    if (probe_after_post_recovery_interval.size() != 1 ||
        probe_after_post_recovery_interval.front() != 0) {
        return fail("probe should fire once health interval elapses after post-recovery failure");
    }

    EtcdProductionConfig first_healthy = production;
    first_healthy.endpoint_policy = EtcdEndpointPolicy::FirstHealthy;
    EtcdClusterState first_healthy_state(first_healthy);
    first_healthy_state.mark_failure(
        0,
        EtcdError(EtcdErrorType::kConnection, "down"),
        true,
        std::chrono::system_clock::time_point(std::chrono::seconds(0)));
    const auto first_healthy_pick = first_healthy_state.select_endpoint();
    if (!first_healthy_pick.has_value() || *first_healthy_pick != 1) {
        return fail("first healthy policy should pick first non-unhealthy endpoint");
    }

    EtcdProductionConfig sticky_leader = production;
    sticky_leader.endpoint_policy = EtcdEndpointPolicy::StickyLeader;
    EtcdClusterState sticky_leader_state(sticky_leader);
    sticky_leader_state.mark_success(
        2,
        std::chrono::system_clock::time_point(std::chrono::seconds(20)));
    const auto sticky_leader_pick = sticky_leader_state.select_endpoint();
    if (!sticky_leader_pick.has_value() || *sticky_leader_pick != 2) {
        return fail("sticky leader policy should prefer known healthy leader endpoint");
    }

    sticky_leader_state.mark_failure(
        2,
        EtcdError(EtcdErrorType::kConnection, "leader down"),
        true,
        std::chrono::system_clock::time_point(std::chrono::seconds(21)));
    const auto sticky_leader_fallback = sticky_leader_state.select_endpoint();
    if (!sticky_leader_fallback.has_value() || *sticky_leader_fallback == 2) {
        return fail("sticky leader policy should fall back when leader becomes unhealthy");
    }

    std::cout << "ETCD CLUSTER POLICY TEST PASSED\n";
    return 0;
}
