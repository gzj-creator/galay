# 02-API参考

本页按当前**公开安装头文件**与**模块导出**整理 API。若与其他 Markdown 页面冲突，请按以下顺序判断真相来源：

1. `galay-mcp/common/{mcp_error,mcp_log,mcp_policy}.h`
2. `galay-mcp/v2/common/{protocol,http_headers}.h`
3. `galay-mcp/v2/server/{stdio_server,http_server}.h`
4. `galay-mcp/v2/client/client.h`
5. `galay-mcp/module/galay_mcp.cppm`

当前对外头文件包括：

- `galay-mcp/common/mcp_error.h`
- `galay-mcp/common/mcp_log.h`
- `galay-mcp/common/mcp_policy.h`
- `galay-mcp/v2/common/protocol.h`
- `galay-mcp/v2/common/http_headers.h`
- `galay-mcp/v2/server/stdio_server.h`
- `galay-mcp/v2/server/http_server.h`
- `galay-mcp/v2/client/client.h`
- `galay-mcp/module/module_prelude.hpp`
- `galay-mcp/module/galay_mcp.cppm`

## 1. 外部工程与模块名

在应用的 `mcpp.toml` 中引用 Galay 工作区：

```toml
[dependencies]
gzj-creator.galay = { path = "../galay", features = ["mcp"] }
```

使用 C++23 和 `import galay.mcp;`，或者直接包含所需头文件。JSON Schema 构建直接使用 `<serde/json/schema.hpp>` 中的 `json::SchemaBuilder`，通用 JSON 解析与序列化直接使用 `<serde/json/json.hpp>`。

## 2. MCP `2026-07-28` 协议契约与核心类型 (`galay::mcp::v2`)

来源：`galay-mcp/v2/common/protocol.h`、`galay-mcp/v2/common/http_headers.h`

`galay::mcp::v2` 实现无会话 MCP `2026-07-28` 协议，不执行握手期 `initialize` / `notifications/initialized`，不携带 `Mcp-Session-Id`，也不提供 `ping`。每个请求的 `params._meta` 都必须包含 `io.modelcontextprotocol/protocolVersion` 与 `io.modelcontextprotocol/clientCapabilities`；服务端提供 `server/discover`。

成功结果带 `resultType`；`tools/list`、`resources/list`、`prompts/list`、`server/discover` 和 `resources/read` 带 `ttlMs` 与 `cacheScope`。HTTP 客户端自动发送 `Accept: application/json, text/event-stream`、`MCP-Protocol-Version`、`Mcp-Method`，命名请求发送 `Mcp-Name`。Header 与请求体不一致返回 HTTP 400 与 `-32020`（`ErrorCodes::HEADER_MISMATCH`）。工具 schema 中的 `x-mcp-header` 会在 HTTP `tools/call` 中镜像为 `Mcp-Param-*`，非法 annotation 会从 HTTP 客户端的工具列表中过滤。HTTP 实现支持 `subscriptions/listen` 长生命周期 SSE 订阅流；服务端只接受客户端显式 opt-in 且当前注册能力支持的通知，客户端使用独立连接接收事件，关闭该连接即取消订阅；`resources/templates/list`、`completion/complete` 等未注册方法显式返回 `-32601`。

### 协议常量

