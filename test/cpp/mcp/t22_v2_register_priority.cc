#include <galay/cpp/galay-mcp/v2/server/http_server.h>

#include <cstddef>
#include <iostream>
#include <latch>
#include <memory>
#include <thread>
#include <vector>

namespace galay::mcp::v2 {

struct McpHttpServerTestAccess {
    using Subscription = McpHttpServer::Subscription;

    static std::expected<void, McpError> submit_register(McpHttpServer& server,
                                                         std::unique_ptr<Subscription> state)
    {
        return server.submit_registration(std::move(state));
    }

    static std::unique_ptr<Subscription> tools_subscription()
    {
        static const RequestId req_id{std::int64_t{7}};
        SubscriptionFilter filter;
        filter.toolsListChanged = true;
        return std::make_unique<Subscription>(req_id, std::move(filter));
    }

    static std::size_t drain(Subscription& subscription)
    {
        std::size_t received = 0;
        while (subscription.events.try_recv()) ++received;
        return received;
    }

    // Runs owner passes until idle. Reports whether R registered in the first
    // pass and how many published notifications R missed.
    static bool run_owner(McpHttpServer& server, Subscription& subscription,
                          std::size_t published, const char* name)
    {
        std::size_t passes = 0;
        std::size_t registeredPass = 0;
        std::size_t received = 0;
        while (server.process_commands()) {
            ++passes;
            if (registeredPass == 0 && subscription.registered.is_ready()) registeredPass = passes;
            received += drain(subscription);
            server.reap_subscriptions();
        }
        const std::size_t missed = published - received;
        const bool passed = registeredPass == 1 && missed == 0;
        std::cout << (passed ? "PASS " : "FAIL ") << name << " registered_pass=" << registeredPass
                  << " missed=" << missed << std::endl;
        subscription.finished.store(true, std::memory_order_release);
        server.reap_subscriptions();
        return passed && server.m_subscriptions == nullptr;
    }

    // 1.1: K notifications from the same thread precede the registration.
    static bool same_thread_backlog()
    {
        McpHttpServer server("127.0.0.1", 0, 1, 0);
        server.m_admission.store(0);
        constexpr std::size_t kBacklog = 300;
        for (std::size_t i = 0; i != kBacklog; ++i) {
            if (!server.notify_tools_list_changed()) return false;
        }
        auto state = tools_subscription();
        auto& subscription = *state;
        if (!submit_register(server, std::move(state))) return false;
        return run_owner(server, subscription, kBacklog, "same_thread_backlog");
    }

    // 1.2: other threads' streams are queued ahead of the registering thread.
    static bool other_thread_backlog()
    {
        McpHttpServer server("127.0.0.1", 0, 1, 0);
        server.m_admission.store(0);
        constexpr std::size_t kProducers = 2;
        constexpr std::size_t kPerProducer = 100;
        std::latch submitted(kProducers);
        std::latch release(1);
        std::vector<std::thread> producers;
        bool ok = true;
        std::vector<char> results(kProducers, 1);
        for (std::size_t j = 0; j != kProducers; ++j) {
            producers.emplace_back([&, j] {
                for (std::size_t i = 0; i != kPerProducer; ++i) {
                    if (!server.notify_tools_list_changed()) results[j] = 0;
                }
                submitted.count_down();
                // Keep each producer alive so it owns a distinct stream.
                release.wait();
            });
        }
        submitted.wait();
        auto state = tools_subscription();
        auto& subscription = *state;
        if (!submit_register(server, std::move(state))) ok = false;
        bool passed = ok && run_owner(server, subscription, kProducers * kPerProducer,
                                      "other_thread_backlog");
        release.count_down();
        for (auto& producer : producers) producer.join();
        for (char result : results) passed = passed && result != 0;
        return passed;
    }

    // 3.3: register then notify on the same thread; the notification reaches R.
    static bool register_then_notify()
    {
        McpHttpServer server("127.0.0.1", 0, 1, 0);
        server.m_admission.store(0);
        auto state = tools_subscription();
        auto& subscription = *state;
        if (!submit_register(server, std::move(state))) return false;
        if (!server.notify_tools_list_changed()) return false;
        return run_owner(server, subscription, 1, "register_then_notify");
    }
};

} // namespace galay::mcp::v2

int main()
{
    using Access = galay::mcp::v2::McpHttpServerTestAccess;
    bool passed = true;
    passed = Access::same_thread_backlog() && passed;
    passed = Access::other_thread_backlog() && passed;
    passed = Access::register_then_notify() && passed;
    if (!passed) {
        std::cerr << "MCP register priority FAIL" << std::endl;
        return 1;
    }
    std::cout << "MCP register priority PASS" << std::endl;
}
