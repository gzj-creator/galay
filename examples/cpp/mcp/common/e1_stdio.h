#include <serde/json/schema.hpp>
#ifndef GALAY_MCP_EXAMPLE_E1_STDIO_H
#define GALAY_MCP_EXAMPLE_E1_STDIO_H

using namespace galay::mcp;

void run_simple_server() {
    v2::McpStdioServer server;
    server.set_server_info("example-server", "2.0.0");

    auto echo_schema = json::SchemaBuilder()
        .add_string("message", "要回显的消息", true)
        .build();
    server.add_tool(
        "echo",
        "回显输入的消息",
        echo_schema,
        [](const json::Json& args) -> std::expected<std::string, McpError> {
            if (!args.is_object()) {
                return std::unexpected(McpError(McpErrorCode::kInvalidParams, "Invalid arguments"));
            }
            auto message = args.at("message").as_string();
            if (!message) {
                return std::unexpected(McpError(McpErrorCode::kInvalidParams, "Missing 'message' parameter"));
            }
            std::string result;
            auto writer = json::stream::StreamWriter{[&result](std::string_view chunk) -> json::result<void> {
                result.append(chunk);
                return {};
            }};
            // StreamWriter 失败粘滞：中间结果统一丢弃，由 finish() 统一检查
            (void)writer.start_object();
            (void)writer.key("echo");
            (void)writer.string(*message);
            (void)writer.end_object();
            if (!writer.finish()) {
                return std::unexpected(McpError(McpErrorCode::kInternalError, "Failed to encode result"));
            }
            return result;
        }
    );

    server.add_resource(
        "example://greeting",
        "greeting",
        "简单的问候资源",
        "text/plain",
        [](const std::string&) -> std::expected<std::string, McpError> {
            return std::string("Hello from MCP Server!");
        }
    );

    std::cerr << "Server started. Waiting for requests..." << std::endl;
    server.run();
}

void run_simple_client() {
    v2::ClientConfig config;
    config.clientName = "example-client";
    config.clientVersion = "2.0.0";
    v2::McpStdioClient client(std::cin, std::cout, std::move(config));

    std::cerr << "Discovering server..." << std::endl;
    auto discover_res = client.discover();
    if (!discover_res) {
        std::cerr << "Failed to discover: " << discover_res.error().to_string() << std::endl;
        return;
    }
    if (discover_res->serverInfo) {
        std::cerr << "Connected to server: " << discover_res->serverInfo->name << std::endl;
    }

    auto tools_res = client.list_tools();
    if (tools_res) {
        for (const auto& tool : tools_res.value()) {
            std::cerr << "  - " << tool.name << ": " << tool.description.value_or("") << std::endl;
        }
    }

    std::string args;
    auto args_writer = json::stream::StreamWriter{[&args](std::string_view chunk) -> json::result<void> {
        args.append(chunk);
        return {};
    }};
    // StreamWriter 失败粘滞：中间结果统一丢弃，由 finish() 统一检查
    (void)args_writer.start_object();
    (void)args_writer.key("message");
    (void)args_writer.string("Hello, MCP!");
    (void)args_writer.end_object();
    if (!args_writer.finish()) {
        std::cerr << "Failed to encode arguments" << std::endl;
        return;
    }
    auto call_res = client.call_tool("echo", args);
    if (call_res) {
        std::cerr << "Result: " << call_res.value() << std::endl;
    }

    auto resources_res = client.list_resources();
    if (resources_res) {
        for (const auto& resource : resources_res.value()) {
            std::cerr << "  - " << resource.uri << ": " << resource.name << std::endl;
        }
    }

    auto read_res = client.read_resource("example://greeting");
    if (read_res) {
        std::cerr << "Content: " << read_res.value() << std::endl;
    }
}

int main(int argc, char* argv[]) {
    if (argc < 2) {
        std::cout << "Usage:\n  " << argv[0] << " server\n  " << argv[0] << " client\n";
        return 1;
    }
    const std::string mode = argv[1];
    if (mode == "server") {
        run_simple_server();
    } else if (mode == "client") {
        run_simple_client();
    } else {
        std::cerr << "Invalid mode: " << mode << std::endl;
        return 1;
    }
    return 0;
}

#endif  // GALAY_MCP_EXAMPLE_E1_STDIO_H
