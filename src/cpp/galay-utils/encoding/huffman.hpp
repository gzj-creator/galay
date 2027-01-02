/**
 * @file huffman.hpp
 * @brief 哈夫曼编解码实现
 * @author galay-utils
 * @version 2.0.0
 *
 * @details 提供零异常的通用哈夫曼编码表、编码器、解码器和构建器，
 *          支持最高 64 位码长与精确有效位长度跟踪（消除尾部零填充伪符号）。
 */

#ifndef GALAY_UTILS_HUFFMAN_HPP
#define GALAY_UTILS_HUFFMAN_HPP

#include "../common/defn.hpp"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <queue>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace galay::utils {

/// 哈夫曼编解码错误码
enum class HuffmanError {
    kCodeTooLong,     ///< 编码位长不在 [1, 64] 范围内
    kInvalidCode,     ///< 编码值超出 length 位可表达范围或码字非法
    kSymbolNotFound,  ///< 编码表中不存在目标符号
    kCodeNotFound,    ///< 编码表中不存在目标编码
    kTruncatedInput,  ///< 待解码位流截断或有效位数越界
};

/**
 * @brief 获取 HuffmanError 的静态描述字符串
 */
[[nodiscard]] inline constexpr const char* huffman_error_string(HuffmanError error) noexcept {
    switch (error) {
    case HuffmanError::kCodeTooLong:
        return "huffman code length must be within [1, 64]";
    case HuffmanError::kInvalidCode:
        return "invalid huffman code";
    case HuffmanError::kSymbolNotFound:
        return "symbol not found in huffman table";
    case HuffmanError::kCodeNotFound:
        return "code not found in huffman table";
    case HuffmanError::kTruncatedInput:
        return "truncated huffman bitstream";
    }
    return "unknown huffman error";
}

/// 哈夫曼编码结构体（支持最高 64 位编码）
struct HuffmanCode {
    uint64_t code;  ///< 编码值
    uint8_t length; ///< 编码位长

    HuffmanCode() : code(0), length(0) {}
    HuffmanCode(uint64_t c, uint8_t len) : code(c), length(len) {}
};

/// 携带精确有效位长度的哈夫曼编码结果
struct HuffmanEncodedData {
    std::vector<uint8_t> bytes; ///< 编码字节流（末字节低位补零）
    size_t bit_count = 0;       ///< 真实有效总位数
};

/**
 * @brief 哈夫曼编码表
 * @details 维护符号到编码的正向和反向映射。
 * @tparam T 符号类型
 */
template<typename T>
class HuffmanTable {
public:
    static constexpr uint8_t kMaxCodeBits = 64;

    HuffmanTable() = default;
    HuffmanTable(HuffmanTable&& other) noexcept
        : m_encodeTable(std::move(other.m_encodeTable))
        , m_decodeTable(std::move(other.m_decodeTable))
        , m_fastDecodeTable(std::move(other.m_fastDecodeTable))
        , m_minCodeLen(std::exchange(other.m_minCodeLen, kMaxCodeBits))
        , m_maxCodeLen(std::exchange(other.m_maxCodeLen, 0)) {}

    HuffmanTable& operator=(HuffmanTable&& other) noexcept {
        if (this != &other) {
            m_encodeTable = std::move(other.m_encodeTable);
            m_decodeTable = std::move(other.m_decodeTable);
            m_fastDecodeTable = std::move(other.m_fastDecodeTable);
            m_minCodeLen = std::exchange(other.m_minCodeLen, kMaxCodeBits);
            m_maxCodeLen = std::exchange(other.m_maxCodeLen, 0);
        }
        return *this;
    }

    /**
     * @brief 显式深拷贝编码表
     */
    [[nodiscard]] HuffmanTable clone() const {
        return HuffmanTable(*this);
    }

