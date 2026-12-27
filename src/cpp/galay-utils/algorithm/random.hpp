/**
 * @file random.hpp
 * @brief 随机数生成器
 * @author galay-utils
 * @version 1.0.0
 *
 * @details 提供本地无锁随机数生成器和线程安全单例随机数生成器，支持整数、
 *          浮点数、布尔值、字符串、十六进制、字节和 UUID 生成。
 */

#ifndef GALAY_UTILS_RANDOM_HPP
#define GALAY_UTILS_RANDOM_HPP

#include "../common/defn.hpp"
#include "../common/string.hpp"
#include <atomic>
#include <random>
#include <string>
#include <string_view>

namespace galay::utils {

namespace detail {

inline std::mt19937_64& thread_local_rng() {
    thread_local std::mt19937_64 rng([] {
        std::random_device rd;
        std::seed_seq seq{rd(), rd(), rd(), rd()};
        return std::mt19937_64(seq);
    }());
    return rng;
}

} // namespace detail

/**
 * @brief 本地随机数生成器
 * @details 使用 Mersenne Twister 19937_64 引擎。不包含互斥锁，非线程安全；
 *          多线程或多个协程并发共享同一个实例时必须由调用方外部同步。
 *          推荐在协程热路径或单线程上下文中使用独立实例，避免共享单例锁竞争。
 */
class RandomGenerator {
public:
    /**
     * @brief 使用随机设备构造生成器
     */
    RandomGenerator() {
        reseed();
    }

    /**
     * @brief 使用固定种子构造生成器
     * @param seedValue 种子值；相同种子会生成相同序列
     */
    explicit RandomGenerator(uint64_t seedValue)
        : m_engine(seedValue) {}

    /**
     * @brief 生成随机整数
     * @param min 最小值（含）
     * @param max 最大值（含）
     * @return min < max 时返回闭区间随机数；否则返回 min
     */
    int random_int(int min, int max) {
        if (min >= max) return min;
        std::uniform_int_distribution<int> dist(min, max);
        return dist(m_engine);
    }

    /**
     * @brief 生成随机 32 位无符号整数
     * @param min 最小值（含）
     * @param max 最大值（含）
     * @return min < max 时返回闭区间随机数；否则返回 min
     */
    uint32_t random_uint32(uint32_t min, uint32_t max) {
        if (min >= max) return min;
        std::uniform_int_distribution<uint32_t> dist(min, max);
        return dist(m_engine);
    }

    /**
     * @brief 生成随机 64 位无符号整数
     * @param min 最小值（含）
     * @param max 最大值（含）
     * @return min < max 时返回闭区间随机数；否则返回 min
     */
    uint64_t random_uint64(uint64_t min, uint64_t max) {
        if (min >= max) return min;
        std::uniform_int_distribution<uint64_t> dist(min, max);
        return dist(m_engine);
    }

    /**
     * @brief 生成随机双精度浮点数
     * @param min 最小值（含）
     * @param max 最大值（不含）
     * @return min < max 时返回半开区间随机数；否则返回 min
     */
    double random_double(double min, double max) {
        if (min >= max) return min;
        std::uniform_real_distribution<double> dist(min, max);
        return dist(m_engine);
    }

    /**
     * @brief 生成随机单精度浮点数
     * @param min 最小值（含）
     * @param max 最大值（不含）
     * @return min < max 时返回半开区间随机数；否则返回 min
     */
    float random_float(float min, float max) {
        if (min >= max) return min;
        std::uniform_real_distribution<float> dist(min, max);
        return dist(m_engine);
    }

    /**
     * @brief 生成随机布尔值
     * @param probability 为 true 的概率；小于等于 0 返回 false，大于等于 1 返回 true
     * @return 随机布尔值
     */
    bool random_bool(double probability = 0.5) {
        if (probability <= 0.0) return false;
        if (probability >= 1.0) return true;
        std::bernoulli_distribution dist(probability);
        return dist(m_engine);
    }

