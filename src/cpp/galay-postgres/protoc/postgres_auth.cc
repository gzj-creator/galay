#include "postgres_auth.h"

#include "../../galay-utils/crypto/hmac.hpp"
#include "../../galay-utils/crypto/md5.hpp"
#include "../../galay-utils/crypto/pbkdf2.hpp"
#include <chrono>
#include "../../galay-utils/crypto/salt.hpp"
#include "../../galay-utils/encoding/base64.hpp"

#include <algorithm>
#include <charconv>
#include <limits>

namespace galay::postgres::protocol
{

namespace
{

bool is_valid_nonce(std::string_view nonce)
{
    if (nonce.empty()) {
        return false;
    }
    for (unsigned char value : nonce) {
        if (value < 0x21 || value > 0x7e || value == ',') {
            return false;
        }
    }
    return true;
}

std::expected<std::string, std::string> escape_username(std::string_view username)
{
    std::string escaped;
    escaped.reserve(username.size());
    for (unsigned char value : username) {
        if (value < 0x20 || value == 0x7f) {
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

std::string base64_encode(std::span<const uint8_t> bytes)
{
    return galay::utils::Base64Util::base64_encode(bytes.data(), bytes.size());
}

std::expected<std::vector<uint8_t>, std::string>
strict_base64_decode(std::string_view encoded)
{
    if (encoded.empty() || encoded.size() % 4 != 0) {
        return std::unexpected("invalid Base64 length");
    }

    size_t padding = 0;
    if (encoded.ends_with("==")) {
        padding = 2;
    } else if (encoded.ends_with('=')) {
        padding = 1;
    }
    for (size_t index = 0; index < encoded.size(); ++index) {
        const unsigned char value = static_cast<unsigned char>(encoded[index]);
        const bool is_alpha_numeric =
            (value >= 'A' && value <= 'Z') ||
            (value >= 'a' && value <= 'z') ||
            (value >= '0' && value <= '9');
        const bool is_data = is_alpha_numeric || value == '+' || value == '/';
        const bool is_padding = value == '=' && index >= encoded.size() - padding;
        if (!is_data && !is_padding) {
            return std::unexpected("invalid Base64 character or padding");
        }
    }

    auto decoded_exp = galay::utils::Base64Util::base64_decode_expected(encoded);
    if (!decoded_exp) {
        return std::unexpected("invalid Base64 input");
    }
    const std::string& decoded = *decoded_exp;
    if (decoded.empty()) {
        return std::unexpected("empty Base64 value");
    }
    const auto* bytes = reinterpret_cast<const uint8_t*>(decoded.data());
    if (base64_encode(std::span<const uint8_t>(bytes, decoded.size())) != encoded) {
        return std::unexpected("non-canonical Base64 input");
    }
    return std::vector<uint8_t>(bytes, bytes + decoded.size());
}

constexpr size_t kMaxScramSaltBytes = 128;
constexpr uint32_t kMaxScramIterations = 1'000'000U;

struct ScramDerivedKeys
{
    std::array<uint8_t, 32> client_key{};
    std::array<uint8_t, 32> stored_key{};
    std::array<uint8_t, 32> server_key{};
};

struct ScramKeyCacheEntry
{
    std::array<uint8_t, 32> digest{};
    uint32_t iterations = 0;
    ScramDerivedKeys keys{};
    bool valid = false;
};

void write_u64_le(uint8_t* dst, uint64_t val) noexcept
{
    for (size_t i = 0; i < 8; ++i) {
        dst[i] = static_cast<uint8_t>((val >> (i * 8)) & 0xFFU);
    }
}

void write_u32_le(uint8_t* dst, uint32_t val) noexcept
{
    for (size_t i = 0; i < 4; ++i) {
        dst[i] = static_cast<uint8_t>((val >> (i * 8)) & 0xFFU);
    }
}

struct ScramKeyCache
{
    static constexpr size_t kCapacity = 64;
    std::array<uint8_t, 32> secret{};
    std::array<ScramKeyCacheEntry, kCapacity> entries{};
    size_t cursor = 0;

    ScramKeyCache()
    {
        const std::vector<uint8_t> rand_bytes = galay::utils::SaltGenerator::generate_secure_bytes(32);
        if (rand_bytes.size() == secret.size()) {
            std::copy(rand_bytes.begin(), rand_bytes.end(), secret.begin());
        } else {
            const auto now_ns = static_cast<uint64_t>(
                std::chrono::steady_clock::now().time_since_epoch().count());
            uint8_t seed[16]{};
            write_u64_le(seed, now_ns);
            write_u64_le(seed + 8, reinterpret_cast< uintptr_t >(this));
            secret = galay::utils::SHA256::hash(seed, sizeof(seed));
        }
    }

    ~ScramKeyCache() noexcept
    {
        std::fill(secret.begin(), secret.end(), uint8_t{0});
        for (auto& entry : entries) {
            std::fill(entry.digest.begin(), entry.digest.end(), uint8_t{0});
            std::fill(entry.keys.client_key.begin(), entry.keys.client_key.end(), uint8_t{0});
            std::fill(entry.keys.stored_key.begin(), entry.keys.stored_key.end(), uint8_t{0});
            std::fill(entry.keys.server_key.begin(), entry.keys.server_key.end(), uint8_t{0});
        }
    }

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
        write_u64_le(buf + offset, static_cast<uint64_t>(password.size()));
        offset += 8;
        if (!password.empty()) {
            std::copy_n(reinterpret_cast<const uint8_t*>(password.data()), password.size(), buf + offset);
            offset += password.size();
        }
        write_u64_le(buf + offset, static_cast<uint64_t>(salt.size()));
        offset += 8;
        if (!salt.empty()) {
            std::copy_n(salt.data(), salt.size(), buf + offset);
            offset += salt.size();
        }
        write_u32_le(buf + offset, iterations);
        offset += 4;

        const auto digest = galay::utils::HMAC::hmac_sha256(
            secret.data(), secret.size(), buf, offset);
        std::fill_n(buf, offset, uint8_t{0});
        return digest;
    }

    std::optional<ScramDerivedKeys> lookup(const std::array<uint8_t, 32>& digest,
                                           uint32_t iterations) const noexcept
    {
        for (const auto& entry : entries) {
            if (entry.valid &&
                entry.iterations == iterations &&
                entry.digest == digest) {
                return entry.keys;
            }
        }
        return std::nullopt;
    }

    void insert(const std::array<uint8_t, 32>& digest,
                uint32_t iterations,
                const ScramDerivedKeys& keys) noexcept
    {
        auto& slot = entries[cursor];
        cursor = (cursor + 1) % kCapacity;
        slot.digest = digest;
        slot.iterations = iterations;
        slot.keys = keys;
        slot.valid = true;
    }
};

std::expected<ScramDerivedKeys, std::string>
derive_or_lookup_scram_keys(std::string_view password,
                            std::span<const uint8_t> salt,
                            uint32_t iterations)
{
    thread_local ScramKeyCache t_cache;
    const auto digest = t_cache.compute_digest(password, salt, iterations);
    if (auto cached = t_cache.lookup(digest, iterations); cached.has_value()) {
        return *cached;
    }

    const auto* password_bytes = reinterpret_cast<const uint8_t*>(password.data());
    std::vector<uint8_t> salted_password = galay::utils::PBKDF2::hmac_sha256(
        password_bytes,
        password.size(),
        salt.data(),
        salt.size(),
        iterations,
        32);
    if (salted_password.size() != 32) {
        return std::unexpected("PBKDF2-HMAC-SHA256 failed");
    }

    static constexpr std::string_view kClientKeyLabel = "Client Key";
    static constexpr std::string_view kServerKeyLabel = "Server Key";
    ScramDerivedKeys keys{};
    keys.client_key = galay::utils::HMAC::hmac_sha256(
        salted_password.data(), salted_password.size(),
        reinterpret_cast<const uint8_t*>(kClientKeyLabel.data()), kClientKeyLabel.size());
    keys.stored_key = galay::utils::SHA256::hash(keys.client_key.data(), keys.client_key.size());
    keys.server_key = galay::utils::HMAC::hmac_sha256(
        salted_password.data(), salted_password.size(),
        reinterpret_cast<const uint8_t*>(kServerKeyLabel.data()), kServerKeyLabel.size());
    std::fill(salted_password.begin(), salted_password.end(), uint8_t{0});

    t_cache.insert(digest, iterations, keys);
    return keys;
}

} // namespace

std::expected<std::string, std::string> ScramSha256::generate_nonce()
{
    const std::vector<uint8_t> bytes = galay::utils::SaltGenerator::generate_secure_bytes(18);
    if (bytes.size() != 18) {
        return std::unexpected("failed to generate SCRAM nonce bytes");
    }
    std::string nonce = base64_encode(bytes);
    if (!is_valid_nonce(nonce)) {
        return std::unexpected("failed to encode a valid SCRAM nonce");
    }
    return nonce;
}

std::expected<std::string, std::string>
ScramSha256::client_first_message(std::string_view username, std::string_view nonce)
{
    if (m_phase != Phase::Initial) {
        return std::unexpected("SCRAM client-first-message is out of order");
    }
    if (!is_valid_nonce(nonce)) {
        return std::unexpected("invalid SCRAM client nonce");
    }
    auto escaped_username = escape_username(username);
    if (!escaped_username) {
        return std::unexpected(escaped_username.error());
    }

    m_client_nonce.assign(nonce);
    m_client_first_bare = "n=" + *escaped_username + ",r=" + m_client_nonce;
    m_phase = Phase::ClientFirstSent;
    return "n,," + m_client_first_bare;
}

std::expected<void, std::string>
ScramSha256::parse_server_first(std::string_view server_first)
{
    if (m_phase != Phase::ClientFirstSent) {
        return std::unexpected("SCRAM server-first-message is out of order");
    }
    if (server_first.starts_with("m=")) {
        return std::unexpected("unsupported mandatory SCRAM extension");
    }

    const size_t first_comma = server_first.find(',');
    const size_t second_comma = first_comma == std::string_view::npos
        ? std::string_view::npos
        : server_first.find(',', first_comma + 1);
    if (first_comma == std::string_view::npos || second_comma == std::string_view::npos ||
        server_first.find(',', second_comma + 1) != std::string_view::npos) {
        return std::unexpected("malformed SCRAM server-first-message");
    }

    const std::string_view nonce_attribute = server_first.substr(0, first_comma);
    const std::string_view salt_attribute =
        server_first.substr(first_comma + 1, second_comma - first_comma - 1);
    const std::string_view iteration_attribute = server_first.substr(second_comma + 1);
    if (!nonce_attribute.starts_with("r=") || !salt_attribute.starts_with("s=") ||
        !iteration_attribute.starts_with("i=")) {
        return std::unexpected("unexpected SCRAM server-first attribute order");
    }

    const std::string_view server_nonce = nonce_attribute.substr(2);
    if (!is_valid_nonce(server_nonce) || !server_nonce.starts_with(m_client_nonce) ||
        server_nonce.size() <= m_client_nonce.size()) {
        return std::unexpected("SCRAM server nonce does not extend the client nonce");
    }

    auto salt = strict_base64_decode(salt_attribute.substr(2));
    if (!salt) {
        return std::unexpected("invalid SCRAM salt: " + salt.error());
    }
    if (salt->size() > kMaxScramSaltBytes) {
        return std::unexpected("SCRAM salt exceeds maximum length");
    }

    const std::string_view iteration_text = iteration_attribute.substr(2);
    uint32_t iterations = 0;
    const auto parsed = std::from_chars(iteration_text.data(),
                                        iteration_text.data() + iteration_text.size(),
                                        iterations);
    if (iteration_text.empty() || parsed.ec != std::errc{} ||
        parsed.ptr != iteration_text.data() + iteration_text.size() || iterations == 0) {
        return std::unexpected("invalid SCRAM iteration count");
    }
    if (iterations > kMaxScramIterations) {
        return std::unexpected("SCRAM iteration count exceeds maximum allowed limit");
    }

    m_server_first.assign(server_first);
    m_server_nonce.assign(server_nonce);
    m_salt = std::move(*salt);
    m_iterations = iterations;
    m_phase = Phase::ServerFirstReceived;
    return {};
}

std::expected<std::string, std::string>
ScramSha256::client_final_message(std::string_view password)
{
    if (m_phase != Phase::ServerFirstReceived) {
        return std::unexpected("SCRAM client-final-message is out of order");
    }

    auto keys = derive_or_lookup_scram_keys(password, m_salt, m_iterations);
    if (!keys) {
        return std::unexpected(keys.error());
    }

    const std::string client_final_without_proof = "c=biws,r=" + m_server_nonce;
    const std::string auth_message = m_client_first_bare + "," + m_server_first + "," +
                                     client_final_without_proof;

    const auto client_signature = galay::utils::HMAC::hmac_sha256(
        keys->stored_key.data(), keys->stored_key.size(),
        reinterpret_cast<const uint8_t*>(auth_message.data()), auth_message.size());

    std::array<uint8_t, 32> client_proof{};
    for (size_t index = 0; index < client_proof.size(); ++index) {
        client_proof[index] = static_cast<uint8_t>(keys->client_key[index] ^ client_signature[index]);
    }

    m_expected_server_signature = galay::utils::HMAC::hmac_sha256(
        keys->server_key.data(), keys->server_key.size(),
        reinterpret_cast<const uint8_t*>(auth_message.data()), auth_message.size());

    m_phase = Phase::ClientFinalSent;
    return client_final_without_proof + ",p=" + base64_encode(client_proof);
}

std::expected<void, std::string>
ScramSha256::verify_server_final(std::string_view server_final)
{
    if (m_phase != Phase::ClientFinalSent) {
        return std::unexpected("SCRAM server-final-message is out of order");
    }
    if (server_final.empty() || server_final.find(',') != std::string_view::npos) {
        return std::unexpected("malformed SCRAM server-final-message");
    }
    if (server_final.starts_with("e=")) {
        const std::string_view server_error = server_final.substr(2);
        return std::unexpected(server_error.empty()
            ? std::string("empty SCRAM server error")
            : std::string("SCRAM server error: ") + std::string(server_error));
    }
    if (!server_final.starts_with("v=")) {
        return std::unexpected("SCRAM server-final-message is missing the verifier");
    }

    auto verifier = strict_base64_decode(server_final.substr(2));
    if (!verifier || verifier->size() != m_expected_server_signature.size()) {
        return std::unexpected("invalid SCRAM server signature");
    }

    uint8_t difference = 0;
    for (size_t index = 0; index < m_expected_server_signature.size(); ++index) {
        difference |= static_cast<uint8_t>((*verifier)[index] ^
                                           m_expected_server_signature[index]);
    }
    if (difference != 0) {
        return std::unexpected("SCRAM server signature mismatch");
    }
    m_phase = Phase::Verified;
    return {};
}

void ScramSha256::reset() noexcept
{
    std::fill(m_expected_server_signature.begin(), m_expected_server_signature.end(), uint8_t{0});
    std::fill(m_salt.begin(), m_salt.end(), uint8_t{0});
    m_client_nonce.clear();
    m_client_first_bare.clear();
    m_server_first.clear();
    m_server_nonce.clear();
    m_salt.clear();
    m_iterations = 0;
    m_phase = Phase::Initial;
}

std::string md5_password(std::string_view username,
                        std::string_view password,
                        std::span<const uint8_t, 4> salt)
{
    std::string first_input;
    first_input.reserve(password.size() + username.size());
    first_input.append(password);
    first_input.append(username);
    const std::string first_digest = galay::utils::MD5Util::md5_view(first_input);

    std::string second_input = first_digest;
    second_input.append(reinterpret_cast<const char*>(salt.data()), salt.size());
    return "md5" + galay::utils::MD5Util::md5_view(second_input);
}

} // namespace galay::postgres::protocol
