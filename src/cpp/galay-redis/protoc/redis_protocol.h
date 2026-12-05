/**
 * @file redis_protocol.h
 * @brief Redis RESP 协议解析与编码
 * @author galay-redis
 * @version 1.0.0
 *
 * @details 实现 Redis RESP2/RESP3 协议的解析器（RespParser）、编码器（RespEncoder）
 *          和回复类型（RedisReply），支持所有 RESP 数据类型的解析和编码。
 */

#ifndef GALAY_REDIS_PROTOCOL_H
#define GALAY_REDIS_PROTOCOL_H

#include <string>
#include <vector>
#include <variant>
#include <memory>
#include <optional>
#include <expected>
#include <cstdint>
#include <string_view>
#include <charconv>
#include <type_traits>
#include <span>
#include <array>

namespace galay::redis::protocol
{
    /**
     * @brief RESP 协议类型枚举
     * @details 包含 RESP2 的基本类型和 RESP3 的扩展类型
     */
    enum class RespType
    {
        SimpleString,   ///< 简单字符串 (+)
        Error,          ///< 错误 (-)
        Integer,        ///< 整数 (:)
        BulkString,     ///< 批量字符串 ($)
        Array,          ///< 数组 (*)
        Null,           ///< 空值 ($-1\r\n 或 *-1\r\n)
        // RESP3扩展类型
        Double,         ///< 双精度浮点数 (,)
        Boolean,        ///< 布尔值 (#)
        BlobError,      ///< 批量错误 (!)
        VerbatimString, ///< 原义字符串 (=)
        BigNumber,      ///< 大数字 (()
        Map,            ///< 映射 (%)
        Set,            ///< 集合 (~)
        Push,           ///< 推送 (>)
        Attribute       ///< 属性 (|)
    };

    // Redis响应值的前向声明
    class RedisReply;

    /**
     * @brief RESP 值类型的变体
     * @details 使用 std::variant 存储所有可能的 RESP 数据类型
     */
    using RespData = std::variant<
        std::string,                           ///< SimpleString, Error, BulkString
        int64_t,                               ///< Integer
        double,                                ///< Double
        bool,                                  ///< Boolean
        std::vector<RedisReply>,               ///< Array, Set, Push
        std::vector<std::pair<RedisReply, RedisReply>>, ///< Map
        std::monostate                         ///< Null
    >;

    /**
     * @brief Redis 响应值类
     * @details 封装单个 Redis 回复，包含类型标签和数据载荷
     */
    class RedisReply
    {
    public:
        RedisReply();                                      ///< 默认构造（Null 类型）
        /**
         * @brief 从类型和数据构造
         * @param type 类型
         * @param data 输入数据
         */
        RedisReply(RespType type, RespData data);
    private:
        /**
         * @brief 禁止隐式拷贝
         * @param other 源对象
         */
        RedisReply(const RedisReply& other) = delete;
        /**
         * @brief 禁止隐式拷贝赋值
         * @param other 源对象
         * @return 该操作已禁用，不可调用
         */
        RedisReply& operator=(const RedisReply& other) = delete;
    public:
        /**
         * @brief 移动构造
         * @param other 源对象
         */
        RedisReply(RedisReply&& other) noexcept;
        /**
         * @brief 移动赋值
         * @param other 源对象
         * @return 当前对象引用
         */
        RedisReply& operator=(RedisReply&& other) noexcept;

        /**
         * @brief 显式克隆 RESP 回复
         * @return 递归复制后的独立 RedisReply
         */
        [[nodiscard]] RedisReply clone() const;

