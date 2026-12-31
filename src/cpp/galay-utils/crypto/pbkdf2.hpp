/**
 * @file pbkdf2.hpp
 * @brief PBKDF2-HMAC-SHA256 helper.
 */

#ifndef GALAY_UTILS_PBKDF2_HPP
#define GALAY_UTILS_PBKDF2_HPP

#include "hmac.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace galay::utils {

class PBKDF2 {
public:
    static std::vector<uint8_t> hmac_sha256(const uint8_t* password,
                                            size_t password_len,
                                            const uint8_t* salt,
                                            size_t salt_len,
                                            uint32_t iterations,
                                            size_t output_len);

    static std::vector<uint8_t> hmac_sha256(const std::string& password,
                                            const std::vector<uint8_t>& salt,
                                            uint32_t iterations,
                                            size_t output_len);
};

inline std::vector<uint8_t> PBKDF2::hmac_sha256(const uint8_t* password,
                                                size_t password_len,
                                                const uint8_t* salt,
                                                size_t salt_len,
                                                uint32_t iterations,
                                                size_t output_len)
{
    constexpr size_t kDigestSize = 32;
    constexpr uint64_t kMaxBlocks = static_cast<uint64_t>(std::numeric_limits<uint32_t>::max());
    constexpr uint64_t kMaxOutputLen = kMaxBlocks * kDigestSize;

    if (iterations == 0 || output_len == 0 || static_cast<uint64_t>(output_len) > kMaxOutputLen) {
        return {};
    }
    if ((password == nullptr && password_len > 0) || (salt == nullptr && salt_len > 0)) {
        return {};
    }
    if (salt_len > std::numeric_limits<size_t>::max() - 4) {
        return {};
    }

    static const uint8_t kEmptyByte = 0;
    const uint8_t* safe_password = password != nullptr ? password : &kEmptyByte;

    const size_t block_count =
        (output_len - 1) / kDigestSize + 1; // Safe against overflow since output_len >= 1
    std::vector<uint8_t> output;
    output.reserve(output_len);

    std::vector<uint8_t> block_input(salt_len + 4);
    if (salt_len > 0) {
        std::memcpy(block_input.data(), salt, salt_len);
    }

    auto prepared_key = HMAC::prepare_key(safe_password, password_len);

    for (size_t block_idx = 1; block_idx <= block_count; ++block_idx) {
        const auto block_index = static_cast<uint32_t>(block_idx);
        block_input[salt_len] = static_cast<uint8_t>((block_index >> 24) & 0xff);
        block_input[salt_len + 1] = static_cast<uint8_t>((block_index >> 16) & 0xff);
        block_input[salt_len + 2] = static_cast<uint8_t>((block_index >> 8) & 0xff);
        block_input[salt_len + 3] = static_cast<uint8_t>(block_index & 0xff);

        auto u = HMAC::hmac_sha256(safe_password, password_len, block_input.data(), block_input.size());
        std::array<uint8_t, kDigestSize> t = u;

        for (uint32_t iteration = 1; iteration < iterations; ++iteration) {
            u = HMAC::hmac_sha256_32(prepared_key, u.data());
            for (size_t i = 0; i < kDigestSize; ++i) {
                t[i] ^= u[i];
            }
        }

        const size_t remaining = output_len - output.size();
        const size_t copy_len = std::min(kDigestSize, remaining);
        output.insert(output.end(), t.begin(), t.begin() + static_cast<std::ptrdiff_t>(copy_len));

        for (volatile uint8_t& b : u) {
            b = 0;
        }
        for (volatile uint8_t& b : t) {
            b = 0;
        }
    }

    return output;
}

inline std::vector<uint8_t> PBKDF2::hmac_sha256(const std::string& password,
                                                const std::vector<uint8_t>& salt,
                                                uint32_t iterations,
                                                size_t output_len)
{
    return hmac_sha256(reinterpret_cast<const uint8_t*>(password.data()),
                       password.size(),
                       salt.data(),
                       salt.size(),
                       iterations,
                       output_len);
}

} // namespace galay::utils

#endif // GALAY_UTILS_PBKDF2_HPP
