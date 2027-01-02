/**
 * @file bloom_filter.hpp
 * @brief Split-block Bloom Filter
 * @author galay-utils
 * @version 2.0.0
 *
 * @details 提供高吞吐、零异常、非线程安全的 Bloom Filter。实现采用 split-block
 *          布局：每个 block 为 256 bit，由 8 个 uint32_t word 组成；一次
 *          add/query 只访问一个 block，并在每个 word 中设置或检查 1 个 bit。
 */

#ifndef GALAY_UTILS_ALGORITHM_BLOOM_FILTER_HPP
#define GALAY_UTILS_ALGORITHM_BLOOM_FILTER_HPP

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <limits>
#include <type_traits>
#include <utility>
#include <vector>

namespace galay::utils {

/// BloomFilter 创建与容量计算错误码
enum class BloomFilterError {
    kZeroBitCount,             ///< bit_count 为 0
    kZeroExpectedItems,        ///< expected_items 为 0
    kInvalidFalsePositiveRate, ///< false_positive_rate 不在 (0, 1) 范围内
    kSizeTooLarge,             ///< 请求的位图规模超出寻址范围
};

/**
 * @brief 获取 BloomFilterError 的静态描述字符串
 */
[[nodiscard]] inline constexpr const char* bloom_filter_error_string(BloomFilterError error) noexcept {
    switch (error) {
    case BloomFilterError::kZeroBitCount:
        return "bloom filter bit count must be greater than 0";
    case BloomFilterError::kZeroExpectedItems:
        return "bloom filter expected items must be greater than 0";
    case BloomFilterError::kInvalidFalsePositiveRate:
        return "bloom filter false positive rate must be in (0, 1)";
    case BloomFilterError::kSizeTooLarge:
        return "bloom filter size exceeds addressable block limit";
    }
    return "unknown bloom filter error";
}

namespace detail {

struct BloomFilterBlock {
    std::array<uint32_t, 8> words{};
};

inline constexpr std::array<uint32_t, 8> kBloomFilterSalt{
    0x47b6137bU,
    0x44974d91U,
    0x8824ad5bU,
    0xa2b7289dU,
    0x705495c7U,
    0x2df1424bU,
    0x9efc4947U,
    0x5c6bfb31U
};

inline uint64_t mix_bloom_hash(uint64_t value) noexcept {
    value ^= value >> 30;
    value *= 0xbf58476d1ce4e5b9ULL;
    value ^= value >> 27;
    value *= 0x94d049bb133111ebULL;
    value ^= value >> 31;
    return value;
}

} // namespace detail

/**
 * @brief 高吞吐 split-block Bloom Filter
 * @tparam T 待判断的值类型
 * @tparam Hash 返回可转换为 uint64_t 的哈希函数；默认 std::hash<T>
 */
template<typename T, typename Hash = std::hash<T>>
class BloomFilter {
public:
    static constexpr size_t kBitsPerBlock = 256; ///< 每个 split block 的 bit 数
    static constexpr size_t kWordsPerBlock = 8;  ///< 每个 block 中的 32-bit word 数
    static constexpr size_t kHashCount = 8;      ///< 每次 add/query 设置或检查的 bit 数

    BloomFilter(BloomFilter&& other) noexcept
        : m_blocks(std::move(other.m_blocks))
        , m_hash(std::move(other.m_hash))
        , m_insertions(std::exchange(other.m_insertions, 0)) {}

    BloomFilter& operator=(BloomFilter&& other) noexcept {
        if (this != &other) {
            m_blocks = std::move(other.m_blocks);
            m_hash = std::move(other.m_hash);
            m_insertions = std::exchange(other.m_insertions, 0);
        }
        return *this;
    }

    /**
     * @brief 显式深拷贝 Bloom Filter 状态
     */
    [[nodiscard]] BloomFilter clone() const {
        return BloomFilter(*this);
    }

    /**
     * @brief 按期望 bit 数创建 Bloom Filter（向上按 256-bit block 对齐）
     */
    [[nodiscard]] static std::expected<BloomFilter, BloomFilterError>
    create(size_t bitCount, Hash hash = Hash{}) {
        if (bitCount == 0) {
            return std::unexpected(BloomFilterError::kZeroBitCount);
        }
        constexpr size_t max_blocks = std::min<size_t>(
            static_cast<size_t>(std::numeric_limits<uint32_t>::max()),
            std::numeric_limits<size_t>::max() / kBitsPerBlock);
        const size_t full_blocks = bitCount / kBitsPerBlock;
        const size_t extra_block = (bitCount % kBitsPerBlock) != 0 ? 1U : 0U;
        if (full_blocks > max_blocks || (full_blocks == max_blocks && extra_block != 0)) {
            return std::unexpected(BloomFilterError::kSizeTooLarge);
        }
        return BloomFilter(BlockCountTag{}, full_blocks + extra_block, std::move(hash));
    }

    /**
     * @brief 根据预计元素数和目标假阳性率构造 Bloom Filter
     */
    [[nodiscard]] static std::expected<BloomFilter, BloomFilterError>
    from_expected_items(size_t expectedItems,
                        double falsePositiveRate,
                        Hash hash = Hash{}) {
        auto bits = bit_count_for_expected_items(expectedItems, falsePositiveRate);
        if (!bits) {
            return std::unexpected(bits.error());
        }
        return create(*bits, std::move(hash));
    }