        // 类型判断
        /**
         * @brief 判断是否为简单字符串
         * @return 满足所检查条件时返回 true，否则返回 false
         */
        bool is_simple_string() const { return m_type == RespType::SimpleString; }
        /**
         * @brief 判断是否为错误（包括 RESP2 Simple Error 和 RESP3 BlobError）
         * @return 满足所检查条件时返回 true，否则返回 false
         */
        bool is_error() const { return m_type == RespType::Error || m_type == RespType::BlobError; }
        /**
         * @brief 判断是否为 RESP3 BlobError (!)
         */
        bool is_blob_error() const { return m_type == RespType::BlobError; }
        /**
         * @brief 判断是否为整数
         * @return 满足所检查条件时返回 true，否则返回 false
         */
        bool is_integer() const { return m_type == RespType::Integer; }
        /**
         * @brief 判断是否为批量字符串
         * @return 满足所检查条件时返回 true，否则返回 false
         */
        bool is_bulk_string() const { return m_type == RespType::BulkString; }
        /**
         * @brief 判断是否为数组
         * @return 满足所检查条件时返回 true，否则返回 false
         */
        bool is_array() const { return m_type == RespType::Array; }
        /**
         * @brief 判断是否为空值
         * @return 满足所检查条件时返回 true，否则返回 false
         */
        bool is_null() const { return m_type == RespType::Null; }
        /**
         * @brief 判断是否为浮点数
         * @return 满足所检查条件时返回 true，否则返回 false
         */
        bool is_double() const { return m_type == RespType::Double; }
        /**
         * @brief 判断是否为布尔值
         * @return 满足所检查条件时返回 true，否则返回 false
         */
        bool is_boolean() const { return m_type == RespType::Boolean; }
        /**
         * @brief 判断是否为映射
         * @return 满足所检查条件时返回 true，否则返回 false
         */
        bool is_map() const { return m_type == RespType::Map; }
        /**
         * @brief 判断是否为集合
         * @return 满足所检查条件时返回 true，否则返回 false
         */
        bool is_set() const { return m_type == RespType::Set; }
        /**
         * @brief 判断是否为推送
         * @return 满足所检查条件时返回 true，否则返回 false
         */
        bool is_push() const { return m_type == RespType::Push; }
        /**
         * @brief 判断是否为原义字符串（RESP3 =）
         */
        bool is_verbatim_string() const { return m_type == RespType::VerbatimString; }
        /**
         * @brief 判断是否为大数字（RESP3 (）
         */
        bool is_big_number() const { return m_type == RespType::BigNumber; }
        /**
         * @brief 判断是否为属性映射（RESP3 |）
         */
        bool is_attribute() const { return m_type == RespType::Attribute; }

        // 获取值
        /**
         * @brief 转换为字符串
         * @return 处理后的 std::string 结果
         */
        std::string as_string() const;
        /**
         * @brief 转换为整数
         * @return int64_t 操作结果
         */
        int64_t as_integer() const;
        /**
         * @brief 转换为浮点数
         * @return double 操作结果
         */
        double as_double() const;
        /**
         * @brief 转换为布尔值
         * @return 当前存储的布尔值
         */
        bool as_boolean() const;
        /**
         * @brief 转换为数组引用
         * @return const std::vector<RedisReply>& 引用
         */
        const std::vector<RedisReply>& as_array() const;
        /**
         * @brief 转换为映射引用
         * @return const std::vector<std::pair<RedisReply, RedisReply>>& 引用
         */
        const std::vector<std::pair<RedisReply, RedisReply>>& as_map() const;

        /**
         * @brief 移动提取字符串载荷（避免二次复制）
         */
        std::string take_string();
        /**
         * @brief 移动提取数组载荷（避免递归 clone）
         */
        std::vector<RedisReply> take_array();
        /**
         * @brief 移动提取映射载荷（避免递归 clone）
         */
        std::vector<std::pair<RedisReply, RedisReply>> take_map();

        /**
         * @brief 获取类型
         * @return 当前对象的类型、状态或错误码
         */
        RespType get_type() const { return m_type; }
        /**
         * @brief 获取数据
         * @return const RespData& 引用
         */
        const RespData& get_data() const { return m_data; }

    private:
        friend class RespParser;

        /**
         * @brief 从解析输入直接写入自有字符串载荷
         * @param type 类型
         * @param data 输入数据
         * @param length 缓冲区字节数
         * @return 无返回值
         * @note 该函数会拷贝 data 指向的字节到 RedisReply 内部的 std::string，
         *       不保存调用方输入缓冲区视图，确保解析结果可独立存活。
         */
        void assign_string(RespType type, const char* data, size_t length);

