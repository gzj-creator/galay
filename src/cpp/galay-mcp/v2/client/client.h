/**
 * @file client.h
 * @brief MCP 2026-07-28 clients.
 */

#ifndef GALAY_MCP_V2_CLIENT_H
#define GALAY_MCP_V2_CLIENT_H

#include "../common/protocol.h"
#include "../common/http_headers.h"
#include "../../common/mcp_error.h"
#include "../../../galay-kernel/common/error.h"
#include "../../../galay-kernel/core/scheduler.hpp"
#include "../../../galay-kernel/core/task.h"

#include <atomic>
#include <cstddef>
#include <expected>
#include <functional>
#include <istream>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <unordered_map>
#include <vector>

namespace galay::kernel {
class Runtime;
}

namespace galay::mcp::v2 {

struct ClientConfig {
    std::string clientName{"galay-mcp-v2-client"};
    std::string clientVersion{"2.0.0"};
    std::string clientCapabilities{"{}"};
    std::string authorization;
    std::string bearerToken;
    std::string caPath;
    std::size_t maxStdioLineBytes = 8U * 1024U * 1024U;
    std::size_t maxSseEventBytes = 8U * 1024U * 1024U;
    bool verifyPeer = true;
    bool tcpNoDelay = true;
};

/**
 * @brief Synchronous, ordered MCP stdio client.
 */
class McpStdioClient {
public:
    McpStdioClient(std::istream& input, std::ostream& output, ClientConfig config = {});

    std::expected<DiscoverResult, McpError> discover();
    std::expected<std::vector<Tool>, McpError> list_tools();
    std::expected<std::string, McpError> call_tool(std::string name, std::string arguments = "{}");
    std::expected<std::vector<Resource>, McpError> list_resources();
    std::expected<std::string, McpError> read_resource(std::string uri);
    std::expected<std::vector<Prompt>, McpError> list_prompts();
    std::expected<std::string, McpError> get_prompt(std::string name, std::string arguments = "{}");

private:
    std::expected<std::string, McpError> request(std::string_view method,
                                                std::string fields = "{}");
    std::expected<void, McpError> write(std::string_view message);
    std::expected<std::string, McpError> read();
    RequestMeta meta() const;
    std::int64_t next_id() noexcept;

    std::istream* m_input;
    std::ostream* m_output;
    ClientConfig m_config;
    std::atomic<std::int64_t> m_nextId{0};
    std::atomic_flag m_requestActive{};
};

/**
 * @brief HTTP/HTTPS client owned by a single IO scheduler.
 */
class McpHttpClient {
public:
    using SubscriptionCallback = std::function<bool(std::string)>;
    using ConnectAwaitable = kernel::Task<std::expected<void, kernel::IOError>>;
    using CloseAwaitable = kernel::Task<std::expected<void, kernel::IOError>>;

    McpHttpClient(kernel::Runtime& runtime, std::string url, ClientConfig config = {});
    McpHttpClient(kernel::Scheduler* owner, std::string url, ClientConfig config = {});
    ~McpHttpClient();
    McpHttpClient(const McpHttpClient&) = delete;
    McpHttpClient& operator=(const McpHttpClient&) = delete;
    McpHttpClient(McpHttpClient&&) = delete;
    McpHttpClient& operator=(McpHttpClient&&) = delete;
    kernel::Scheduler* owner() const noexcept { return m_owner; }

    std::expected<ConnectAwaitable, McpError> connect();
    std::expected<CloseAwaitable, McpError> close();

    kernel::Task<void> discover(std::expected<DiscoverResult, McpError>& result);
    kernel::Task<void> list_tools(std::expected<std::vector<Tool>, McpError>& result);
    kernel::Task<void> call_tool(std::string name, std::string arguments,
                                std::expected<std::string, McpError>& result);
    kernel::Task<void> list_resources(std::expected<std::vector<Resource>, McpError>& result);
    kernel::Task<void> read_resource(std::string uri,
                                    std::expected<std::string, McpError>& result);
    kernel::Task<void> list_prompts(std::expected<std::vector<Prompt>, McpError>& result);
    kernel::Task<void> get_prompt(std::string name, std::string arguments,
                                 std::expected<std::string, McpError>& result);
    kernel::Task<void> listen(SubscriptionFilter filter,
                               SubscriptionCallback callback,
                               std::expected<SubscriptionFilter, McpError>& result);

private:
    using ToolHeaderAnnotations = std::unordered_map<std::string, std::vector<HeaderAnnotation>>;
    struct RequestLease;

    ConnectAwaitable connect_with_lease(RequestLease lease);
    CloseAwaitable close_with_lease(RequestLease lease);
    kernel::Task<void> request(std::string method,
                               std::optional<std::string> target_name,
                               std::optional<std::string> raw_arguments,
                               std::expected<std::string, McpError>& result);
#ifdef GALAY_SSL_FEATURE_ENABLED
    ConnectAwaitable connect_https();
#endif
    std::string effective_authorization() const;
    RequestMeta meta() const;
    std::int64_t next_id() noexcept;
    bool on_owner() const noexcept;

    struct Transport;
    std::unique_ptr<Transport> m_transport;
    ClientConfig m_config;
    ToolHeaderAnnotations m_tool_annotations;
    std::string m_url;
    kernel::Scheduler* const m_owner;
    std::int64_t m_nextId{0};
    bool m_isSecure{false};
    bool m_requestActive{false};
};

} // namespace galay::mcp::v2

#endif // GALAY_MCP_V2_CLIENT_H