    /**
     * @brief 添加符号编码映射
     * @param symbol 符号
     * @param code 编码值
     * @param length 编码位长（1..64）
     * @return 成功返回空 expected，失败返回 HuffmanError
     */
    [[nodiscard]] std::expected<void, HuffmanError>
    add_code(const T& symbol, uint64_t code, uint8_t length) {
        if (length == 0 || length > kMaxCodeBits) {
            return std::unexpected(HuffmanError::kCodeTooLong);
        }
        if (length < 64 && (code >> length) != 0) {
            return std::unexpected(HuffmanError::kInvalidCode);
        }

        if (auto existing = m_encodeTable.find(symbol); existing != m_encodeTable.end()) {
            const auto old_code = existing->second;
            m_decodeTable.erase({old_code.code, old_code.length});
            if (old_code.length <= 8 && m_fastDecodeTable) {
                const uint8_t old_shift = static_cast<uint8_t>(8 - old_code.length);
                const uint16_t old_start = static_cast<uint16_t>(old_code.code << old_shift);
                const uint16_t old_count = static_cast<uint16_t>(uint16_t{1} << old_shift);
                for (uint16_t i = 0; i < old_count; ++i) {
                    auto& entry = (*m_fastDecodeTable)[old_start + i];
                    if (entry.length == old_code.length && entry.symbol == symbol) {
                        entry.length = 0;
                    }
                }
            }
        }

        m_encodeTable[symbol] = HuffmanCode(code, length);
        m_decodeTable[{code, length}] = symbol;
        if (length < m_minCodeLen) {
            m_minCodeLen = length;
        }
        if (length > m_maxCodeLen) {
            m_maxCodeLen = length;
        }

        if (length <= 8) {
            if (!m_fastDecodeTable) {
                m_fastDecodeTable = std::make_unique<std::array<FastEntry, 256>>();
            }
            const uint8_t shift = static_cast<uint8_t>(8 - length);
            const uint16_t start = static_cast<uint16_t>(code << shift);
            const uint16_t count = static_cast<uint16_t>(uint16_t{1} << shift);
            for (uint16_t i = 0; i < count; ++i) {
                (*m_fastDecodeTable)[start + i] = FastEntry{symbol, length};
            }
        }
        return {};
    }

    /**
     * @brief 获取符号的哈夫曼编码
     */
    [[nodiscard]] std::expected<HuffmanCode, HuffmanError> get_code(const T& symbol) const {
        auto it = m_encodeTable.find(symbol);
        if (it == m_encodeTable.end()) {
            return std::unexpected(HuffmanError::kSymbolNotFound);
        }
        return it->second;
    }

    /**
     * @brief 检查符号是否存在
     */
    bool has_symbol(const T& symbol) const {
        return m_encodeTable.find(symbol) != m_encodeTable.end();
    }

    /**
     * @brief 根据编码获取符号
     */
    [[nodiscard]] std::expected<T, HuffmanError> get_symbol(uint64_t code, uint8_t length) const {
        auto it = m_decodeTable.find({code, length});
        if (it == m_decodeTable.end()) {
            return std::unexpected(HuffmanError::kCodeNotFound);
        }
        return it->second;
    }

    /**
     * @brief 尝试根据编码获取符号
     */
    bool try_get_symbol(uint64_t code, uint8_t length, T& symbol) const {
        auto it = m_decodeTable.find({code, length});
        if (it != m_decodeTable.end()) {
            symbol = it->second;
            return true;
        }
        return false;
    }

    /**
     * @brief 获取所有符号列表
     */
    std::vector<T> get_symbols() const {
        std::vector<T> result;
        result.reserve(m_encodeTable.size());
        for (const auto& entry : m_encodeTable) {
            result.push_back(entry.first);
        }
        return result;
    }

    size_t size() const noexcept { return m_encodeTable.size(); }
    uint8_t min_code_length() const noexcept { return m_encodeTable.empty() ? 1 : m_minCodeLen; }
    uint8_t max_code_length() const noexcept { return m_encodeTable.empty() ? 0 : m_maxCodeLen; }

    bool try_decode_fast_byte(uint8_t byte, T& symbol, uint8_t& consumed_bits) const {
        if (!m_fastDecodeTable) {
            return false;
        }
        const auto& entry = (*m_fastDecodeTable)[byte];
        if (entry.length == 0) {
            return false;
        }
        symbol = entry.symbol;
        consumed_bits = entry.length;
        return true;
    }