```cpp
namespace galay::mcp::v2 {

inline constexpr const char* MCP_VERSION = "2026-07-28";
inline constexpr const char* JSONRPC_VERSION = "2.0";

namespace Methods {
inline constexpr const char* SERVER_DISCOVER = "server/discover";
inline constexpr const char* TOOLS_LIST = "tools/list";
inline constexpr const char* TOOLS_CALL = "tools/call";
inline constexpr const char* RESOURCES_LIST = "resources/list";
inline constexpr const char* RESOURCES_TEMPLATES_LIST = "resources/templates/list";
inline constexpr const char* RESOURCES_READ = "resources/read";
inline constexpr const char* PROMPTS_LIST = "prompts/list";
inline constexpr const char* PROMPTS_GET = "prompts/get";
inline constexpr const char* SUBSCRIPTIONS_LISTEN = "subscriptions/listen";
inline constexpr const char* CANCELLED = "notifications/cancelled";
}

namespace NotificationMethods {
inline constexpr const char* SUBSCRIPTIONS_ACKNOWLEDGED = "notifications/subscriptions/acknowledged";
inline constexpr const char* TOOLS_LIST_CHANGED = "notifications/tools/list_changed";
inline constexpr const char* RESOURCES_LIST_CHANGED = "notifications/resources/list_changed";
inline constexpr const char* RESOURCES_UPDATED = "notifications/resources/updated";
inline constexpr const char* PROMPTS_LIST_CHANGED = "notifications/prompts/list_changed";
}

namespace ErrorCodes {
inline constexpr int PARSE_ERROR = -32700;
inline constexpr int INVALID_REQUEST = -32600;
inline constexpr int METHOD_NOT_FOUND = -32601;
inline constexpr int INVALID_PARAMS = -32602;
inline constexpr int INTERNAL_ERROR = -32603;
inline constexpr int HEADER_MISMATCH = -32020;
inline constexpr int MISSING_REQUIRED_CLIENT_CAPABILITY = -32021;
inline constexpr int UNSUPPORTED_PROTOCOL_VERSION = -32022;
}

using RequestId = std::variant<int64_t, std::string>;

} // namespace galay::mcp::v2
```

### 协议数据结构与编解码函数

| 类型 / 函数 | 说明 |
| --- | --- |
| `Implementation` | 实现身份（`name`、`version` 必填；`title`、`description`、`websiteUrl`、`icons` 可选），提供 `encode()` / `decode()` |
| `RequestMeta` | 每条请求必填的 `_meta`（`protocolVersion`、`clientCapabilities` 等），提供 `encode()` / `decode()` |
| `ServerCapabilities` | 发现返回的能力集合（`tools`、`resources`、`prompts`、`resourceSubscriptions`、`*ListChanged` 等），提供 `encode()` / `decode()` |
| `Tool` / `Resource` / `PromptArgument` / `Prompt` | 工具、资源、提示及提示参数元数据，均提供 `encode()` / `decode()`（`Tool::decode` 要求 `inputSchema` 顶层 `type == "object"`） |
| `DiscoverResult` / `ListResult` | `server/discover` 与列表响应编码结构 |
| `ToolCallResult` / `ReadResourceResult` / `GetPromptResult` | 工具执行、资源读取、提示结果结构（提供 `ToolCallResult::text(...)`、`ReadResourceResult::text(...)` 和 `encode()`） |
| `JsonRpcRequest` / `JsonRpcError` | JSON-RPC 请求与错误对象（`JsonRpcError` 提供 `encode()` / `decode()`） |
| `SubscriptionFilter` | `subscriptions/listen` 订阅过滤集合，提供 `encode()` / `decode()` |
| `ParsedRequest` / `InboundMessage` / `ParsedResponse` / `ParsedResult` | Move-only 解析拥有对象，内部 `json::Json` 视图在移动后保持可读 |
| `make_request_params(meta[, fieldsJson])` | 将请求业务字段与 `_meta` 合并为 JSON 对象字符串 |
| `parse_inbound_message` / `parse_request` / `parse_response` / `parse_result` | JSON-RPC 2.0 请求、通知、响应与结果校验解析入口 |
| `make_result_response` / `make_error_response` / `make_unsupported_protocol_version_response` | JSON-RPC 响应构造 helper |
| `encode_sse_event` / `extract_sse_event_data` / `parse_sse_event` | SSE 事件帧编解码 helper |
| `read_bounded_stdio_line(input, max_bytes)` | 有界行长 stdio 读取 helper，超限返回 `McpErrorCode::kPayloadTooLarge` |
| `HeaderAnnotation` / `tool_header_annotations` / `argument_header_value` / `encode_header_value` / `decode_header_value` | `x-mcp-header` 静态路径提取、参数提取及安全/base64 HTTP 头编解码 |

## 3. 错误、日志与生产运行策略 (`galay::mcp`)

来源：`galay-mcp/common/mcp_error.h`、`galay-mcp/common/mcp_log.h`、`galay-mcp/common/mcp_policy.h`

### `McpErrorCode` 与 `McpError`

