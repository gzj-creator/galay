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
#include "../../common/mcp_error.h"
#include "../../common/request_codec.h"
#include "../../common/mcp_policy.h"
#include "../../../galay-http/server/http_server.h"
#include "../../../galay-http/server/http_router.h"
#include "../../../galay-kernel/async/async_mutex.h"
#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <string_view>
#include <unordered_map>
#include <memory>
#include <atomic>

namespace galay::mcp {

/**
 * @brief 基于HTTP的MCP服务器
 *
 * @note 非线程安全：add_tool/add_resource/add_prompt 必须在 start() 之前调用，
 *       服务器运行期间不支持动态添加工具、资源或提示。
 */
class McpHttpServer {
public:
    using ToolHandler = std::function<galay::kernel::Task<void>(const json::Json&, std::expected<std::string, McpError>&)>; ///< 工具处理函数类型（协程）
    using ResourceReader = std::function<galay::kernel::Task<void>(const std::string&, std::expected<std::string, McpError>&)>; ///< 资源读取函数类型（协程）
    using PromptGetter = std::function<galay::kernel::Task<void>(const std::string&, const json::Json&, std::expected<std::string, McpError>&)>; ///< 提示获取函数类型（协程）

    /**
     * @brief 构造HTTP MCP服务器
     * @param host 监听地址，默认"0.0.0.0"
     * @param port 监听端口，默认8080
     * @param ioSchedulers IO调度线程数，默认8
     * @param parallelSchedulers 计算调度线程数，默认0（自动）
     * @param tcpNoDelay 是否启用 TCP_NODELAY
     */
    McpHttpServer(const std::string& host = "0.0.0.0",
                  int port = 8080,
                  size_t ioSchedulers = 8,
                  size_t parallelSchedulers = 0,
                  bool tcpNoDelay = true);
    ~McpHttpServer(); ///< 析构函数

    McpHttpServer(const McpHttpServer&) = delete; ///< 禁止拷贝构造
    /**
     * @brief 禁止拷贝赋值
     * @return 该操作已禁用，不可调用
     */
    McpHttpServer& operator=(const McpHttpServer&) = delete;
    McpHttpServer(McpHttpServer&&) = delete; ///< 禁止移动构造
    /**
     * @brief 禁止移动赋值
     * @return 该操作已禁用，不可调用
     */
    McpHttpServer& operator=(McpHttpServer&&) = delete;

    /**
     * @brief 设置服务器信息
     * @param name 服务器名称
     * @param version 服务器版本
     * @return 无返回值
     */
    void set_server_info(const std::string& name, const std::string& version);

    /**
     * @brief 设置生产运行策略
     * @details 策略按值保存；应在 start() 前配置，运行中修改不保证并发可见性。
     * @param policy 传输限制、超时和会话策略
     * @return 无返回值
     */
    void set_production_policy(McpProductionPolicy policy);

    /**
     * @brief 注册工具
     * @param name 工具名称
     * @param description 工具描述
     * @param inputSchema 输入参数的JSON Schema
     * @param handler 工具处理函数（协程）
     * @return 无返回值
     */
    void add_tool(std::string name,
                 std::string description,
                 std::string inputSchema,
                 ToolHandler handler);

    /**
     * @brief 注册资源
     * @param uri 资源URI标识
     * @param name 资源名称
     * @param description 资源描述
     * @param mimeType 资源MIME类型
     * @param reader 资源读取函数（协程）
     * @return 无返回值
     */
    void add_resource(std::string uri,
                     std::string name,
                     std::string description,
                     std::string mimeType,
                     ResourceReader reader);

    /**
     * @brief 注册提示
     * @param name 提示名称
     * @param description 提示描述
     * @param arguments 参数定义列表
     * @param getter 提示获取函数（协程）
     * @return 无返回值
     */
    void add_prompt(std::string name,
                   std::string description,
                   std::vector<PromptArgument> arguments,
                   PromptGetter getter);

    /**
     * @brief 启动服务器
     * @return 无返回值
     */
    void start();
    /**
     * @brief 停止服务器
     * @return 无返回值
     */
    void stop();
    /**
     * @brief 检查服务器是否正在运行
     * @return 满足所检查条件时返回 true，否则返回 false
     */
    bool is_running() const;

private:
    /**
     * @brief 处理单个 HTTP POST MCP 请求（协程）
     * @param conn HTTP连接
     * @param req HTTP请求
     * @return 协程任务
     */
    galay::kernel::Task<void> handle_http_request(http::HttpConn& conn,
                                                  http::HttpRequest& req);