    /**
     * @brief 生成随机字符串
     * @param length 字符串长度
     * @param charset 字符集（默认为字母数字）；为空时返回空字符串
     * @return 随机字符串；length 为 0 或 charset 为空时返回空字符串
     */
    std::string random_string(size_t length,
                             std::string_view charset = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") {
        if (charset.empty() || length == 0) return "";

        std::string result;
        result.resize(length); // 预分配内存

        std::uniform_int_distribution<size_t> dist(0, charset.length() - 1);

        for (size_t i = 0; i < length; ++i) {
            result[i] = charset[dist(m_engine)]; // 直接赋值，避免+=操作
        }

        return result;
    }

    /**
     * @brief 生成随机十六进制字符串
     * @param length 字符串长度
     * @param uppercase 是否使用大写字母
     * @return 随机十六进制字符串；length 为 0 时返回空字符串
     */
    std::string random_hex(size_t length, bool uppercase = false) {
        if (length == 0) return "";

        const char* hexChars = uppercase ? detail::kHexDigitsUpper : detail::kHexDigitsLower;

        std::string result;
        result.resize(length);

        size_t i = 0;
        while (i + 16 <= length) {
            uint64_t word = m_engine();
            for (size_t j = 0; j < 16; ++j) {
                result[i + j] = hexChars[word & 0x0Fu];
                word >>= 4;
            }
            i += 16;
        }
        if (i < length) {
            uint64_t word = m_engine();
            for (; i < length; ++i) {
                result[i] = hexChars[word & 0x0Fu];
                word >>= 4;
            }
        }

        return result;
    }

    /**
     * @brief 生成随机字节序列
     * @param buffer 输出缓冲区；为空时直接返回
     * @param length 字节数量
     * @return 无返回值
     */
    void random_bytes(uint8_t* buffer, size_t length) {
        if (buffer == nullptr || length == 0) return;

        size_t i = 0;
        while (i + 8 <= length) {
            uint64_t word = m_engine();
            for (size_t j = 0; j < 8; ++j) {
                buffer[i + j] = static_cast<uint8_t>(word & 0xFFu);
                word >>= 8;
            }
            i += 8;
        }
        if (i < length) {
            uint64_t word = m_engine();
            for (; i < length; ++i) {
                buffer[i] = static_cast<uint8_t>(word & 0xFFu);
                word >>= 8;
            }
        }
    }

    /**
     * @brief 生成 UUID（版本 4）
     * @return 36 字符的 UUID 字符串
     */
    std::string uuid() {
        uint64_t hi = m_engine();
        uint64_t lo = m_engine();
        // RFC 4122 version 4 & variant 10xx
        hi = (hi & 0xFFFFFFFFFFFF0FFFULL) | 0x0000000000004000ULL;
        lo = (lo & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;

        std::string out(36, '-');
        static constexpr int kHiPositions[16] = {0, 1, 2, 3, 4, 5, 6, 7, 9, 10, 11, 12, 14, 15, 16, 17};
        static constexpr int kLoPositions[16] = {19, 20, 21, 22, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35};
        for (int i = 0; i < 16; ++i) {
            out[kHiPositions[i]] = detail::kHexDigitsLower[(hi >> ((15 - i) * 4)) & 0x0Fu];
            out[kLoPositions[i]] = detail::kHexDigitsLower[(lo >> ((15 - i) * 4)) & 0x0Fu];
        }
        return out;
    }

    /**
     * @brief 使用固定种子重置生成器状态
     * @param seed 种子值；相同种子会生成相同序列
     * @return 无返回值
     */
    void seed(uint64_t seed) {
        m_engine.seed(seed);
    }

    /**
     * @brief 使用随机设备重新播种
     * @return 无返回值
     */
    void reseed() {
        std::random_device rd;
        m_engine.seed(rd());
    }

private:
    std::mt19937_64 m_engine;
};

/**
 * @brief 线程安全随机数生成器单例
 * @details 单例模式，内部持有 RandomGenerator 并使用互斥锁保护共享状态。
 *          所有需要推进随机引擎状态的方法都会短暂加锁，因此可安全跨线程共享，
 *          但不适合协程调度线程或高频热路径；这些场景应优先使用调用方自持有、
 *          自同步的 RandomGenerator。
 */
class Randomizer {
public:
    /**
     * @brief 获取单例实例
     * @return 随机数生成器实例引用
     */
    static Randomizer& instance() {
        static Randomizer instance;
        return instance;
    }

