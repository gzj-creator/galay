#ifndef GALAY_MONGO_PROTOCOL_SCRAM_SHA256_H
#define GALAY_MONGO_PROTOCOL_SCRAM_SHA256_H

#include "../base/mongo_error.h"
#include "../../galay-utils/crypto/hmac.hpp"
#include "../../galay-utils/crypto/pbkdf2.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace galay::mongo::detail
{

inline constexpr int32_t kScramMinIterations = 4096;
inline constexpr int32_t kScramMaxIterations = 100000;

inline void secure_zero_bytes(void* ptr, size_t len) noexcept
{
    if (ptr == nullptr || len == 0) {
        return;
    }
    volatile auto* p = static_cast<volatile uint8_t*>(ptr);
    for (size_t i = 0; i < len; ++i) {
        p[i] = 0;
    }
}

[[nodiscard]] inline bool constant_time_equals(std::string_view lhs,
                                               std::string_view rhs) noexcept
{
    const size_t lhs_len = lhs.size();
    const size_t rhs_len = rhs.size();
    volatile uint8_t diff = static_cast<uint8_t>(lhs_len != rhs_len ? 1u : 0u);
    const size_t common = std::min(lhs_len, rhs_len);
    for (size_t i = 0; i < common; ++i) {
        diff = static_cast<uint8_t>(
            diff | (static_cast<uint8_t>(lhs[i]) ^ static_cast<uint8_t>(rhs[i])));
    }
    return diff == 0u && lhs_len == rhs_len;
}

[[nodiscard]] inline std::expected<void, MongoError>
validate_scram_server_nonce(std::string_view client_nonce,
                            std::string_view server_nonce)
{
    if (client_nonce.empty() ||
        server_nonce.size() <= client_nonce.size() ||
        !server_nonce.starts_with(client_nonce)) {
        return std::unexpected(MongoError(
            MongoErrorType::kAuth,
            "SCRAM server nonce must start with client nonce and append server randomness"));
    }
    return {};
}

[[nodiscard]] inline std::expected<int32_t, MongoError>
parse_and_validate_scram_iterations(std::string_view text)
{
    if (text.empty()) {
        return std::unexpected(MongoError(MongoErrorType::kAuth,
                                          "Missing SCRAM iteration count"));
    }
    int64_t parsed = 0;
    const char* begin = text.data();
    const char* end = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(begin, end, parsed);
    if (ec != std::errc{} || ptr != end) {
        return std::unexpected(MongoError(MongoErrorType::kAuth,
                                          "Invalid SCRAM iteration count"));
    }
    if (parsed < kScramMinIterations || parsed > kScramMaxIterations) {
        return std::unexpected(MongoError(
            MongoErrorType::kAuth,
            "SCRAM iteration count out of allowed bounds [4096, 100000]"));
    }
    return static_cast<int32_t>(parsed);
}

struct MongoScramDerivedKeys
{
    std::vector<uint8_t> client_key;
    std::vector<uint8_t> stored_key;
    std::vector<uint8_t> server_key;

    void wipe() noexcept
    {
        if (!client_key.empty()) secure_zero_bytes(client_key.data(), client_key.size());
        if (!stored_key.empty()) secure_zero_bytes(stored_key.data(), stored_key.size());
        if (!server_key.empty()) secure_zero_bytes(server_key.data(), server_key.size());
    }
};

[[nodiscard]] inline std::array<uint8_t, 32>
compute_scram_cache_digest(std::string_view password,
                           const std::vector<uint8_t>& salt,
                           int32_t iterations)
{
    static constexpr uint8_t kDomainKey[] = "galay-mongo-scram-sha256-cache-v1";
    std::vector<uint8_t> material;
    material.reserve(8 + password.size() + 8 + salt.size() + 4);

    const auto append_u64_le = [&material](uint64_t v) {
        for (size_t i = 0; i < 8; ++i) {
            material.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFFu));
        }
    };
    append_u64_le(static_cast<uint64_t>(password.size()));
    material.insert(material.end(),
                    reinterpret_cast<const uint8_t*>(password.data()),
                    reinterpret_cast<const uint8_t*>(password.data()) + password.size());
    append_u64_le(static_cast<uint64_t>(salt.size()));
    material.insert(material.end(), salt.begin(), salt.end());
    const auto iter_u32 = static_cast<uint32_t>(iterations);
    for (size_t i = 0; i < 4; ++i) {
        material.push_back(static_cast<uint8_t>((iter_u32 >> (8 * i)) & 0xFFu));
    }

    const auto digest = galay::utils::HMAC::hmac_sha256(
        kDomainKey,
        sizeof(kDomainKey) - 1,
        material.data(),
        material.size());
    secure_zero_bytes(material.data(), material.size());
    return digest;
}