    /**
     * @brief 清空编码表
     */
    void clear() {
        m_encodeTable.clear();
        m_decodeTable.clear();
        m_fastDecodeTable.reset();
        m_minCodeLen = kMaxCodeBits;
        m_maxCodeLen = 0;
    }

private:
    HuffmanTable(const HuffmanTable& other)
        : m_encodeTable(other.m_encodeTable)
        , m_decodeTable(other.m_decodeTable)
        , m_minCodeLen(other.m_minCodeLen)
        , m_maxCodeLen(other.m_maxCodeLen) {
        if (other.m_fastDecodeTable) {
            m_fastDecodeTable = std::make_unique<std::array<FastEntry, 256>>(*other.m_fastDecodeTable);
        }
    }

    HuffmanTable& operator=(const HuffmanTable& other) {
        if (this != &other) {
            m_encodeTable = other.m_encodeTable;
            m_decodeTable = other.m_decodeTable;
            m_minCodeLen = other.m_minCodeLen;
            m_maxCodeLen = other.m_maxCodeLen;
            if (other.m_fastDecodeTable) {
                m_fastDecodeTable = std::make_unique<std::array<FastEntry, 256>>(*other.m_fastDecodeTable);
            } else {
                m_fastDecodeTable.reset();
            }
        }
        return *this;
    }

    struct FastEntry {
        T symbol{};
        uint8_t length{0};
    };

    struct CodeKey {
        uint64_t code;
        uint8_t length;

        bool operator==(const CodeKey& other) const noexcept {
            return code == other.code && length == other.length;
        }
    };

    struct CodeKeyHash {
        size_t operator()(const CodeKey& key) const noexcept {
            const uint64_t mixed = key.code ^ (static_cast<uint64_t>(key.length) * 0x9e3779b97f4a7c15ULL);
            return std::hash<uint64_t>{}(mixed);
        }
    };

    std::unordered_map<T, HuffmanCode> m_encodeTable;
    std::unordered_map<CodeKey, T, CodeKeyHash> m_decodeTable;
    std::unique_ptr<std::array<FastEntry, 256>> m_fastDecodeTable;
    uint8_t m_minCodeLen{kMaxCodeBits};
    uint8_t m_maxCodeLen{0};
};

/**
 * @brief 哈夫曼编码器
 * @tparam T 符号类型
 */
template<typename T>
class HuffmanEncoder {
public:
    explicit HuffmanEncoder(const HuffmanTable<T>& table)
        : m_table(table), m_buffer(0), m_bufferBits(0) {}

    /**
     * @brief 编码单个符号
     */
    [[nodiscard]] std::expected<void, HuffmanError> encode(const T& symbol) {
        auto code = m_table.get_code(symbol);
        if (!code) {
            return std::unexpected(code.error());
        }
        append_bits(code->code, code->length);
        return {};
    }

    /**
     * @brief 编码符号序列
     */
    [[nodiscard]] std::expected<void, HuffmanError> encode(const std::vector<T>& symbols) {
        for (const auto& sym : symbols) {
            auto status = encode(sym);
            if (!status) {
                return status;
            }
        }
        return {};
    }

    /**
     * @brief 完成编码并返回带有效位数的编码结果
     */
    [[nodiscard]] HuffmanEncodedData finish() {
        const size_t valid_bits = bit_count();
        if (m_bufferBits > 0) {
            m_output.push_back(static_cast<uint8_t>(m_buffer << (8 - m_bufferBits)));
        }
        HuffmanEncodedData result{std::move(m_output), valid_bits};
        reset();
        return result;
    }

    /**
     * @brief 获取当前编码位总数
     */
    size_t bit_count() const noexcept {
        return m_output.size() * 8 + m_bufferBits;
    }

    /**
     * @brief 重置编码器状态
     */
    void reset() {
        m_output.clear();
        m_buffer = 0;
        m_bufferBits = 0;
    }

private:
    void append_bits(uint64_t bits, uint8_t count) {
        while (count > 0) {
            const uint8_t available = static_cast<uint8_t>(8 - m_bufferBits);
            const uint8_t to_write = std::min(available, count);

            const uint8_t shift = static_cast<uint8_t>(count - to_write);
            const uint64_t mask = (uint64_t{1} << to_write) - 1ULL;
            const uint8_t extracted = static_cast<uint8_t>((bits >> shift) & mask);

            m_buffer = static_cast<uint8_t>((m_buffer << to_write) | extracted);
            m_bufferBits = static_cast<uint8_t>(m_bufferBits + to_write);
            count = static_cast<uint8_t>(count - to_write);

            if (m_bufferBits == 8) {
                m_output.push_back(m_buffer);
                m_buffer = 0;
                m_bufferBits = 0;
            }
        }
    }