    int random_int(int min, int max) {
        if (min >= max) return min;
        return tls_generator().random_int(min, max);
    }

    uint32_t random_uint32(uint32_t min, uint32_t max) {
        if (min >= max) return min;
        return tls_generator().random_uint32(min, max);
    }

    uint64_t random_uint64(uint64_t min, uint64_t max) {
        if (min >= max) return min;
        return tls_generator().random_uint64(min, max);
    }

    double random_double(double min, double max) {
        if (min >= max) return min;
        return tls_generator().random_double(min, max);
    }

    float random_float(float min, float max) {
        if (min >= max) return min;
        return tls_generator().random_float(min, max);
    }

    bool random_bool(double probability = 0.5) {
        if (probability <= 0.0) return false;
        if (probability >= 1.0) return true;
        return tls_generator().random_bool(probability);
    }

    std::string random_string(size_t length,
                             std::string_view charset = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") {
        if (charset.empty() || length == 0) return "";
        return tls_generator().random_string(length, charset);
    }

    std::string random_hex(size_t length, bool uppercase = false) {
        if (length == 0) return "";
        return tls_generator().random_hex(length, uppercase);
    }

    void random_bytes(uint8_t* buffer, size_t length) {
        if (buffer == nullptr || length == 0) return;
        tls_generator().random_bytes(buffer, length);
    }

    std::string uuid() {
        return tls_generator().uuid();
    }

    /**
     * @brief 使用固定种子重置生成器状态
     */
    void seed(uint64_t seed_value) {
        m_seed_value.store(seed_value, std::memory_order_relaxed);
        m_seed_thread_counter.store(0, std::memory_order_relaxed);
        m_has_explicit_seed.store(true, std::memory_order_relaxed);
        m_epoch.fetch_add(1, std::memory_order_acq_rel);
        sync_current_thread();
    }

    /**
     * @brief 使用随机设备重新播种
     */
    void reseed() {
        m_has_explicit_seed.store(false, std::memory_order_relaxed);
        m_epoch.fetch_add(1, std::memory_order_acq_rel);
        sync_current_thread();
    }

private:
    struct TlsState {
        RandomGenerator generator;
        uint64_t observed_epoch{0};
    };

    static TlsState& tls_state() {
        thread_local TlsState state{};
        return state;
    }

    void sync_tls_state(TlsState& state) {
        const uint64_t target_epoch = m_epoch.load(std::memory_order_acquire);
        if (state.observed_epoch != target_epoch) {
            state.observed_epoch = target_epoch;
            if (m_has_explicit_seed.load(std::memory_order_acquire)) {
                const uint64_t val = m_seed_value.load(std::memory_order_acquire);
                const uint64_t idx = m_seed_thread_counter.fetch_add(1, std::memory_order_relaxed);
                const uint64_t salted = (idx > 0) ? (val ^ (idx * 0x9e3779b97f4a7c15ULL)) : val;
                state.generator.seed(salted);
            } else {
                state.generator.reseed();
            }
        }
    }

    void sync_current_thread() {
        sync_tls_state(tls_state());
    }

    RandomGenerator& tls_generator() {
        TlsState& state = tls_state();
        sync_tls_state(state);
        return state.generator;
    }

    Randomizer() = default;
    ~Randomizer() = default;

    Randomizer(const Randomizer&) = delete;
    Randomizer& operator=(const Randomizer&) = delete;

    std::atomic<uint64_t> m_epoch{0};
    std::atomic<uint64_t> m_seed_value{0};
    std::atomic<uint64_t> m_seed_thread_counter{0};
    std::atomic<bool> m_has_explicit_seed{false};
};

} // namespace galay::utils

#endif // GALAY_UTILS_RANDOM_HPP
