/**
 * @file http_router.h
 * @brief HTTP 路由器，支持精确匹配和 Trie 树模糊匹配
 * @author galay-http
 * @version 1.0.0
 *
 * @details 提供基于 HTTP 方法和路径的路由功能，使用混合策略：
 *          精确匹配（unordered_map，O(1)）和模糊匹配（Trie 树，O(k)）。
 *          支持路径参数、通配符、静态文件挂载和反向代理。
 */

#ifndef GALAY_HTTP_ROUTER_H
#define GALAY_HTTP_ROUTER_H

#include "../kernel/http_conn.h"
#include "file_settings.h"
#include "http_policy.h"
#include "http_range.h"
#include "../protoc/http_fast.h"
#include "../protoc/http_request.h"
#include "../protoc/http_response.h"
#include "../protoc/http_base.h"
#include "../../galay-kernel/core/runtime.h"
#include "../../galay-kernel/core/task.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <ctime>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace galay::http
{

namespace server_detail { template<bool> class ServerRoutes; }

using namespace galay::kernel;

template<typename SocketType>
class HttpServerImpl;

/**
 * @brief HTTP路由处理器类型
 * @details 用户提供的处理函数，接收HttpConn引用和HttpRequest
 */
using HttpRouteHandler = std::function<Task<void>(HttpConn&, HttpRequest)>;

using HttpResponseResult = std::expected<HttpResponse, HttpError>;
using HttpRequestHandler = std::function<Task<HttpResponseResult>(HttpRequest)>;
using HttpFastHandler = std::function<void(const HttpRequestView&, HttpResponseWriter&)>;

struct TransparentStringHash {
    using is_transparent = void;
    size_t operator()(std::string_view value) const noexcept {
        return std::hash<std::string_view>{}(value);
    }
    size_t operator()(const std::string& value) const noexcept {
        return std::hash<std::string_view>{}(value);
    }
};

struct TransparentStringEqual {
    using is_transparent = void;
    bool operator()(std::string_view lhs, std::string_view rhs) const noexcept {
        return lhs == rhs;
    }
};

struct HttpRouteEntry {
    HttpRouteHandler handler;
    HttpRequestHandler request_handler;
    HttpFastHandler fast_handler;
    bool managed_conn_handler = false;
};

/**
 * @brief 代理转发模式
 * @details
 * - Http: HTTP 语义转发（可改写头部、支持连接池）
 * - Raw: 原始字节流回包透传（更适合流式响应）
 */
enum class ProxyMode
{
    Http, ///< HTTP 语义转发（可改写头部、支持连接池）
    Raw   ///< 原始字节流回包透传（更适合流式响应）
};

/**
 * @brief 路由匹配结果
 */
struct RouteMatch
{
    HttpRouteHandler* handler = nullptr; ///< 匹配到的处理器指针
    RouteParams params;  ///< 路径参数，例如 /user/:id 中的 id
    HttpRequestHandler* request_handler = nullptr;
    HttpFastHandler* fast_handler = nullptr;

    explicit operator bool() const noexcept { return handler || request_handler || fast_handler; }
};

/**
 * @brief Trie树节点（用于路由树）
 */
struct RouteTrieNode
{
    std::unordered_map<std::string, std::unique_ptr<RouteTrieNode>,
                       TransparentStringHash, TransparentStringEqual> children; ///< 精确段子节点（透明 string_view 查找零分配）
    std::unique_ptr<RouteTrieNode> param_child;     ///< 参数子节点（:id）
    std::unique_ptr<RouteTrieNode> wildcard_child;  ///< 单段通配符子节点（*）
    std::unique_ptr<RouteTrieNode> greedy_child;    ///< 贪婪通配符子节点（**）
    HttpRouteEntry handlers;
    std::vector<std::string> paramNames;            ///< 该路由的参数名序列（仅isEnd节点）
    bool isEnd = false;                             ///< 是否为路径终点
    bool isParam = false;                           ///< 是否为参数节点（:id）
    bool isWildcard = false;                        ///< 是否为通配符节点（*）
};

/**
 * @brief HTTP路由器类（Drogon策略实现）
 * @details 提供基于HTTP方法和路径的路由功能，使用混合策略：
 *          1. 精确匹配：使用 unordered_map，O(1) 查找
 *          2. 模糊匹配：使用 Trie树，O(k) 查找（k为路径段数）
 *
 *          支持的路径模式：
 *          - 精确路径：/api/users
 *          - 路径参数：/user/:id 匹配 /user/123，提取 id=123
 *          - 通配符：/static/\* 匹配 /static/任意单段
 *          - 贪婪通配符：/files/\*\* 匹配 /files/任意多段
 */
class HttpRouter
{
    template<bool>
    friend class server_detail::ServerRoutes;
    template<typename SocketType>
    friend class HttpServerImpl;

public:
    /**
     * @brief 构造函数
     */
    HttpRouter();

    /**
     * @brief 析构函数
     */
    ~HttpRouter() = default;

    // 禁用拷贝
    HttpRouter(const HttpRouter&) = delete;
    HttpRouter& operator=(const HttpRouter&) = delete;

    // 启用移动
    HttpRouter(HttpRouter&&) = default;
    HttpRouter& operator=(HttpRouter&&) = default;

    /**
     * @brief 添加路由处理器（模板方法）
     * @tparam Methods HTTP方法类型（可变参数模板）
     * @param path 路由路径，支持：
     *             - 精确路径：/api/users
     *             - 路径参数：/user/:id 或 /user/:id/posts/:postId
     *             - 通配符：/static/\* 或 /files/\*\*
     * @param handler 处理函数
     * @return 无返回值
     * @details 支持多个HTTP方法，例如: add_handler<HttpMethod::GET, HttpMethod::POST>("/api", handler)
     */
    template<HttpMethod... Methods>
    void add_handler(const std::string& path, HttpRouteHandler handler) {
        (add_handler_internal(Methods, path, handler), ...);
    }

    // Request handlers return an owned response; the protocol server performs I/O.
    template<HttpMethod... Methods>
    void add_request_handler(const std::string& path, HttpRequestHandler handler) {
        (add_route(Methods, path, HttpRouteEntry{{}, handler, {}}), ...);
    }

    /**
     * @brief 注册同步零协程快速处理器（直接在连接循环内执行，零堆分配、支持 pipelining 批量写）
     */
    template<HttpMethod... Methods>
    void add_fast_handler(const std::string& path, HttpFastHandler handler) {
        (add_route(Methods, path, HttpRouteEntry{{}, {}, handler}), ...);
    }

    bool has_connection_handlers() const;

    /**
     * @brief 零分配路由匹配（热路径专用，直接填充 RouteParamsView 并返回路由条目指针）
     */
    HttpRouteEntry* find_handler_view(HttpMethod method,
                                      std::string_view path,
                                      RouteParamsView& params_out) noexcept;

    /**
     * @brief 查找路由处理器
     * @param method HTTP方法
     * @param path 请求路径
     * @return RouteMatch 匹配结果，包含处理器和路径参数
     */
    RouteMatch find_handler(HttpMethod method, std::string_view path);

    /**
     * @brief 移除路由处理器
     * @param method HTTP方法
     * @param path 路由路径
     * @return 是否成功移除
     */
    bool del_handler(HttpMethod method, const std::string& path);

    /**
     * @brief 清空所有路由
     * @return 无返回值
     */
    void clear();

    /**
     * @brief 设置路由器默认生产策略
     * @param policy route-mode 默认策略，按值保存，调用方可安全释放原对象
     * @return 无返回值
     * @details Task 1 仅保存该策略；后续限流、超时、代理和静态文件任务会读取这些值。
     */
    void set_default_policy(HttpServerPolicy policy) {
        m_defaultPolicy = std::move(policy);
        m_hasExplicitPolicy = true;
        sync_proxy_runtime_policy();
    }

    /**
     * @brief 获取路由器默认生产策略
     * @return 当前默认策略引用，生命周期与路由器一致
     */
    const HttpServerPolicy& default_policy() const {
        return m_defaultPolicy;
    }

    /**
     * @brief 在服务器停机前关闭当前路由器归属的所有反向代理空闲连接
     */
    void close_proxy_pools(Runtime& runtime);

    /**
     * @brief 获取所有已注册的路由数量
     * @return 路由数量
     */
    size_t size() const;

    /**
     * @brief 动态挂载静态文件目录（运行时查找）
     * @param routePrefix 路由前缀，例如 "/static"
     * @param dirPath 本地文件系统目录路径
     * @param setting 静态文件传输配置（可选）
     * @return 无返回值
     * @details 注册一个模糊匹配路由，运行时动态查找文件系统中的文件
     *          例如：mount("/static", "./public")
     *          访问 /static/css/style.css 会查找 ./public/css/style.css
     *
     *          支持三种传输模式：
     *          - MEMORY: 将文件完整读入内存后发送（适合小文件）
     *          - CHUNK: 使用 HTTP chunked 编码分块传输（适合中等文件）
     *          - SENDFILE: 使用零拷贝 sendfile 系统调用（适合大文件）
     *          - AUTO: 根据文件大小自动选择（默认）
     */
    void mount(const std::string& routePrefix, const std::string& dirPath,
               const StaticFileSetting& setting = StaticFileSetting());

    /**
     * @brief 静态挂载静态文件目录（启动时注册）
     * @param routePrefix 路由前缀，例如 "/static"
     * @param dirPath 本地文件系统目录路径
     * @param setting 静态文件传输配置（可选）
     * @return 无返回值
     * @details 在调用时遍历目录，为所有文件创建精确路由并注册到 map
     *          例如：mount_hardly("/static", "./public")
     *          会为 ./public 下的所有文件创建精确路由
     *
     *          支持三种传输模式（同 mount）
     */
    void mount_hardly(const std::string& routePrefix, const std::string& dirPath,
                     const StaticFileSetting& setting = StaticFileSetting());

    /**
     * @brief Nginx 风格 try_files（静态命中优先，未命中回源代理）
     * @param routePrefix 路由前缀，例如 "/static"
     * @param dirPath 本地文件系统目录路径
     * @param upstreamHost 上游主机
     * @param upstreamPort 上游端口
     * @param setting 静态文件传输配置（可选）
     * @param mode
     * @return 无返回值
     * @details 行为等价于：
     *          location /static/ { try_files $uri @upstream; }
     */
    void try_files(const std::string& routePrefix,
                  const std::string& dirPath,
                  const std::string& upstreamHost,
                  uint16_t upstreamPort,
                  const StaticFileSetting& setting = StaticFileSetting(),
                  ProxyMode mode = ProxyMode::Http);

    /**
     * @brief 挂载反向代理路由（运行时转发到上游）
     * @param routePrefix 路由前缀，例如 "/api" 或 "/"（全量代理）
     * @param upstreamHost 上游主机
     * @param upstreamPort 上游端口
     * @param mode
     * @return 无返回值
     * @details 注册一个通配符路由，将请求转发到上游 HTTP 服务
     *          例如：proxy("/api", "127.0.0.1", 8080)
     *          访问 /api/users 会转发为 http://127.0.0.1:8080/users
     *          当 routePrefix 为 "/" 时，也会作为本地路由未命中时的 fallback proxy
     */
    void proxy(const std::string& routePrefix,
               const std::string& upstreamHost,
               uint16_t upstreamPort,
               ProxyMode mode = ProxyMode::Http);

private:
    struct ProxyRuntimeState;

    bool has_explicit_policy() const noexcept { return m_hasExplicitPolicy; }
    void apply_server_policy_if_unset(const HttpServerPolicy& policy) {
        if (!m_hasExplicitPolicy) {
            m_defaultPolicy = policy;
            sync_proxy_runtime_policy();
        }
    }
    void sync_proxy_runtime_policy() noexcept;

    bool has_fallback_proxy() const;
    HttpRouteHandler* fallback_proxy_handler();

    /**
     * @brief 内部添加路由处理器的实现
     * @param method HTTP方法
     * @param path 路由路径
     * @param handler 处理函数
     * @return 无返回值
     */
    template<HttpMethod... Methods>
    void add_managed_handler(const std::string& path, HttpRouteHandler handler) {
        (add_route(Methods, path, HttpRouteEntry{handler, {}, {}, true}), ...);
    }

    void add_handler_internal(HttpMethod method, const std::string& path, HttpRouteHandler handler);
    void add_route(HttpMethod method, const std::string& path, HttpRouteEntry handlers);

    /**
     * @brief 判断路径是否为模糊匹配模式
     * @param path 路径
     * @return 是否为模糊匹配
     */
    bool is_fuzzy_pattern(const std::string& path) const;

    /**
     * @brief 分割路径为段
     * @param path 路径
     * @return 路径段列表
     */
    static std::vector<std::string> split_path(const std::string& path);

    /**
     * @brief 验证路径格式是否合法
     * @param path 路径
     * @param error 错误信息（输出参数）
     * @return 是否合法
     */
    static bool validate_path(const std::string& path, std::string& error);

    /**
     * @brief 在Trie树中插入路由
     * @param root Trie树根节点
     * @param segments 路径段列表
     * @param handlers 处理函数
     * @return 无返回值
     */
    bool insert_route(RouteTrieNode* root, const std::vector<std::string>& segments,
                     HttpRouteEntry handlers);

    /**
     * @brief 使用 string_view 段扫描在 Trie 树中查找路由，避免请求热路径分配路径段。
     * @param root Trie树根节点
     * @param path 请求路径；只在本次调用栈内借用
     * @param params 输出参数：提取的路径参数
     * @return 处理函数指针，未找到返回nullptr
     */
    static constexpr size_t kMaxStackRouteParams = 16;

    HttpRouteEntry* search_route_path(RouteTrieNode* root,
                                      std::string_view path,
                                      RouteParams& params);

    HttpRouteEntry* search_route_path_view(RouteTrieNode* root,
                                           std::string_view path,
                                           RouteParamsView& params) noexcept;

    template<typename ParamsTarget>
    HttpRouteEntry* search_route_path_recursive(RouteTrieNode* node,
                                                std::string_view path,
                                                size_t offset,
                                                std::array<std::string_view, kMaxStackRouteParams>& paramValues,
                                                size_t paramDepth,
                                                ParamsTarget& params);

    /**
     * @brief 创建静态文件服务处理器（动态查找）
     * @param routePrefix 路由前缀
     * @param dirPath 文件系统目录路径
     * @param config 静态文件传输配置
     * @param fallback_handler 默认处理器
     * @return 处理函数
     */
    HttpRouteHandler create_static_file_handler(const std::string& routePrefix,
                                             const std::string& dirPath,
                                             const StaticFileSetting& config,
                                             HttpRouteHandler fallback_handler = HttpRouteHandler());

    /**
     * @brief 递归遍历目录并注册所有文件
     * @param routePrefix 路由前缀
     * @param dirPath 文件系统目录路径
     * @param canonicalRoot 规范化挂载根目录
     * @param config 静态文件传输配置
     * @return 无返回值
     */
    void register_files_recursively(const std::string& routePrefix,
                                   const std::string& dirPath,
                                   const std::string& canonicalRoot,
                                   const StaticFileSetting& config);

    /**
     * @brief 创建单个文件的处理器
     * @param lookupPath 运行时元数据检查路径
     * @param precomputedCanonicalFile 注册期预计算的规范化文件路径
     * @param canonicalRoot 规范化挂载根目录
     * @param precomputedMimeType 注册期预计算的 MIME 类型
     * @param config 静态文件传输配置
     * @return 处理函数
     */
    HttpRouteHandler create_single_file_handler(const std::string& lookupPath,
                                             const std::string& precomputedCanonicalFile,
                                             const std::string& canonicalRoot,
                                             const std::string& precomputedMimeType,
                                             const StaticFileSetting& config);

    /**
     * @brief 创建反向代理处理器
     * @param routePrefix 路由前缀
     * @param upstreamHost 上游主机
     * @param upstreamPort 上游端口
     * @param mode 操作模式
     * @return 处理函数
     */
    HttpRouteHandler create_proxy_handler(const std::string& routePrefix,
                                        const std::string& upstreamHost,
                                        uint16_t upstreamPort,
                                        ProxyMode mode);

    struct StaticMountRouteContext;
    struct SingleFileRouteContext;
    struct ProxyRouteContext;

    static Task<void> serve_mounted_static_route(
        std::shared_ptr<const StaticMountRouteContext> ctx,
        HttpConn& conn,
        HttpRequest req);
    static Task<void> serve_single_file_route(
        std::shared_ptr<const SingleFileRouteContext> ctx,
        HttpConn& conn,
        HttpRequest req);
    static Task<void> serve_proxy_route(
        std::shared_ptr<const ProxyRouteContext> ctx,
        HttpConn& conn,
        HttpRequest req);

    /**
     * @brief 发送文件内容（根据配置选择传输方式）
     * @param conn HTTP连接
     * @param req HTTP请求（用于处理 Range 和条件请求）
     * @param filePath 文件路径
     * @param fileSize 文件大小
     * @param mimeType MIME类型
     * @param config 静态文件传输配置
     * @param lastModified 文件最后修改时间；为 0 时在发送前生成回退值
     * @return 协程
     */
    static Task<void> send_file_content(HttpConn& conn,
                                      HttpRequest& req,
                                      const std::string& filePath,
                                      size_t fileSize,
                                      const std::string& mimeType,
                                      const StaticFileSetting& config,
                                      std::time_t lastModified = static_cast<std::time_t>(-1),
                                      uint64_t inode = 0,
                                      int64_t lastModifiedNsec = 0,
                                      std::time_t statusChanged = 0,
                                      int64_t statusChangedNsec = 0);

    /**
     * @brief 发送单个 Range 响应（206 Partial Content）
     * @param conn HTTP连接
     * @param req HTTP请求
     * @param filePath 文件路径
     * @param fileSize 文件大小
     * @param mimeType MIME类型
     * @param etag ETag
     * @param lastModified 最后修改时间
     * @param range Range 范围
     * @param config 静态文件传输配置
     * @return 协程
     */
    static Task<void> send_single_range(HttpConn& conn,
                                      HttpRequest& req,
                                      const std::string& filePath,
                                      size_t fileSize,
                                      const std::string& mimeType,
                                      const std::string& etag,
                                      const std::string& lastModified,
                                      const HttpRange& range,
                                      const StaticFileSetting& config);

    /**
     * @brief 发送多个 Range 响应（206 Partial Content with multipart/byteranges）
     * @param conn HTTP连接
     * @param req HTTP请求
     * @param filePath 文件路径
     * @param fileSize 文件大小
     * @param mimeType MIME类型
     * @param etag ETag
     * @param lastModified 最后修改时间
     * @param rangeResult Range 解析结果
     * @param config 静态文件传输配置
     * @return 协程
     */
    static Task<void> send_multiple_ranges(HttpConn& conn,
                                         HttpRequest& req,
                                         const std::string& filePath,
                                         size_t fileSize,
                                         const std::string& mimeType,
                                         const std::string& etag,
                                         const std::string& lastModified,
                                         const RangeParseResult& rangeResult,
                                         const StaticFileSetting& config);

private:
    using ExactRouteMap = std::unordered_map<std::string, HttpRouteEntry,
                                             TransparentStringHash, TransparentStringEqual>;

    static size_t method_index(HttpMethod method) noexcept {
        const size_t idx = static_cast<size_t>(method);
        return idx < kHttpMethodCount ? idx : (kHttpMethodCount - 1);
    }

    // 精确匹配路由表：按 HttpMethod 直接数组索引，内部使用透明 string_view 哈希查找（零分配）
    std::array<ExactRouteMap, kHttpMethodCount> m_exactRoutes;

    // 模糊匹配路由树：按 HttpMethod 直接数组索引
    std::array<std::unique_ptr<RouteTrieNode>, kHttpMethodCount> m_fuzzyRoutes;

    // 默认回退代理（本地路由 miss 或 mount 文件未命中时使用）
    std::shared_ptr<std::optional<HttpRouteHandler>> m_fallbackProxyHandlerState;

    // route-mode 默认生产策略
    HttpServerPolicy m_defaultPolicy;
    bool m_hasExplicitPolicy = false;
    std::shared_ptr<ProxyRuntimeState> m_proxyRuntimeState;

    // 路由计数
    size_t m_routeCount = 0;
};

} // namespace galay::http

#endif // GALAY_HTTP_ROUTER_H