class MongoScramKeyCache
{
public:
    static constexpr size_t kCapacity = 16;

    struct Entry
    {
        std::array<uint8_t, 32> key_digest{};
        MongoScramDerivedKeys keys;
        bool valid = false;
    };

    ~MongoScramKeyCache() noexcept
    {
        for (auto& entry : m_entries) {
            secure_zero_bytes(entry.key_digest.data(), entry.key_digest.size());
            entry.keys.wipe();
            entry.valid = false;
        }
    }

    [[nodiscard]] std::optional<MongoScramDerivedKeys>
    lookup(const std::array<uint8_t, 32>& key_digest) const
    {
        const std::string_view needle(
            reinterpret_cast<const char*>(key_digest.data()), key_digest.size());
        for (const auto& entry : m_entries) {
            if (!entry.valid) {
                continue;
            }
            const std::string_view candidate(
                reinterpret_cast<const char*>(entry.key_digest.data()),
                entry.key_digest.size());
            if (constant_time_equals(needle, candidate)) {
                return entry.keys;
            }
        }
        return std::nullopt;
    }

    void insert(const std::array<uint8_t, 32>& key_digest,
                const MongoScramDerivedKeys& keys)
    {
        auto& slot = m_entries[m_cursor];
        m_cursor = (m_cursor + 1) % kCapacity;
        slot.keys.wipe();
        slot.key_digest = key_digest;
        slot.keys = keys;
        slot.valid = true;
    }

    [[nodiscard]] const std::array<Entry, kCapacity>& entries() const noexcept
    {
        return m_entries;
    }

private:
    std::array<Entry, kCapacity> m_entries{};
    size_t m_cursor = 0;
};

[[nodiscard]] inline MongoScramKeyCache& thread_local_scram_key_cache()
{
    thread_local MongoScramKeyCache cache;
    return cache;
}

[[nodiscard]] inline std::expected<MongoScramDerivedKeys, MongoError>
derive_mongo_scram_keys_uncached(const std::string& password,
                                 const std::vector<uint8_t>& salt,
                                 int32_t iterations)
{
    if (iterations < kScramMinIterations || iterations > kScramMaxIterations) {
        return std::unexpected(MongoError(
            MongoErrorType::kAuth,
            "SCRAM iteration count out of allowed bounds [4096, 100000]"));
    }

    auto salted_password = galay::utils::PBKDF2::hmac_sha256(
        password, salt, static_cast<uint32_t>(iterations), 32);
    if (salted_password.size() != 32) {
        return std::unexpected(MongoError(MongoErrorType::kAuth,
                                          "PBKDF2-HMAC-SHA256 derivation failed"));
    }

    static constexpr uint8_t kClientKeyLabel[] = "Client Key";
    static constexpr uint8_t kServerKeyLabel[] = "Server Key";
    const auto client_key_arr = galay::utils::HMAC::hmac_sha256(
        salted_password.data(), salted_password.size(),
        kClientKeyLabel, sizeof(kClientKeyLabel) - 1);
    const auto stored_key_arr = galay::utils::SHA256::hash(
        client_key_arr.data(), client_key_arr.size());
    const auto server_key_arr = galay::utils::HMAC::hmac_sha256(
        salted_password.data(), salted_password.size(),
        kServerKeyLabel, sizeof(kServerKeyLabel) - 1);

    secure_zero_bytes(salted_password.data(), salted_password.size());

    return MongoScramDerivedKeys{
        std::vector<uint8_t>(client_key_arr.begin(), client_key_arr.end()),
        std::vector<uint8_t>(stored_key_arr.begin(), stored_key_arr.end()),
        std::vector<uint8_t>(server_key_arr.begin(), server_key_arr.end()),
    };
}

[[nodiscard]] inline std::expected<MongoScramDerivedKeys, MongoError>
derive_or_lookup_mongo_scram_keys_sync(const std::string& password,
                                       const std::vector<uint8_t>& salt,
                                       int32_t iterations)
{
    if (iterations < kScramMinIterations || iterations > kScramMaxIterations) {
        return std::unexpected(MongoError(
            MongoErrorType::kAuth,
            "SCRAM iteration count out of allowed bounds [4096, 100000]"));
    }
    const auto digest = compute_scram_cache_digest(password, salt, iterations);
    auto& cache = thread_local_scram_key_cache();
    if (auto cached = cache.lookup(digest); cached.has_value()) {
        return *cached;
    }
    auto derived = derive_mongo_scram_keys_uncached(password, salt, iterations);
    if (!derived) {
        return std::unexpected(derived.error());
    }
    cache.insert(digest, *derived);
    return derived;
}

} // namespace galay::mongo::detail

#endif // GALAY_MONGO_PROTOCOL_SCRAM_SHA256_H