        RespData m_data;  ///< 回复数据
        RespType m_type;  ///< 回复类型
    };

    /**
     * @brief Redis 协议解析错误枚举
     */
    enum class ParseError
    {
        kSuccess,        ///< 解析成功
        kIncomplete,     ///< 数据不完整，需要更多数据
        kInvalidFormat,  ///< 格式错误
        kInvalidType,    ///< 无效的类型标识
        kInvalidLength,  ///< 无效的长度
        kBufferOverflow  ///< 缓冲区溢出
    };

    /**
     * @brief Redis 协议解析器
     * @details 实现 RESP2/RESP3 协议的完整解析功能，
     *          提供常规解析和快速解析两种接口
     */
    class RespParser
    {
    public:
        static constexpr size_t kMaxRespDepth = 64;

        RespParser();
        ~RespParser();

        /**
         * @brief 解析 RESP 数据
         * @param data 输入数据指针
         * @param length 数据长度
         * @return 解析的字节数和解析结果，或解析错误
         */
        std::expected<std::pair<size_t, RedisReply>, ParseError>
            parse(const char* data, size_t length);

        /**
         * @brief 热路径解析接口，输出到 out，避免 pair 临时对象
         * @param data 输入数据指针
         * @param length 数据长度
         * @param[out] out 解析结果输出
         * @return 解析的字节数，或解析错误
         */
        std::expected<size_t, ParseError> parse_fast(const char* data,
                                                    size_t length,
                                                    RedisReply* out);

        /**
         * @brief 重置解析器状态
         * @return 无返回值
         */
        void reset();

    private:
        std::expected<size_t, ParseError>
            parse_fast_impl(const char* data,
                            size_t length,
                            RedisReply* out,
                            size_t depth);

        /**
         * @brief 解析简单字符串 (+OK\r\n)
         * @param data 输入数据
         * @param length 缓冲区字节数
         * @param out 接收输出结果的指针
         * @return 成功时返回 size_t，失败时返回 ParseError 错误
         */
        std::expected<size_t, ParseError>
            parse_simple_string_fast(const char* data,
                                     size_t length,
                                     RedisReply* out,
                                     RespType type = RespType::SimpleString);

        /**
         * @brief 解析错误 (-Error message\r\n)
         * @param data 输入数据
         * @param length 缓冲区字节数
         * @param out 接收输出结果的指针
         * @return 成功时返回 size_t，失败时返回 ParseError 错误
         */
        std::expected<size_t, ParseError>
            parse_error_fast(const char* data, size_t length, RedisReply* out);

        /**
         * @brief 解析整数 (:1000\r\n)
         * @param data 输入数据
         * @param length 缓冲区字节数
         * @param out 接收输出结果的指针
         * @return 成功时返回 size_t，失败时返回 ParseError 错误
         */
        std::expected<size_t, ParseError>
            parse_integer_fast(const char* data, size_t length, RedisReply* out);

        /**
         * @brief 解析批量字符串 ($6\r\nfoobar\r\n) / BlobError (!) / VerbatimString (=)
         * @param data 输入数据
         * @param length 缓冲区字节数
         * @param out 接收输出结果的指针
         * @param type 目标 RESP 类型
         * @return 成功时返回 size_t，失败时返回 ParseError 错误
         */
        std::expected<size_t, ParseError>
            parse_bulk_string_fast(const char* data,
                                   size_t length,
                                   RedisReply* out,
                                   RespType type = RespType::BulkString);

        /**
         * @brief 解析数组 (*2\r\n...) / 推送 (>2\r\n...)
         * @param data 输入数据
         * @param length 缓冲区字节数
         * @param out 接收输出结果的指针
         * @param type 目标 RESP 类型
         * @return 成功时返回 size_t，失败时返回 ParseError 错误
         */
        std::expected<size_t, ParseError>
            parse_array_fast(const char* data,
                             size_t length,
                             RedisReply* out,
                             RespType type = RespType::Array,
                             size_t depth = 0);

