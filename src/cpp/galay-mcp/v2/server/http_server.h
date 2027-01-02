/**
 * @file http_server.h
 * @brief MCP 2026-07-28 Streamable HTTP server.
 */

#ifndef GALAY_MCP_V2_HTTP_SERVER_H
#define GALAY_MCP_V2_HTTP_SERVER_H

#include "../common/protocol.h"
#include "../common/http_headers.h"
#include "../../common/http_server_support.h"
#include "../../../galay-http/server/http_router.h"
#include "../../../galay-kernel/concurrency/mpmc/bounded_channel.h"
#include "../../../galay-kernel/concurrency/mpsc/unbounded_channel.h"
#include "../../../galay-kernel/async/async_waiter.h"

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace galay::mcp::v2 {

class McpHttpServer {
public:
    using ToolHandler = std::function<galay::kernel::Task<void>(
        const json::Json&, std::expected<std::string, McpError>&)>;
    using ResourceReader = std::function<galay::kernel::Task<void>(
        const std::string&, std::expected<std::string, McpError>&)>;
    using PromptGetter = std::function<galay::kernel::Task<void>(
        const std::string&, const json::Json&, std::expected<std::string, McpError>&)>;

    McpHttpServer(std::string host = "127.0.0.1", int port = 8080,
                  std::size_t ioSchedulers = 8, std::size_t parallelSchedulers = 0,
                  bool tcpNoDelay = true);
    ~McpHttpServer();
    McpHttpServer(const McpHttpServer&) = delete;
    McpHttpServer& operator=(const McpHttpServer&) = delete;

    // Configure only while stopped. A concurrent configuration or start owns
    // the lifecycle until it has published all changes to the request paths.
    [[nodiscard]] std::expected<void, McpError> set_server_info(std::string name, std::string version);
    [[nodiscard]] std::expected<void, McpError> set_production_policy(McpProductionPolicy policy);
    [[nodiscard]] std::expected<void, McpError> add_tool(std::string name, std::string description, std::string inputSchema,
                 ToolHandler handler);
    [[nodiscard]] std::expected<void, McpError> add_resource(std::string uri, std::string name, std::string description,
                     std::string mimeType, ResourceReader reader);
    [[nodiscard]] std::expected<void, McpError> add_prompt(std::string name, std::string description,
                   std::vector<PromptArgument> arguments, PromptGetter getter);

    std::expected<void, McpError> notify_tools_list_changed();
    std::expected<void, McpError> notify_resources_list_changed();
    std::expected<void, McpError> notify_prompts_list_changed();
    std::expected<void, McpError> notify_resource_updated(std::string uri);

    void start();
    void stop();
    bool is_running() const noexcept;

private:
    friend struct McpHttpServerTestAccess;
    static constexpr std::size_t kAdmissionClosed = std::size_t{1} << (sizeof(std::size_t) * 8 - 1);

    enum class AcquireStatus : unsigned char {
        kAcquired,
        kClosed,
        kLimitExceeded,
    };

    class Operation {
    public:
        static Operation acquire(std::atomic<std::size_t>& count) noexcept;
        static Operation acquire_bounded(std::atomic<std::size_t>& count,
                                         std::size_t max_active,
                                         AcquireStatus& status) noexcept;
        Operation(Operation&& other) noexcept : m_count(std::exchange(other.m_count, nullptr)) {}
        ~Operation();
        void release() noexcept;
        explicit operator bool() const noexcept { return m_count != nullptr; }
    private:
        explicit Operation(std::atomic<std::size_t>* count) noexcept : m_count(count) {}
        Operation(const Operation&) = delete;
        Operation& operator=(const Operation&) = delete;
        std::atomic<std::size_t>* m_count;
    };

    struct ToolEntry {
        Tool tool;
        std::expected<std::string, McpError> encoded_json;
        std::expected<std::vector<HeaderAnnotation>, McpError> header_annotations;
        ToolHandler handler;
    };
    struct ResourceEntry {
        Resource resource;
        std::expected<std::string, McpError> encoded_json;
        ResourceReader reader;
    };
    struct PromptEntry {
        Prompt prompt;
        std::expected<std::string, McpError> encoded_json;
        PromptGetter getter;
    };
    struct HttpResult { int status = 200; std::string body; };
    enum class LifecycleState : unsigned char {
        kStopped,
        kConfiguring,
        kStarting,
        kRunning,
        kStopping,
    };

    struct Subscription {
        explicit Subscription(const RequestId& requestId, SubscriptionFilter acceptedFilter)
            : events(256)
            , id(requestId)
            , filter(std::move(acceptedFilter))
        {
            if (auto serialized_id = json::serialize(id); serialized_id.has_value()) {
                encoded_id = std::move(*serialized_id);
            }
        }

        void attach_socket_fd(int fd) noexcept;
        void detach_socket_fd() noexcept;
        bool abort_socket_fd() noexcept;

        galay::mpmc::BoundedChannel<std::string> events;
        kernel::AsyncWaiter<bool> registered;
        RequestId id;
        std::optional<std::string> encoded_id;
        SubscriptionFilter filter;
        std::shared_ptr<Subscription> next;
        detail::AtomicSpinLock socket_lock;
        int socket_fd = -1;
        std::atomic<bool> overflowed{false};
        std::atomic<bool> finished{false};
    };

    struct SubscriptionGuard {
        McpHttpServer* server = nullptr;
        Subscription* subscription = nullptr;

        void reset() noexcept;
        ~SubscriptionGuard() noexcept;
    };

    enum class CommandKind { Tools, Resources, Prompts, Resource };
    struct Command {
        explicit Command(CommandKind value, std::string resource = {})
            : uri(std::move(resource)), kind(value) {}
        Command(Command&&) noexcept = default;
        Command& operator=(Command&&) noexcept = default;
        std::string uri;
        CommandKind kind;
    private:
        Command(const Command&) = delete;
        Command& operator=(const Command&) = delete;
    };

    template<typename Update>
    std::expected<void, McpError> configure(Update update);
    void rebuild_cached_payloads();
    galay::kernel::Task<void> handle_post_route(http::HttpConn& conn, http::HttpRequest request);
    galay::kernel::Task<void> process(http::HttpConn& conn, http::HttpRequest& request);
    galay::kernel::Task<void> listen(http::HttpConn& conn,
                                     const ParsedRequest& request,
                                     bool keep_alive = true,
                                     bool close_after_send = false,
                                     const detail::HttpConnectionLease* lease = nullptr);
    galay::kernel::Task<void> send_response(http::HttpConn& conn,
                                            HttpResult result,
                                            bool keep_alive = true,
                                            bool close_after_send = false,
                                            const detail::HttpConnectionLease* lease = nullptr);
    galay::kernel::Task<HttpResult> dispatch(const ParsedRequest& request);
    HttpResult result_or_error(const RequestId& id,
                               const std::expected<std::string, McpError>& payload) const;
    HttpResult error(const std::optional<RequestId>& id, int code, std::string_view message,
                     std::optional<std::string_view> data = std::nullopt,
                     int status = 400) const;
    HttpResult error(const std::optional<RequestId>& id, const McpError& value,
                     int status = 400) const;
    std::expected<void, McpError> validate_headers(http::HttpRequest& request,
                                                  const ParsedRequest& parsed) const;
    std::expected<std::string, McpError> header_name(http::HttpRequest& request,
                                                    const ParsedRequest& parsed) const;
    SubscriptionFilter accepted_filter(const SubscriptionFilter& requested) const;
    std::expected<void, McpError> submit(Command command);
    std::expected<void, McpError> submit_registration(std::shared_ptr<Subscription> subscription);
    void wake_owner() noexcept;
    bool process_commands();
    void publish(CommandKind notification, const std::string& uri);
    bool index_subscription(Subscription* subscription) noexcept;
    void unindex_subscription(Subscription* subscription) noexcept;
    void reap_subscriptions();
    void close_subscriptions();
    void shutdown_subscription_sockets() noexcept;

    mpsc::UnboundedChannel<Command> m_commands;
    mpsc::UnboundedChannel<std::shared_ptr<Subscription>> m_registrations;
    http::HttpServer m_httpServer;
    McpProductionPolicy m_policy;
    std::map<std::string, ToolEntry> m_tools;
    std::map<std::string, ResourceEntry> m_resources;
    std::map<std::string, PromptEntry> m_prompts;
    std::string m_serverName{"galay-mcp-v2-http"};
    std::string m_serverVersion{"2.0.0"};
    std::expected<std::string, McpError> m_cachedDiscoverJson;
    std::expected<std::string, McpError> m_cachedToolsListJson;
    std::expected<std::string, McpError> m_cachedResourcesListJson;
    std::expected<std::string, McpError> m_cachedPromptsListJson;
    std::shared_ptr<Subscription> m_subscriptions;
    std::vector<Subscription*> m_toolsSubscribers;
    std::vector<Subscription*> m_resourcesSubscribers;
    std::vector<Subscription*> m_promptsSubscribers;
    std::unordered_map<std::string, std::vector<Subscription*>> m_resourceUriSubscribers;
    std::optional<Command> m_pendingNotification;
    std::atomic<std::size_t> m_admission{kAdmissionClosed};
    std::atomic<std::size_t> m_activeSubscriptions{kAdmissionClosed};
    std::atomic<std::size_t> m_inFlightRequests{0};
    std::atomic<std::uint64_t> m_wakeSequence{0};
    std::atomic<LifecycleState> m_lifecycle{LifecycleState::kStopped};
    std::atomic<bool> m_running{false};
    detail::HttpConnectionTracker m_connections;
};

} // namespace galay::mcp::v2

#endif // GALAY_MCP_V2_HTTP_SERVER_H
