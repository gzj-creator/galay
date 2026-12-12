/**
 * @file http2_hpack.h
 * @brief HTTP/2 HPACK 头部压缩编解码
 * @author galay-http
 * @version 1.0.0
 *
 * @details 实现 RFC 7541 HPACK 头部压缩算法，包括静态表、动态表、
 *          霍夫曼编解码，以及头部构建器（Http2Headers）。
 */

#ifndef GALAY_HTTP2_HPACK_H
#define GALAY_HTTP2_HPACK_H

#include "http2_base.h"
#include "http2_error.h"
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
#include <unordered_map>
#include <expected>
#include <optional>

namespace galay::http2
{

/**
 * @brief HTTP/2 头部字段
 */
struct Http2HeaderField
{
    std::string name;
    std::string value;

    bool operator==(const Http2HeaderField& other) const {
        return name == other.name && value == other.value;
    }

    size_t size() const {
        // RFC 7541: 头部字段大小 = 名称长度 + 值长度 + 32
        return name.size() + value.size() + 32;
    }
};

/**
 * @brief HTTP/2 头部构建器，支持链式调用
 * @details 通过隐式转换兼容所有接受 const std::vector<Http2HeaderField>& 的 API
 */
class Http2Headers
{
public:
    Http2Headers() = default;

    // 通用添加
    Http2Headers& add(std::string name, std::string value) {
        m_fields.push_back({std::move(name), std::move(value)});
        return *this;
    }

    // 请求伪头部
    Http2Headers& method(const std::string& m)     { return add(":method", m); }
    Http2Headers& scheme(const std::string& s)     { return add(":scheme", s); }
    Http2Headers& authority(const std::string& a)  { return add(":authority", a); }
    Http2Headers& path(const std::string& p)       { return add(":path", p); }

    // 响应伪头部
    Http2Headers& status(int code) { return add(":status", std::to_string(code)); }

    // 常用头部快捷方法
    Http2Headers& content_type(const std::string& ct) { return add("content-type", ct); }
    Http2Headers& content_length(size_t len)           { return add("content-length", std::to_string(len)); }
    Http2Headers& server(const std::string& s)        { return add("server", s); }

    // 隐式转换为 vector，兼容现有 API
    operator const std::vector<Http2HeaderField>&() const { return m_fields; }
    const std::vector<Http2HeaderField>& fields() const { return m_fields; }

private:
    std::vector<Http2HeaderField> m_fields;
};

/**
 * @brief HPACK 静态表
 * @details RFC 7541 Appendix A 定义的静态表
 */
class HpackStaticTable
{
public:
    static const HpackStaticTable& instance();

    // 获取静态表条目（索引从 1 开始）
    const Http2HeaderField* get(size_t index) const;

    // 查找头部字段在静态表中的索引
    // 返回 {index, name_only}，name_only 表示只匹配了名称
    std::pair<size_t, bool> find(const std::string& name, const std::string& value) const;

    // 静态表大小
    size_t size() const { return m_table.size(); }

private:
    HpackStaticTable();
    std::vector<Http2HeaderField> m_table;
    // name -> static table indices (1-based), in declaration order.
    std::unordered_map<std::string, std::vector<size_t>> m_name_to_indices;
};

/**
 * @brief HPACK 动态表
 */
class HpackDynamicTable
{
public:
    HpackDynamicTable(size_t max_size = kDefaultHeaderTableSize);
    HpackDynamicTable(HpackDynamicTable&&) noexcept = default;
    HpackDynamicTable& operator=(HpackDynamicTable&&) noexcept = default;

    // 添加条目到动态表头部
    void add(const Http2HeaderField& field);

    // 获取条目（索引从 0 开始，0 是最新的）
    const Http2HeaderField* get(size_t index) const;

    // 查找头部字段
    std::pair<size_t, bool> find(const std::string& name, const std::string& value) const;

    // 设置最大大小
    void set_max_size(size_t max_size);

    // 获取当前大小
    size_t current_size() const { return m_current_size; }

    // 获取最大大小
    size_t max_size() const { return m_max_size; }

    // 获取条目数量
    size_t count() const { return m_count; }

    // 清空动态表
    void clear();

    /**
     * @brief 显式深拷贝 HPACK 动态表状态。
     * @return 独立持有相同环形表内容和大小计数的新对象。
     */
    HpackDynamicTable clone() const {
        HpackDynamicTable copy(m_max_size);
        copy.m_ring = m_ring;
        copy.m_tail_seq = m_tail_seq;
        copy.m_next_seq = m_next_seq;
        copy.m_count = m_count;
        copy.m_current_size = m_current_size;
        return copy;
    }

private:
    struct IndexBucket {
        static constexpr uint64_t kEmptySeq = UINT64_MAX;
        uint64_t seq = kEmptySeq;
        uint64_t hash = 0;
    };