        /**
         * @brief 解析 RESP3 空值 (_\r\n)
         */
        std::expected<size_t, ParseError>
            parse_null_fast(const char* data, size_t length, RedisReply* out);

        /**
         * @brief 解析双精度浮点数 (,1.23\r\n) - RESP3
         * @param data 输入数据
         * @param length 缓冲区字节数
         * @param out 接收输出结果的指针
         * @return 成功时返回 size_t，失败时返回 ParseError 错误
         */
        std::expected<size_t, ParseError>
            parse_double_fast(const char* data, size_t length, RedisReply* out);

        /**
         * @brief 解析布尔值 (#t\r\n or #f\r\n) - RESP3
         * @param data 输入数据
         * @param length 缓冲区字节数
         * @param out 接收输出结果的指针
         * @return 成功时返回 size_t，失败时返回 ParseError 错误
         */
        std::expected<size_t, ParseError>
            parse_boolean_fast(const char* data, size_t length, RedisReply* out);

        /**
         * @brief 解析映射 (%2\r\n...) / 属性 (|2\r\n...) - RESP3
         * @param data 输入数据
         * @param length 缓冲区字节数
         * @param out 接收输出结果的指针
         * @param type 目标 RESP 类型
         * @return 成功时返回 size_t，失败时返回 ParseError 错误
         */
        std::expected<size_t, ParseError>
            parse_map_fast(const char* data,
                           size_t length,
                           RedisReply* out,
                           RespType type = RespType::Map,
                           size_t depth = 0);

        /**
         * @brief 解析集合 (~2\r\n...) - RESP3
         * @param data 输入数据
         * @param length 缓冲区字节数
         * @param out 接收输出结果的指针
         * @return 成功时返回 size_t，失败时返回 ParseError 错误
         */
        std::expected<size_t, ParseError>
            parse_set_fast(const char* data, size_t length, RedisReply* out, size_t depth = 0);

        /**
         * @brief 查找 CRLF (\r\n) 位置
         * @param data 数据指针
         * @param length 数据长度
         * @param offset 起始偏移
         * @return CRLF 位置，未找到返回空
         */
        std::optional<size_t> find_crlf(const char* data, size_t length, size_t offset = 0);

        /**
         * @brief 解析整数值
         * @param data 数据指针
         * @param length 数据长度
         * @return 解析的整数值，或解析错误
         */
        std::expected<int64_t, ParseError> parse_integer_value(const char* data, size_t length);
    };

    /**
     * @brief Redis 协议编码器
     * @details 实现 RESP2/RESP3 协议的编码功能，
     *          支持各种类型的编码和命令构建
     */
    class RespEncoder
    {
    public:
        RespEncoder();
        ~RespEncoder();

        /**
         * @brief 编码简单字符串
         * @param str 字符串内容
         * @return 编码后的 RESP 数据
         */
        std::string encode_simple_string(const std::string& str);

        /**
         * @brief 编码错误消息
         * @param error 错误消息
         * @return 编码后的 RESP 数据
         */
        std::string encode_error(const std::string& error);

        /**
         * @brief 编码整数
         * @param value 整数值
         * @return 编码后的 RESP 数据
         */
        std::string encode_integer(int64_t value);

        /**
         * @brief 编码批量字符串
         * @param str 字符串内容
         * @return 编码后的 RESP 数据
         */
        std::string encode_bulk_string(const std::string& str);

        /**
         * @brief 编码空值
         * @return 编码后的 RESP 数据
         */
        std::string encode_null();

        /**
         * @brief 编码数组
         * @param elements 数组元素列表
         * @return 编码后的 RESP 数据
         */
        std::string encode_array(const std::vector<std::string>& elements);

        /**
         * @brief 编码 Redis 命令（模板化版本）
         * @tparam Args 参数类型
         * @param cmd 命令名
         * @param args 命令参数
         * @return 编码后的 RESP 命令
         */
        template<typename... Args>
        std::string encode_command(const std::string& cmd, Args&&... args);