    const HuffmanTable<T>& m_table;
    std::vector<uint8_t> m_output;
    uint8_t m_buffer;
    uint8_t m_bufferBits;
};

/**
 * @brief 哈夫曼解码器
 * @tparam T 符号类型
 */
template<typename T>
class HuffmanDecoder {
public:
    HuffmanDecoder(const HuffmanTable<T>& table,
                   uint8_t minCodeLen = 1,
                   uint8_t maxCodeLen = HuffmanTable<T>::kMaxCodeBits)
        : m_table(table)
        , m_minCodeLen(std::max<uint8_t>(1, minCodeLen))
        , m_maxCodeLen(std::min<uint8_t>(HuffmanTable<T>::kMaxCodeBits, maxCodeLen)) {}

    /**
     * @brief 解码带精确有效位数的编码结果（不将末字节补零误解析为符号）
     */
    [[nodiscard]] std::expected<std::vector<T>, HuffmanError>
    decode(const HuffmanEncodedData& encoded, size_t max_symbols = 0) const {
        return decode_bits(encoded.bytes, encoded.bit_count, max_symbols);
    }

    /**
     * @brief 按指定有效位数解码原始字节流
     */
    [[nodiscard]] std::expected<std::vector<T>, HuffmanError>
    decode_bits(std::span<const uint8_t> data, size_t valid_bits, size_t max_symbols = 0) const {
        const size_t full_bytes = valid_bits / 8;
        if (full_bytes > data.size() || (full_bytes == data.size() && (valid_bits & 7U) != 0)) {
            return std::unexpected(HuffmanError::kTruncatedInput);
        }

        std::vector<T> result;
        if (valid_bits == 0) {
            return result;
        }
        if (m_table.size() == 0 || m_maxCodeLen < m_minCodeLen) {
            return std::unexpected(HuffmanError::kInvalidCode);
        }
        const size_t min_code_bits = std::max<size_t>(1, m_minCodeLen);
        const size_t max_possible_symbols = valid_bits / min_code_bits;
        if (max_symbols > 0) {
            result.reserve(std::min(max_symbols, max_possible_symbols));
        }

        const uint8_t effective_max_len =
            m_table.max_code_length() > 0 ? std::min(m_maxCodeLen, m_table.max_code_length()) : m_maxCodeLen;

        uint64_t code = 0;
        uint8_t code_len = 0;
        size_t bit_index = 0;

        while (bit_index < valid_bits) {
            if (code_len == 0 && bit_index + 8 <= valid_bits) {
                const size_t byte_index = bit_index >> 3;
                const size_t bit_in_byte = bit_index & 7;
                const uint8_t peek_byte = (bit_in_byte == 0)
                    ? data[byte_index]
                    : static_cast<uint8_t>((data[byte_index] << bit_in_byte) |
                                           (data[byte_index + 1] >> (8 - bit_in_byte)));
                T fast_sym;
                uint8_t consumed = 0;
                if (m_table.try_decode_fast_byte(peek_byte, fast_sym, consumed) &&
                    consumed >= m_minCodeLen && consumed <= effective_max_len) {
                    result.push_back(std::move(fast_sym));
                    bit_index += consumed;
                    if (max_symbols > 0 && result.size() >= max_symbols) {
                        return result;
                    }
                    continue;
                }
            }

            const size_t byte_index = bit_index >> 3;
            const size_t bit_offset = 7 - (bit_index & 7);
            const uint8_t bit = static_cast<uint8_t>((data[byte_index] >> bit_offset) & 1U);

            if (code_len >= effective_max_len) {
                return std::unexpected(HuffmanError::kInvalidCode);
            }

            code = (code << 1) | bit;
            ++code_len;
            ++bit_index;

            if (code_len >= m_minCodeLen) {
                T symbol;
                if (m_table.try_get_symbol(code, code_len, symbol)) {
                    result.push_back(std::move(symbol));
                    code = 0;
                    code_len = 0;

                    if (max_symbols > 0 && result.size() >= max_symbols) {
                        return result;
                    }
                } else if (code_len == effective_max_len) {
                    return std::unexpected(HuffmanError::kInvalidCode);
                }
            }
        }

        if (code_len != 0) {
            return std::unexpected(HuffmanError::kTruncatedInput);
        }

        return result;
    }

private:
    const HuffmanTable<T>& m_table;
    uint8_t m_minCodeLen;
    uint8_t m_maxCodeLen;
};