    HpackDynamicTable(const HpackDynamicTable&) = delete;
    HpackDynamicTable& operator=(const HpackDynamicTable&) = delete;

    void evict();
    void rebuild_index() const;
    void index_entry(uint64_t seq, const Http2HeaderField& field) const;
    void upsert_pair_bucket(uint64_t seq, const Http2HeaderField& field, uint64_t pair_hash) const;
    void upsert_name_bucket(uint64_t seq, const Http2HeaderField& field, uint64_t name_hash) const;

    std::vector<Http2HeaderField> m_ring;  // 2 的幂容量环形缓冲区，按 seq & (cap - 1) 寻址
    uint64_t m_tail_seq = 0;               // 最旧存活条目的单调序号
    uint64_t m_next_seq = 0;               // 下一个待插入条目的单调序号
    size_t m_count = 0;                    // 当前条目数
    size_t m_max_size;
    size_t m_current_size = 0;
    mutable std::vector<IndexBucket> m_pair_buckets;
    mutable std::vector<IndexBucket> m_name_buckets;
    mutable size_t m_pair_occupied = 0;
    mutable size_t m_name_occupied = 0;
    mutable bool m_index_ready = false;
};

/**
 * @brief HPACK 编码器
 */
class HpackEncoder
{
public:
    HpackEncoder(size_t max_table_size = kDefaultHeaderTableSize);
    HpackEncoder(HpackEncoder&&) noexcept = default;
    HpackEncoder& operator=(HpackEncoder&&) noexcept = default;

    // 编码头部列表
    std::string encode(const std::vector<Http2HeaderField>& headers);
    std::string encode_stateless(const std::vector<Http2HeaderField>& headers);

    // 编码单个头部字段
    void encode_field(const Http2HeaderField& field, std::string& output);

    // 设置动态表最大大小
    void set_max_table_size(size_t size);
    bool has_pending_table_size_update() const noexcept { return m_table_size_update_pending; }
    std::string take_pending_table_size_update();

    // 控制字面字符串是否启用长度守卫的 Huffman 编码（默认启用）
    void set_use_huffman(bool enable) noexcept { m_use_huffman = enable; }
    bool use_huffman() const noexcept { return m_use_huffman; }

    // 获取动态表
    HpackDynamicTable& dynamic_table() { return m_dynamic_table; }

    /**
     * @brief 显式深拷贝 HPACK 编码器动态状态。
     * @return 独立持有相同动态表、表大小更新状态和编码策略的新对象。
     */
    HpackEncoder clone() const {
        HpackEncoder copy;
        copy.m_dynamic_table = m_dynamic_table.clone();
        copy.m_pending_table_size = m_pending_table_size;
        copy.m_min_pending_table_size = m_min_pending_table_size;
        copy.m_use_huffman = m_use_huffman;
        copy.m_table_size_update_pending = m_table_size_update_pending;
        return copy;
    }

private:
    HpackEncoder(const HpackEncoder&) = delete;
    HpackEncoder& operator=(const HpackEncoder&) = delete;

    // 编码整数
    static void encode_integer(uint32_t value, uint8_t prefix_bits, uint8_t prefix, std::string& output);

    // 编码字符串（可选 Huffman 编码）
    void encode_string(const std::string& str, bool use_huffman, std::string& output);

    // 编码索引头部字段
    void encode_indexed(size_t index, std::string& output);

    // 编码字面头部字段
    void encode_literal(size_t name_index,
                        const std::string& name,
                        const std::string& value,
                        uint8_t prefix_bits,
                        uint8_t prefix,
                        std::string& output);
    void encode_field_stateless(const Http2HeaderField& field, std::string& output);

    HpackDynamicTable m_dynamic_table;
    size_t m_pending_table_size = 0;
    size_t m_min_pending_table_size = SIZE_MAX;
    bool m_use_huffman = true;  // 是否对缩短字节数的字面字符串启用 Huffman 编码
    bool m_table_size_update_pending = false;
};

/**
 * @brief HPACK 解码器
 */
class HpackDecoder
{
public:
    struct RequestTarget {
        std::string method;
        std::string path;
        std::string if_none_match;
        std::string range;
        std::string if_range;
    };

    struct RequestTargetView {
        std::string_view method;
        std::string_view path;
        std::string_view if_none_match;
        std::string_view range;
        std::string_view if_range;
    };

    HpackDecoder(size_t max_table_size = kDefaultHeaderTableSize);
    HpackDecoder(HpackDecoder&&) noexcept = default;
    HpackDecoder& operator=(HpackDecoder&&) noexcept = default;

