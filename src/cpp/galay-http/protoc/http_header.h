/**
 * @file http_header.h
 * @brief HTTP 头部解析与存储
 * @author galay-http
 * @version 1.0.0
 *
 * @details 定义 HTTP 请求头与响应头的解析状态机、Header 键值对存储，
 *          以及基于 fast-path 优化的常见 Header 索引机制。
 */

#ifndef GALAY_HTTP_HEADER_H
#define GALAY_HTTP_HEADER_H

#include "http_base.h"
#include "http_error.h"
#include "route_params.h"
#include <array>
#include <bitset>
#include <cstddef>
#include <memory>
#include <span>
#include <string_view>
#include <sys/uio.h>
#include <vector>


namespace galay::http {

    /**
     * @brief 常见 HTTP Header 索引（用于 fast-path 优化）
     * @details 在服务端模式下，高频 Header 存储在固定大小数组中，
     *          通过索引直接访问，避免 map 查找开销。
     */
    enum class CommonHeaderIndex : uint8_t {
        Host = 0,           ///< Host 头
        ContentLength,      ///< Content-Length 头
        ContentType,        ///< Content-Type 头
        UserAgent,          ///< User-Agent 头
        Accept,             ///< Accept 头
        AcceptEncoding,     ///< Accept-Encoding 头
        Connection,         ///< Connection 头
        CacheControl,       ///< Cache-Control 头
        Cookie,             ///< Cookie 头
        Authorization,      ///< Authorization 头
        IfModifiedSince,    ///< If-Modified-Since 头
        IfNoneMatch,        ///< If-None-Match 头
        Referer,            ///< Referer 头
        AcceptLanguage,     ///< Accept-Language 头
        Range,              ///< Range 头
        NotCommon = 255     ///< 非常见 Header 标记
    };

    /**
     * @brief HTTP 请求头增量解析状态
     * @details 状态机枚举，用于逐字符解析请求行与头部字段
     */
    enum class RequestParseState {
        Method,         ///< 正在解析请求方法
        MethodSP,       ///< 方法后的空格
        Uri,            ///< 正在解析 URI
        UriSP,          ///< URI 后的空格
        Version,        ///< 正在解析 HTTP 版本
        VersionCR,      ///< 版本后的回车符
        VersionLF,      ///< 版本后的换行符
        HeaderKey,      ///< 正在解析头部键名
        HeaderColon,    ///< 头部键名后的冒号
        HeaderSpace,    ///< 冒号后的空格
        HeaderValue,    ///< 正在解析头部值
        HeaderCR,       ///< 头部值后的回车符
        HeaderLF,       ///< 头部值后的换行符
        HeaderEndCR,    ///< 头部结束标记的回车符
        Done            ///< 解析完成
    };

    /**
     * @brief HTTP 响应头增量解析状态
     * @details 状态机枚举，用于逐字符解析状态行与头部字段
     */
    enum class ResponseParseState {
        Version,        ///< 正在解析 HTTP 版本
        VersionSP,      ///< 版本后的空格
        Code,           ///< 正在解析状态码
        CodeSP,         ///< 状态码后的空格
        Status,         ///< 正在解析状态描述
        StatusCR,       ///< 状态描述后的回车符
        StatusLF,       ///< 状态描述后的换行符
        HeaderKey,      ///< 正在解析头部键名
        HeaderColon,    ///< 头部键名后的冒号
        HeaderSpace,    ///< 冒号后的空格
        HeaderValue,    ///< 正在解析头部值
        HeaderCR,       ///< 头部值后的回车符
        HeaderLF,       ///< 头部值后的换行符
        HeaderEndCR,    ///< 头部结束标记的回车符
        Done            ///< 解析完成
    };

    /**
     * @brief HTTP 头部键值对存储
     * @details 支持两种模式：服务端模式（fast-path + 统一小写键名）
     *          和客户端模式（保留原始大小写、仅使用 slow-path map）。
     */
    class HeaderPair
    {
        friend class HttpRequestHeader;
        friend class HttpResponseHeader;

    public:
        /**
         * @brief 头部存储模式
         */
        enum class Mode {
            ServerSide,   ///< 服务端：统一小写，使用 fast-path
            ClientSide    ///< 客户端：保留原始大小写，不使用 fast-path
        };

