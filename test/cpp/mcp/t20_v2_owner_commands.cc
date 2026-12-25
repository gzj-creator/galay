#include <galay/cpp/galay-mcp/v2/server/http_server.h>

#include <iostream>

namespace galay::mcp::v2 {

struct McpHttpServerTestAccess {
    static bool configuration_requires_stopped_server()
    {
        using State = McpHttpServer::LifecycleState;
        McpHttpServer server("127.0.0.1", 0, 1, 0);
        const auto original = server.m_cachedDiscoverJson;
        for (auto state : {State::kConfiguring, State::kStarting, State::kRunning, State::kStopping}) {
            server.m_lifecycle.store(state);
            auto rejected = [](const std::expected<void, McpError>& result) {
                return !result && result.error().code() == McpErrorCode::kInvalidRequest;
            };
            const bool info = rejected(server.set_server_info("late", "0"));
            McpProductionPolicy policy;
            policy.transport.max_subscriptions = 3;
            const bool limits = rejected(server.set_production_policy(policy));
            const bool tool = rejected(server.add_tool("late", "late", "{}", {}));
            const bool resource = rejected(server.add_resource("mem://late", "late", "late", "text/plain", {}));
            const bool prompt = rejected(server.add_prompt("late", "late", {}, {}));
            server.m_lifecycle.store(State::kStopped);
            if (!info || !limits || !tool || !resource || !prompt || !original || !server.m_cachedDiscoverJson ||
                *original != *server.m_cachedDiscoverJson ||
                server.m_policy.transport.max_subscriptions == 3 ||
                !server.m_tools.empty() || !server.m_resources.empty() ||
                !server.m_prompts.empty()) return false;
        }
        return server.set_server_info("stopped", "1") &&
               server.set_production_policy({}) &&
               server.add_tool("echo", "echo", "{}", {}) &&
               server.add_resource("mem://data", "data", "data", "text/plain", {}) &&
               server.add_prompt("test", "test", {}, {}) &&
               server.m_tools.contains("echo") && server.m_resources.contains("mem://data") &&
               server.m_prompts.contains("test") && server.m_lifecycle.load() == State::kStopped;
    }

    static bool cancel_registration()
    {
        McpHttpServer server("127.0.0.1", 0, 1, 0);
        server.m_admission.store(0);
        server.m_activeSubscriptions.store(0);
        auto params = make_request_params(RequestMeta{}, R"({"notifications":{"toolsListChanged":true}})");
        if (!params) return false;
        JsonRpcRequest request;
        request.id = 1;
        request.method = Methods::SUBSCRIPTIONS_LISTEN;
        request.params = std::move(*params);
        auto encoded = request.encode();
        if (!encoded) return false;
        auto parsed = parse_request(*encoded);
        if (!parsed) return false;

        http::HttpConn connection{async::AsyncTcpSocket{}};
        auto listener = server.listen(connection, *parsed);
        auto* state = kernel::detail::TaskAccess::task_ref(listener).state();
        if (!state || !state->m_handle) return false;
        state->m_handle.resume();
        if (server.m_activeSubscriptions.load() != 1 || server.m_registrations.empty()) return false;
        if (!kernel::detail::destroy_task_frame(state)) return false;
        if (!server.process_commands()) return false;
        server.reap_subscriptions();
        return !server.m_subscriptions && server.m_toolsSubscribers.empty() &&
               server.m_activeSubscriptions.load() == 0;
    }

    static bool run()
    {
        McpHttpServer server("127.0.0.1", 0, 1, 0);
        server.m_admission.store(0);
        SubscriptionFilter filter;
        filter.toolsListChanged = true;
        filter.resourceSubscriptions.emplace_back("mem://owned");
        static const RequestId req_id{std::int64_t{42}};
        auto state = std::make_unique<McpHttpServer::Subscription>(req_id, std::move(filter));
        auto& subscription = *state;
        auto registered = server.submit_registration(std::move(state));
        if (!registered || !server.process_commands() || !subscription.registered.is_ready()) return false;

        // These paths must work even when no new coroutine can be allocated.
        kernel::detail::set_frame_allocation_failure_for_testing(true);
        auto notified = server.notify_tools_list_changed();
        auto uri = std::string("mem://owned");
        auto resource = server.notify_resource_updated(uri);
        uri.assign("mem://changed");
        const bool processed = server.process_commands();
        kernel::detail::set_frame_allocation_failure_for_testing(false);
        if (!notified || !resource || !processed) return false;
        auto first = subscription.events.try_recv();
        auto second = subscription.events.try_recv();
        if (!first || !second || first->find("notifications/tools/list_changed") == std::string::npos ||
            second->find("mem://owned") == std::string::npos ||
            second->find("mem://changed") != std::string::npos) return false;

        // Subscriber overflow remains bounded; accepted commands are not receipts.
        for (int i = 0; i != 257; ++i) {
            if (!server.notify_tools_list_changed()) return false;
        }
        while (server.process_commands()) {}
        std::size_t received = 0;
        while (subscription.events.try_recv()) ++received;
        if (received != 256) return false;

        if (!server.m_commands.close()) return false;
        auto rejected = server.notify_tools_list_changed();
        if (rejected || rejected.error().code() != McpErrorCode::kOverload) return false;
        // Release cannot require another command, allocation, or coroutine.
        kernel::detail::set_frame_allocation_failure_for_testing(true);
        subscription.finished.store(true, std::memory_order_release);
        server.reap_subscriptions();
        kernel::detail::set_frame_allocation_failure_for_testing(false);
        if (server.m_subscriptions != nullptr) return false;
        server.m_admission.store(McpHttpServer::kAdmissionClosed);
        rejected = server.notify_tools_list_changed();
        return !rejected && rejected.error().code() == McpErrorCode::kConnectionClosed;
    }
};

} // namespace galay::mcp::v2

int main()
{
    if (!galay::mcp::v2::McpHttpServerTestAccess::configuration_requires_stopped_server()) {
        std::cerr << "configuration changed outside the stopped state" << std::endl;
        return 1;
    }
    if (!galay::mcp::v2::McpHttpServerTestAccess::cancel_registration()) {
        std::cerr << "destroyed listener left a live registration" << std::endl;
        return 1;
    }
    if (!galay::mcp::v2::McpHttpServerTestAccess::run()) {
        std::cerr << "MCP owner command boundary failed" << std::endl;
        return 1;
    }
    std::cout << "MCP owner commands PASS" << std::endl;
}
