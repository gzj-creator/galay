#include <serde/json/schema.hpp>
#ifndef GALAY_MCP_EXAMPLE_E2_HTTP_H
#define GALAY_MCP_EXAMPLE_E2_HTTP_H

using namespace galay::mcp;
using namespace galay::kernel;

struct ClientRunState {
    std::atomic<bool> done{false};
};

static void finish_client_run(int code, int& exit_code, ClientRunState* state) {
    exit_code = code;
    state->done.store(true, std::memory_order_release);
}

void run_http_server() {
    v2::McpHttpServer server("0.0.0.0", 8080);
    if (!server.set_server_info("example-http-server", "2.0.0")) {
        std::cerr << "HTTP server configuration failed\n";
        return;
    }

    auto calc_schema = json::SchemaBuilder()
        .add_enum("operation", "运算类型", {"add", "subtract", "multiply", "divide"}, true)
        .add_number("a", "第一个操作数", true)
        .add_number("b", "第二个操作数", true)
        .build();
    if (!server.add_tool(
        "calculate",
        "执行基本的数学计算",
        calc_schema,
        [](const json::Json& args, std::expected<std::string, McpError>& result) -> galay::kernel::Task<void> {
            if (!args.is_object()) {
                result = std::unexpected(McpError(McpErrorCode::kInvalidParams, "Invalid arguments"));
                co_return;
            }
            auto op = args.at("operation").as_string();
            auto a_num = args.at("a").as_double();
            auto b_num = args.at("b").as_double();
            if (!op || !a_num || !b_num) {
                result = std::unexpected(McpError(McpErrorCode::kInvalidParams, "Invalid or missing parameters"));
                co_return;
            }
            const double a = *a_num;
            const double b = *b_num;
            const std::string operation(*op);
            double answer = 0.0;
            if (operation == "add") {
                answer = a + b;
            } else if (operation == "subtract") {
                answer = a - b;
            } else if (operation == "multiply") {
                answer = a * b;
            } else if (operation == "divide") {
                if (b == 0.0) {
                    result = std::unexpected(McpError(McpErrorCode::kInvalidParams, "Division by zero"));
                    co_return;
                }
                answer = a / b;
            } else {
                result = std::unexpected(McpError(McpErrorCode::kInvalidParams, "Invalid operation"));
                co_return;
            }

            std::string result_json;
            auto res_writer = json::stream::StreamWriter{[&result_json](std::string_view chunk) -> json::result<void> {
                result_json.append(chunk);
                return {};
            }};
            // StreamWriter 失败粘滞：中间结果统一丢弃，由 finish() 统一检查
            (void)res_writer.start_object();
            (void)res_writer.key("result");
            (void)res_writer.number(answer);
            (void)res_writer.key("operation");
            (void)res_writer.string(operation);
            (void)res_writer.end_object();
            if (!res_writer.finish()) {
                result = std::unexpected(McpError(McpErrorCode::kInternalError, "Failed to encode result"));
                co_return;
            }
            result = std::move(result_json);
            co_return;
        }
    )) {
        std::cerr << "HTTP server configuration failed\n";
        return;
    }

    if (!server.add_resource(
        "example://time",
        "current-time",
        "获取当前时间",
        "text/plain",
        [](const std::string&, std::expected<std::string, McpError>& result) -> galay::kernel::Task<void> {
            auto now = std::chrono::system_clock::now();
            auto now_time_t = std::chrono::system_clock::to_time_t(now);
            result = std::ctime(&now_time_t);
            co_return;
        }
    )) {
        std::cerr << "HTTP server configuration failed\n";
        return;
    }

    std::vector<v2::PromptArgument> prompt_args{
        v2::PromptArgument{.name = "language", .description = "编程语言", .required = true}
    };
    if (!server.add_prompt(
        "code_review",
        "生成代码审查提示",
        std::move(prompt_args),
        [](const std::string&, const json::Json& args, std::expected<std::string, McpError>& result) -> galay::kernel::Task<void> {
            if (!args.is_object()) {
                result = std::unexpected(McpError(McpErrorCode::kInvalidParams, "Invalid arguments"));
                co_return;
            }
            auto lang = args.at("language").as_string();
            if (!lang) {
                result = std::unexpected(McpError(McpErrorCode::kInvalidParams, "Missing 'language' parameter"));
                co_return;
            }
            std::string result_json;
            auto res_writer = json::stream::StreamWriter{[&result_json](std::string_view chunk) -> json::result<void> {
                result_json.append(chunk);
                return {};
            }};
            // StreamWriter 失败粘滞：中间结果统一丢弃，由 finish() 统一检查
            (void)res_writer.start_object();
            (void)res_writer.key("description");
            (void)res_writer.string("Code review prompt for " + std::string(*lang));
            (void)res_writer.key("messages");
            (void)res_writer.start_array();
            (void)res_writer.start_object();
            (void)res_writer.key("role");
            (void)res_writer.string("user");
            (void)res_writer.key("content");
            (void)res_writer.start_object();
            (void)res_writer.key("type");
            (void)res_writer.string("text");
            (void)res_writer.key("text");
            (void)res_writer.string("Please review this " + std::string(*lang) + " code for best practices and potential issues.");
            (void)res_writer.end_object();
            (void)res_writer.end_object();
            (void)res_writer.end_array();
            (void)res_writer.end_object();
            if (!res_writer.finish()) {
                result = std::unexpected(McpError(McpErrorCode::kInternalError, "Failed to encode result"));
                co_return;
            }
            result = std::move(result_json);
            co_return;
        }
    )) {
        std::cerr << "HTTP server configuration failed\n";
        return;
    }

    std::cout << "HTTP MCP Server starting on http://0.0.0.0:8080/mcp" << std::endl;
    server.start();
}

