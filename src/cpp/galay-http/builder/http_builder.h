/**
 * @file http_builder.h
 * @brief HTTP/1.1 request and response builders.
 */

#ifndef GALAY_HTTP_BUILDER_H
#define GALAY_HTTP_BUILDER_H

#include "../protoc/http_base.h"
#include "../protoc/http_header.h"
#include "../protoc/http_request.h"
#include "../protoc/http_response.h"

#include <concepts>
#include <map>
#include <string>
#include <string_view>
#include <utility>

namespace galay::http
{

/**
 * @brief HTTP/1.1 请求构造器
 * @details 提供链式调用接口来构造 HTTP 请求，简化代码。
 */
class Http1_1RequestBuilder
{
public:
    /**
     * @brief 构造函数
     * @param mode Header 归一化策略（默认 ClientSide，适合 Client 端）
     */
    explicit Http1_1RequestBuilder(HeaderPair::Mode mode = HeaderPair::Mode::ClientSide);
    Http1_1RequestBuilder(Http1_1RequestBuilder&&) noexcept = default; ///< 移动构造
    /**
     * @brief 移动赋值
     * @return 当前对象引用
     */
    Http1_1RequestBuilder& operator=(Http1_1RequestBuilder&&) noexcept = default;

    /**
     * @brief 显式复制请求构造器状态
     * @return 独立的 Http1_1RequestBuilder 副本
     */
    Http1_1RequestBuilder clone() const;

    /**
     * @brief 设置 HTTP 方法
     * @param method HTTP 方法
     * @return 返回自身引用，支持链式调用
     */
    Http1_1RequestBuilder& method(HttpMethod method);

    /**
     * @brief 设置请求 URI
     * @param uri 请求 URI
     * @return 返回自身引用，支持链式调用
     */
    Http1_1RequestBuilder& uri(std::string_view uri);

    template<std::same_as<std::string> S>
    Http1_1RequestBuilder& uri(S&& uri) {
        m_request.header().uri() = std::move(uri);
        return *this;
    }

    /**
     * @brief 添加请求头
     * @param key 头部键
     * @param value 头部值
     * @return 返回自身引用，支持链式调用
     */
    Http1_1RequestBuilder& header(std::string_view key, std::string_view value);

    /**
     * @brief 批量添加请求头
     * @param headers 头部键值对
     * @return 返回自身引用，支持链式调用
     */
    Http1_1RequestBuilder& headers(const std::map<std::string, std::string>& headers);

    /**
     * @brief 设置 Host 头
     * @param host 主机名
     * @return 返回自身引用，支持链式调用
     */
    Http1_1RequestBuilder& host(std::string_view host);

    /**
     * @brief 设置 Content-Type
     * @param content_type 内容类型
     * @return 返回自身引用，支持链式调用
     */
    Http1_1RequestBuilder& content_type(std::string_view content_type);

    /**
     * @brief 设置 User-Agent
     * @param user_agent 用户代理
     * @return 返回自身引用，支持链式调用
     */
    Http1_1RequestBuilder& user_agent(std::string_view user_agent);

    /**
     * @brief 设置 Connection 头
     * @param connection 连接类型（如 "keep-alive" 或 "close"）
     * @return 返回自身引用，支持链式调用
     */
    Http1_1RequestBuilder& connection(std::string_view connection);

    /**
     * @brief 设置请求体
     * @param body 请求体内容
     * @return 返回自身引用，支持链式调用
     */
    Http1_1RequestBuilder& body(std::string_view body);

    /**
     * @brief 设置请求体（移动语义）
     * @param body 请求体内容
     * @return 返回自身引用，支持链式调用
     */
    template<std::same_as<std::string> S>
    Http1_1RequestBuilder& body(S&& body) {
        m_body = std::move(body);
        return *this;
    }

    /**
     * @brief 设置 JSON 请求体（自动设置 Content-Type）
     * @param json JSON 字符串
     * @return 返回自身引用，支持链式调用
     */
    Http1_1RequestBuilder& json(std::string_view json);

    template<std::same_as<std::string> S>
    Http1_1RequestBuilder& json(S&& json) {
        content_type("application/json; charset=utf-8");
        m_body = std::move(json);
        return *this;
    }

    /**
     * @brief 设置表单请求体（自动设置 Content-Type）
     * @param form 表单数据
     * @return 返回自身引用，支持链式调用
     */
    Http1_1RequestBuilder& form(const std::map<std::string, std::string>& form);

    /**
     * @brief 构建 HttpRequest 对象
     * @return HttpRequest 对象
     */
    HttpRequest build();

    /**
     * @brief 构建 HttpRequest 对象（移动语义）
     * @return HttpRequest 对象
     */
    HttpRequest build_move();

    static Http1_1RequestBuilder get(std::string_view uri, HeaderPair::Mode mode = HeaderPair::Mode::ClientSide);
    static Http1_1RequestBuilder post(std::string_view uri, HeaderPair::Mode mode = HeaderPair::Mode::ClientSide);
    static Http1_1RequestBuilder put(std::string_view uri, HeaderPair::Mode mode = HeaderPair::Mode::ClientSide);
    static Http1_1RequestBuilder del(std::string_view uri, HeaderPair::Mode mode = HeaderPair::Mode::ClientSide);
    static Http1_1RequestBuilder patch(std::string_view uri, HeaderPair::Mode mode = HeaderPair::Mode::ClientSide);
    static Http1_1RequestBuilder head(std::string_view uri, HeaderPair::Mode mode = HeaderPair::Mode::ClientSide);
    static Http1_1RequestBuilder options(std::string_view uri, HeaderPair::Mode mode = HeaderPair::Mode::ClientSide);

private:
    Http1_1RequestBuilder(const Http1_1RequestBuilder&) = delete;
    Http1_1RequestBuilder& operator=(const Http1_1RequestBuilder&) = delete;