/**
 * @brief 哈夫曼树构建器
 * @tparam T 符号类型
 */
template<typename T>
class HuffmanBuilder {
public:
    /**
     * @brief 根据频率表构建哈夫曼编码表
     */
    [[nodiscard]] static std::expected<HuffmanTable<T>, HuffmanError>
    build(const std::unordered_map<T, size_t>& frequencies) {
        HuffmanTable<T> table;
        if (frequencies.empty()) {
            return table;
        }

        std::vector<ArenaNode> arena;
        arena.reserve(frequencies.size() * 2);

        auto cmp = [&arena](size_t lhs, size_t rhs) noexcept {
            if (arena[lhs].frequency != arena[rhs].frequency) {
                return arena[lhs].frequency > arena[rhs].frequency;
            }
            return lhs > rhs;
        };

        std::priority_queue<size_t, std::vector<size_t>, decltype(cmp)> pq(cmp);
        for (const auto& [symbol, freq] : frequencies) {
            const size_t idx = arena.size();
            arena.push_back(ArenaNode{symbol, freq, kNullIndex, kNullIndex});
            pq.push(idx);
        }

        while (pq.size() > 1) {
            const size_t left = pq.top();
            pq.pop();
            const size_t right = pq.top();
            pq.pop();

            const size_t combined_freq =
                arena[left].frequency > (~size_t{0} - arena[right].frequency)
                    ? ~size_t{0}
                    : (arena[left].frequency + arena[right].frequency);
            const size_t parent = arena.size();
            arena.push_back(ArenaNode{T{}, combined_freq, left, right});
            pq.push(parent);
        }

        const size_t root = pq.top();
        auto status = generate_codes(arena, root, 0, 0, table);
        if (!status) {
            return std::unexpected(status.error());
        }
        return table;
    }

    /**
     * @brief 根据原始数据构建哈夫曼编码表
     */
    [[nodiscard]] static std::expected<HuffmanTable<T>, HuffmanError>
    build_from_data(const std::vector<T>& data) {
        std::unordered_map<T, size_t> frequencies;
        for (const auto& item : data) {
            ++frequencies[item];
        }
        return build(frequencies);
    }

private:
    static constexpr size_t kNullIndex = ~size_t{0};

    struct ArenaNode {
        T symbol{};
        size_t frequency{0};
        size_t left{kNullIndex};
        size_t right{kNullIndex};

        bool is_leaf() const noexcept {
            return left == kNullIndex && right == kNullIndex;
        }
    };

    static std::expected<void, HuffmanError>
    generate_codes(const std::vector<ArenaNode>& arena,
                   size_t node_idx,
                   uint64_t code,
                   uint8_t length,
                   HuffmanTable<T>& table) {
        if (node_idx == kNullIndex) {
            return {};
        }

        const ArenaNode& node = arena[node_idx];
        if (node.is_leaf()) {
            if (length == 0) {
                return table.add_code(node.symbol, 0, 1);
            }
            return table.add_code(node.symbol, code, length);
        }

        if (length >= HuffmanTable<T>::kMaxCodeBits) {
            return std::unexpected(HuffmanError::kCodeTooLong);
        }

        auto left_res = generate_codes(arena, node.left, code << 1, static_cast<uint8_t>(length + 1), table);
        if (!left_res) {
            return left_res;
        }
        return generate_codes(arena, node.right, (code << 1) | 1ULL, static_cast<uint8_t>(length + 1), table);
    }
};

} // namespace galay::utils

#endif // GALAY_UTILS_HUFFMAN_HPP