        /**
         * @brief 编码 Redis 命令（初始化列表参数）
         * @param cmd 命令名
         * @param args 命令参数初始化列表
         * @return 编码后的 RESP 命令
         */
        std::string encode_command(const std::string& cmd, std::initializer_list<std::string> args);

        /**
         * @brief 编码完整的 Redis 命令（容器版本）
         * @tparam Container 容器类型
         * @param cmd_parts 命令各部分
         * @return 编码后的 RESP 命令
         */
        template<typename Container>
        std::string encode_command(const Container& cmd_parts);

        /**
         * @brief 编码完整的 Redis 命令（初始化列表版本）
         * @param cmd_parts 命令各部分初始化列表
         * @return 编码后的 RESP 命令
         */
        std::string encode_command(std::initializer_list<std::string> cmd_parts);

        /**
         * @brief 追加编码后的命令到输出字符串
         * @param[out] out 输出字符串
         * @param cmd_parts 命令各部分
         * @return 无返回值
         */
        void append(std::string& out, const std::vector<std::string>& cmd_parts) const;

        /**
         * @brief 追加编码后的命令到输出字符串
         * @param[out] out 输出字符串
         * @param cmd 命令名
         * @param args 命令参数
         * @return 无返回值
         */
        void append(std::string& out,
                           std::string_view cmd,
                           const std::vector<std::string>& args) const;

        /**
         * @brief 追加编码后的命令到输出字符串（span 版本）
         * @param[out] out 输出字符串
         * @param cmd 命令名
         * @param args 命令参数视图
         * @return 无返回值
         */
        void append(std::string& out,
                           std::string_view cmd,
                           std::span<const std::string_view> args) const;

        /**
         * @brief 追加编码后的命令到输出字符串（初始化列表版本）
         * @param[out] out 输出字符串
         * @param cmd 命令名
         * @param args 命令参数初始化列表
         * @return 无返回值
         */
        void append(std::string& out,
                           std::string_view cmd,
                           std::initializer_list<std::string_view> args) const;

        /**
         * @brief 估算命令编码后的字节数
         * @param cmd 命令名
         * @param args 命令参数
         * @return 预估字节数
         */
        [[nodiscard]] size_t estimate_command_bytes(std::string_view cmd,
                                                  std::span<const std::string_view> args) const
        {
            size_t total = 1 + decimal_digits(1 + args.size()) + 2;
            total += estimate_bulk_string_bytes(cmd.size());
            for (const auto& arg : args) {
                total += estimate_bulk_string_bytes(arg.size());
            }
            return total;
        }

        [[nodiscard]] size_t estimate_command_bytes(std::string_view cmd,
                                                  std::initializer_list<std::string_view> args) const
        {
            return estimate_command_bytes(
                cmd,
                std::span<const std::string_view>(args.begin(), args.size()));
        }

        [[nodiscard]] size_t estimate_command_bytes(std::string_view cmd,
                                                  const std::vector<std::string>& args) const
        {
            size_t total = 1 + decimal_digits(1 + args.size()) + 2;
            total += estimate_bulk_string_bytes(cmd.size());
            for (const auto& arg : args) {
                total += estimate_bulk_string_bytes(arg.size());
            }
            return total;
        }

        /**
         * @brief 快速路径：追加命令（调用方必须确保输出缓冲区已预留足够空间）
         * @param[out] out 输出字符串
         * @param cmd_parts 命令各部分
         * @return 无返回值
         */
        void append_command_fast(std::string& out, const std::vector<std::string>& cmd_parts) const
        {
            if (cmd_parts.empty()) {
                out += "*0\r\n";
                return;
            }
            out.push_back('*');
            append_unsigned_decimal(out, cmd_parts.size());
            out += "\r\n";
            for (const auto& part : cmd_parts) {
                append_bulk_string(out, part);
            }
        }

