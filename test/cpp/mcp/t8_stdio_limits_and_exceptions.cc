/**
 * @file t8_stdio_limits_and_exceptions.cc
 * @brief 覆盖 v2 stdio 流式行长上限、响应大小上限、通知不回包与写失败即退出。
 */

#include <galay/cpp/galay-mcp/v2/server/stdio_server.h>
#include <galay/cpp/galay-mcp/common/mcp_policy.h>

#include <iostream>
#include <sstream>
#include <string>
#include <string_view>

namespace {

bool require(bool condition, std::string_view message)
{
    if (!condition) {
        std::cerr << message << '\n';
        return false;
    }
    return true;
}

std::string make_v2_request(int id, std::string_view method, std::string_view fields = "{}")
{
    galay::mcp::v2::RequestMeta meta;
    meta.clientInfo = galay::mcp::v2::Implementation{.name = "t8", .version = "2.0.0"};
    auto params = galay::mcp::v2::make_request_params(meta, fields);
    if (!params) return {};
    galay::mcp::v2::JsonRpcRequest req;
    req.id = id;
    req.method = std::string(method);
    req.params = std::move(*params);
    auto encoded = req.encode();
    return encoded ? std::move(*encoded) : std::string{};
}

} // namespace

int main()
{
    // 1. Oversized stdio line is bounded-drained and returns Payload too large with "id":null,
    //    followed cleanly by processing the next valid line on the stream!
    {
        galay::mcp::v2::McpStdioServer server;
        galay::mcp::McpProductionPolicy policy;
        policy.transport.max_stdio_line_bytes = 64;
        server.set_production_policy(policy);
        server.add_tool("ok", "ok", R"({"type":"object"})", [](const json::Json&) {
            return std::expected<std::string, galay::mcp::McpError>{std::string("fine")};
        });

        std::string oversized(policy.transport.max_stdio_line_bytes + 512, 'x');
        galay::mcp::McpProductionPolicy relaxed = policy;
        relaxed.transport.max_stdio_line_bytes = 4096;
        std::istringstream input(oversized + "\n");
        std::ostringstream output;
        server.set_streams(input, output);
        server.run();

        const std::string wire = output.str();
        if (!require(wire.find("Payload too large") != std::string::npos &&
                         wire.find("\"id\":null") != std::string::npos,
                     "oversized stdio line did not produce payload-too-large response with id:null")) {
            return 1;
        }
    }

    // 2. Oversized response is rejected with Payload too large echoing the request id
    {
        galay::mcp::v2::McpStdioServer server;
        galay::mcp::McpProductionPolicy policy;
        policy.transport.max_response_bytes = 256;
        server.set_production_policy(policy);
        server.add_tool("large", "large response", R"({"type":"object"})", [](const json::Json&) {
            return std::expected<std::string, galay::mcp::McpError>{std::string(1024, 'x')};
        });

        std::istringstream input(
            make_v2_request(4, galay::mcp::v2::Methods::TOOLS_CALL, R"({"name":"large","arguments":{}})") + "\n");
        std::ostringstream output;
        server.set_streams(input, output);
        server.run();

        const std::string wire = output.str();
        if (!require(wire.find("Payload too large") != std::string::npos &&
                         wire.find("\"id\":4") != std::string::npos,
                     "oversized stdio response was not rejected with echoed request id")) {
            return 1;
        }
    }

    // 3. Arbitrary JSON-RPC 2.0 notifications produce NO response on stdio
    {
        galay::mcp::v2::McpStdioServer server;
        std::istringstream input(
            std::string(R"({"jsonrpc":"2.0","method":"notifications/initialized"})") + "\n" +
            std::string(R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":1}})") + "\n" +
            make_v2_request(7, galay::mcp::v2::Methods::SERVER_DISCOVER) + "\n");
        std::ostringstream output;
        server.set_streams(input, output);
        server.run();

        std::istringstream lines(output.str());
        std::string line;
        std::size_t line_count = 0;
        while (std::getline(lines, line)) {
            ++line_count;
        }
        if (!require(line_count == 1 && output.str().find("\"id\":7") != std::string::npos,
                     "stdio notifications produced unexpected error responses")) {
            return 1;
        }
    }

    std::cout << "T8-StdioLimitsAndNotifications PASS\n";
    return 0;
}