        /**
         * @brief 构造 HeaderPair
         * @param mode 存储模式，默认为服务端模式
         */
        explicit HeaderPair(Mode mode = Mode::ServerSide);
        /**
         * @brief 移动构造
         * @param other 源对象
         */
        HeaderPair(HeaderPair&& other) noexcept;
        /**
         * @brief 移动赋值
         * @param other 源对象
         * @return 当前对象引用
         */
        HeaderPair& operator=(HeaderPair&& other) noexcept;

        /**
         * @brief 显式复制头部键值对状态
         * @return 独立的 HeaderPair 副本
         */
        HeaderPair clone() const;

        /**
         * @brief 判断指定键名是否存在
         * @param key 头部键名
         * @return 存在返回 true
         */
        bool has_key(std::string_view key) const;

        /**
         * @brief 获取指定键名的值
         * @param key 头部键名
         * @return 对应的值字符串，不存在时返回空串
         */
        std::string get_value(std::string_view key) const;

        /**
         * @brief 获取指定键名的值指针
         * @param key 头部键名
         * @return 值的指针，不存在时返回 nullptr
         */
        const std::string* get_value_ptr(std::string_view key) const;

        /**
         * @brief 移除指定键名的头部字段
         * @param key 头部键名
         * @return 成功返回 kNoError，不存在返回 kHeaderPairNotExist
         */
        HttpErrorCode remove_header_pair(std::string_view key);

        /**
         * @brief 仅在键名不存在时添加头部字段
         * @param key 头部键名
         * @param value 头部值
         * @return 成功返回 kNoError，已存在返回 kHeaderPairExist
         */
        HttpErrorCode add_header_pair_if_not_exist(std::string_view key, std::string_view value);

        /**
         * @brief 添加头部字段（若键名已存在则覆盖或按规范合并）
         * @param key 头部键名
         * @param value 头部值
         * @return 成功返回 kNoError
         */
        HttpErrorCode add_header_pair(std::string_view key, std::string_view value);

        /**
         * @brief 按报文头规则合并头部字段（同名非 Set-Cookie 头以 ", " 或 "; " 折叠）
         * @param key 头部键名
         * @param value 头部值
         * @return 成功返回 kNoError
         */
        HttpErrorCode merge_wire_header_pair(std::string_view key, std::string_view value);

        /**
         * @brief 设置单例头部字段（若已存在同名字段则覆盖，而非按逗号折叠）
         * @param key 头部键名
         * @param value 头部值
         * @return 成功返回 kNoError
         */
        HttpErrorCode set_header_pair(std::string_view key, std::string_view value);

        /**
         * @brief 获取指定键名的全部值视图（用于 Set-Cookie 等多值头）
         * @param key 头部键名
         * @return 匹配到的全部值视图
         */
        std::vector<std::string_view> get_values(std::string_view key) const;

        /**
         * @brief 添加已规范化的头部字段（fast-path 专用）
         * @param key 已规范化的键名（调用方保证）
         * @param value 头部值
         * @return 成功返回 kNoError
         * @note 仅在解析器内部使用，调用方需确保键名已按当前模式规范化
         */
        HttpErrorCode add_normalized_header_pair(std::string key, std::string value);

        /**
         * @brief 估算序列化后的字节大小
         * @return 预估字节数
         */
        size_t estimated_serialized_size() const;

        /**
         * @brief 将头部字段追加到输出字符串
         * @param out 输出字符串，以 "Key: Value\r\n" 格式追加
         * @return 无返回值
         */
        void append_to(std::string& out) const;

        /**
         * @brief 将头部字段序列化为字符串
         * @return 包含所有键值对的字符串
         */
        std::string to_string() const;

        /**
         * @brief 清空所有头部字段
         * @return 无返回值
         */
        void clear();

        /**
         * @brief 获取当前存储模式
         * @return 模式枚举值
         */
        Mode mode() const { return m_mode; }

        /**
         * @brief 设置常见头部字段（fast-path）
         * @param idx 常见头部索引
         * @param value 头部值
         * @return 无返回值
         */
        void set_common_header(CommonHeaderIndex idx, std::string value);

        /**
         * @brief 以 string_view 设置常见头部字段（零临时字符串分配）
         * @param idx 常见头部索引
         * @param value 头部值视图
         * @return 无返回值
         */
        void set_common_header_view(CommonHeaderIndex idx, std::string_view value);

        /**
         * @brief 获取常见头部字段值（fast-path）
         * @param idx 常见头部索引
         * @return 头部值的 string_view
         */
        std::string_view get_common_header(CommonHeaderIndex idx) const;

        /**
         * @brief 检查常见头部字段是否存在（fast-path）
         * @param idx 常见头部索引
         * @return 存在返回 true
         */
        bool has_common_header(CommonHeaderIndex idx) const;

