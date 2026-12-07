/**
 * @brief 锁定 v2::McpHttpClient 的 HTTP awaitable surface 与底层 HttpClient 保持一致。
 */

#include <galay/cpp/galay-mcp/v2/client/client.h>
#include <galay/cpp/galay-http/client/http_client.h>

#include <concepts>
#include <expected>
#include <string>
#include <utility>

using galay::http::HttpClient;
using galay::mcp::McpError;
using galay::mcp::v2::McpHttpClient;

using RawConnectAwaitable = decltype(std::declval<HttpClient&>().connect(std::declval<const std::string&>()));
using RawCloseAwaitable = decltype(std::declval<HttpClient&>().close());

static_assert(std::same_as<McpHttpClient::ConnectAwaitable, RawConnectAwaitable>);
static_assert(std::same_as<McpHttpClient::CloseAwaitable, RawCloseAwaitable>);

static_assert(requires(McpHttpClient& client) {
    { client.connect() } -> std::same_as<std::expected<RawConnectAwaitable, McpError>>;
    { client.close() } -> std::same_as<std::expected<RawCloseAwaitable, McpError>>;
});

int main()
{
    return 0;
}
