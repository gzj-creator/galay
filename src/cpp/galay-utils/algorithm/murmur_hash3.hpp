/**
 * @file murmur_hash3.hpp
 * @brief MurmurHash3 哈希算法实现
 * @author galay-utils
 * @version 1.1.0
 *
 * @details 提供 MurmurHash3 的 32 位和 128 位哈希计算功能，
 *          使用 std::memcpy 读取未对齐块并使用 size_t 块索引支持 >= 8 GiB 输入。
 */

#ifndef GALAY_UTILS_MURMURHASH3_H
#define GALAY_UTILS_MURMURHASH3_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

#if __cplusplus >= 201703L
#include <string_view>
#endif

namespace galay::utils
{
    /**
     * @brief MurmurHash3 哈希工具类
     */
    class MurmurHash3Util
    {
    public:
        static uint32_t hash32(const void* key, size_t len, uint32_t seed = 0);
        static uint32_t hash32(const std::string& str, uint32_t seed = 0);
        static uint32_t hash32(const char* str, uint32_t seed = 0);

        static std::string hash128(const void* key, size_t len, uint32_t seed = 0);
        static std::string hash128(const std::string& str, uint32_t seed = 0);
        static std::string hash128(const char* str, uint32_t seed = 0);

        static std::array<uint64_t, 2> hash128_raw(const void* key, size_t len, uint32_t seed = 0);
        static std::array<uint64_t, 2> hash128_raw(const std::string& str, uint32_t seed = 0);
        static std::array<uint64_t, 2> hash128_raw(const char* str, uint32_t seed = 0);

#if __cplusplus >= 201703L
        static uint32_t hash32_view(std::string_view str, uint32_t seed = 0);
        static std::string hash128_view(std::string_view str, uint32_t seed = 0);
        static std::array<uint64_t, 2> hash128_raw_view(std::string_view str, uint32_t seed = 0);
#endif

    private:
        static inline uint32_t rotl32(uint32_t x, int8_t r) noexcept
        {
            return (x << r) | (x >> (32 - r));
        }

        static inline uint32_t fmix32(uint32_t h) noexcept
        {
            h ^= h >> 16;
            h *= 0x85ebca6b;
            h ^= h >> 13;
            h *= 0xc2b2ae35;
            h ^= h >> 16;
            return h;
        }

        static inline uint64_t rotl64(uint64_t x, int8_t r) noexcept
        {
            return (x << r) | (x >> (64 - r));
        }

        static inline uint64_t fmix64(uint64_t k) noexcept
        {
            k ^= k >> 33;
            k *= 0xff51afd7ed558ccdULL;
            k ^= k >> 33;
            k *= 0xc4ceb9fe1a85ec53ULL;
            k ^= k >> 33;
            return k;
        }

        static std::string to_hex_string(uint64_t high, uint64_t low);
    };

    inline uint32_t MurmurHash3Util::hash32(const void* key, size_t len, uint32_t seed)
    {
        uint32_t h1 = seed;
        if (key == nullptr || len == 0) {
            h1 ^= static_cast<uint32_t>(len);
            return fmix32(h1);
        }

        const auto* data = static_cast<const uint8_t*>(key);
        const size_t nblocks = len / 4;

        const uint32_t c1 = 0xcc9e2d51;
        const uint32_t c2 = 0x1b873593;

        for (size_t i = 0; i < nblocks; ++i)
        {
            uint32_t k1 = 0;
            std::memcpy(&k1, data + i * sizeof(k1), sizeof(k1));

            k1 *= c1;
            k1 = rotl32(k1, 15);
            k1 *= c2;

            h1 ^= k1;
            h1 = rotl32(h1, 13);
            h1 = h1 * 5 + 0xe6546b64;
        }

        const uint8_t* tail = data + nblocks * 4;
        uint32_t k1 = 0;

        switch (len & 3)
        {
        case 3: k1 ^= static_cast<uint32_t>(tail[2]) << 16; [[fallthrough]];
        case 2: k1 ^= static_cast<uint32_t>(tail[1]) << 8;  [[fallthrough]];
        case 1: k1 ^= static_cast<uint32_t>(tail[0]);
                k1 *= c1;
                k1 = rotl32(k1, 15);
                k1 *= c2;
                h1 ^= k1;
        }

        h1 ^= static_cast<uint32_t>(len);
        h1 = fmix32(h1);

        return h1;
    }

    inline uint32_t MurmurHash3Util::hash32(const std::string& str, uint32_t seed)
    {
        return hash32(str.data(), str.length(), seed);
    }

    inline uint32_t MurmurHash3Util::hash32(const char* str, uint32_t seed)
    {
        return str == nullptr ? hash32("", 0, seed) : hash32(str, std::strlen(str), seed);
    }