        /**
         * @brief 遍历所有头部字段（零 std::function 堆分配）
         * @param callback 回调函数，参数为 (std::string_view key, std::string_view value)
         * @return 无返回值
         */
        template<typename Fn>
        void for_each_header(Fn&& callback) const
        {
            if (m_mode == Mode::ServerSide && m_commonHeaderMask != 0) {
                for (size_t i = 0; i < kCommonHeaderCount; ++i) {
                    if (const std::string* val = find_common_const(i); val != nullptr) {
                        callback(common_header_name(static_cast<CommonHeaderIndex>(i)),
                                 std::string_view(*val));
                    }
                }
            }
            for (size_t i = 0; i < m_inlineHeaderCount; ++i) {
                callback(std::string_view(m_inlineHeaders[i].first),
                         std::string_view(m_inlineHeaders[i].second));
            }
            for (const auto& [k, v] : m_overflowHeaders) {
                callback(std::string_view(k), std::string_view(v));
            }
        }

    private:
        using Entry = std::pair<std::string, std::string>;
        static constexpr size_t kCommonHeaderCount = 15;
        static constexpr size_t kInlineCommonCapacity = 6;
        static constexpr size_t kInlineUncommonCapacity = 5;
        static constexpr uint8_t kNoCommonSlot = 0xFF;

        static constexpr std::string_view common_header_name(CommonHeaderIndex idx) noexcept
        {
            constexpr std::array<std::string_view, kCommonHeaderCount> names = {
                "host",
                "content-length",
                "content-type",
                "user-agent",
                "accept",
                "accept-encoding",
                "connection",
                "cache-control",
                "cookie",
                "authorization",
                "if-modified-since",
                "if-none-match",
                "referer",
                "accept-language",
                "range",
            };
            return names[static_cast<size_t>(idx)];
        }

        HeaderPair(const HeaderPair& other) = delete;
        HeaderPair& operator=(const HeaderPair& other) = delete;

        std::string& ensure_common_slot(size_t common_idx);
        std::string* find_common_mutable(size_t common_idx) noexcept;
        const std::string* find_common_const(size_t common_idx) const noexcept
        {
            if (common_idx >= kCommonHeaderCount) {
                return nullptr;
            }
            const uint8_t slot = m_commonSlots[common_idx];
            if (slot == kNoCommonSlot) {
                return nullptr;
            }
            if (slot < kInlineCommonCapacity) {
                return &m_inlineCommonValues[slot];
            }
            const size_t overflow_idx = static_cast<size_t>(slot) - kInlineCommonCapacity;
            return overflow_idx < m_overflowCommonValues.size()
                ? &m_overflowCommonValues[overflow_idx]
                : nullptr;
        }
        void erase_common_slot(size_t common_idx) noexcept;

        Entry* find_uncommon_mutable(std::string_view key) noexcept;
        const Entry* find_uncommon_const(std::string_view key) const noexcept;
        void emplace_uncommon_entry(std::string_view normalized_key, std::string_view value);
        void emplace_uncommon_entry_move(std::string normalized_key, std::string value);
        void set_normalized_uncommon_header_pair(std::string key, std::string value);
        void merge_normalized_uncommon_header_pair(std::string key, std::string value);

        std::array<std::string, kInlineCommonCapacity> m_inlineCommonValues; ///< 稀疏内联常见头值（零堆分配）
        std::vector<std::string> m_overflowCommonValues;                     ///< 超出内联槽位时的溢出常见头值
        std::array<Entry, kInlineUncommonCapacity> m_inlineHeaders;          ///< 内联非常见头存储（零红黑树分配）
        std::vector<Entry> m_overflowHeaders;                                ///< 溢出非常见头存储
        std::array<uint8_t, kCommonHeaderCount> m_commonSlots;               ///< CommonHeaderIndex -> 值槽位映射
        uint8_t m_inlineCommonCount = 0;                                     ///< 当前已用内联常见头槽位数
        uint8_t m_inlineHeaderCount = 0;                                     ///< 当前内联非常见头数量
        uint16_t m_commonHeaderMask = 0;                                     ///< Fast-path 存在位掩码
        Mode m_mode;                                                         ///< 存储模式
    };