    /**
     * @brief 估算满足目标假阳性率所需的 bit 数（仅按 256-bit block 向上对齐，不做 2 的幂膨胀）
     */
    [[nodiscard]] static std::expected<size_t, BloomFilterError>
    bit_count_for_expected_items(size_t expectedItems, double falsePositiveRate) {
        if (expectedItems == 0) {
            return std::unexpected(BloomFilterError::kZeroExpectedItems);
        }
        if (!(falsePositiveRate > 0.0 && falsePositiveRate < 1.0)) {
            return std::unexpected(BloomFilterError::kInvalidFalsePositiveRate);
        }

        const double k = static_cast<double>(kHashCount);
        const double n = static_cast<double>(expectedItems);
        const double denominator = std::log(1.0 - std::pow(falsePositiveRate, 1.0 / k));
        if (!(denominator < 0.0) || !std::isfinite(denominator)) {
            return std::unexpected(BloomFilterError::kInvalidFalsePositiveRate);
        }

        const double rawBits = std::ceil((-k * n) / denominator);
        constexpr size_t max_blocks = std::min<size_t>(
            static_cast<size_t>(std::numeric_limits<uint32_t>::max()),
            std::numeric_limits<size_t>::max() / kBitsPerBlock);
        const double rawBlocks = std::ceil(rawBits / static_cast<double>(kBitsPerBlock));
        if (!std::isfinite(rawBits) || rawBits <= 0.0 ||
            !std::isfinite(rawBlocks) || rawBlocks <= 0.0 ||
            rawBlocks > static_cast<double>(max_blocks)) {
            return std::unexpected(BloomFilterError::kSizeTooLarge);
        }

        const size_t blockCount = std::max<size_t>(1, static_cast<size_t>(rawBlocks));
        return blockCount * kBitsPerBlock;
    }

    /**
     * @brief 加入一个值
     */
    void add(const T& value) {
        add_hash(hash_value(value));
    }

    /**
     * @brief 加入一个已计算好的 64-bit hash
     */
    void add_hash(uint64_t hash64) {
        if (m_blocks.empty()) {
            return;
        }
        auto& block = m_blocks[block_index(hash64)];
        const auto mask = make_mask(static_cast<uint32_t>(hash64));
        for (size_t i = 0; i < kWordsPerBlock; ++i) {
            block.words[i] |= mask[i];
        }
        ++m_insertions;
    }

    /**
     * @brief 判断一个值是否可能已加入
     */
    bool possibly_contains(const T& value) const {
        return possibly_contains_hash(hash_value(value));
    }

    /**
     * @brief 判断一个 64-bit hash 是否可能已加入
     */
    bool possibly_contains_hash(uint64_t hash64) const {
        if (m_blocks.empty()) {
            return false;
        }
        const auto& block = m_blocks[block_index(hash64)];
        const auto mask = make_mask(static_cast<uint32_t>(hash64));
        for (size_t i = 0; i < kWordsPerBlock; ++i) {
            if ((block.words[i] & mask[i]) == 0) {
                return false;
            }
        }
        return true;
    }

    /**
     * @brief 清空过滤器
     */
    void clear() {
        for (auto& block : m_blocks) {
            block.words.fill(0);
        }
        m_insertions = 0;
    }

    size_t bit_count() const noexcept {
        return m_blocks.size() * kBitsPerBlock;
    }

    size_t block_count() const noexcept {
        return m_blocks.size();
    }

    static constexpr size_t hash_count() noexcept {
        return kHashCount;
    }

    bool empty() const noexcept {
        return m_insertions == 0;
    }

    size_t insertion_count() const noexcept {
        return m_insertions;
    }

private:
    struct BlockCountTag {};

    BloomFilter(BlockCountTag, size_t block_count, Hash hash)
        : m_blocks(block_count)
        , m_hash(std::move(hash)) {}

    BloomFilter(const BloomFilter&) = default;
    BloomFilter& operator=(const BloomFilter&) = default;

    uint64_t hash_value(const T& value) const {
        using Result = std::invoke_result_t<Hash, const T&>;
        static_assert(std::is_convertible_v<Result, uint64_t>,
                      "BloomFilter Hash result must be convertible to uint64_t");
        return detail::mix_bloom_hash(static_cast<uint64_t>(m_hash(value)));
    }

    size_t block_index(uint64_t hash64) const noexcept {
        const uint64_t high = hash64 >> 32;
        const uint64_t blocks = static_cast<uint64_t>(m_blocks.size());
        return static_cast<size_t>((high * blocks) >> 32);
    }

    static std::array<uint32_t, kWordsPerBlock> make_mask(uint32_t hash32) noexcept {
        std::array<uint32_t, kWordsPerBlock> mask{};
        for (size_t i = 0; i < kWordsPerBlock; ++i) {
            const uint32_t bit =
                (hash32 * detail::kBloomFilterSalt[i]) >> 27;
            mask[i] = uint32_t{1} << bit;
        }
        return mask;
    }

    std::vector<detail::BloomFilterBlock> m_blocks;
    Hash m_hash;
    size_t m_insertions{0};
};

} // namespace galay::utils

#endif // GALAY_UTILS_ALGORITHM_BLOOM_FILTER_HPP