    /**
     * @brief 发送JSON响应（协程）
     * @param conn HTTP连接
     * @param responseJson 响应JSON字符串
     * @param status_code HTTP 状态码
     * @param session_id 可选 Mcp-Session-Id 响应头
     * @param keep_alive 是否保持连接（false 时发送 Connection: close）
     * @return 协程任务
     */
    galay::kernel::Task<void> send_json_response(http::HttpConn& conn,
                                                 const std::string& responseJson,
                                                 int status_code = 200,
                                                 std::string_view session_id = {},
                                                 bool keep_alive = true);

    /**
     * @brief 处理JSON-RPC请求（协程）
     * @param requestBody 请求体
     * @param requestSessionId 请求携带的 Mcp-Session-Id
     * @param responseJson [out] 响应JSON
     * @param responseStatus [in,out] HTTP 状态码
     * @param responseSessionId [out] 需要下发的 Mcp-Session-Id
     * @param connectionInitialized [in,out] 连接初始化状态（非严格会话模式使用）
     * @return 协程任务
     */
    galay::kernel::Task<void> process_request(const std::string& requestBody,
                                              std::string_view requestSessionId,
                                              std::string& responseJson,
                                              int& responseStatus,
                                              std::string& responseSessionId,
                                              bool& connectionInitialized);

    /**
     * @brief 处理 DELETE /mcp 会话销毁请求（协程）
     */
    galay::kernel::Task<void> handle_delete_session(http::HttpConn& conn, http::HttpRequest& req);

    /**
     * @brief 处理initialize方法
     * @param request 请求视图
     * @param connectionInitialized [out] 连接初始化状态
     * @return 响应JSON字符串
     */
    std::string handle_initialize(const JsonRpcRequestView& request, bool& connectionInitialized);

    /**
     * @brief 处理tools/list方法
     * @param request 请求视图
     * @param connectionInitialized 连接初始化状态
     * @return 响应JSON字符串
     */
    std::string handle_tools_list(const JsonRpcRequestView& request, bool& connectionInitialized);

    /**
     * @brief 处理tools/call方法（协程）
     * @param request 请求视图
     * @param responseJson [out] 响应JSON
     * @param connectionInitialized 连接初始化状态
     * @return 协程任务
     */
    galay::kernel::Task<void> handle_tools_call(const JsonRpcRequestView& request, std::string& responseJson, bool& connectionInitialized);

    /**
     * @brief 处理resources/list方法
     * @param request 请求视图
     * @param connectionInitialized 连接初始化状态
     * @return 响应JSON字符串
     */
    std::string handle_resources_list(const JsonRpcRequestView& request, bool& connectionInitialized);

    /**
     * @brief 处理resources/read方法（协程）
     * @param request 请求视图
     * @param responseJson [out] 响应JSON
     * @param connectionInitialized 连接初始化状态
     * @return 协程任务
     */
    galay::kernel::Task<void> handle_resources_read(const JsonRpcRequestView& request, std::string& responseJson, bool& connectionInitialized);

    /**
     * @brief 处理prompts/list方法
     * @param request 请求视图
     * @param connectionInitialized 连接初始化状态
     * @return 响应JSON字符串
     */
    std::string handle_prompts_list(const JsonRpcRequestView& request, bool& connectionInitialized);

    /**
     * @brief 处理prompts/get方法（协程）
     * @param request 请求视图
     * @param responseJson [out] 响应JSON
     * @param connectionInitialized 连接初始化状态
     * @return 协程任务
     */
    galay::kernel::Task<void> handle_prompts_get(const JsonRpcRequestView& request, std::string& responseJson, bool& connectionInitialized);

    /**
     * @brief 处理ping方法
     * @param request 请求视图
     * @return 响应JSON字符串
     */
    std::string handle_ping(const JsonRpcRequestView& request);

    /**
     * @brief 创建错误响应JSON
     * @param id 请求标识符
     * @param code 错误码
     * @param message 错误消息
     * @param details 错误详情
     * @return 错误响应JSON字符串
     */
    std::string create_error_response(int64_t id, int code, const std::string& message, const std::string& details = "");

    /**
     * @brief 获取缓存的工具列表结果
     * @return 工具列表JSON字符串引用
     */
    const std::string& get_tools_list_result();

    /**
     * @brief 获取缓存的资源列表结果
     * @return 资源列表JSON字符串引用
     */
    const std::string& get_resources_list_result();

    /**
     * @brief 获取缓存的提示列表结果
     * @return 提示列表JSON字符串引用
     */
    const std::string& get_prompts_list_result();

private:
    std::string m_host; ///< 监听地址
    std::string m_serverName; ///< 服务器名称
    std::string m_serverVersion; ///< 服务器版本