        /**
         * @brief 快速路径：追加命令（span 参数版本）
         * @param out 追加 RESP 命令编码字节的输出字符串
         * @param cmd 命令名称
         * @param args 调用参数包
         * @return 无返回值
         */
        void append_command_fast(std::string& out,
                               std::string_view cmd,
                               std::span<const std::string_view> args) const
        {
            const size_t arg_count = 1 + args.size();
            out.push_back('*');
            append_unsigned_decimal(out, arg_count);
            out += "\r\n";
            append_bulk_string(out, cmd);
            for (const auto& arg : args) {
                append_bulk_string(out, arg);
            }
        }

        /**
         * @brief 快速路径：追加命令（vector 参数版本）
         * @param out 追加 RESP 命令编码字节的输出字符串
         * @param cmd 命令名称
         * @param args 调用参数包
         * @return 无返回值
         */
        void append_command_fast(std::string& out,
                               std::string_view cmd,
                               const std::vector<std::string>& args) const
        {
            const size_t arg_count = 1 + args.size();
            out.push_back('*');
            append_unsigned_decimal(out, arg_count);
            out += "\r\n";
            append_bulk_string(out, cmd);
            for (const auto& arg : args) {
                append_bulk_string(out, arg);
            }
        }

        /**
         * @brief 快速路径：追加命令（初始化列表版本）
         * @param out 追加 RESP 命令编码字节的输出字符串
         * @param cmd 命令名称
         * @param args 调用参数包
         * @return 无返回值
         */
        void append_command_fast(std::string& out,
                               std::string_view cmd,
                               std::initializer_list<std::string_view> args) const
        {
            const size_t arg_count = 1 + args.size();
            out.push_back('*');
            append_unsigned_decimal(out, arg_count);
            out += "\r\n";
            append_bulk_string(out, cmd);
            for (const auto& arg : args) {
                append_bulk_string(out, arg);
            }
        }

    private:
        /**
         * @brief 追加无符号十进制数字符串到输出
         * @param[out] out 输出字符串
         * @param value 无符号整数值
         * @return 无返回值
         */
        static void append_unsigned_decimal(std::string& out, size_t value)
        {
            char buf[32];
            auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value);
            if (ec == std::errc()) {
                out.append(buf, static_cast<size_t>(ptr - buf));
            } else {
                out += std::to_string(value);
            }
        }

        /**
         * @brief 计算无符号整数的十进制位数
         * @param value 无符号整数值
         * @return 十进制位数
         */
        static size_t decimal_digits(size_t value)
        {
            size_t digits = 1;
            while (value >= 10) {
                value /= 10;
                ++digits;
            }
            return digits;
        }

        /**
         * @brief 估算批量字符串编码后的字节数
         * @param value_len 原始值长度
         * @return 编码后的预估字节数
         */
        static size_t estimate_bulk_string_bytes(size_t value_len)
        {
            return 1 + decimal_digits(value_len) + 2 + value_len + 2;
        }

        /**
         * @brief 追加编码后的批量字符串到输出
         * @param[out] out 输出字符串
         * @param value 字符串值
         * @return 无返回值
         */
        static void append_bulk_string(std::string& out, std::string_view value)
        {
            out.push_back('$');
            append_unsigned_decimal(out, value.size());
            out += "\r\n";
            out.append(value.data(), value.size());
            out += "\r\n";
        }

