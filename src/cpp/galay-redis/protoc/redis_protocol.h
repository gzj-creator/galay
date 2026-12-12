/**
 * @file redis_protocol.h
 * @brief Redis RESP 协议解析与编码
 * @author galay-redis
 * @version 1.0.0
 *
 * @details 实现 Redis RESP2/RESP3 协议的解析器（RespParser，支持单缓冲快路径与跨分片有状态增量解析）、
 *          编码器（RespEncoder）和回复类型（RedisReply）。
 */

#ifndef GALAY_REDIS_PROTOCOL_H
#define GALAY_REDIS_PROTOCOL_H

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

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
        BulkString,     ///< 批量字符串 ($ / $?)
        Array,          ///< 数组 (* / *?)
        Null,           ///< 空值 ($-1\r\n、*-1\r\n 或 _\r\n)
        // RESP3 扩展类型
        Double,         ///< 双精度浮点数 (,)
        Boolean,        ///< 布尔值 (#)
        BlobError,      ///< 批量错误 (!)
        VerbatimString, ///< 原义字符串 (=)
        BigNumber,      ///< 大数字 (()
        Map,            ///< 映射 (% / %?)
        Set,            ///< 集合 (~ / ~?)
        Push,           ///< 推送 (>)
        Attribute       ///< 属性 (|)
    };

    class RedisReply;

    /**
     * @brief RESP 值类型的变体
     */
    using RespData = std::variant<
        std::string,                                    ///< SimpleString, Error, BulkString, BlobError, VerbatimString, BigNumber
        int64_t,                                        ///< Integer
        double,                                         ///< Double
        bool,                                           ///< Boolean
        std::vector<RedisReply>,                        ///< Array, Set, Push
        std::vector<std::pair<RedisReply, RedisReply>>, ///< Map, Attribute
        std::monostate                                  ///< Null
    >;

    /**
     * @brief Redis 响应值类
     */
    class RedisReply
    {
    public:
        RedisReply();
        RedisReply(RespType type, RespData data);

    private:
        RedisReply(const RedisReply& other) = delete;
        RedisReply& operator=(const RedisReply& other) = delete;

    public:
        RedisReply(RedisReply&& other) noexcept;
        RedisReply& operator=(RedisReply&& other) noexcept;

        [[nodiscard]] RedisReply clone() const;

        bool is_simple_string() const noexcept { return m_type == RespType::SimpleString; }
        bool is_error() const noexcept { return m_type == RespType::Error || m_type == RespType::BlobError; }
        bool is_blob_error() const noexcept { return m_type == RespType::BlobError; }
        bool is_integer() const noexcept { return m_type == RespType::Integer; }
        bool is_bulk_string() const noexcept { return m_type == RespType::BulkString; }
        bool is_array() const noexcept { return m_type == RespType::Array; }
        bool is_null() const noexcept { return m_type == RespType::Null; }
        bool is_double() const noexcept { return m_type == RespType::Double; }
        bool is_boolean() const noexcept { return m_type == RespType::Boolean; }
        bool is_map() const noexcept { return m_type == RespType::Map; }
        bool is_set() const noexcept { return m_type == RespType::Set; }
        bool is_push() const noexcept { return m_type == RespType::Push; }
        bool is_verbatim_string() const noexcept { return m_type == RespType::VerbatimString; }
        bool is_big_number() const noexcept { return m_type == RespType::BigNumber; }
        bool is_attribute() const noexcept { return m_type == RespType::Attribute; }

        std::string as_string() const;
        [[nodiscard]] std::string_view as_string_view() const noexcept;
        [[nodiscard]] std::string_view verbatim_format() const noexcept;
        [[nodiscard]] std::string_view verbatim_payload() const noexcept;
        int64_t as_integer() const noexcept;
        double as_double() const noexcept;
        bool as_boolean() const noexcept;
        const std::vector<RedisReply>& as_array() const noexcept;
        const std::vector<std::pair<RedisReply, RedisReply>>& as_map() const noexcept;

        std::string take_string();
        std::vector<RedisReply> take_array();
        std::vector<std::pair<RedisReply, RedisReply>> take_map();

        RespType get_type() const noexcept { return m_type; }
        const RespData& get_data() const noexcept { return m_data; }

    private:
        friend class RespParser;

        void assign_string(RespType type, const char* data, size_t length);

        RespData m_data;
        RespType m_type;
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
     * @brief 增量解析状态
     */
    enum class IncrementalParseState : uint8_t
    {
        kComplete,
        kIncomplete,
        kError,
    };

    /**
     * @brief 增量解析单步结果
     */
    struct IncrementalParseResult
    {
        size_t consumed = 0;
        IncrementalParseState state = IncrementalParseState::kIncomplete;
        ParseError error = ParseError::kSuccess;
    };

    /**
     * @brief Redis 协议解析器（同时提供单块快路径与跨分片 O(N) 有状态增量解析）
     */
    class RespParser
    {
    public:
        static constexpr size_t kMaxRespDepth = 64;

        RespParser();
        RespParser(const RespParser& other);
        RespParser& operator=(const RespParser& other);
        RespParser(RespParser&& other) noexcept = default;
        RespParser& operator=(RespParser&& other) noexcept = default;
        ~RespParser();

        /**
         * @brief 从完整连续缓冲区解析单条 RESP 回复
         */
        std::expected<std::pair<size_t, RedisReply>, ParseError>
            parse(const char* data, size_t length);

        /**
         * @brief 热路径连续缓冲区解析接口
         */
        std::expected<size_t, ParseError> parse_fast(const char* data,
                                                     size_t length,
                                                     RedisReply* out);

        /**
         * @brief 有状态增量解析接口：流式消费任意切分的数据块并增量构建 RedisReply
         * @details 返回 kIncomplete 时会消费输入块中的全部字节（consumed == length），
         *          使调用方环形缓冲区立即可腾出写空间，彻底消除 64 KiB 单帧上限与 O(N^2) 重扫。
         */
        IncrementalParseResult parse_incremental(const char* data,
                                                 size_t length,
                                                 RedisReply* out);

        /**
         * @brief 当前是否存在跨分片未完成的中间解析状态
         */
        [[nodiscard]] bool has_pending_state() const noexcept;

        /**
         * @brief 重置有状态增量解析器
         */
        void reset() noexcept;

        /**
         * @brief 设置聚合类型（Array/Set/Push/Map，含 RESP3 流式聚合）最大元素上限
         */
        void set_max_aggregate_elements(size_t max_elements) noexcept
        {
            m_max_aggregate_elements = max_elements;
        }

        [[nodiscard]] size_t max_aggregate_elements() const noexcept
        {
            return m_max_aggregate_elements;
        }

    private:
        enum class StreamState : uint8_t
        {
            kReadLine,
            kBulkPayload,
            kBulkCr,
            kBulkLf,
            kStreamedBulkHeader,
        };

        enum class AggregateKind : uint8_t
        {
            kArray,
            kStreamedArray,
            kMap,
            kStreamedMap,
        };

        struct AggregateFrame
        {
            AggregateKind kind = AggregateKind::kArray;
            RespType type = RespType::Array;
            size_t remaining = 0;
            size_t saved_attr_count = 0;
            bool awaiting_map_value = false;
            bool is_attribute = false;
            std::vector<RedisReply> elements;
            std::vector<std::pair<RedisReply, RedisReply>> map_entries;
            RedisReply pending_key;

            [[nodiscard]] AggregateFrame clone() const;
        };

        ParseError emit_incremental_reply(RedisReply&& reply, RedisReply* out, bool& completed);
        ParseError consume_header_line(const char* line_data,
                                       size_t line_len,
                                       const char* chunk_data,
                                       size_t chunk_len,
                                       size_t& chunk_pos,
                                       RedisReply* out,
                                       bool& completed);
        ParseError consume_streamed_bulk_header_line(const char* line_data,
                                                     size_t line_len,
                                                     RedisReply* out,
                                                     bool& completed);

        std::expected<size_t, ParseError>
            parse_fast_impl(const char* data,
                            size_t length,
                            RedisReply* out,
                            size_t depth);

        std::expected<size_t, ParseError>
            parse_simple_string_fast(const char* data,
                                     size_t length,
                                     RedisReply* out,
                                     RespType type = RespType::SimpleString);

        std::expected<size_t, ParseError>
            parse_error_fast(const char* data, size_t length, RedisReply* out);

        std::expected<size_t, ParseError>
            parse_integer_fast(const char* data, size_t length, RedisReply* out);

        std::expected<size_t, ParseError>
            parse_bulk_string_fast(const char* data,
                                   size_t length,
                                   RedisReply* out,
                                   RespType type = RespType::BulkString);

        std::expected<size_t, ParseError>
            parse_streamed_bulk_fast(const char* data,
                                     size_t length,
                                     size_t offset,
                                     RedisReply* out);

        std::expected<size_t, ParseError>
            parse_array_fast(const char* data,
                             size_t length,
                             RedisReply* out,
                             RespType type = RespType::Array,
                             size_t depth = 0);

        std::expected<size_t, ParseError>
            parse_null_fast(const char* data, size_t length, RedisReply* out);

        std::expected<size_t, ParseError>
            parse_double_fast(const char* data, size_t length, RedisReply* out);

        std::expected<size_t, ParseError>
            parse_boolean_fast(const char* data, size_t length, RedisReply* out);

        std::expected<size_t, ParseError>
            parse_map_fast(const char* data,
                           size_t length,
                           RedisReply* out,
                           RespType type = RespType::Map,
                           size_t depth = 0);

        std::expected<size_t, ParseError>
            parse_set_fast(const char* data, size_t length, RedisReply* out, size_t depth = 0);

        std::optional<size_t> find_crlf(const char* data, size_t length, size_t offset = 0);
        std::expected<int64_t, ParseError> parse_integer_value(const char* data, size_t length);
        std::expected<double, ParseError> parse_double_value(const char* data, size_t length);

        StreamState m_stream_state = StreamState::kReadLine;
        RespType m_pending_bulk_type = RespType::BulkString;
        bool m_in_streamed_bulk = false;
        size_t m_bulk_remaining = 0;
        size_t m_consecutive_attrs = 0;
        size_t m_max_aggregate_elements = 512ULL * 1024ULL * 1024ULL;
        std::string m_line_buf;
        std::string m_bulk_buf;
        std::vector<AggregateFrame> m_frames;
    };

    /**
     * @brief Redis 协议编码器
     */
    class RespEncoder
    {
    public:
        RespEncoder();
        ~RespEncoder();

        std::string encode_simple_string(const std::string& str);
        std::string encode_error(const std::string& error);
        std::string encode_integer(int64_t value);
        std::string encode_bulk_string(const std::string& str);
        std::string encode_null();
        std::string encode_array(const std::vector<std::string>& elements);

        template<typename... Args>
        std::string encode_command(const std::string& cmd, Args&&... args);

        std::string encode_command(const std::string& cmd, std::initializer_list<std::string> args);

        template<typename Container>
        std::string encode_command(const Container& cmd_parts);

        std::string encode_command(std::initializer_list<std::string> cmd_parts);

        void append(std::string& out, const std::vector<std::string>& cmd_parts) const;
        void append(std::string& out,
                    std::string_view cmd,
                    const std::vector<std::string>& args) const;
        void append(std::string& out,
                    std::string_view cmd,
                    std::span<const std::string_view> args) const;
        void append(std::string& out,
                    std::string_view cmd,
                    std::initializer_list<std::string_view> args) const;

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

        static void append_unsigned_decimal(std::string& out, size_t value)
        {
            char buf[32];
            auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value);
            if (ec == std::errc()) {
                out.append(buf, static_cast<size_t>(ptr - buf));
            }
        }

        static void append_signed_decimal(std::string& out, int64_t value)
        {
            char buf[32];
            auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value);
            if (ec == std::errc()) {
                out.append(buf, static_cast<size_t>(ptr - buf));
            }
        }

        static size_t decimal_digits(size_t value) noexcept
        {
            size_t digits = 1;
            while (value >= 10) {
                value /= 10;
                ++digits;
            }
            return digits;
        }

        static size_t estimate_bulk_string_bytes(size_t value_len) noexcept
        {
            return 1 + decimal_digits(value_len) + 2 + value_len + 2;
        }

        static void append_bulk_string(std::string& out, std::string_view value)
        {
            out.push_back('$');
            append_unsigned_decimal(out, value.size());
            out.append("\r\n", 2);
            if (!value.empty()) {
                out.append(value.data(), value.size());
            }
            out.append("\r\n", 2);
        }

        std::string encode_double(double value);
        std::string encode_boolean(bool value);

    private:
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
                }
            } else if constexpr (std::is_floating_point_v<Decayed>) {
                char buf[64];
                auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value, std::chars_format::general);
                if (ec == std::errc()) {
                    append_bulk_string(out, std::string_view(buf, static_cast<size_t>(ptr - buf)));
                }
            } else if constexpr (std::is_convertible_v<T, std::string_view>) {
                append_bulk_string(out, std::string_view(value));
            } else {
                auto str = std::string(value);
                append_bulk_string(out, str);
            }
        }

        template<typename T, typename... Rest>
        void build_command_args(std::string& result, T&& first, Rest&&... rest)
        {
            append_command_part(result, std::forward<T>(first));
            if constexpr (sizeof...(rest) > 0) {
                build_command_args(result, std::forward<Rest>(rest)...);
            }
        }
    };

    template<typename... Args>
    std::string RespEncoder::encode_command(const std::string& cmd, Args&&... args)
    {
        const size_t arg_count = 1 + sizeof...(args);
        std::string result;
        result.reserve(1 + decimal_digits(arg_count) + 2 + estimate_bulk_string_bytes(cmd.size()));
        result.push_back('*');
        append_unsigned_decimal(result, arg_count);
        result.append("\r\n", 2);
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
            size = static_cast<size_t>(std::distance(std::begin(cmd_parts), std::end(cmd_parts)));
        }

        if (size == 0) {
            return "*0\r\n";
        }

        std::string result;
        result.reserve(1 + decimal_digits(size) + 2 + size * 8);
        result.push_back('*');
        append_unsigned_decimal(result, size);
        result.append("\r\n", 2);
        for (const auto& part : cmd_parts) {
            append_command_part(result, part);
        }
        return result;
    }

} // namespace galay::redis::protocol

#endif // GALAY_REDIS_PROTOCOL_H
