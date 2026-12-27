/**
 * @file scram_sha256.hpp
 * @brief RFC 5802 / RFC 7677 SCRAM-SHA-256 密钥派生、CSPRNG-HMAC 线程本地密钥缓存与证明辅助。
 */

#ifndef GALAY_UTILS_CRYPTO_SCRAM_SHA256_HPP
#define GALAY_UTILS_CRYPTO_SCRAM_SHA256_HPP

#include "../encoding/base64.hpp"
#include "hmac.hpp"
#include "pbkdf2.hpp"
#include "salt.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace galay::utils
{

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

[[nodiscard]] inline bool scram_constant_time_equals(std::span<const uint8_t> lhs,
                                                     std::span<const uint8_t> rhs) noexcept
{
    const size_t lhs_len = lhs.size();
    const size_t rhs_len = rhs.size();
    volatile uint8_t diff = static_cast<uint8_t>(lhs_len != rhs_len ? 1u : 0u);
    const size_t common = std::min(lhs_len, rhs_len);
    for (size_t i = 0; i < common; ++i) {
        diff = static_cast<uint8_t>(diff | (lhs[i] ^ rhs[i]));
    }
    return diff == 0u && lhs_len == rhs_len;
}

[[nodiscard]] inline bool scram_constant_time_equals(std::string_view lhs,
                                                     std::string_view rhs) noexcept
{
    return scram_constant_time_equals(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(lhs.data()), lhs.size()),
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(rhs.data()), rhs.size()));
}