    /**
     * @brief HTTP 请求头
     * @details 封装请求行（方法、URI、版本）与头部字段，支持增量解析。
     */
    class HttpRequestHeader
    {
    public:
        HttpRequestHeader() = default;
        HttpRequestHeader(HttpRequestHeader&&) noexcept = default; ///< 移动构造
        /**
         * @brief 移动赋值
         * @return 当前对象引用
         */
        HttpRequestHeader& operator=(HttpRequestHeader&&) noexcept = default;

        /**
         * @brief 显式复制请求头及其解析状态
         * @return 独立的 HttpRequestHeader 副本
         */
        HttpRequestHeader clone() const;

        friend class HttpRequest;

        /**
         * @brief 获取请求方法的可变引用
         * @return HTTP 方法枚举引用
         */
        HttpMethod& method();

        /**
         * @brief 获取 URI 的可变引用
         * @return URI 字符串引用
         */
        std::string& uri();

        /**
         * @brief 获取 HTTP 版本的可变引用
         * @return HTTP 版本枚举引用
         */
        HttpVersion& version();

        /**
         * @brief 获取 URI 查询参数容器的可变引用
         * @return 查询参数 QueryParams 引用
         */
        QueryParams& args();

        /**
         * @brief 获取 URI 查询参数容器的常量引用
         * @return 查询参数 QueryParams 常量引用
         */
        const QueryParams& args() const;

        // Shared target decoding for parsed HTTP/1 and structured HTTP/2 requests.
        HttpErrorCode set_request_target(std::string_view target);

        const std::string& raw_target() const noexcept { return m_rawTarget; }
        void set_raw_target(std::string target) { m_rawTarget = std::move(target); }
        bool has_host_header() const noexcept { return m_hasHost; }

        /**
         * @brief 获取头部键值对的可变引用
         * @return HeaderPair 引用
         */
        HeaderPair& header_pairs();
        const HeaderPair& header_pairs() const;

        /**
         * @brief 将请求头序列化为字符串
         * @return 格式如 "GET /path HTTP/1.1\r\nHost: example.com\r\n\r\n"
         */
        std::string to_string() const;

        /**
         * @brief 将请求头直接追加序列化到目标缓冲区（复用容量，避免临时字符串分配）
         * @param out 目标输出缓冲区
         */
        void append_to(std::string& out) const;

        /**
         * @brief 判断是否为 Keep-Alive 连接
         * @return Keep-Alive 返回 true
         */
        bool is_keep_alive() const;

        /**
         * @brief 判断是否使用 Chunked 传输编码
         * @return 使用 Chunked 返回 true
         */
        bool is_chunked() const;

        /**
         * @brief 判断是否为 Connection: close
         * @return 连接即将关闭返回 true
         */
        bool is_connection_close() const;

        /**
         * @brief 判断请求头是否解析完成
         * @return 解析完成返回 true
         */
        bool is_header_complete() const { return m_parseState == RequestParseState::Done; }

        /**
         * @brief 获取当前已解析的请求头字节数
         */
        size_t parsed_bytes() const noexcept { return m_parsedBytes; }

        /**
         * @brief 从字符串增量解析请求头
         * @param str 待解析的字符串
         * @return pair.first 为错误码（kNoError/kBadRequest/kVersionNotSupport），
         *         pair.second 为消耗的字节数（>0 完成，0 不完整，-1 错误）
         */
        std::pair<HttpErrorCode, ssize_t> from_string(std::string_view str);

        /**
         * @brief 从 iovec 数组增量解析请求头
         * @param iovecs 离散缓冲区数组
         * @return 同 from_string
         */
        std::pair<HttpErrorCode, ssize_t> from_io_vec(const std::vector<iovec>& iovecs);
        std::pair<HttpErrorCode, ssize_t> from_io_vec(std::span<const iovec> iovecs);

        /**
         * @brief 设置请求解析限制
         * @param max_header_count 最大头字段数，0 表示不限制
         * @param max_header_line_size 单个头字段行长度上限，0 表示不限制
         * @param max_uri_size URI 长度上限，0 表示不限制
         * @return 无返回值
         */
        void set_parse_limits(size_t max_header_count,
                            size_t max_header_line_size,
                            size_t max_uri_size);

        /**
         * @brief 从另一个请求头拷贝内容
         * @param header 源请求头
         * @return 无返回值
         */
        void copy_from(const HttpRequestHeader& header);

        /**
         * @brief 重置所有解析状态与数据
         * @return 无返回值
         */
        void reset();

    private:
        HttpRequestHeader(const HttpRequestHeader&) = delete;
        HttpRequestHeader& operator=(const HttpRequestHeader&) = delete;