    inline std::array<uint64_t, 2> MurmurHash3Util::hash128_raw(const void* key, size_t len, uint32_t seed)
    {
        uint64_t h1 = seed;
        uint64_t h2 = seed;

        if (key != nullptr && len > 0) {
            const auto* data = static_cast<const uint8_t*>(key);
            const size_t nblocks = len / 16;

            const uint64_t c1 = 0x87c37b91114253d5ULL;
            const uint64_t c2 = 0x4cf5ad432745937fULL;

            for (size_t i = 0; i < nblocks; ++i)
            {
                uint64_t k1 = 0;
                uint64_t k2 = 0;
                std::memcpy(&k1, data + i * 16, sizeof(k1));
                std::memcpy(&k2, data + i * 16 + sizeof(k1), sizeof(k2));

                k1 *= c1;
                k1 = rotl64(k1, 31);
                k1 *= c2;
                h1 ^= k1;

                h1 = rotl64(h1, 27);
                h1 += h2;
                h1 = h1 * 5 + 0x52dce729;

                k2 *= c2;
                k2 = rotl64(k2, 33);
                k2 *= c1;
                h2 ^= k2;

                h2 = rotl64(h2, 31);
                h2 += h1;
                h2 = h2 * 5 + 0x38495ab5;
            }

            const uint8_t* tail = data + nblocks * 16;

            uint64_t k1 = 0;
            uint64_t k2 = 0;

            switch (len & 15)
            {
            case 15: k2 ^= static_cast<uint64_t>(tail[14]) << 48; [[fallthrough]];
            case 14: k2 ^= static_cast<uint64_t>(tail[13]) << 40; [[fallthrough]];
            case 13: k2 ^= static_cast<uint64_t>(tail[12]) << 32; [[fallthrough]];
            case 12: k2 ^= static_cast<uint64_t>(tail[11]) << 24; [[fallthrough]];
            case 11: k2 ^= static_cast<uint64_t>(tail[10]) << 16; [[fallthrough]];
            case 10: k2 ^= static_cast<uint64_t>(tail[9]) << 8;   [[fallthrough]];
            case 9:  k2 ^= static_cast<uint64_t>(tail[8]) << 0;
                     k2 *= c2;
                     k2 = rotl64(k2, 33);
                     k2 *= c1;
                     h2 ^= k2;
                     [[fallthrough]];

            case 8:  k1 ^= static_cast<uint64_t>(tail[7]) << 56; [[fallthrough]];
            case 7:  k1 ^= static_cast<uint64_t>(tail[6]) << 48; [[fallthrough]];
            case 6:  k1 ^= static_cast<uint64_t>(tail[5]) << 40; [[fallthrough]];
            case 5:  k1 ^= static_cast<uint64_t>(tail[4]) << 32; [[fallthrough]];
            case 4:  k1 ^= static_cast<uint64_t>(tail[3]) << 24; [[fallthrough]];
            case 3:  k1 ^= static_cast<uint64_t>(tail[2]) << 16; [[fallthrough]];
            case 2:  k1 ^= static_cast<uint64_t>(tail[1]) << 8;  [[fallthrough]];
            case 1:  k1 ^= static_cast<uint64_t>(tail[0]) << 0;
                     k1 *= c1;
                     k1 = rotl64(k1, 31);
                     k1 *= c2;
                     h1 ^= k1;
            }
        }

        h1 ^= static_cast<uint64_t>(len);
        h2 ^= static_cast<uint64_t>(len);

        h1 += h2;
        h2 += h1;

        h1 = fmix64(h1);
        h2 = fmix64(h2);

        h1 += h2;
        h2 += h1;

        return {h1, h2};
    }

    inline std::array<uint64_t, 2> MurmurHash3Util::hash128_raw(const std::string& str, uint32_t seed)
    {
        return hash128_raw(str.data(), str.length(), seed);
    }

    inline std::array<uint64_t, 2> MurmurHash3Util::hash128_raw(const char* str, uint32_t seed)
    {
        return str == nullptr ? hash128_raw("", 0, seed) : hash128_raw(str, std::strlen(str), seed);
    }

    inline std::string MurmurHash3Util::to_hex_string(uint64_t high, uint64_t low)
    {
        static const char hexChars[] = "0123456789abcdef";
        std::string result;
        result.reserve(32);

        for (int i = 60; i >= 0; i -= 4)
        {
            result.push_back(hexChars[(high >> i) & 0xF]);
        }

        for (int i = 60; i >= 0; i -= 4)
        {
            result.push_back(hexChars[(low >> i) & 0xF]);
        }

        return result;
    }

    inline std::string MurmurHash3Util::hash128(const void* key, size_t len, uint32_t seed)
    {
        auto result = hash128_raw(key, len, seed);
        return to_hex_string(result[0], result[1]);
    }

    inline std::string MurmurHash3Util::hash128(const std::string& str, uint32_t seed)
    {
        return hash128(str.data(), str.length(), seed);
    }

    inline std::string MurmurHash3Util::hash128(const char* str, uint32_t seed)
    {
        return str == nullptr ? hash128("", 0, seed) : hash128(str, std::strlen(str), seed);
    }

#if __cplusplus >= 201703L
    inline uint32_t MurmurHash3Util::hash32_view(std::string_view str, uint32_t seed)
    {
        return hash32(str.data(), str.length(), seed);
    }

    inline std::string MurmurHash3Util::hash128_view(std::string_view str, uint32_t seed)
    {
        return hash128(str.data(), str.length(), seed);
    }

    inline std::array<uint64_t, 2> MurmurHash3Util::hash128_raw_view(std::string_view str, uint32_t seed)
    {
        return hash128_raw(str.data(), str.length(), seed);
    }
#endif

} // namespace galay::utils

#endif /* GALAY_UTILS_MURMURHASH3_H */