[[nodiscard]] inline bool is_valid_scram_nonce(std::string_view nonce) noexcept
{
    if (nonce.empty()) {
        return false;
    }
    for (const unsigned char value : nonce) {
        if (value < 0x21 || value > 0x7e || value == ',') {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline std::expected<std::string, std::string>
escape_scram_username(std::string_view username, bool reject_control_chars = true)
{
    std::string escaped;
    escaped.reserve(username.size());
    for (const unsigned char value : username) {
        if (reject_control_chars && (value < 0x20 || value == 0x7f)) {
            return std::unexpected("SCRAM username contains a control character");
        }
        if (value == ',') {
            escaped.append("=2C");
        } else if (value == '=') {
            escaped.append("=3D");
        } else {
            escaped.push_back(static_cast<char>(value));
        }
    }
    return escaped;
}

[[nodiscard]] inline std::expected<std::string, std::string>
generate_scram_nonce(size_t random_byte_count = 18)
{
    const std::vector<uint8_t> bytes = SaltGenerator::generate_secure_bytes(random_byte_count);
    if (bytes.size() != random_byte_count) {
        return std::unexpected("failed to generate SCRAM nonce bytes");
    }
    std::string nonce = Base64Util::base64_encode(bytes.data(), bytes.size());
    if (!is_valid_scram_nonce(nonce)) {
        return std::unexpected("failed to encode a valid SCRAM nonce");
    }
    return nonce;
}

[[nodiscard]] inline std::expected<uint32_t, std::string>
parse_scram_iterations(std::string_view text,
                       uint32_t min_iterations,
                       uint32_t max_iterations)
{
    if (text.empty()) {
        return std::unexpected("Missing SCRAM iteration count");
    }
    uint64_t parsed_value = 0;
    const char* begin = text.data();
    const char* end = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(begin, end, parsed_value);
    if (ec != std::errc{} || ptr != end || parsed_value == 0) {
        return std::unexpected("Invalid SCRAM iteration count");
    }
    if (parsed_value < min_iterations || parsed_value > max_iterations) {
        return std::unexpected("SCRAM iteration count out of allowed bounds");
    }
    return static_cast<uint32_t>(parsed_value);
}

struct ScramDerivedKeys
{
    std::array<uint8_t, 32> client_key{};
    std::array<uint8_t, 32> stored_key{};
    std::array<uint8_t, 32> server_key{};

    void wipe() noexcept
    {
        secure_zero_bytes(client_key.data(), client_key.size());
        secure_zero_bytes(stored_key.data(), stored_key.size());
        secure_zero_bytes(server_key.data(), server_key.size());
    }
};

namespace detail
{

inline void scram_write_u64_le(uint8_t* dst, uint64_t val) noexcept
{
    for (size_t i = 0; i < 8; ++i) {
        dst[i] = static_cast<uint8_t>((val >> (i * 8)) & 0xFFU);
    }
}

inline void scram_write_u32_le(uint8_t* dst, uint32_t val) noexcept
{
    for (size_t i = 0; i < 4; ++i) {
        dst[i] = static_cast<uint8_t>((val >> (i * 8)) & 0xFFU);
    }
}

} // namespace detail

template <size_t Capacity = 64>
class ScramKeyCache
{
public:
    static constexpr size_t kCapacity = Capacity;

    struct Entry
    {
        std::array<uint8_t, 32> key_digest{};
        uint32_t iterations = 0;
        ScramDerivedKeys keys{};
        bool valid = false;
    };

    ScramKeyCache()
    {
        const std::vector<uint8_t> rand_bytes = SaltGenerator::generate_secure_bytes(32);
        if (rand_bytes.size() == m_secret.size()) {
            std::copy(rand_bytes.begin(), rand_bytes.end(), m_secret.begin());
        } else {
            const auto now_ns = static_cast<uint64_t>(
                std::chrono::steady_clock::now().time_since_epoch().count());
            uint8_t seed[16]{};
            detail::scram_write_u64_le(seed, now_ns);
            detail::scram_write_u64_le(seed + 8, reinterpret_cast<uintptr_t>(this));
            m_secret = SHA256::hash(seed, sizeof(seed));
            secure_zero_bytes(seed, sizeof(seed));
        }
    }

    ~ScramKeyCache() noexcept
    {
        secure_zero_bytes(m_secret.data(), m_secret.size());
        for (auto& entry : m_entries) {
            secure_zero_bytes(entry.key_digest.data(), entry.key_digest.size());
            entry.keys.wipe();
            entry.valid = false;
        }
    }

    ScramKeyCache(const ScramKeyCache&) = delete;
    ScramKeyCache& operator=(const ScramKeyCache&) = delete;

    [[nodiscard]] std::array<uint8_t, 32> compute_digest(std::string_view password,
                                                         std::span<const uint8_t> salt,
                                                         uint32_t iterations) const
    {
        const size_t total = 8 + password.size() + 8 + salt.size() + 4;
        std::array<uint8_t, 384> stack_buf{};
        std::vector<uint8_t> heap_buf;
        uint8_t* buf = nullptr;
        if (total <= stack_buf.size()) {
            buf = stack_buf.data();
        } else {
            heap_buf.resize(total);
            buf = heap_buf.data();
        }

        size_t offset = 0;
        detail::scram_write_u64_le(buf + offset, static_cast<uint64_t>(password.size()));
        offset += 8;
        if (!password.empty()) {
            std::copy_n(reinterpret_cast<const uint8_t*>(password.data()),
                        password.size(),
                        buf + offset);
            offset += password.size();
        }
        detail::scram_write_u64_le(buf + offset, static_cast<uint64_t>(salt.size()));
        offset += 8;
        if (!salt.empty()) {
            std::copy_n(salt.data(), salt.size(), buf + offset);
            offset += salt.size();
        }
        detail::scram_write_u32_le(buf + offset, iterations);
        offset += 4;

        const auto digest = HMAC::hmac_sha256(m_secret.data(), m_secret.size(), buf, offset);
        secure_zero_bytes(buf, offset);
        return digest;
    }

    [[nodiscard]] std::optional<ScramDerivedKeys>
    lookup(const std::array<uint8_t, 32>& key_digest, uint32_t iterations) const noexcept
    {
        for (const auto& entry : m_entries) {
            if (!entry.valid || entry.iterations != iterations) {
                continue;
            }
            if (scram_constant_time_equals(entry.key_digest, key_digest)) {
                return entry.keys;
            }
        }
        return std::nullopt;
    }

    void insert(const std::array<uint8_t, 32>& key_digest,
                uint32_t iterations,
                const ScramDerivedKeys& keys) noexcept
    {
        auto& slot = m_entries[m_cursor];
        m_cursor = (m_cursor + 1) % kCapacity;
        slot.keys.wipe();
        slot.key_digest = key_digest;
        slot.iterations = iterations;
        slot.keys = keys;
        slot.valid = true;
    }

    [[nodiscard]] const std::array<Entry, kCapacity>& entries() const noexcept
    {
        return m_entries;
    }

private:
    std::array<uint8_t, 32> m_secret{};
    std::array<Entry, kCapacity> m_entries{};
    size_t m_cursor = 0;
};

[[nodiscard]] inline ScramKeyCache<64>& thread_local_scram_key_cache()
{
    thread_local ScramKeyCache<64> cache;
    return cache;
}

[[nodiscard]] inline std::expected<ScramDerivedKeys, std::string>
derive_scram_sha256_keys_uncached(std::string_view password,
                                  std::span<const uint8_t> salt,
                                  uint32_t iterations,
                                  uint32_t min_iterations = 1,
                                  uint32_t max_iterations = 1'000'000U)
{
    if (iterations < min_iterations || iterations > max_iterations) {
        return std::unexpected("SCRAM iteration count out of allowed bounds");
    }

    const auto* password_bytes = reinterpret_cast<const uint8_t*>(password.data());
    std::vector<uint8_t> salted_password = PBKDF2::hmac_sha256(
        password_bytes,
        password.size(),
        salt.data(),
        salt.size(),
        iterations,
        32);
    if (salted_password.size() != 32) {
        return std::unexpected("PBKDF2-HMAC-SHA256 derivation failed");
    }

    static constexpr std::string_view kClientKeyLabel = "Client Key";
    static constexpr std::string_view kServerKeyLabel = "Server Key";
    ScramDerivedKeys keys{};
    keys.client_key = HMAC::hmac_sha256(
        salted_password.data(),
        salted_password.size(),
        reinterpret_cast<const uint8_t*>(kClientKeyLabel.data()),
        kClientKeyLabel.size());
    keys.stored_key = SHA256::hash(keys.client_key.data(), keys.client_key.size());
    keys.server_key = HMAC::hmac_sha256(
        salted_password.data(),
        salted_password.size(),
        reinterpret_cast<const uint8_t*>(kServerKeyLabel.data()),
        kServerKeyLabel.size());
    secure_zero_bytes(salted_password.data(), salted_password.size());
    return keys;
}

[[nodiscard]] inline std::expected<ScramDerivedKeys, std::string>
derive_or_lookup_scram_sha256_keys(std::string_view password,
                                   std::span<const uint8_t> salt,
                                   uint32_t iterations,
                                   uint32_t min_iterations = 1,
                                   uint32_t max_iterations = 1'000'000U)
{
    if (iterations < min_iterations || iterations > max_iterations) {
        return std::unexpected("SCRAM iteration count out of allowed bounds");
    }

    auto& cache = thread_local_scram_key_cache();
    const auto digest = cache.compute_digest(password, salt, iterations);
    if (auto cached = cache.lookup(digest, iterations); cached.has_value()) {
        return *cached;
    }

    auto derived = derive_scram_sha256_keys_uncached(
        password, salt, iterations, min_iterations, max_iterations);
    if (!derived) {
        return std::unexpected(derived.error());
    }
    cache.insert(digest, iterations, *derived);
    return *derived;
}

struct ScramProofBundle
{
    std::string client_final_message;
    std::array<uint8_t, 32> expected_server_signature{};
    std::string expected_server_signature_b64;
};

[[nodiscard]] inline ScramProofBundle
compute_scram_proof_and_verifier(const ScramDerivedKeys& keys,
                                 std::string_view client_first_bare,
                                 std::string_view server_first,
                                 std::string_view server_nonce)
{
    std::string client_final_without_proof;
    client_final_without_proof.reserve(9 + server_nonce.size());
    client_final_without_proof.append("c=biws,r=");
    client_final_without_proof.append(server_nonce);

    std::string auth_message;
    auth_message.reserve(client_first_bare.size() + 1 + server_first.size() + 1 +
                         client_final_without_proof.size());
    auth_message.append(client_first_bare);
    auth_message.push_back(',');
    auth_message.append(server_first);
    auth_message.push_back(',');
    auth_message.append(client_final_without_proof);

    const auto client_signature = HMAC::hmac_sha256(
        keys.stored_key.data(),
        keys.stored_key.size(),
        reinterpret_cast<const uint8_t*>(auth_message.data()),
        auth_message.size());

    std::array<uint8_t, 32> client_proof{};
    for (size_t index = 0; index < client_proof.size(); ++index) {
        client_proof[index] = static_cast<uint8_t>(keys.client_key[index] ^ client_signature[index]);
    }

    ScramProofBundle out{};
    out.expected_server_signature = HMAC::hmac_sha256(
        keys.server_key.data(),
        keys.server_key.size(),
        reinterpret_cast<const uint8_t*>(auth_message.data()),
        auth_message.size());
    out.expected_server_signature_b64 = Base64Util::base64_encode(
        out.expected_server_signature.data(), out.expected_server_signature.size());

    const std::string proof_b64 =
        Base64Util::base64_encode(client_proof.data(), client_proof.size());
    out.client_final_message.reserve(client_final_without_proof.size() + 3 + proof_b64.size());
    out.client_final_message.append(client_final_without_proof);
    out.client_final_message.append(",p=");
    out.client_final_message.append(proof_b64);
    return out;
}

} // namespace galay::utils

#endif // GALAY_UTILS_CRYPTO_SCRAM_SHA256_HPP