        /**
         * @brief 提交当前解析中的头部键值对并校验限制
         * @return HttpErrorCode 操作结果
         */
        HttpErrorCode commit_parsed_header_pair();
    private:
        std::string m_uri;                                    ///< 请求 URI
        std::string m_rawTarget;                              ///< 原始已校验请求目标（供反向代理无损转发）
        QueryParams m_argList;                                ///< URI 查询参数（零红黑树分配）
        HeaderPair m_headerPairs;                             ///< 头部键值对
        std::string m_parseMethodStr;                         ///< 解析中的方法字符串
        std::string m_parseUriStr;                            ///< 解析中的 URI 字符串
        std::string m_parseVersionStr;                        ///< 解析中的版本字符串
        std::string m_parseHeaderKey;                         ///< 解析中的头部键名
        std::string m_parseHeaderValue;                       ///< 解析中的头部值
        size_t m_parsedBytes = 0;                             ///< 已解析的字节数
        size_t m_maxHeaderCount = 0;                          ///< 最大头字段数，0 表示不限制
        size_t m_maxHeaderLineSize = 0;                       ///< 单行头字段长度上限，0 表示不限制
        size_t m_maxUriSize = 0;                              ///< URI 长度上限，0 表示不限制
        size_t m_headerCount = 0;                             ///< 已提交头字段数
        size_t m_contentLengthValue = 0;                      ///< 首个 Content-Length 数值
        HttpMethod m_method = HttpMethod::GET;               ///< 请求方法
        HttpVersion m_version = HttpVersion::HttpVersion_1_1; ///< HTTP 版本
        RequestParseState m_parseState = RequestParseState::Method; ///< 解析状态
        CommonHeaderIndex m_currentCommonHeaderIdx = CommonHeaderIndex::NotCommon; ///< 当前解析的常见头部索引
        bool m_hasContentLength = false;                      ///< 是否已经见过 Content-Length
        bool m_hasHost = false;                               ///< 是否已经见过 Host 头
    };

    class HttpResponse;
    class HttpResponseHeader;

    namespace detail {
        void set_response_header_parse_limits(
            HttpResponseHeader& header,
            size_t max_header_count,
            size_t max_header_line_size) noexcept;
    }

    namespace fast_detail {
        std::pair<HttpErrorCode, size_t> parse_http1_response_fast_impl(
            const char* data,
            size_t len,
            size_t max_body_size,
            HttpMethod request_method,
            HttpResponse& out,
            size_t max_header_size,
            size_t max_header_count,
            size_t max_header_line_size);
    }

    /**
     * @brief HTTP 响应头
     * @details 封装状态行（版本、状态码）与头部字段，支持增量解析。
     */
    class HttpResponseHeader
    {
    public:
        using ptr = std::shared_ptr<HttpResponseHeader>; ///< 共享指针类型别名

        HttpResponseHeader() = default;
        HttpResponseHeader(HttpResponseHeader&&) noexcept = default; ///< 移动构造
        /**
         * @brief 移动赋值
         * @return 当前对象引用
         */
        HttpResponseHeader& operator=(HttpResponseHeader&&) noexcept = default;

        /**
         * @brief 显式复制响应头及其解析状态
         * @return 独立的 HttpResponseHeader 副本
         */
        HttpResponseHeader clone() const;

        friend class HttpResponse;
        friend void detail::set_response_header_parse_limits(
            HttpResponseHeader& header,
            size_t max_header_count,
            size_t max_header_line_size) noexcept;
        friend std::pair<HttpErrorCode, size_t> parse_http1_response_fast(
            const char* data,
            size_t len,
            size_t max_body_size,
            HttpMethod request_method,
            HttpResponse& out,
            size_t max_header_size);
        friend std::pair<HttpErrorCode, size_t> fast_detail::parse_http1_response_fast_impl(
            const char* data,
            size_t len,
            size_t max_body_size,
            HttpMethod request_method,
            HttpResponse& out,
            size_t max_header_size,
            size_t max_header_count,
            size_t max_header_line_size);

        /**
         * @brief 获取 HTTP 版本的可变引用
         * @return HTTP 版本枚举引用
         */
        HttpVersion& version();

        /**
         * @brief 获取状态码的可变引用
         * @return HttpStatusCode 枚举引用
         */
        HttpStatusCode& code();

        /**
         * @brief 获取头部键值对的可变引用
         * @return HeaderPair 引用
         */
        HeaderPair& header_pairs();

        /**
         * @brief 判断是否为 Keep-Alive 连接
         * @return Keep-Alive 返回 true
         */
        bool is_keep_alive() const;