- `enum class McpErrorCode` 全部枚举项使用 `kPascalCase`：
  - 成功：`kSuccess`
  - 连接：`kConnectionFailed`、`kConnectionClosed`、`kConnectionTimeout`
  - 协议与治理：`kProtocolError`、`kInvalidMessage`、`kInvalidMethod`、`kInvalidParams`、`kInvalidTransportMode`、`kTimeout`、`kCancelled`、`kOverload`、`kUnauthorized`、`kPayloadTooLarge`
  - JSON-RPC：`kParseError`、`kInvalidRequest`、`kMethodNotFound`、`kInternalError`
  - 业务：`kToolNotFound`、`kToolExecutionFailed`、`kResourceNotFound`、`kResourceAccessDenied`、`kPromptNotFound`
  - 生命周期与 IO：`kInitializationFailed`、`kAlreadyInitialized`、`kNotInitialized`、`kReadError`、`kWriteError`、`kUnknown`
- `McpError` 提供 `code()`、`message()`、`details()`、`is_success()`、`to_string()`、`to_json_rpc_error_code()` 以及对应的 `snake_case` 静态工厂函数（如 `McpError::invalid_params(...)`、`McpError::overload(...)`、`McpError::from_json_rpc_error(...)`）。

### `McpProductionPolicy`

```cpp
struct McpTransportLimits {
    std::size_t max_stdio_line_bytes = 8U * 1024U * 1024U;
    std::size_t max_http_body_bytes = 32U * 1024U * 1024U;
    std::size_t max_response_bytes = 32U * 1024U * 1024U;
    std::size_t max_in_flight_requests = 1024;
    std::size_t max_keep_alive_requests = 1000;
    std::size_t max_subscriptions = 1024;
};

struct McpTimeoutPolicy {
    std::chrono::milliseconds request_timeout{0};
    bool request_timeout_enabled() const noexcept;
};

struct McpHttpAuthPolicy {
    enum class Mode { Disabled, BearerToken, Callback };
    using Validator = std::function<std::expected<void, McpError>(std::string_view)>;
    std::string bearer_token;
    Validator validator;
    Mode mode = Mode::Disabled;
    bool enabled() const noexcept;
    std::expected<void, McpError> validate(std::string_view authorization_header) const;
};

struct McpProductionPolicy {
    McpTransportLimits transport;
    McpTimeoutPolicy timeouts;
    McpHttpAuthPolicy http_auth;
};
```

### 库级日志

- `galay::mcp::log::set(BaseLogger::uptr)` / `galay::mcp::log::get()`
- 宏：`MCP_LOG_ENABLED`、`MCP_LOG_TRACE`、`MCP_LOG_DEBUG`、`MCP_LOG_INFO`、`MCP_LOG_WARN`、`MCP_LOG_ERROR`

## 4. `v2::McpStdioServer`

来源：`galay-mcp/v2/server/stdio_server.h`

```cpp
class McpStdioServer {
public:
    using ToolHandler = std::function<std::expected<std::string, McpError>(const json::Json&)>;
    using ResourceReader = std::function<std::expected<std::string, McpError>(const std::string&)>;
    using PromptGetter = std::function<std::expected<std::string, McpError>(
        const std::string&, const json::Json&)>;

    McpStdioServer();
    ~McpStdioServer();

    void set_server_info(std::string name, std::string version);
    void set_production_policy(McpProductionPolicy policy);
    void set_streams(std::istream& input, std::ostream& output) noexcept;
    void add_tool(std::string name, std::string description, std::string inputSchema, ToolHandler handler);
    void add_resource(std::string uri, std::string name, std::string description,
                      std::string mimeType, ResourceReader reader);
    void add_prompt(std::string name, std::string description,
                    std::vector<PromptArgument> arguments, PromptGetter getter);
    void run();
    void stop() noexcept;
    bool is_running() const noexcept;
};
```

- 锚点：`examples/cpp/mcp/common/e1_stdio.h`、`test/cpp/mcp/t16_v2_stdio_server.cc`、`test/cpp/mcp/t8_stdio_limits_and_exceptions.cc`。

## 5. `v2::McpHttpServer`

来源：`galay-mcp/v2/server/http_server.h`

