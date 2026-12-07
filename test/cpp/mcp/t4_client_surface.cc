#include <galay/cpp/galay-mcp/v2/client/client.h>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <concepts>
#include <expected>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using galay::kernel::Runtime;
using galay::kernel::RuntimeBuilder;
using galay::mcp::McpError;
using galay::mcp::v2::ClientConfig;
using galay::mcp::v2::DiscoverResult;
using galay::mcp::v2::McpHttpClient;
using galay::mcp::v2::McpStdioClient;
using galay::mcp::v2::Prompt;
using galay::mcp::v2::Resource;
using galay::mcp::v2::SubscriptionFilter;
using galay::mcp::v2::Tool;

static_assert(!std::movable<McpHttpClient>);

static_assert(requires(McpStdioClient& client, const std::string& s, const std::string& json) {
    { client.discover() } -> std::same_as<std::expected<DiscoverResult, McpError>>;
    { client.call_tool(s, json) } -> std::same_as<std::expected<std::string, McpError>>;
    { client.list_tools() } -> std::same_as<std::expected<std::vector<Tool>, McpError>>;
    { client.list_resources() } -> std::same_as<std::expected<std::vector<Resource>, McpError>>;
    { client.read_resource(s) } -> std::same_as<std::expected<std::string, McpError>>;
    { client.list_prompts() } -> std::same_as<std::expected<std::vector<Prompt>, McpError>>;
    { client.get_prompt(s, json) } -> std::same_as<std::expected<std::string, McpError>>;
});

static_assert(requires(McpHttpClient& client,
                       std::string s,
                       std::string json,
                       SubscriptionFilter filter,
                       McpHttpClient::SubscriptionCallback cb,
                       std::expected<DiscoverResult, McpError>& discover_result,
                       std::expected<std::string, McpError>& json_result,
                       std::expected<std::vector<Tool>, McpError>& tools_result,
                       std::expected<SubscriptionFilter, McpError>& listen_result) {
    client.discover(discover_result);
    client.call_tool(std::move(s), std::move(json), json_result);
    client.list_tools(tools_result);
    client.listen(std::move(filter), std::move(cb), listen_result);
});

int main()
{
    std::istringstream in;
    std::ostringstream out;
    McpStdioClient stdio_client(in, out, ClientConfig{});

    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(1).build();
    McpHttpClient http_client(runtime, "http://127.0.0.1:8080/mcp");

    return http_client.owner() == runtime.get_io_scheduler(0) ? 0 : 1;
}