        /**
         * @brief 追加命令部分（自动类型推导和编码）
         * @tparam T 值类型
         * @param[out] out 输出字符串
         * @param value 命令部分值
         * @return 无返回值
         */
        template<typename T>
        static void append_command_part(std::string& out, T&& value)
        {
            using Decayed = std::decay_t<T>;
            if constexpr (std::is_same_v<Decayed, std::string>) {
                append_bulk_string(out, value);
            } else if constexpr (std::is_same_v<Decayed, std::string_view>) {
                append_bulk_string(out, value);
            } else if constexpr (std::is_same_v<Decayed, const char*> ||
                                 std::is_same_v<Decayed, char*>) {
                append_bulk_string(out, value ? std::string_view(value) : std::string_view{});
            } else if constexpr (std::is_integral_v<Decayed>) {
                char buf[32];
                auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value);
                if (ec == std::errc()) {
                    append_bulk_string(out, std::string_view(buf, static_cast<size_t>(ptr - buf)));
                } else {
                    auto str = std::to_string(value);
                    append_bulk_string(out, str);
                }
            } else if constexpr (std::is_floating_point_v<Decayed>) {
                auto str = std::to_string(value);
                append_bulk_string(out, str);
            } else if constexpr (std::is_convertible_v<T, std::string_view>) {
                append_bulk_string(out, std::string_view(value));
            } else {
                auto str = std::string(value);
                append_bulk_string(out, str);
            }
        }

        /**
         * @brief 将参数转换为字符串（辅助函数）
         * @tparam T 值类型
         * @param value 输入值
         * @return 字符串表示
         */
        template<typename T>
        std::string to_string(T&& value);

        /**
         * @brief 递归构建命令参数（辅助函数）
         * @tparam T 第一个参数类型
         * @tparam Rest 剩余参数类型
         * @param[out] result 输出字符串
         * @param first 第一个参数
         * @param rest 剩余参数
         * @return 无返回值
         */
        template<typename T, typename... Rest>
        void build_command_args(std::string& result, T&& first, Rest&&... rest);

        // RESP3扩展
        /**
         * @brief 编码双精度浮点数（RESP3）
         * @param value 待设置或处理的值
         * @return 处理后的 std::string 结果
         */
        std::string encode_double(double value);
        /**
         * @brief 编码布尔值（RESP3）
         * @param value 待设置或处理的值
         * @return 处理后的 std::string 结果
         */
        std::string encode_boolean(bool value);
    };

    // 模板实现必须在头文件中
    template<typename T>
    std::string RespEncoder::to_string(T&& value)
    {
        if constexpr (std::is_same_v<std::decay_t<T>, std::string> ||
                      std::is_same_v<std::decay_t<T>, const char*> ||
                      std::is_convertible_v<T, std::string_view>) {
            return std::string(std::forward<T>(value));
        } else if constexpr (std::is_integral_v<std::decay_t<T>>) {
            return std::to_string(value);
        } else if constexpr (std::is_floating_point_v<std::decay_t<T>>) {
            return std::to_string(value);
        } else {
            // 对于其他类型，尝试转换为字符串
            return std::string(value);
        }
    }

    template<typename T, typename... Rest>
    void RespEncoder::build_command_args(std::string& result, T&& first, Rest&&... rest)
    {
        append_command_part(result, std::forward<T>(first));
        if constexpr (sizeof...(rest) > 0) {
            build_command_args(result, std::forward<Rest>(rest)...);
        }
    }

    template<typename... Args>
    std::string RespEncoder::encode_command(const std::string& cmd, Args&&... args)
    {
        const size_t arg_count = 1 + sizeof...(args);
        std::string result;
        result.reserve(1 + decimal_digits(arg_count) + 2 + estimate_bulk_string_bytes(cmd.size()));
        result.push_back('*');
        result += std::to_string(arg_count);
        result += "\r\n";
        append_bulk_string(result, cmd);
        if constexpr (sizeof...(args) > 0) {
            build_command_args(result, std::forward<Args>(args)...);
        }
        return result;
    }

    template<typename Container>
    std::string RespEncoder::encode_command(const Container& cmd_parts)
    {
        size_t size = 0;
        if constexpr (requires { cmd_parts.size(); }) {
            size = cmd_parts.size();
        } else {
            size = std::distance(std::begin(cmd_parts), std::end(cmd_parts));
        }

        if (size == 0) {
            return "*0\r\n";
        }

        std::string result;
        result.reserve(1 + decimal_digits(size) + 2 + size * 8);
        result.push_back('*');
        result += std::to_string(size);
        result += "\r\n";
        for (const auto& part : cmd_parts) {
            append_command_part(result, part);
        }
        return result;
    }

} // namespace galay::redis::protocol

#endif // GALAY_REDIS_PROTOCOL_H