    /**
     * @brief 工具注册信息
     */
    struct ToolInfo {
        ToolInfo() = default; ///< 默认构造
        ToolInfo(ToolInfo&&) noexcept = default; ///< 移动构造注册项
        /**
         * @brief 移动赋值注册项
         * @return 当前对象引用
         */
        ToolInfo& operator=(ToolInfo&&) noexcept = default;

        Tool tool; ///< 工具定义
        ToolHandler handler; ///< 工具处理函数

    private:
        ToolInfo(const ToolInfo&) = delete;
        ToolInfo& operator=(const ToolInfo&) = delete;
    };
    std::unordered_map<std::string, ToolInfo> m_tools; ///< 工具注册表

    /**
     * @brief 资源注册信息
     */
    struct ResourceInfo {
        ResourceInfo() = default; ///< 默认构造
        ResourceInfo(ResourceInfo&&) noexcept = default; ///< 移动构造注册项
        /**
         * @brief 移动赋值注册项
         * @return 当前对象引用
         */
        ResourceInfo& operator=(ResourceInfo&&) noexcept = default;

        Resource resource; ///< 资源定义
        ResourceReader reader; ///< 资源读取函数

    private:
        ResourceInfo(const ResourceInfo&) = delete;
        ResourceInfo& operator=(const ResourceInfo&) = delete;
    };
    std::unordered_map<std::string, ResourceInfo> m_resources; ///< 资源注册表

    /**
     * @brief 提示注册信息
     */
    struct PromptInfo {
        PromptInfo() = default; ///< 默认构造
        PromptInfo(PromptInfo&&) noexcept = default; ///< 移动构造注册项
        /**
         * @brief 移动赋值注册项
         * @return 当前对象引用
         */
        PromptInfo& operator=(PromptInfo&&) noexcept = default;

        Prompt prompt; ///< 提示定义
        PromptGetter getter; ///< 提示获取函数

    private:
        PromptInfo(const PromptInfo&) = delete;
        PromptInfo& operator=(const PromptInfo&) = delete;
    };
    std::unordered_map<std::string, PromptInfo> m_prompts; ///< 提示注册表

    std::string m_toolsListCache; ///< 工具列表缓存
    std::string m_resourcesListCache; ///< 资源列表缓存
    std::string m_promptsListCache; ///< 提示列表缓存
    McpProductionPolicy m_policy; ///< 生产运行策略

    std::unique_ptr<http::HttpServer> m_httpServer; ///< HTTP服务器实例
    std::unique_ptr<http::HttpRouter> m_router; ///< HTTP路由器实例
    size_t m_ioSchedulers; ///< IO调度线程数
    size_t m_parallelSchedulers; ///< 计算调度线程数
    int m_port; ///< 监听端口
    bool m_tcpNoDelay; ///< 是否为已接受 HTTP 连接启用 TCP_NODELAY
    bool m_toolsCacheDirty; ///< 工具列表缓存脏标志
    bool m_resourcesCacheDirty; ///< 资源列表缓存脏标志
    bool m_promptsCacheDirty; ///< 提示列表缓存脏标志
    struct HttpSessionRecord {
        std::chrono::steady_clock::time_point created_at;
        std::chrono::steady_clock::time_point last_active_at;
    };

    struct HttpConnectionRecord {
        uint16_t family = 0;
        uint16_t peer_port = 0;
        std::array<uint8_t, 16> peer_addr{};
        std::size_t keep_alive_requests = 0;
        std::chrono::steady_clock::time_point last_active_at{};
        bool initialized = false;
    };

    bool is_session_expired(const HttpSessionRecord& record,
                            std::chrono::steady_clock::time_point now) const noexcept;

    std::atomic<bool> m_running; ///< 服务器运行状态
    std::atomic<bool> m_initialized; ///< 初始化状态
    std::atomic<std::size_t> m_inFlightRequests{0}; ///< 当前在途请求数
    galay::kernel::AsyncMutex m_sessionsMutex; ///< 异步会话表互斥锁（不阻塞 IO 线程）
    std::unordered_map<std::string, HttpSessionRecord> m_sessions; ///< 活跃 HTTP 会话表
    galay::kernel::AsyncMutex m_connectionsMutex; ///< 异步连接状态表互斥锁（不阻塞 IO 线程）
    std::unordered_map<int, HttpConnectionRecord> m_connections; ///< 每连接保活计数与非严格初始化状态表
};

} // namespace galay::mcp

#endif // GALAY_MCP_SERVER_MCPHTTPSERVER_H