        /**
         * @brief 判断是否使用 Chunked 传输编码
         * @return 使用 Chunked 返回 true
         */
        bool is_chunked() const;

        /**
         * @brief 判断是否为 Connection: close
         * @return 连接即将关闭返回 true
         */
        bool is_connection_close() const;

        /**
         * @brief 判断响应头是否解析完成
         * @return 解析完成返回 true
         */
        bool is_header_complete() const { return m_parseState == ResponseParseState::Done; }

        /**
         * @brief 获取当前已解析的响应头字节数
         */
        size_t parsed_bytes() const noexcept { return m_parsedBytes; }

        /**
         * @brief 将响应头序列化为字符串
         * @return 格式如 "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n"
         */
        std::string to_string() const;

        /**
         * @brief 将响应头直接追加序列化到目标缓冲区（复用容量，避免临时字符串分配）
         * @param out 目标输出缓冲区
         */
        void append_to(std::string& out) const;

        /**
         * @brief 从字符串增量解析响应头
         * @param str 待解析的字符串
         * @return pair.first 为错误码（kNoError/kBadRequest/kVersionNotSupport/kHttpCodeInvalid），
         *         pair.second 为消耗的字节数（>0 完成，0 不完整，-1 错误）
         */
        std::pair<HttpErrorCode, ssize_t> from_string(std::string_view str);

        /**
         * @brief 从 iovec 数组增量解析响应头
         * @param iovecs 离散缓冲区数组
         * @return 同 from_string
         */
        std::pair<HttpErrorCode, ssize_t> from_io_vec(const std::vector<iovec>& iovecs);
        std::pair<HttpErrorCode, ssize_t> from_io_vec(std::span<const iovec> iovecs);

        /**
         * @brief 从另一个响应头拷贝内容
         * @param header 源响应头
         * @return 无返回值
         */
        void copy_from(const HttpResponseHeader& header);

        /**
         * @brief 重置所有解析状态与数据
         * @return 无返回值
         */
        void reset();
        bool has_duplicate_content_length() const noexcept { return m_duplicateContentLength; }
        void set_force_close(bool force_close) noexcept { m_forceClose = force_close; }
        bool is_force_close() const noexcept { return m_forceClose; }

    private:
        HttpResponseHeader(const HttpResponseHeader&) = delete;
        HttpResponseHeader& operator=(const HttpResponseHeader&) = delete;

        /**
         * @brief 提交当前解析中的头部键值对
         * @return HttpErrorCode 操作结果
         */
        HttpErrorCode commit_parsed_header_pair();

        void set_parse_limits(size_t max_header_count, size_t max_header_line_size) noexcept {
            m_maxHeaderCount = max_header_count;
            m_maxHeaderLineSize = max_header_line_size;
        }
    private:
        HeaderPair m_headerPairs;                             ///< 头部键值对
        std::string m_parseVersionStr;                        ///< 解析中的版本字符串
        std::string m_parseCodeStr;                           ///< 解析中的状态码字符串
        std::string m_parseHeaderKey;                         ///< 解析中的头部键名
        std::string m_parseHeaderValue;                       ///< 解析中的头部值
        size_t m_parsedBytes = 0;                             ///< 已解析的字节数
        size_t m_maxHeaderCount = 0;                          ///< 最大头字段数，0 表示不限制
        size_t m_maxHeaderLineSize = 0;                       ///< 单行头字段长度上限，0 表示不限制
        size_t m_headerCount = 0;                             ///< 已提交头字段数
        HttpStatusCode m_code = HttpStatusCode::OK_200;       ///< 状态码
        HttpVersion m_version = HttpVersion::HttpVersion_1_1; ///< HTTP 版本
        ResponseParseState m_parseState = ResponseParseState::Version; ///< 解析状态
        CommonHeaderIndex m_currentCommonHeaderIdx = CommonHeaderIndex::NotCommon; ///< 当前解析的常见头部索引
        bool m_hasContentLength = false;                      ///< 是否已出现 Content-Length 头
        bool m_duplicateContentLength = false;                ///< 是否出现重复 Content-Length 头
        bool m_forceClose = false;                            ///< close-delimited 等必须关闭连接的响应
    };

    namespace detail {
        inline void set_response_header_parse_limits(
            HttpResponseHeader& header,
            size_t max_header_count,
            size_t max_header_line_size) noexcept
        {
            header.set_parse_limits(max_header_count, max_header_line_size);
        }
    }

}


#endif
