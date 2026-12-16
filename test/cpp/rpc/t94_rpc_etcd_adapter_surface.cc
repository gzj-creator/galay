#include <galay/cpp/galay-rpc/discovery/etcd_service_registry.h>

#ifndef GALAY_RPC_HAS_ETCD
#error "galay::rpc must expose the etcd adapter feature macro when the mcpp rpc-etcd feature is enabled"
#endif

int main()
{
    galay::rpc::RpcEtcdRegistryConfig config;
    config.endpoint = "http://127.0.0.1:2379";
    config.prefix = "/galay/test";

    [[maybe_unused]] galay::rpc::EtcdServiceRegistry registry(config);

    galay::rpc::FakeEtcdServiceRegistry fake(config.prefix);
    galay::rpc::RpcEndpointInfo endpoint;
    endpoint.service = "adapter";
    endpoint.instance_id = "local";
    endpoint.host = "127.0.0.1";
    endpoint.port = 50051;

    if (!fake.register_endpoint(endpoint).has_value()) {
        return 1;
    }

    // P0-36 regression: RpcRegistryDiscovery move + destruction must unwatch cleanly
    // so subsequent registry notifications never touch a dangling RpcEndpointCache.
    {
        galay::rpc::RpcRegistryDiscovery<galay::rpc::FakeEtcdServiceRegistry> discovery(fake);
        auto initial = discovery.resolve_infos("adapter");
        if (!initial.has_value() || initial->size() != 1 || initial->front().port != 50051) {
            return 2;
        }

        auto moved_discovery = std::move(discovery);
        endpoint.port = 50052;
        if (!fake.register_endpoint(endpoint).has_value()) {
            return 4;
        }
        auto updated = moved_discovery.resolve_infos("adapter");
        if (!updated.has_value() || updated->size() != 1 || updated->front().port != 50052) {
            return 5;
        }
    }

    size_t direct_events = 0;
    auto direct_watch = fake.watch("adapter", [&](const galay::rpc::RpcEndpointEvent&) {
        ++direct_events;
    });
    if (!direct_watch.has_value() || *direct_watch == 0 || direct_events != 1) {
        return 3;
    }
    fake.unwatch("adapter", *direct_watch);

    endpoint.port = 50053;
    if (!fake.register_endpoint(endpoint).has_value() ||
        !fake.deregister_endpoint("adapter", "local").has_value()) {
        return 7;
    }
    if (direct_events != 1) {
        return 6;
    }

    // Also verify EtcdServiceRegistry::watch + unwatch lifecycle without a live server.
    {
        galay::rpc::RpcEtcdRegistryConfig offline_cfg;
        offline_cfg.endpoint.clear();
        offline_cfg.prefix = "/galay/test";
        galay::rpc::EtcdServiceRegistry offline_reg(offline_cfg);
        auto wid = offline_reg.watch("adapter", [](const galay::rpc::RpcEndpointEvent&) {});
        if (!wid.has_value() || *wid == 0) {
            return 8;
        }
        offline_reg.unwatch("adapter", *wid);
    }

    return 0;
}
