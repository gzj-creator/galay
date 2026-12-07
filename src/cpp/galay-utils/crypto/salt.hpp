/**
 * @file salt.hpp
 * @brief 随机盐值生成器
 * @author galay-utils
 * @version 1.1.0
 */

#ifndef GALAY_UTILS_SALT_H
#define GALAY_UTILS_SALT_H

#include <array>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace galay::utils
{
    /**
     * @brief 随机盐值生成器
     */
    class SaltGenerator
    {
    public:
        static std::string generate_hex(size_t length = 32);
        static std::string generate_base64(size_t length = 32);
        static std::vector<uint8_t> generate_bytes(size_t length = 32);
        static std::string generate_custom(size_t length, const std::string& charset);
        static std::string generate_secure_hex(size_t length = 32);
        static std::string generate_secure_base64(size_t length = 32);
        static std::vector<uint8_t> generate_secure_bytes(size_t length = 32);
        static std::string generate_bcrypt_salt();
        static std::string generate_timestamped(size_t length = 32);
        static bool is_valid_hex(const std::string& salt);
        static bool is_valid_base64(const std::string& salt);

    private:
        static std::string to_base64(const uint8_t* data, size_t length);
        static std::string to_hex(const uint8_t* data, size_t length);
        static void get_secure_random_bytes(uint8_t* buffer, size_t length);
        static std::mt19937_64& thread_rng();

        static constexpr const char* BCRYPT_BASE64 =
            "./ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    };

    inline std::mt19937_64& SaltGenerator::thread_rng()
    {
        thread_local std::mt19937_64 gen([] {
            std::random_device rd;
            std::seed_seq seq{rd(), rd(), rd(), rd()};
            return std::mt19937_64(seq);
        }());
        return gen;
    }

    inline std::string SaltGenerator::to_hex(const uint8_t* data, size_t length)
    {
        if (data == nullptr || length == 0) {
            return {};
        }
        static const char hexChars[] = "0123456789abcdef";
        std::string result;
        result.reserve(length * 2);

        for (size_t i = 0; i < length; ++i)
        {
            result.push_back(hexChars[data[i] >> 4]);
            result.push_back(hexChars[data[i] & 0x0F]);
        }

        return result;
    }

    inline std::string SaltGenerator::to_base64(const uint8_t* data, size_t length)
    {
        if (data == nullptr || length == 0) {
            return {};
        }
        static const char base64Chars[] =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

        std::string result;
        result.reserve(((length + 2) / 3) * 4);

        for (size_t i = 0; i < length; i += 3)
        {
            uint32_t n = static_cast<uint32_t>(data[i]) << 16;
            if (i + 1 < length) n |= static_cast<uint32_t>(data[i + 1]) << 8;
            if (i + 2 < length) n |= static_cast<uint32_t>(data[i + 2]);

            result.push_back(base64Chars[(n >> 18) & 0x3F]);
            result.push_back(base64Chars[(n >> 12) & 0x3F]);
            result.push_back(i + 1 < length ? base64Chars[(n >> 6) & 0x3F] : '=');
            result.push_back(i + 2 < length ? base64Chars[n & 0x3F] : '=');
        }

        return result;
    }

    inline void SaltGenerator::get_secure_random_bytes(uint8_t* buffer, size_t length)
    {
        if (buffer == nullptr || length == 0) {
            return;
        }
        std::random_device rd;
        size_t i = 0;
        while (i + 4 <= length) {
            const uint32_t word = rd();
            buffer[i] = static_cast<uint8_t>(word & 0xFFU);
            buffer[i + 1] = static_cast<uint8_t>((word >> 8) & 0xFFU);
            buffer[i + 2] = static_cast<uint8_t>((word >> 16) & 0xFFU);
            buffer[i + 3] = static_cast<uint8_t>((word >> 24) & 0xFFU);
            i += 4;
        }
        if (i < length) {
            uint32_t word = rd();
            for (; i < length; ++i) {
                buffer[i] = static_cast<uint8_t>(word & 0xFFU);
                word >>= 8;
            }
        }
    }

    inline std::vector<uint8_t> SaltGenerator::generate_bytes(size_t length)
    {
        std::vector<uint8_t> salt(length);
        if (length == 0) {
            return salt;
        }
        auto& gen = thread_rng();
        std::uniform_int_distribution<int> dis(0, 255);

        for (size_t i = 0; i < length; ++i)
        {
            salt[i] = static_cast<uint8_t>(dis(gen));
        }

        return salt;
    }

    inline std::vector<uint8_t> SaltGenerator::generate_secure_bytes(size_t length)
    {
        std::vector<uint8_t> salt(length);
        get_secure_random_bytes(salt.data(), length);
        return salt;
    }

    inline std::string SaltGenerator::generate_hex(size_t length)
    {
        auto bytes = generate_bytes(length);
        return to_hex(bytes.data(), bytes.size());
    }

    inline std::string SaltGenerator::generate_secure_hex(size_t length)
    {
        auto bytes = generate_secure_bytes(length);
        return to_hex(bytes.data(), bytes.size());
    }

    inline std::string SaltGenerator::generate_base64(size_t length)
    {
        auto bytes = generate_bytes(length);
        return to_base64(bytes.data(), bytes.size());
    }

    inline std::string SaltGenerator::generate_secure_base64(size_t length)
    {
        auto bytes = generate_secure_bytes(length);
        return to_base64(bytes.data(), bytes.size());
    }

    inline std::string SaltGenerator::generate_custom(size_t length, const std::string& charset)
    {
        if (charset.empty() || length == 0)
            return "";

        std::string result;
        result.reserve(length);

        auto& gen = thread_rng();
        std::uniform_int_distribution<size_t> dis(0, charset.length() - 1);

        for (size_t i = 0; i < length; ++i)
        {
            result.push_back(charset[dis(gen)]);
        }

        return result;
    }

    inline std::string SaltGenerator::generate_bcrypt_salt()
    {
        std::vector<uint8_t> bytes = generate_secure_bytes(16);

        std::string result;
        result.reserve(22);

        for (size_t i = 0; i < 16; i += 3)
        {
            uint32_t n = static_cast<uint32_t>(bytes[i]) << 16;
            if (i + 1 < 16) n |= static_cast<uint32_t>(bytes[i + 1]) << 8;
            if (i + 2 < 16) n |= static_cast<uint32_t>(bytes[i + 2]);

            result.push_back(BCRYPT_BASE64[(n >> 18) & 0x3F]);
            result.push_back(BCRYPT_BASE64[(n >> 12) & 0x3F]);
            if (i + 1 < 16) result.push_back(BCRYPT_BASE64[(n >> 6) & 0x3F]);
            if (i + 2 < 16) result.push_back(BCRYPT_BASE64[n & 0x3F]);
        }

        if (result.length() > 22)
            result.resize(22);

        return result;
    }

    inline std::string SaltGenerator::generate_timestamped(size_t length)
    {
        if (length == 0) {
            return {};
        }

        const auto now = std::chrono::system_clock::now();
        const auto timestamp = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                now.time_since_epoch()).count());

        std::stringstream ss;
        ss << std::hex << std::setfill('0') << std::setw(16) << timestamp;
        std::string timestamp_hex = ss.str();

        if (length <= timestamp_hex.size()) {
            return timestamp_hex.substr(timestamp_hex.size() - length);
        }

        const size_t rem_chars = length - timestamp_hex.size();
        const size_t random_bytes = (rem_chars + 1) / 2;
        std::string random_part = generate_secure_hex(random_bytes);
        random_part.resize(rem_chars);
        return timestamp_hex + random_part;
    }

    inline bool SaltGenerator::is_valid_hex(const std::string& salt)
    {
        if (salt.empty())
            return false;

        for (char c : salt)
        {
            if (!((c >= '0' && c <= '9') ||
                  (c >= 'a' && c <= 'f') ||
                  (c >= 'A' && c <= 'F')))
            {
                return false;
            }
        }

        return true;
    }

    inline bool SaltGenerator::is_valid_base64(const std::string& salt)
    {
        if (salt.empty())
            return false;

        for (char c : salt)
        {
            if (!((c >= 'A' && c <= 'Z') ||
                  (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') ||
                  c == '+' || c == '/' || c == '='))
            {
                return false;
            }
        }

        return true;
    }

} // namespace galay::utils

#endif /* GALAY_UTILS_SALT_H */
