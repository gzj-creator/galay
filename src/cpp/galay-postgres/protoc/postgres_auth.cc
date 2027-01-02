#include "postgres_auth.h"

#include "../../galay-utils/crypto/md5.hpp"
#include "../../galay-utils/crypto/scram_sha256.hpp"
#include "../../galay-utils/encoding/base64.hpp"

#include <algorithm>
#include <limits>

namespace galay::postgres::protocol
{

namespace
{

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
constexpr uint32_t kMinScramIterations = 1U;
constexpr uint32_t kMaxScramIterations = 1'000'000U;

} // namespace

ScramSha256::ScramSha256(ScramSha256&& other) noexcept
    : m_client_nonce(std::move(other.m_client_nonce))
    , m_client_first_bare(std::move(other.m_client_first_bare))
    , m_server_first(std::move(other.m_server_first))
    , m_server_nonce(std::move(other.m_server_nonce))
    , m_salt(std::move(other.m_salt))
    , m_expected_server_signature(other.m_expected_server_signature)
    , m_iterations(other.m_iterations)
    , m_phase(other.m_phase)
{
    other.reset();
}

ScramSha256& ScramSha256::operator=(ScramSha256&& other) noexcept
{
    if (this != &other) {
        reset();
        m_client_nonce = std::move(other.m_client_nonce);
        m_client_first_bare = std::move(other.m_client_first_bare);
        m_server_first = std::move(other.m_server_first);
        m_server_nonce = std::move(other.m_server_nonce);
        m_salt = std::move(other.m_salt);
        m_expected_server_signature = other.m_expected_server_signature;
        m_iterations = other.m_iterations;
        m_phase = other.m_phase;
        other.reset();
    }
    return *this;
}

std::expected<std::string, std::string> ScramSha256::generate_nonce()
{
    try {
        return galay::utils::generate_scram_nonce(18);
    } catch (...) {
        return std::unexpected(std::string("SCRAM error"));
    }
}

std::expected<std::string, std::string>
ScramSha256::client_first_message(std::string_view username, std::string_view nonce)
{
    try {
        if (m_phase != Phase::Initial) {
            return std::unexpected("SCRAM client-first-message is out of order");
        }
        if (!galay::utils::is_valid_scram_nonce(nonce)) {
            return std::unexpected("invalid SCRAM client nonce");
        }
        auto escaped_username = galay::utils::escape_scram_username(username, true);
        if (!escaped_username) {
            return std::unexpected(escaped_username.error());
        }

        m_client_nonce.assign(nonce);
        m_client_first_bare = "n=" + *escaped_username + ",r=" + m_client_nonce;
        m_phase = Phase::ClientFirstSent;
        return "n,," + m_client_first_bare;
    } catch (...) {
        reset();
        return std::unexpected(std::string("SCRAM error"));
    }
}

std::expected<void, std::string>
ScramSha256::parse_server_first(std::string_view server_first)
{
    try {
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
        if (!galay::utils::is_valid_scram_nonce(server_nonce) ||
            !server_nonce.starts_with(m_client_nonce) ||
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

        auto iterations = galay::utils::parse_scram_iterations(
            iteration_attribute.substr(2), kMinScramIterations, kMaxScramIterations);
        if (!iterations) {
            return std::unexpected(iterations.error());
        }

        m_server_first.assign(server_first);
        m_server_nonce.assign(server_nonce);
        m_salt = std::move(*salt);
        m_iterations = *iterations;
        m_phase = Phase::ServerFirstReceived;
        return {};
    } catch (...) {
        reset();
        return std::unexpected(std::string("SCRAM error"));
    }
}

std::expected<std::string, std::string>
ScramSha256::client_final_message(std::string_view password)
{
    try {
        if (m_phase != Phase::ServerFirstReceived) {
            return std::unexpected("SCRAM client-final-message is out of order");
        }

        auto keys = galay::utils::derive_or_lookup_scram_sha256_keys(
            password, m_salt, m_iterations, kMinScramIterations, kMaxScramIterations);
        if (!keys) {
            return std::unexpected(keys.error());
        }

        struct ScramKeysWipeGuard
        {
            galay::utils::ScramDerivedKeys& ref;
            ~ScramKeysWipeGuard() noexcept { ref.wipe(); }
        } wipe_guard{*keys};

        auto bundle = galay::utils::compute_scram_proof_and_verifier(
            *keys, m_client_first_bare, m_server_first, m_server_nonce);
        m_expected_server_signature = bundle.expected_server_signature;
        m_phase = Phase::ClientFinalSent;
        return std::move(bundle.client_final_message);
    } catch (...) {
        reset();
        return std::unexpected(std::string("SCRAM error"));
    }
}

std::expected<void, std::string>
ScramSha256::verify_server_final(std::string_view server_final)
{
    try {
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

        if (!galay::utils::scram_constant_time_equals(*verifier, m_expected_server_signature)) {
            return std::unexpected("SCRAM server signature mismatch");
        }
        m_phase = Phase::Verified;
        return {};
    } catch (...) {
        return std::unexpected(std::string("SCRAM error"));
    }
}

void ScramSha256::reset() noexcept
{
    galay::utils::secure_zero_bytes(
        m_expected_server_signature.data(), m_expected_server_signature.size());
    galay::utils::secure_zero_bytes(m_salt.data(), m_salt.size());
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
