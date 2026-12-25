#include <galay/cpp/galay-rpc/discovery/etcd_service_registry.h>

#include <arpa/inet.h>
#include <atomic>
#include <charconv>
#include <future>
#include <iostream>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef GALAY_RPC_HAS_ETCD
#error "galay::rpc must expose the etcd adapter feature macro when the mcpp rpc-etcd feature is enabled"
#endif

namespace {

using namespace std::chrono_literals;

bool read_range_request(int socket)
{
    std::string request;
    char bytes[512];
    for (;;) {
        const auto count = ::recv(socket, bytes, sizeof(bytes), 0);
        if (count <= 0) {
            return false;
        }
        request.append(bytes, static_cast<size_t>(count));
        const auto headers_end = request.find("\r\n\r\n");
        if (headers_end == std::string::npos) {
            continue;
        }
        constexpr std::string_view length_header = "\r\nContent-Length: ";
        const auto length_pos = request.find(length_header);
        if (length_pos == std::string::npos || length_pos >= headers_end) {
            return false;
        }
        size_t body_size = 0;
        const auto parsed = std::from_chars(request.data() + length_pos + length_header.size(),
                                            request.data() + headers_end, body_size);
        if (parsed.ec != std::errc{}) {
            return false;
        }
        if (request.size() - headers_end - 4 >= body_size) {
            return request.starts_with("POST /v3/kv/range HTTP/1.1\r\n");
        }
    }
}

bool test_unwatch_while_poll_is_parked()
{
    using namespace galay::rpc;
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0) {
        return false;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t address_size = sizeof(address);
    if (::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
        ::listen(listener, 1) != 0 ||
        ::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &address_size) != 0) {
        if (::close(listener) != 0) {
            std::cerr << "could not close etcd fixture listener\n";
        }
        return false;
    }

    std::promise<bool> polled;
    auto poll_started = polled.get_future();
    std::atomic<bool> reply_allowed{false};
    bool server_ok = false;
    std::thread peer([&] {
        pollfd pending{listener, POLLIN, 0};
        if (::poll(&pending, 1, 3000) <= 0 || (pending.revents & POLLIN) == 0) {
            polled.set_value(false);
            return;
        }
        const int client = ::accept(listener, nullptr, nullptr);
        if (client < 0) {
            polled.set_value(false);
            return;
        }
        const timeval timeout{3, 0};
        constexpr std::string_view response =
            "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: keep-alive\r\n\r\n{}";
        auto reply = [&] {
            return ::send(client, response.data(), response.size(), 0) ==
                static_cast<ssize_t>(response.size());
        };
        const bool parked = ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
            read_range_request(client) && reply() && read_range_request(client);
        polled.set_value(parked);
        if (parked) {
            reply_allowed.wait(false, std::memory_order_acquire);
            server_ok = reply();
        }
        server_ok = (::close(client) == 0) && server_ok;
    });

    bool canceled_in_time = false;
    {
        RpcEtcdRegistryConfig config;
        config.endpoint = "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port));
        config.watch_poll_interval = 50ms;
        config.request_timeout = 2s;
        EtcdServiceRegistry registry(std::move(config));
        const auto subscription = registry.watch("adapter", [](const RpcEndpointEvent&) {});
        if (subscription && poll_started.wait_for(3s) == std::future_status::ready && poll_started.get()) {
            auto canceled = std::async(std::launch::async, [&] { registry.unwatch("adapter", *subscription); });
            canceled_in_time = canceled.wait_for(500ms) == std::future_status::ready;
            reply_allowed.store(true, std::memory_order_release);
            reply_allowed.notify_one();
            canceled.get();
        } else {
            reply_allowed.store(true, std::memory_order_release);
            reply_allowed.notify_one();
        }
    }
    peer.join();
    return ::close(listener) == 0 && server_ok && canceled_in_time;
}

} // namespace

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

    if (!test_unwatch_while_poll_is_parked()) {
        std::cerr << "etcd unwatch did not complete while the poll was parked\n";
        return 9;
    }
    return 0;
}