    // 解码头部块
    std::expected<std::vector<Http2HeaderField>, Http2ErrorCode> decode(const uint8_t* data, size_t length);
    std::expected<std::vector<Http2HeaderField>, Http2ErrorCode> decode(const std::string& data) {
        return decode(reinterpret_cast<const uint8_t*>(data.data()), data.size());
    }
    std::expected<RequestTarget, Http2ErrorCode> decode_request_target(const uint8_t* data, size_t length);
    std::expected<RequestTarget, Http2ErrorCode> decode_request_target(const std::string& data) {
        return decode_request_target(reinterpret_cast<const uint8_t*>(data.data()), data.size());
    }
    std::expected<bool, Http2ErrorCode> try_decode_indexed_request_target(
        const uint8_t* data,
        size_t length,
        RequestTargetView& out) const;

    // 设置动态表最大大小
    void set_max_table_size(size_t size);
    // 设置头部列表最大大小（RFC 7541 字段大小累计）
    void set_max_header_list_size(size_t size);
    size_t max_header_list_size() const { return m_max_header_list_size; }
    bool last_decode_exceeded_header_list_size() const noexcept {
        return m_last_header_list_size_exceeded;
    }

    // 获取动态表
    HpackDynamicTable& dynamic_table() { return m_dynamic_table; }

    /**
     * @brief 显式深拷贝 HPACK 解码器动态状态。
     * @return 独立持有相同动态表和限制参数的新对象。
     */
    HpackDecoder clone() const {
        HpackDecoder copy(m_max_table_size);
        copy.m_dynamic_table = m_dynamic_table.clone();
        copy.m_max_header_list_size = m_max_header_list_size;
        copy.m_last_header_list_size_exceeded = m_last_header_list_size_exceeded;
        return copy;
    }

private:
    HpackDecoder(const HpackDecoder&) = delete;
    HpackDecoder& operator=(const HpackDecoder&) = delete;

    // 解码整数
    static std::expected<uint32_t, Http2ErrorCode> decode_integer(const uint8_t*& data, const uint8_t* end, uint8_t prefix_bits);

    // 解码字符串
    std::expected<std::string, Http2ErrorCode> decode_string(const uint8_t*& data, const uint8_t* end);

    // 从索引获取头部字段
    const Http2HeaderField* get_field(size_t index) const;

    template <typename FieldConsumer>
    std::expected<void, Http2ErrorCode> decode_fields_impl(
        const uint8_t* data,
        size_t length,
        FieldConsumer&& on_field);

    HpackDynamicTable m_dynamic_table;
    size_t m_max_table_size;
    size_t m_max_header_list_size = static_cast<size_t>(-1);
    bool m_last_header_list_size_exceeded = false;
};

/**
 * @brief Huffman 编码/解码
 */
class HpackHuffman
{
public:
    // Huffman 编码
    static std::string encode(const std::string& input);
    static void encode_to(std::string_view input, std::string& output);

    // Huffman 解码
    static std::expected<std::string, Http2ErrorCode> decode(const uint8_t* data, size_t length);

    // 计算 Huffman 编码后的长度
    static size_t encoded_length(std::string_view input);
    static size_t encoded_length(const std::string& input) {
        return encoded_length(std::string_view(input));
    }
};

/**
 * @brief 校验 HTTP/2 头字段值是否符合 RFC 9113 §8.2.1（禁止 NUL/CR/LF 及首尾 SP/HTAB）。
 */
inline bool is_valid_http2_header_value(std::string_view value) noexcept
{
    if (!value.empty() &&
        (value.front() == ' ' || value.front() == '\t' ||
         value.back() == ' ' || value.back() == '\t')) {
        return false;
    }
    for (const char ch : value) {
        if (ch == '\0' || ch == '\r' || ch == '\n') {
            return false;
        }
    }
    return true;
}

/**
 * @brief 校验 HTTP/2 常规（非伪头部）请求头字段是否符合 RFC 9113 §8.2.1/§8.2.2。
 */
inline bool is_valid_http2_regular_request_header(std::string_view name,
                                                  std::string_view value) noexcept
{
    if (name.empty()) {
        return false;
    }
    for (const char ch : name) {
        const auto uch = static_cast<unsigned char>(ch);
        if ((ch >= 'A' && ch <= 'Z') || uch <= 0x20 || ch == ':' || uch >= 0x7f) {
            return false;
        }
    }
    if (!is_valid_http2_header_value(value)) {
        return false;
    }
    if (name == "connection" || name == "keep-alive" ||
        name == "proxy-connection" || name == "transfer-encoding" ||
        name == "upgrade") {
        return false;
    }
    if (name == "te" && value != "trailers") {
        return false;
    }
    return true;
}

} // namespace galay::http2

#endif // GALAY_HTTP2_HPACK_H