    HttpRequest m_request;
    std::string m_body;
};

/**
 * @brief HTTP/1.1 响应构造器
 * @details 提供链式调用接口来构造 HTTP 响应，简化代码。
 */
class Http1_1ResponseBuilder
{
public:
    /**
     * @brief 构造函数
     */
    Http1_1ResponseBuilder();
    Http1_1ResponseBuilder(Http1_1ResponseBuilder&&) noexcept = default; ///< 移动构造
    /**
     * @brief 移动赋值
     * @return 当前对象引用
     */
    Http1_1ResponseBuilder& operator=(Http1_1ResponseBuilder&&) noexcept = default;

    /**
     * @brief 显式复制响应构造器状态
     * @return 独立的 Http1_1ResponseBuilder 副本
     */
    Http1_1ResponseBuilder clone() const;

    /**
     * @brief 设置状态码
     * @param code HTTP 状态码
     * @return 返回自身引用，支持链式调用
     */
    Http1_1ResponseBuilder& status(int code);

    /**
     * @brief 设置状态码（使用枚举）
     * @param code HTTP 状态码枚举
     * @return 返回自身引用，支持链式调用
     */
    Http1_1ResponseBuilder& status(HttpStatusCode code);

    /**
     * @brief 添加响应头
     * @param key 头部键
     * @param value 头部值
     * @return 返回自身引用，支持链式调用
     */
    Http1_1ResponseBuilder& header(std::string_view key, std::string_view value);

    /**
     * @brief 批量添加响应头
     * @param headers 头部键值对
     * @return 返回自身引用，支持链式调用
     */
    Http1_1ResponseBuilder& headers(const std::map<std::string, std::string>& headers);

    /**
     * @brief 设置 Content-Type
     * @param content_type 内容类型
     * @return 返回自身引用，支持链式调用
     */
    Http1_1ResponseBuilder& content_type(std::string_view content_type);

    /**
     * @brief 设置响应体
     * @param body 响应体内容
     * @return 返回自身引用，支持链式调用
     */
    Http1_1ResponseBuilder& body(std::string_view body);

    /**
     * @brief 设置响应体（移动语义）
     * @param body 响应体内容
     * @return 返回自身引用，支持链式调用
     */
    template<std::same_as<std::string> S>
    Http1_1ResponseBuilder& body(S&& body) {
        m_body = std::move(body);
        return *this;
    }

    /**
     * @brief 设置 JSON 响应体（自动设置 Content-Type）
     * @param json JSON 字符串
     * @return 返回自身引用，支持链式调用
     */
    Http1_1ResponseBuilder& json(std::string_view json);

    template<std::same_as<std::string> S>
    Http1_1ResponseBuilder& json(S&& json) {
        content_type("application/json; charset=utf-8");
        m_body = std::move(json);
        return *this;
    }

    /**
     * @brief 设置 HTML 响应体（自动设置 Content-Type）
     * @param html HTML 字符串
     * @return 返回自身引用，支持链式调用
     */
    Http1_1ResponseBuilder& html(std::string_view html);

    template<std::same_as<std::string> S>
    Http1_1ResponseBuilder& html(S&& html) {
        content_type("text/html; charset=utf-8");
        m_body = std::move(html);
        return *this;
    }

    /**
     * @brief 设置纯文本响应体（自动设置 Content-Type）
     * @param text 文本内容
     * @return 返回自身引用，支持链式调用
     */
    Http1_1ResponseBuilder& text(std::string_view text);

    template<std::same_as<std::string> S>
    Http1_1ResponseBuilder& text(S&& text) {
        content_type("text/plain; charset=utf-8");
        m_body = std::move(text);
        return *this;
    }

    /**
     * @brief 构建 HttpResponse 对象
     * @return HttpResponse 对象
     */
    HttpResponse build();

    /**
     * @brief 构建 HttpResponse 对象（移动语义）
     * @return HttpResponse 对象
     */
    HttpResponse build_move();

    /**
     * @brief 创建 200 OK 响应
     * @return Builder 对象
     */
    static Http1_1ResponseBuilder ok();

    /**
     * @brief 创建 201 Created 响应
     * @return Builder 对象
     */
    static Http1_1ResponseBuilder created();

    /**
     * @brief 创建 204 No Content 响应
     * @return Builder 对象
     */
    static Http1_1ResponseBuilder no_content();

    /**
     * @brief 创建 400 Bad Request 响应
     * @return Builder 对象
     */
    static Http1_1ResponseBuilder bad_request();

    /**
     * @brief 创建 401 Unauthorized 响应
     * @return Builder 对象
     */
    static Http1_1ResponseBuilder unauthorized();

    /**
     * @brief 创建 403 Forbidden 响应
     * @return Builder 对象
     */
    static Http1_1ResponseBuilder forbidden();

    /**
     * @brief 创建 404 Not Found 响应
     * @return Builder 对象
     */
    static Http1_1ResponseBuilder not_found();

    /**
     * @brief 创建 500 Internal Server Error 响应
     * @return Builder 对象
     */
    static Http1_1ResponseBuilder internal_server_error();

private:
    Http1_1ResponseBuilder(const Http1_1ResponseBuilder&) = delete;
    Http1_1ResponseBuilder& operator=(const Http1_1ResponseBuilder&) = delete;

    HttpResponse m_response;
    std::string m_body;
};

} // namespace galay::http

#endif // GALAY_HTTP_BUILDER_H