```cpp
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

    [[nodiscard]] std::expected<void, McpError> set_server_info(std::string name, std::string version);
    [[nodiscard]] std::expected<void, McpError> set_production_policy(McpProductionPolicy policy);
    [[nodiscard]] std::expected<void, McpError> add_tool(std::string name, std::string description,
                                                         std::string inputSchema, ToolHandler handler);
    [[nodiscard]] std::expected<void, McpError> add_resource(std::string uri, std::string name,
                                                             std::string description, std::string mimeType,
                                                             ResourceReader reader);
    [[nodiscard]] std::expected<void, McpError> add_prompt(std::string name, std::string description,
                                                           std::vector<PromptArgument> arguments,
                                                           PromptGetter getter);

    std::expected<void, McpError> notify_tools_list_changed();
    std::expected<void, McpError> notify_resources_list_changed();
    std::expected<void, McpError> notify_prompts_list_changed();
    std::expected<void, McpError> notify_resource_updated(std::string uri);

    void start();
    void stop();
    bool is_running() const noexcept;
};
```

### 生命周期与并发契约

- `set_server_info`、`set_production_policy`、`add_tool`、`add_resource`、`add_prompt` 仅允许在停止态单线程调用，非停止态返回 `McpErrorCode::kInvalidRequest`。
- `notify_*` 函数可从任意线程无锁提交值命令，不阻塞也不创建协程；服务未运行时返回 `McpErrorCode::kConnectionClosed`，队列满/分配失败返回 `McpErrorCode::kOverload`。
- `start()` 所在线程独占订阅链表并优先处理注册队列，再广播通知；`stop()` 为外部线程调用的阻塞停机接口，销毁前必须 join `start()` 线程。
- 锚点：`examples/cpp/mcp/common/e2_http.h`、`test/cpp/mcp/t17_v2_http_server.cc`、`test/cpp/mcp/t19_v2_owner_boundaries.cc`、`test/cpp/mcp/t20_v2_owner_commands.cc`、`test/cpp/mcp/t21_v2_owner_lifecycle.cc`、`test/cpp/mcp/t22_v2_register_priority.cc`、`test/cpp/mcp/t23_v2_security_and_https_regressions.cc`。

## 6. `v2::McpStdioClient` 与 `v2::McpHttpClient`

来源：`galay-mcp/v2/client/client.h`

```cpp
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
};

class McpHttpClient {
public:
    using SubscriptionCallback = std::function<bool(std::string)>;
    using ConnectAwaitable = decltype(std::declval<http::HttpClient&>().connect(
        std::declval<const std::string&>()));
    using CloseAwaitable = decltype(std::declval<http::HttpClient&>().close());

    McpHttpClient(kernel::Runtime& runtime, std::string url, ClientConfig config = {});
    McpHttpClient(kernel::Scheduler* owner, std::string url, ClientConfig config = {});
    kernel::Scheduler* owner() const noexcept;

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
};
```

### 客户端并发与调度边界

- `McpStdioClient` 同一时刻只允许一个在途请求；并发调用立即无阻塞返回 `McpErrorCode::kOverload`。
- `McpHttpClient` 的 HTTP/HTTPS transport 与 `x-mcp-header` 注解缓存归 `owner()`（默认 `runtime.get_io_scheduler(0)`）独占。所有 RPC、`listen()`、`connect()`、`close()` 必须在 `owner()` 线程上执行；跨线程/调度器调用返回 `McpErrorCode::kInvalidParams`，同一客户端上的重叠普通 RPC 返回 `McpErrorCode::kOverload`。`listen()` 使用独立 HTTP/HTTPS 连接，可与普通 RPC 在同一 `owner()` 上并发运行。
- 锚点：`test/cpp/mcp/t18_v2_http_client_listen.cc`、`test/cpp/mcp/t19_v2_owner_boundaries.cc`、`test/cpp/mcp/t19_v2_stdio_client_concurrency.cc`、`test/cpp/mcp/t23_v2_security_and_https_regressions.cc`。

## 7. 模块导出

来源：`galay-mcp/module/module_prelude.hpp`、`galay-mcp/module/galay_mcp.cppm`

模块 `galay.mcp` 导出以下公共头：

- `common/mcp_error.h`
- `common/mcp_log.h`
- `common/mcp_policy.h`
- `v2/common/protocol.h`
- `v2/common/http_headers.h`
- `v2/server/stdio_server.h`
- `v2/server/http_server.h`
- `v2/client/client.h`

## 8. 相关文档

- [00-快速开始](00-快速开始.md)
- [03-使用指南](03-使用指南.md)
- [04-示例代码](04-示例代码.md)
- [07-常见问题](07-常见问题.md)
