#include <galay/cpp/galay-rpc/discovery/etcd_service_registry.h>

#include <cstdlib>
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
    FakeEtcdServiceRegistry fake("/galay/rpc");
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

    const char* endpoint_env = std::getenv("GALAY_ETCD_ENDPOINT");
    if (endpoint_env == nullptr || endpoint_env[0] == '\0' || !integration_enabled()) {
        std::cout << "RPC etcd real integration SKIP: set GALAY_IT_ENABLE=1 and GALAY_ETCD_ENDPOINT\n";
        std::cout << "RPC etcd registry contract PASS\n";
        return 0;
    }

#ifdef GALAY_RPC_HAS_ETCD
    EtcdServiceRegistry registry(RpcEtcdRegistryConfig{.endpoint = endpoint_env,
                                                       .prefix = "/galay/rpc/test"});
    auto real_result = registry.integration_available();
    if (auto rc = expect(real_result.has_value(), "real etcd adapter reported unavailable")) {
        return rc;
    }
#else
    std::cout << "RPC etcd real integration SKIP: galay-rpc was built without galay-etcd\n";
#endif

    std::cout << "RPC etcd registry contract PASS\n";
    return 0;
}
