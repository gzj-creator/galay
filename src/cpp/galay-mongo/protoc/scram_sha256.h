#ifndef GALAY_MONGO_PROTOCOL_SCRAM_SHA256_H
#define GALAY_MONGO_PROTOCOL_SCRAM_SHA256_H

#include "../base/mongo_error.h"
#include "../base/mongo_value.h"
#include "../../galay-utils/crypto/scram_sha256.hpp"
#include "../../galay-utils/encoding/base64.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace galay::mongo::detail
{

inline constexpr int32_t kScramMinIterations = 4096;
inline constexpr int32_t kScramMaxIterations = 100000;

[[nodiscard]] inline bool constant_time_equals(std::string_view lhs,
                                               std::string_view rhs) noexcept
{
    return galay::utils::scram_constant_time_equals(lhs, rhs);
}

[[nodiscard]] inline std::expected<void, MongoError>
validate_scram_server_nonce(std::string_view client_nonce,
                            std::string_view server_nonce)
{
    if (client_nonce.empty() ||
        server_nonce.size() <= client_nonce.size() ||
        !server_nonce.starts_with(client_nonce) ||
        !galay::utils::is_valid_scram_nonce(server_nonce)) {
        return std::unexpected(MongoError(
            MongoErrorType::kAuth,
            "SCRAM server nonce must start with client nonce and append server randomness"));
    }
    return {};
}

[[nodiscard]] inline std::expected<int32_t, MongoError>
parse_and_validate_scram_iterations(std::string_view text)
{
    auto parsed = galay::utils::parse_scram_iterations(
        text,
        static_cast<uint32_t>(kScramMinIterations),
        static_cast<uint32_t>(kScramMaxIterations));
    if (!parsed) {
        return std::unexpected(MongoError(MongoErrorType::kAuth, parsed.error()));
    }
    return static_cast<int32_t>(*parsed);
}

using MongoScramDerivedKeys = galay::utils::ScramDerivedKeys;
using MongoScramKeyCache = galay::utils::ScramKeyCache<64>;

[[nodiscard]] inline MongoScramKeyCache& thread_local_scram_key_cache()
{
    return galay::utils::thread_local_scram_key_cache();
}

[[nodiscard]] inline std::array<uint8_t, 32>
compute_scram_cache_digest(std::string_view password,
                           std::span<const uint8_t> salt,
                           int32_t iterations)
{
    return thread_local_scram_key_cache().compute_digest(
        password, salt, static_cast<uint32_t>(iterations));
}

[[nodiscard]] inline std::expected<MongoScramDerivedKeys, MongoError>
derive_mongo_scram_keys_uncached(std::string_view password,
                                 std::span<const uint8_t> salt,
                                 int32_t iterations)
{
    if (iterations < kScramMinIterations || iterations > kScramMaxIterations) {
        return std::unexpected(MongoError(
            MongoErrorType::kAuth,
            "SCRAM iteration count out of allowed bounds [4096, 100000]"));
    }
    auto derived = galay::utils::derive_scram_sha256_keys_uncached(
        password,
        salt,
        static_cast<uint32_t>(iterations),
        static_cast<uint32_t>(kScramMinIterations),
        static_cast<uint32_t>(kScramMaxIterations));
    if (!derived) {
        return std::unexpected(MongoError(MongoErrorType::kAuth, derived.error()));
    }
    return *derived;
}

[[nodiscard]] inline std::expected<MongoScramDerivedKeys, MongoError>
derive_or_lookup_mongo_scram_keys_sync(std::string_view password,
                                       std::span<const uint8_t> salt,
                                       int32_t iterations)
{
    if (iterations < kScramMinIterations || iterations > kScramMaxIterations) {
        return std::unexpected(MongoError(
            MongoErrorType::kAuth,
            "SCRAM iteration count out of allowed bounds [4096, 100000]"));
    }
    auto derived = galay::utils::derive_or_lookup_scram_sha256_keys(
        password,
        salt,
        static_cast<uint32_t>(iterations),
        static_cast<uint32_t>(kScramMinIterations),
        static_cast<uint32_t>(kScramMaxIterations));
    if (!derived) {
        return std::unexpected(MongoError(MongoErrorType::kAuth, derived.error()));
    }
    return *derived;
}

[[nodiscard]] inline MongoDocument build_mongo_client_metadata(const std::string& app_name)
{
    MongoDocument driver;
    driver.append("name", "galay-mongo");
    driver.append("version", "1.1.1");

    MongoDocument os;
#if defined(__APPLE__)
    os.append("type", "Darwin");
    os.append("name", "macOS");
#elif defined(__linux__)
    os.append("type", "Linux");
    os.append("name", "Linux");
#elif defined(_WIN32)
    os.append("type", "Windows");
    os.append("name", "Windows");
#else
    os.append("type", "Unknown");
    os.append("name", "Unknown");
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
    os.append("architecture", "arm64");
#elif defined(__x86_64__) || defined(_M_X64)
    os.append("architecture", "x86_64");
#elif defined(__i386__) || defined(_M_IX86)
    os.append("architecture", "x86");
#endif

    MongoDocument client;
    if (!app_name.empty()) {
        MongoDocument app;
        app.append("name", app_name);
        client.append("application", std::move(app));
    }
    client.append("driver", std::move(driver));
    client.append("os", std::move(os));
    return client;
}

[[nodiscard]] inline std::expected<std::unordered_map<std::string, std::string>, MongoError>
parse_scram_kv_payload(std::string_view payload)
{
    if (payload.empty()) {
        return std::unexpected(MongoError(MongoErrorType::kAuth,
                                          "Empty SCRAM attribute payload"));
    }

    std::unordered_map<std::string, std::string> kv;
    size_t start = 0;
    while (true) {
        const size_t comma = payload.find(',', start);
        const std::string_view item = comma == std::string_view::npos
            ? payload.substr(start)
            : payload.substr(start, comma - start);
        if (item.empty()) {
            return std::unexpected(MongoError(MongoErrorType::kAuth,
                                              "Empty attribute in SCRAM payload"));
        }
        const size_t eq = item.find('=');
        if (eq != 1) {
            return std::unexpected(MongoError(MongoErrorType::kAuth,
                                              "Invalid attribute syntax in SCRAM payload"));
        }
        const unsigned char key_ch = static_cast<unsigned char>(item[0]);
        const bool is_ascii_alpha =
            (key_ch >= 'a' && key_ch <= 'z') || (key_ch >= 'A' && key_ch <= 'Z');
        if (!is_ascii_alpha) {
            return std::unexpected(MongoError(MongoErrorType::kAuth,
                                              "Invalid SCRAM attribute name"));
        }
        const std::string_view value = item.substr(2);
        if (value.find('\0') != std::string_view::npos) {
            return std::unexpected(MongoError(MongoErrorType::kAuth,
                                              "SCRAM attribute value contains NUL byte"));
        }
        auto [_, inserted] = kv.emplace(std::string(1, static_cast<char>(key_ch)),
                                        std::string(value));
        if (!inserted) {
            return std::unexpected(MongoError(MongoErrorType::kAuth,
                                              "Duplicate attribute in SCRAM payload"));
        }
        if (comma == std::string_view::npos) {
            break;
        }
        start = comma + 1;
        if (start == payload.size()) {
            return std::unexpected(MongoError(MongoErrorType::kAuth,
                                              "Trailing comma in SCRAM payload"));
        }
    }
    return kv;
}

[[nodiscard]] inline std::expected<int32_t, MongoError>
read_scram_conversation_id(const MongoDocument& doc)
{
    const auto* field = doc.find("conversationId");
    if (field == nullptr) {
        return std::unexpected(MongoError(MongoErrorType::kAuth,
                                          "Missing conversationId in SCRAM response"));
    }
    if (field->is_int32()) {
        const int32_t value = field->to_int32();
        if (value <= 0) {
            return std::unexpected(MongoError(MongoErrorType::kAuth, "Invalid conversationId value"));
        }
        return value;
    }
    if (field->is_int64()) {
        const int64_t value = field->to_int64();
        if (value <= 0 || value > std::numeric_limits<int32_t>::max()) {
            return std::unexpected(MongoError(MongoErrorType::kAuth, "Invalid conversationId value"));
        }
        return static_cast<int32_t>(value);
    }
    if (field->is_double()) {
        const double d = field->to_double();
        if (!std::isfinite(d) ||
            d < 1.0 ||
            d > static_cast<double>(std::numeric_limits<int32_t>::max()) ||
            std::trunc(d) != d) {
            return std::unexpected(MongoError(MongoErrorType::kAuth, "Invalid conversationId value"));
        }
        return static_cast<int32_t>(d);
    }
    return std::unexpected(MongoError(MongoErrorType::kAuth,
                                      "Invalid conversationId type in SCRAM response"));
}

[[nodiscard]] inline std::expected<std::string, MongoError>
read_scram_binary_payload(const MongoDocument& doc)
{
    const auto* payload_field = doc.find("payload");
    if (payload_field == nullptr || !payload_field->is_binary()) {
        return std::unexpected(MongoError(MongoErrorType::kAuth,
                                          "Missing payload in SCRAM response"));
    }
    const auto& payload = payload_field->to_binary();
    return std::string(payload.begin(), payload.end());
}

struct MongoScramConversation
{
    struct ParsedServerFirst
    {
        std::string server_first_message;
        std::string server_nonce;
        std::vector<uint8_t> salt;
        int32_t iterations = 0;
    };

    std::string client_nonce;
    std::string client_first_bare;
    std::string expected_server_signature;
    int32_t conversation_id = 0;

    [[nodiscard]] std::expected<MongoDocument, MongoError>
    build_sasl_start(std::string_view username,
                     std::string_view auth_db,
                     bool include_db_field)
    {
        auto nonce = galay::utils::generate_scram_nonce(18);
        if (!nonce) {
            return std::unexpected(MongoError(MongoErrorType::kAuth, nonce.error()));
        }
        auto escaped_user = galay::utils::escape_scram_username(username, false);
        if (!escaped_user) {
            return std::unexpected(MongoError(MongoErrorType::kAuth, escaped_user.error()));
        }
        client_nonce = std::move(*nonce);
        client_first_bare = "n=" + *escaped_user + ",r=" + client_nonce;
        const std::string client_first_message = "n,," + client_first_bare;

        MongoValue::Binary payload(client_first_message.begin(), client_first_message.end());
        MongoDocument sasl_start;
        sasl_start.append("saslStart", int32_t(1));
        sasl_start.append("mechanism", "SCRAM-SHA-256");
        sasl_start.append("payload", std::move(payload));
        sasl_start.append("autoAuthorize", int32_t(1));
        if (include_db_field) {
            sasl_start.append("$db", std::string(auth_db));
        }
        return sasl_start;
    }

    [[nodiscard]] std::expected<ParsedServerFirst, MongoError>
    parse_server_first(const MongoDocument& doc)
    {
        auto conv_id = read_scram_conversation_id(doc);
        if (!conv_id) {
            return std::unexpected(conv_id.error());
        }
        conversation_id = *conv_id;

        auto server_first_or_err = read_scram_binary_payload(doc);
        if (!server_first_or_err) {
            return std::unexpected(server_first_or_err.error());
        }

        ParsedServerFirst out;
        out.server_first_message = std::move(*server_first_or_err);
        auto kv_or_err = parse_scram_kv_payload(out.server_first_message);
        if (!kv_or_err) {
            return std::unexpected(kv_or_err.error());
        }
        const auto& kv = *kv_or_err;
        if (kv.find("m") != kv.end()) {
            return std::unexpected(MongoError(MongoErrorType::kAuth,
                                              "Unsupported mandatory SCRAM extension"));
        }
        const auto nonce_it = kv.find("r");
        const auto salt_it = kv.find("s");
        const auto iter_it = kv.find("i");
        if (nonce_it == kv.end() || salt_it == kv.end() || iter_it == kv.end() ||
            salt_it->second.empty()) {
            return std::unexpected(MongoError(MongoErrorType::kAuth,
                                              "Invalid SCRAM server-first-message"));
        }

        if (auto nonce_ok = validate_scram_server_nonce(client_nonce, nonce_it->second);
            !nonce_ok) {
            return std::unexpected(nonce_ok.error());
        }
        out.server_nonce = nonce_it->second;

        auto iterations_or_err = parse_and_validate_scram_iterations(iter_it->second);
        if (!iterations_or_err) {
            return std::unexpected(iterations_or_err.error());
        }
        out.iterations = *iterations_or_err;

        auto decoded_salt = galay::utils::Base64Util::base64_decode_expected(salt_it->second);
        if (!decoded_salt || decoded_salt->empty()) {
            return std::unexpected(MongoError(MongoErrorType::kAuth,
                                              "Invalid SCRAM salt: base64 decode failed"));
        }
        out.salt.assign(decoded_salt->begin(), decoded_salt->end());
        return out;
    }

    [[nodiscard]] std::expected<MongoDocument, MongoError>
    build_sasl_continue(const ParsedServerFirst& parsed,
                        const MongoScramDerivedKeys& keys,
                        std::string_view auth_db,
                        bool include_db_field)
    {
        auto bundle = galay::utils::compute_scram_proof_and_verifier(
            keys,
            client_first_bare,
            parsed.server_first_message,
            parsed.server_nonce);
        if (bundle.expected_server_signature_b64.empty()) {
            return std::unexpected(MongoError(MongoErrorType::kAuth,
                                              "Failed to encode SCRAM server signature"));
        }
        expected_server_signature = std::move(bundle.expected_server_signature_b64);

        MongoValue::Binary continue_payload(bundle.client_final_message.begin(),
                                            bundle.client_final_message.end());
        MongoDocument sasl_continue;
        sasl_continue.append("saslContinue", int32_t(1));
        sasl_continue.append("conversationId", conversation_id);
        sasl_continue.append("payload", std::move(continue_payload));
        if (include_db_field) {
            sasl_continue.append("$db", std::string(auth_db));
        }
        return sasl_continue;
    }

    [[nodiscard]] std::expected<std::optional<MongoDocument>, MongoError>
    verify_sasl_continue_reply(const MongoDocument& doc,
                               std::string_view auth_db,
                               bool include_db_field) const
    {
        auto server_final_or_err = read_scram_binary_payload(doc);
        if (!server_final_or_err) {
            return std::unexpected(server_final_or_err.error());
        }

        auto kv_or_err = parse_scram_kv_payload(*server_final_or_err);
        if (!kv_or_err) {
            return std::unexpected(kv_or_err.error());
        }
        const auto& kv = *kv_or_err;
        if (kv.find("m") != kv.end()) {
            return std::unexpected(MongoError(MongoErrorType::kAuth,
                                              "Unsupported mandatory SCRAM extension"));
        }
        const auto error_it = kv.find("e");
        const auto verifier_it = kv.find("v");
        if (error_it != kv.end() && verifier_it != kv.end()) {
            return std::unexpected(MongoError(MongoErrorType::kAuth,
                                              "SCRAM server-final-message cannot contain both e and v"));
        }
        if (error_it != kv.end()) {
            return std::unexpected(MongoError(MongoErrorType::kAuth,
                                              "SCRAM server-final-message error: " +
                                                  error_it->second));
        }
        if (verifier_it == kv.end() || verifier_it->second.empty()) {
            return std::unexpected(MongoError(MongoErrorType::kAuth,
                                              "SCRAM server-final-message missing verifier"));
        }
        if (!constant_time_equals(verifier_it->second, expected_server_signature)) {
            return std::unexpected(MongoError(MongoErrorType::kAuth,
                                              "SCRAM server signature mismatch"));
        }
        if (doc.get_bool("done", false)) {
            return std::optional<MongoDocument>{};
        }

        MongoDocument final_continue;
        final_continue.append("saslContinue", int32_t(1));
        final_continue.append("conversationId", conversation_id);
        final_continue.append("payload", MongoValue::Binary{});
        if (include_db_field) {
            final_continue.append("$db", std::string(auth_db));
        }
        return std::optional<MongoDocument>(std::move(final_continue));
    }

    [[nodiscard]] static std::expected<void, MongoError>
    verify_sasl_final_reply(const MongoDocument& doc)
    {
        if (!doc.get_bool("done", false)) {
            return std::unexpected(MongoError(MongoErrorType::kAuth,
                                              "SCRAM authentication not finished"));
        }
        return {};
    }
};

} // namespace galay::mongo::detail

#endif // GALAY_MONGO_PROTOCOL_SCRAM_SHA256_H