galay::kernel::Task<void> run_client_test(v2::McpHttpClient& client,
                                          const std::string& url,
                                          int& exit_code,
                                          ClientRunState* state) {
    std::cout << "Connecting to " << url << "..." << std::endl;
    auto connect_task = client.connect();
    if (!connect_task) {
        std::cerr << "Failed to create connect task: " << connect_task.error().message() << std::endl;
        finish_client_run(1, exit_code, state);
        co_return;
    }
    auto connected = co_await std::move(*connect_task);
    if (!connected || !*connected) {
        std::cerr << "Failed to connect" << std::endl;
        finish_client_run(1, exit_code, state);
        co_return;
    }

    std::expected<v2::DiscoverResult, McpError> discover_res;
    auto d_status = co_await client.discover(discover_res);
    if (!d_status || !discover_res) {
        std::cerr << "Failed to discover server" << std::endl;
        finish_client_run(1, exit_code, state);
        co_return;
    }
    if (discover_res->serverInfo) {
        std::cout << "Connected to: " << discover_res->serverInfo->name << std::endl;
    }

    std::expected<std::vector<v2::Tool>, McpError> tools_res;
    (void)co_await client.list_tools(tools_res);
    if (tools_res) {
        for (const auto& tool : tools_res.value()) {
            std::cout << "  - " << tool.name << ": " << tool.description.value_or("") << std::endl;
        }
    }

    std::expected<std::string, McpError> calc_res;
    (void)co_await client.call_tool("calculate", R"({"operation":"multiply","a":12,"b":8})", calc_res);
    if (calc_res) {
        std::cout << "Result: " << calc_res.value() << std::endl;
    }

    std::expected<std::vector<v2::Resource>, McpError> resources_res;
    (void)co_await client.list_resources(resources_res);
    if (resources_res) {
        for (const auto& resource : resources_res.value()) {
            std::cout << "  - " << resource.uri << ": " << resource.name << std::endl;
        }
    }

    std::expected<std::string, McpError> time_res;
    (void)co_await client.read_resource("example://time", time_res);
    if (time_res) {
        std::cout << "Current time: " << time_res.value();
    }

    std::expected<std::vector<v2::Prompt>, McpError> prompts_res;
    (void)co_await client.list_prompts(prompts_res);
    if (prompts_res) {
        for (const auto& prompt : prompts_res.value()) {
            std::cout << "  - " << prompt.name << ": " << prompt.description.value_or("") << std::endl;
        }
    }

    std::expected<std::string, McpError> prompt_res;
    (void)co_await client.get_prompt("code_review", R"({"language":"C++"})", prompt_res);
    if (prompt_res) {
        std::cout << "Prompt: " << prompt_res.value() << std::endl;
    }

    if (auto close_task = client.close()) {
        (void)co_await std::move(*close_task);
    }
    finish_client_run(0, exit_code, state);
    co_return;
}

int run_http_client(const std::string& url) {
    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(1).build();
    if (auto started = runtime.start(); !started) {
        std::cerr << "Failed to start HTTP client runtime: " << started.error().message() << std::endl;
        return 1;
    }

    v2::ClientConfig config;
    config.clientName = "example-http-client";
    config.clientVersion = "2.0.0";
    v2::McpHttpClient client(runtime, url, std::move(config));

    int exit_code = 0;
    ClientRunState state;

    auto* scheduler = client.owner();
    if (!scheduler || !schedule_task(scheduler, run_client_test(client, url, exit_code, &state))) {
        std::cerr << "Failed to schedule HTTP MCP client task" << std::endl;
        runtime.stop();
        return 1;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (!state.done.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    runtime.stop();
    if (!state.done.load(std::memory_order_acquire)) {
        std::cerr << "HTTP MCP client example timed out" << std::endl;
        return 1;
    }
    return exit_code;
}

int main(int argc, char* argv[]) {
    if (argc < 2) {
        std::cout << "Usage:\n  " << argv[0] << " server\n  " << argv[0] << " client [url]\n";
        return 1;
    }
    const std::string mode = argv[1];
    if (mode == "server") {
        run_http_server();
    } else if (mode == "client") {
        std::string url = argc > 2 ? argv[2] : "http://127.0.0.1:8080/mcp";
        return run_http_client(url);
    } else {
        std::cerr << "Invalid mode: " << mode << std::endl;
        return 1;
    }
    return 0;
}

#endif  // GALAY_MCP_EXAMPLE_E2_HTTP_H
