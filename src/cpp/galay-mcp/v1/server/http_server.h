/**
 * @file http_server.h
 * @brief 基于HTTP传输的MCP协议服务器
 * @author galay-mcp
 * @version 1.0.0
 *
 * @details 提供通过HTTP POST方式接收MCP客户端请求的异步服务器实现，
 *          支持工具注册、资源注册、提示注册等MCP协议功能。
 */

#ifndef GALAY_MCP_SERVER_MCPHTTPSERVER_H
#define GALAY_MCP_SERVER_MCPHTTPSERVER_H

#include "../../common/mcp_base.h"
#include "../../common/request_codec.h"
#include "../../common/http_server_support.h"
#include "../../../galay-http/server/http_router.h"

#include <functional>
#include <memory>

namespace galay::mcp {

/**
 * @brief 基于HTTP的MCP服务器
 *
 * @note 非线程安全：add_tool/add_resource/add_prompt 必须在 start() 之前调用，
 *       服务器运行期间不支持动态添加工具、资源或提示。
 */
class McpHttpServer {
public:
    using ToolHandler = std::function<galay::kernel::Task<void>(const json::Json&, std::expected<std::string, McpError>&)>;
    using ResourceReader = std::function<galay::kernel::Task<void>(const std::string&, std::expected<std::string, McpError>&)>;
    using PromptGetter = std::function<galay::kernel::Task<void>(const std::string&, const json::Json&, std::expected<std::string, McpError>&)>;

    McpHttpServer(const std::string& host = "0.0.0.0",
                  int port = 8080,
                  size_t ioSchedulers = 8,
                  size_t parallelSchedulers = 0,
                  bool tcpNoDelay = true);
    ~McpHttpServer();

    McpHttpServer(const McpHttpServer&) = delete;
    McpHttpServer& operator=(const McpHttpServer&) = delete;
    McpHttpServer(McpHttpServer&&) = delete;
    McpHttpServer& operator=(McpHttpServer&&) = delete;

    void set_server_info(const std::string& name, const std::string& version);
    void set_production_policy(McpProductionPolicy policy);

    void add_tool(std::string name,
                 std::string description,
                 std::string inputSchema,
                 ToolHandler handler);

    void add_resource(std::string uri,
                     std::string name,
                     std::string description,
                     std::string mimeType,
                     ResourceReader reader);

    void add_prompt(std::string name,
                   std::string description,
                   std::vector<PromptArgument> arguments,
                   PromptGetter getter);

    void start();
    void stop();
    bool is_running() const;

private:
    struct ToolInfo {
        ToolInfo() = default;
        ToolInfo(ToolInfo&&) noexcept = default;
        ToolInfo& operator=(ToolInfo&&) noexcept = default;
        ToolInfo(const ToolInfo&) = delete;
        ToolInfo& operator=(const ToolInfo&) = delete;

        Tool tool;
        ToolHandler handler;
    };

    struct ResourceInfo {
        ResourceInfo() = default;
        ResourceInfo(ResourceInfo&&) noexcept = default;
        ResourceInfo& operator=(ResourceInfo&&) noexcept = default;
        ResourceInfo(const ResourceInfo&) = delete;
        ResourceInfo& operator=(const ResourceInfo&) = delete;

        Resource resource;
        ResourceReader reader;
    };

    struct PromptInfo {
        PromptInfo() = default;
        PromptInfo(PromptInfo&&) noexcept = default;
        PromptInfo& operator=(PromptInfo&&) noexcept = default;
        PromptInfo(const PromptInfo&) = delete;
        PromptInfo& operator=(const PromptInfo&) = delete;

        Prompt prompt;
        PromptGetter getter;
    };

    galay::kernel::Task<void> handle_http_request(http::HttpConn& conn,
                                                  http::HttpRequest& req);
    galay::kernel::Task<void> handle_delete_session(http::HttpConn& conn,
                                                    http::HttpRequest& req);
    galay::kernel::Task<void> send_json_response(http::HttpConn& conn,
                                                 const std::string& responseJson,
                                                 int status_code = 200,
                                                 std::string_view session_id = {},
                                                 bool keep_alive = true,
                                                 bool close_after_send = false,
                                                 const detail::HttpConnectionLease* lease = nullptr);
    galay::kernel::Task<void> process_request(const std::string& requestBody,
                                              std::string_view requestSessionId,
                                              std::string& responseJson,
                                              int& responseStatus,
                                              std::string& responseSessionId,
                                              bool& connectionInitialized);

    std::string handle_initialize(const JsonRpcRequestView& request, bool& connectionInitialized);
    std::string handle_cached_list(const JsonRpcRequestView& request,
                                   bool connectionInitialized,
                                   const std::string& cachedResult,
                                   std::string_view methodName);
    galay::kernel::Task<void> handle_tools_call(const JsonRpcRequestView& request,
                                                std::string& responseJson,
                                                bool& connectionInitialized);
    galay::kernel::Task<void> handle_resources_read(const JsonRpcRequestView& request,
                                                    std::string& responseJson,
                                                    bool& connectionInitialized);
    galay::kernel::Task<void> handle_prompts_get(const JsonRpcRequestView& request,
                                                 std::string& responseJson,
                                                 bool& connectionInitialized);
    std::string handle_ping(const JsonRpcRequestView& request);
    std::string create_error_response(int64_t id,
                                      int code,
                                      const std::string& message,
                                      const std::string& details = "");

    template <typename ParamsT>
    std::optional<ParamsT> decode_initialized_params(const JsonRpcRequestView& request,
                                                     bool connectionInitialized,
                                                     std::string_view methodName,
                                                     std::string& responseJson);

    std::string m_host;
    std::string m_serverName;
    std::string m_serverVersion;

    std::unordered_map<std::string, ToolInfo> m_tools;
    std::unordered_map<std::string, ResourceInfo> m_resources;
    std::unordered_map<std::string, PromptInfo> m_prompts;

    std::string m_toolsListCache;
    std::string m_resourcesListCache;
    std::string m_promptsListCache;
    McpProductionPolicy m_policy;

    std::unique_ptr<http::HttpServer> m_httpServer;
    std::unique_ptr<http::HttpRouter> m_router;
    size_t m_ioSchedulers;
    size_t m_parallelSchedulers;
    int m_port;
    bool m_tcpNoDelay;

    std::atomic<bool> m_running;
    std::atomic<std::size_t> m_inFlightRequests{0};
    detail::HttpSessionStore m_sessions;
    detail::HttpConnectionTracker m_connections;
};

} // namespace galay::mcp

#endif // GALAY_MCP_SERVER_MCPHTTPSERVER_H
