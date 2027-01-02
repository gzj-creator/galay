#include <galay/cpp/galay-rpc/discovery/etcd_service_registry.h>
#include <galay/cpp/galay-kernel/async/async_waiter.h>

#include <atomic>
#include <functional>
#include <cstdlib>
#include <unistd.h>
#include <iostream>
#include <vector>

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

RpcEndpointInfo endpoint()
{
    RpcEndpointInfo info;
    info.host = "127.0.0.1";
    info.port = 7010;
    info.service = "Echo";
    info.instance_id = "fake-1";
    info.weight = 100;
    info.status = RpcEndpointStatus::Serving;
    return info;
}

// RPC-010 mock registry whose watch_async suspends indefinitely when hang_watch is true.
struct HangingWatchRegistry {
    bool hang_watch = true;
    std::atomic<int> watch_attempts{0};
    galay::kernel::AsyncWaiter<std::expected<uint64_t, RpcError>> hang_waiter;

    std::expected<std::vector<RpcEndpointInfo>, RpcError> discover(const std::string& service) const {
        RpcEndpointInfo info = endpoint();
        info.service = service;
        return std::vector<RpcEndpointInfo>{info};
    }

    galay::kernel::Task<std::expected<std::vector<RpcEndpointInfo>, RpcError>>
    discover_async(std::string service) const {
        co_return discover(service);
    }

    std::expected<uint64_t, RpcError> watch(
        const std::string&,
        std::function<void(const RpcEndpointEvent&)>) {
        return uint64_t{77};
    }

    galay::kernel::Task<std::expected<uint64_t, RpcError>>
    watch_async(std::string, std::function<void(const RpcEndpointEvent&)>) {
        watch_attempts.fetch_add(1, std::memory_order_relaxed);
        if (hang_watch) {
            auto waited = co_await hang_waiter.wait();
            if (!waited.has_value()) {
                co_return std::unexpected(RpcError(RpcErrorCode::kInternalError, "wait failed"));
            }
            co_return *waited;
        }
        co_return uint64_t{77};
    }

    void unwatch(const std::string&, uint64_t) noexcept {}
};

galay::kernel::Task<bool> run_rpc010_early_destroy_on_io(
    RpcRegistryDiscovery<HangingWatchRegistry>* discovery,
    HangingWatchRegistry* reg)
{
    auto pending = discovery->resolve_infos_async("HangSvc");
    galay::kernel::TaskRef ref =
        galay::kernel::detail::TaskAccess::detach_task(std::move(pending));
    auto* sched = galay::kernel::detail::current_scheduler();
    ref.state()->m_scheduler = sched;
    ref.state()->m_handle.resume();
    // Wait until discover_async completes and watch_async parks on hang_waiter
    for (int i = 0; i < 50 && reg->watch_attempts.load(std::memory_order_acquire) == 0; ++i) {
        galay::kernel::AsyncWaiter<void> pause_waiter;
        (void)co_await pause_waiter.wait().timeout(std::chrono::milliseconds(5));
    }
    const bool parked = reg->watch_attempts.load(std::memory_order_acquire) == 1;
    // Destroy resolve_infos_async frame early while suspended in watch_async
    galay::kernel::detail::destroy_task_frame(ref.state());
    co_return parked;
}

bool test_rpc010_watch_placeholder_raii_cleanup()
{
    HangingWatchRegistry reg;
    RpcRegistryDiscovery<HangingWatchRegistry> discovery(reg);

    galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    if (!rt.start().has_value()) {
        return false;
    }

    auto early_ok = rt.block_on_io(run_rpc010_early_destroy_on_io(&discovery, &reg));
    if (!early_ok || !*early_ok) {
        rt.stop();
        return false;
    }

    // Now allow watch_async() to succeed; WatchPlaceholderGuard must have cleared the 0 placeholder
    // so the second resolve_infos_async() installs the real watch!
    reg.hang_watch = false;
    auto res = rt.block_on_io(discovery.resolve_infos_async("HangSvc"));
    rt.stop();
    return res.has_value() && res->has_value() && !(*res)->empty() &&
           reg.watch_attempts.load(std::memory_order_relaxed) == 2;
}

bool integration_enabled()
{
    const char* value = std::getenv("GALAY_IT_ENABLE");
    if (value == nullptr || value[0] == '\0') {
        return false;
    }
    const std::string enabled(value);
    return enabled == "1" || enabled == "true" || enabled == "TRUE" ||
           enabled == "yes" || enabled == "YES" || enabled == "on" ||
           enabled == "ON";
}

} // namespace

int main()
{
    RpcEndpointCache cache;
    FakeEtcdServiceRegistry fake;
    if (auto rc = expect(fake.register_endpoint(endpoint()).has_value(),
                         "fake registry register failed")) {
        return rc;
    }
    auto discovered = fake.discover("Echo");
    if (auto rc = expect(discovered.has_value() && discovered->size() == 1,
                         "fake registry discover contract failed")) {
        return rc;
    }

    bool watched = false;
    auto watch = fake.watch("Echo", [&](const RpcEndpointEvent& event) {
        cache.apply(event);
        watched = true;
    });
    if (auto rc = expect(watch.has_value() && *watch != 0, "fake registry watch failed")) {
        return rc;
    }
    watched = false;
    auto updated = endpoint();
    updated.port = 7011;
    if (auto rc = expect(fake.register_endpoint(updated).has_value(),
                         "fake registry update failed")) {
        return rc;
    }
    if (auto rc = expect(watched, "fake registry did not notify watcher")) {
        return rc;
    }
    if (auto rc = expect(cache.selectable("Echo").size() == 1 &&
                             cache.selectable("Echo").front().port == 7011,
                         "fake registry did not update endpoint cache")) {
        return rc;
    }
    if (auto rc = expect(fake.deregister_endpoint("Echo", "fake-1").has_value(),
                         "fake registry deregister failed")) {
        return rc;
    }
    if (auto rc = expect(cache.snapshot("Echo").empty(),
                         "fake registry did not remove endpoint from cache")) {
        return rc;
    }
    fake.unwatch("Echo", *watch);

    if (auto rc = expect(test_rpc010_watch_placeholder_raii_cleanup(),
                         "RPC-010 WatchPlaceholderGuard did not clean up 0 placeholder on early destroy")) {
        return rc;
    }

    const char* endpoint_env = std::getenv("GALAY_ETCD_ENDPOINT");
    if (endpoint_env == nullptr || endpoint_env[0] == '\0' || !integration_enabled()) {
        std::cout << "RPC etcd real integration SKIP: set GALAY_IT_ENABLE=1 and GALAY_ETCD_ENDPOINT\n";
        std::cout << "RPC etcd registry contract PASS\n";
        return 0;
    }

#ifdef GALAY_RPC_HAS_ETCD
    const std::string prefix = "/galay/rpc/test-" + std::to_string(::getpid());
    std::atomic<unsigned> first_events{0};
    std::atomic<unsigned> second_events{0};
    EtcdServiceRegistry registry(RpcEtcdRegistryConfig{.endpoint = endpoint_env,
                                                       .prefix = prefix, .lease_ttl_seconds = 90,
                                                       .watch_poll_interval = std::chrono::minutes(1)});
    auto real_result = registry.integration_available();
    if (auto rc = expect(real_result.has_value(), "real etcd adapter reported unavailable")) {
        return rc;
    }
    auto first = endpoint();
    if (!registry.register_endpoint(first)) return 1;
    auto watch_a = registry.watch(first.service, [&](const RpcEndpointEvent&) { ++first_events; });
    auto watch_b = registry.watch(first.service, [&](const RpcEndpointEvent&) { ++second_events; });
    if (!watch_a || !watch_b) return 1;
    const bool snapshots = first_events == 1 && second_events == 1;
    registry.unwatch(first.service, *watch_a);
    registry.unwatch(first.service, *watch_b);
    auto etcd = galay::etcd::EtcdClientBuilder().endpoint(endpoint_env).build();
    if (!etcd.connect()) return 1;
    auto before = etcd.get(prefix + "/Echo/", true);
    if (!before || before->size() != 1 || before->front().lease <= 0 ||
        !etcd.revoke_lease(before->front().lease)) return 1;
    // The final unwatch must have discarded the polling snapshot. A new
    // subscriber must see the empty registry immediately after revocation.
    std::atomic<unsigned> after_unwatch{0};
    auto watch_c = registry.watch(first.service, [&](const RpcEndpointEvent&) { ++after_unwatch; });
    if (!watch_c || after_unwatch != 0) return 1;
    registry.unwatch(first.service, *watch_c);
    auto second = first;
    second.instance_id = "fake-2";
    if (!registry.register_endpoint(second)) return 1;
    auto after = etcd.get(prefix + "/Echo/", true);
    const bool restored = after && after->size() == 2 && after->front().lease > 0 &&
        after->front().lease == after->back().lease && after->front().lease != before->front().lease;
    if (!snapshots) std::cerr << "second watcher did not receive the full initial snapshot\n";
    if (!restored) std::cerr << "replacement lease did not restore both registered endpoints\n";
    if (!snapshots || !restored || first_events != 1 || second_events != 1) return 1;
#else
    std::cout << "RPC etcd real integration SKIP: galay-rpc was built without galay-etcd\n";
#endif

    std::cout << "RPC etcd registry contract PASS\n";
    return 0;
}
