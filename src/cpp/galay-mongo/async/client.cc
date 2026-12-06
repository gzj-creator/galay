#include "client.h"

#include "../protoc/builder.h"

#include "../../galay-kernel/common/handle_option.h"
#include "../../galay-utils/crypto/hmac.hpp"
#include "../../galay-utils/crypto/pbkdf2.hpp"
#include "../../galay-utils/crypto/salt.hpp"
#include "../../galay-utils/encoding/base64.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace galay::mongo
{

namespace
{

int32_t read_int32_le(const char* p)
{
    return static_cast<int32_t>(
        (static_cast<uint32_t>(static_cast<uint8_t>(p[0]))      ) |
        (static_cast<uint32_t>(static_cast<uint8_t>(p[1])) <<  8) |
        (static_cast<uint32_t>(static_cast<uint8_t>(p[2])) << 16) |
        (static_cast<uint32_t>(static_cast<uint8_t>(p[3])) << 24));
}

void write_int32_le(char* p, int32_t value)
{
    const auto u = static_cast<uint32_t>(value);
    p[0] = static_cast<char>(u & 0xFF);
    p[1] = static_cast<char>((u >> 8) & 0xFF);
    p[2] = static_cast<char>((u >> 16) & 0xFF);
    p[3] = static_cast<char>((u >> 24) & 0xFF);
}

MongoError map_io_error(const IOError& io_error, MongoErrorType fallback)
{
    if (IOError::contains(io_error.code(), galay::kernel::kTimeout)) {
        return MongoError(MongoErrorType::kTimeout, io_error.message());
    }
    if (IOError::contains(io_error.code(), galay::kernel::kDisconnectError)) {
        return MongoError(MongoErrorType::kConnectionClosed, io_error.message());
    }
    return MongoError(fallback, io_error.message());
}

MongoError map_task_result_error(const galay::kernel::detail::TaskResultError& task_error,
                              MongoErrorType fallback)
{
    return MongoError(fallback, std::string(task_error.message()));
}

std::expected<size_t, MongoError>
flatten_io_task_result(std::expected<std::expected<size_t, IOError>,
                                  galay::kernel::detail::TaskResultError>&& task_result,
                    MongoErrorType fallback)
{
    if (!task_result) {
        return std::unexpected(map_task_result_error(task_result.error(), fallback));
    }

    auto io_result = std::move(task_result.value());
    if (!io_result) {
        return std::unexpected(map_io_error(io_result.error(), fallback));
    }
    return io_result.value();
}

template <typename T>
std::expected<T, MongoError>
flatten_mongo_task_result(std::expected<std::expected<T, MongoError>,
                                     galay::kernel::detail::TaskResultError>&& task_result,
                       MongoErrorType fallback)
{
    if (!task_result) {
        return std::unexpected(map_task_result_error(task_result.error(), fallback));
    }
    return std::move(task_result.value());
}

std::string escape_scram_username(const std::string& username)
{
    std::string escaped;
    escaped.reserve(username.size());

    for (char ch : username) {
        if (ch == '=') {
            escaped += "=3D";
        } else if (ch == ',') {
            escaped += "=2C";
        } else {
            escaped.push_back(ch);
        }
    }

    return escaped;
}

std::unordered_map<std::string, std::string> parse_scram_payload(const std::string& payload)
{
    std::unordered_map<std::string, std::string> kv;

    size_t start = 0;
    while (start < payload.size()) {
        size_t comma = payload.find(',', start);
        if (comma == std::string::npos) {
            comma = payload.size();
        }

        const std::string item = payload.substr(start, comma - start);
        const size_t eq = item.find('=');
        if (eq != std::string::npos && eq > 0) {
            kv[item.substr(0, eq)] = item.substr(eq + 1);
        }

        start = comma + 1;
    }

    return kv;
}

std::string base64_encode(const std::vector<uint8_t>& bytes)
{
    if (bytes.empty()) {
        return "";
    }
    return galay::utils::Base64Util::base64_encode(bytes.data(), bytes.size());
}

std::expected<std::vector<uint8_t>, MongoError> base64_decode(const std::string& text)
{
    if (text.empty()) {
        return std::vector<uint8_t>{};
    }

    auto decoded = galay::utils::Base64Util::base64_decode_expected(text);
    if (!decoded) {
        return std::unexpected(MongoError(MongoErrorType::kAuth, "base64 decode failed"));
    }
    return std::vector<uint8_t>(decoded->begin(), decoded->end());
}

std::expected<std::vector<uint8_t>, MongoError>
pbkdf2_hmac_sha256(const std::string& password,
                 const std::vector<uint8_t>& salt,
                 int iterations)
{
    if (iterations <= 0) {
        return std::unexpected(MongoError(MongoErrorType::kAuth, "PKCS5_PBKDF2_HMAC failed"));
    }
    return galay::utils::PBKDF2::hmac_sha256(password, salt, static_cast<uint32_t>(iterations), 32);
}

std::expected<std::vector<uint8_t>, MongoError>
hmac_sha256(const std::vector<uint8_t>& key, const std::string& data)
{
    const auto digest = galay::utils::HMAC::hmac_sha256(
        key.data(),
        key.size(),
        reinterpret_cast<const uint8_t*>(data.data()),
        data.size());
    return std::vector<uint8_t>(digest.begin(), digest.end());
}

std::expected<std::vector<uint8_t>, MongoError> sha256(const std::vector<uint8_t>& data)
{
    const auto digest = galay::utils::SHA256::hash(data.data(), data.size());
    return std::vector<uint8_t>(digest.begin(), digest.end());
}

struct MongoScramDerivedKeys
{
    std::vector<uint8_t> client_key;
    std::vector<uint8_t> stored_key;
    std::vector<uint8_t> server_key;
};

struct MongoScramKeyCacheEntry
{
    std::string password;
    std::vector<uint8_t> salt;
    int32_t iterations = 0;
    MongoScramDerivedKeys keys;
    bool valid = false;
};

struct MongoScramKeyCache
{
    static constexpr size_t kCapacity = 16;
    std::array<MongoScramKeyCacheEntry, kCapacity> entries{};
    size_t cursor = 0;

    ~MongoScramKeyCache() noexcept
    {
        for (auto& entry : entries) {
            std::fill(entry.password.begin(), entry.password.end(), '\0');
            std::fill(entry.keys.client_key.begin(), entry.keys.client_key.end(), uint8_t{0});
            std::fill(entry.keys.stored_key.begin(), entry.keys.stored_key.end(), uint8_t{0});
            std::fill(entry.keys.server_key.begin(), entry.keys.server_key.end(), uint8_t{0});
        }
    }

    std::optional<MongoScramDerivedKeys> lookup(const std::string& password,
                                                const std::vector<uint8_t>& salt,
                                                int32_t iterations) const
    {
        for (const auto& entry : entries) {
            if (entry.valid &&
                entry.iterations == iterations &&
                entry.password == password &&
                entry.salt == salt) {
                return entry.keys;
            }
        }
        return std::nullopt;
    }

    void insert(const std::string& password,
                const std::vector<uint8_t>& salt,
                int32_t iterations,
                const MongoScramDerivedKeys& keys)
    {
        auto& slot = entries[cursor];
        cursor = (cursor + 1) % kCapacity;
        slot.password = password;
        slot.salt = salt;
        slot.iterations = iterations;
        slot.keys = keys;
        slot.valid = true;
    }
};

std::expected<MongoScramDerivedKeys, MongoError>
derive_or_lookup_mongo_scram_keys(const std::string& password,
                                  const std::vector<uint8_t>& salt,
                                  int32_t iterations)
{
    if (iterations <= 0) {
        return std::unexpected(MongoError(MongoErrorType::kAuth, "PKCS5_PBKDF2_HMAC failed"));
    }
    thread_local MongoScramKeyCache t_cache;
    if (auto cached = t_cache.lookup(password, salt, iterations); cached.has_value()) {
        return *cached;
    }
    auto salted_password = pbkdf2_hmac_sha256(password, salt, iterations);
    if (!salted_password) {
        return std::unexpected(salted_password.error());
    }
    auto client_key = hmac_sha256(salted_password.value(), "Client Key");
    if (!client_key) {
        return std::unexpected(client_key.error());
    }
    auto stored_key = sha256(client_key.value());
    if (!stored_key) {
        return std::unexpected(stored_key.error());
    }
    auto server_key = hmac_sha256(salted_password.value(), "Server Key");
    if (!server_key) {
        return std::unexpected(server_key.error());
    }
    std::fill(salted_password->begin(), salted_password->end(), uint8_t{0});
    MongoScramDerivedKeys keys{
        std::move(*client_key),
        std::move(*stored_key),
        std::move(*server_key),
    };
    t_cache.insert(password, salt, iterations, keys);
    return keys;
}

std::vector<uint8_t> xor_bytes(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b)
{
    const size_t size = std::min(a.size(), b.size());
    std::vector<uint8_t> out(size, 0);
    for (size_t i = 0; i < size; ++i) {
        out[i] = static_cast<uint8_t>(a[i] ^ b[i]);
    }
    return out;
}

std::expected<std::string, MongoError> generate_client_nonce()
{
    std::vector<uint8_t> random_bytes = galay::utils::SaltGenerator::generate_secure_bytes(18);
    return base64_encode(random_bytes);
}

std::expected<int32_t, MongoError> read_conversation_id(const MongoDocument& doc)
{
    const auto* field = doc.find("conversationId");
    if (field == nullptr) {
        return std::unexpected(MongoError(MongoErrorType::kAuth,
                                          "Missing conversationId in SCRAM response"));
    }

    int64_t value = 0;
    if (field->is_int32()) {
        value = field->to_int32();
    } else if (field->is_int64()) {
        value = field->to_int64();
    } else if (field->is_double()) {
        value = static_cast<int64_t>(field->to_double());
    } else {
        return std::unexpected(MongoError(MongoErrorType::kAuth,
                                          "Invalid conversationId type in SCRAM response"));
    }

    if (value <= 0 || value > std::numeric_limits<int32_t>::max()) {
        return std::unexpected(MongoError(MongoErrorType::kAuth, "Invalid conversationId value"));
    }

    return static_cast<int32_t>(value);
}

std::expected<std::string, MongoError> read_binary_payload_as_string(const MongoDocument& doc)
{
    const auto* payload_field = doc.find("payload");
    if (payload_field == nullptr || !payload_field->is_binary()) {
        return std::unexpected(MongoError(MongoErrorType::kAuth,
                                          "Missing payload in SCRAM response"));
    }

    const auto& payload = payload_field->to_binary();
    return std::string(payload.begin(), payload.end());
}

MongoDocument build_client_metadata(const std::string& app_name)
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

struct DecodeView
{
    const char* data = nullptr;
    int32_t msg_len = 0;
};

struct SendSegment
{
    const char* data = nullptr;
    size_t len = 0;
};

constexpr size_t kAsyncMaxMessageSize = 48 * 1024 * 1024;
constexpr size_t kLargeFrameInitialChunkBytes = 64 * 1024;

std::expected<std::optional<DecodeView>, MongoError>
prepare_decode_view(std::span<const struct iovec> read_iovecs, std::string& parse_buffer)
{
    if (read_iovecs.empty()) {
        return std::optional<DecodeView>{};
    }

    const auto& first = read_iovecs.front();
    size_t total_len = first.iov_len;
    for (size_t i = 1; i < read_iovecs.size(); ++i) {
        total_len += read_iovecs[i].iov_len;
    }
    if (total_len < 4) {
        return std::optional<DecodeView>{};
    }

    int32_t msg_len = 0;
    if (first.iov_len >= 4) {
        msg_len = read_int32_le(static_cast<const char*>(first.iov_base));
    } else {
        char header_bytes[4];
        size_t copied = 0;
        for (const auto& iov : read_iovecs) {
            if (copied >= 4) {
                break;
            }
            const size_t chunk = std::min(iov.iov_len, static_cast<size_t>(4 - copied));
            std::memcpy(header_bytes + copied, iov.iov_base, chunk);
            copied += chunk;
        }
        msg_len = read_int32_le(header_bytes);
    }

    if (msg_len < 16) {
        return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                          "Invalid Mongo message length in response"));
    }
    if (static_cast<size_t>(msg_len) > kAsyncMaxMessageSize) {
        return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                          "Mongo message exceeds max supported size"));
    }
    if (total_len < static_cast<size_t>(msg_len)) {
        return std::optional<DecodeView>{};
    }

    if (first.iov_len >= static_cast<size_t>(msg_len)) {
        return std::optional<DecodeView>(
            DecodeView{static_cast<const char*>(first.iov_base), msg_len});
    }

    const size_t msg_size = static_cast<size_t>(msg_len);
    if (parse_buffer.size() < msg_size) {
        parse_buffer.resize(msg_size);
    }

    size_t copied = std::min(first.iov_len, msg_size);
    if (copied > 0) {
        std::memcpy(parse_buffer.data(), first.iov_base, copied);
    }

    for (size_t i = 1; i < read_iovecs.size() && copied < msg_size; ++i) {
        const auto& iov = read_iovecs[i];
        const size_t chunk = std::min(iov.iov_len, msg_size - copied);
        std::memcpy(parse_buffer.data() + copied, iov.iov_base, chunk);
        copied += chunk;
    }

    return std::optional<DecodeView>(DecodeView{parse_buffer.data(), msg_len});
}

size_t fill_send_iovecs_from_segments(std::array<struct iovec, 3>& iovecs,
                                      std::span<const SendSegment> segments,
                                      size_t sent) noexcept
{
    size_t count = 0;
    size_t skip = sent;

    for (const auto& segment : segments) {
        if (segment.data == nullptr || segment.len == 0) {
            continue;
        }
        if (skip >= segment.len) {
            skip -= segment.len;
            continue;
        }

        iovecs[count++] = iovec{
            const_cast<char*>(segment.data + skip),
            segment.len - skip
        };
        skip = 0;
        if (count == iovecs.size()) {
            break;
        }
    }
    return count;
}

bool is_simple_ping_command(const MongoDocument& command, const std::string& database)
{
    if (command.empty() || command.size() > 2) {
        return false;
    }

    const MongoValue* ping = command.find("ping");
    if (ping == nullptr) {
        return false;
    }

    const MongoValue* db = command.find("$db");
    if (db != nullptr) {
        if (command.size() != 2) {
            return false;
        }
        if (!db->is_string() || db->to_string() != database) {
            return false;
        }
    } else if (command.size() != 1) {
        return false;
    }

    if (ping->is_int32()) {
        return ping->to_int32() == 1;
    }
    if (ping->is_int64()) {
        return ping->to_int64() == 1;
    }
    if (ping->is_double()) {
        return std::abs(ping->to_double() - 1.0) < 1e-12;
    }
    return false;
}

MongoError make_server_error(MongoReply&& reply, std::string_view default_message)
{
    return MongoError(MongoErrorType::kServer,
                      reply.error_code(),
                      reply.error_message().empty()
                          ? std::string(default_message)
                          : reply.error_message());
}

} // namespace

struct AsyncMongoClientInternals
{
    enum class AuthPhase {
        HelloReply,
        SaslStartReply,
        SaslContinueReply,
        SaslFinalReply,
    };

    struct ConnectFlowState {
        AsyncMongoClient& client;
        MongoConfig config;
        std::string auth_db;
        std::string auth_client_nonce;
        std::string auth_client_first_bare;
        std::string auth_expected_server_signature;
        std::string encoded_request;
        int32_t auth_conversation_id = 0;
        AuthPhase auth_phase = AuthPhase::HelloReply;
        bool auth_enabled = false;

        ConnectFlowState(AsyncMongoClient& client_ref, MongoConfig cfg)
            : client(client_ref)
            , config(std::move(cfg))
        {
        }

        std::expected<void, MongoError> initialize()
        {
            auth_enabled = !config.username.empty() || !config.password.empty();
            auth_db = !config.auth_database.empty()
                ? config.auth_database
                : (!config.database.empty() ? config.database : "admin");

            if ((config.username.empty() && !config.password.empty()) ||
                (!config.username.empty() && config.password.empty())) {
                return std::unexpected(MongoError(
                    MongoErrorType::kInvalidParam,
                    "Both username and password are required for SCRAM authentication"));
            }

            MongoDocument hello;
            hello.append("hello", int32_t(1));
            hello.append("helloOk", true);
            hello.append("$db", config.hello_database.empty() ? std::string("admin")
                                                              : config.hello_database);
            hello.append("client", build_client_metadata(config.app_name));

            encoded_request.clear();
            auto encoded = protocol::MongoProtocol::append_op_msg(
                encoded_request,
                client.next_request_id(),
                hello);
            if (!encoded) {
                return std::unexpected(MongoError(MongoErrorType::kInvalidParam, encoded.error()));
            }
            return {};
        }

        std::expected<bool, MongoError> handle_reply(MongoReply&& reply)
        {
            switch (auth_phase) {
            case AuthPhase::HelloReply:
                return handle_hello_reply(std::move(reply));
            case AuthPhase::SaslStartReply:
                return handle_sasl_start_reply(std::move(reply));
            case AuthPhase::SaslContinueReply:
                return handle_sasl_continue_reply(std::move(reply));
            case AuthPhase::SaslFinalReply:
                return handle_sasl_final_reply(std::move(reply));
            }

            return std::unexpected(MongoError(MongoErrorType::kInternal,
                                              "Unknown auth phase in connect flow"));
        }

    private:
        std::expected<bool, MongoError> handle_hello_reply(MongoReply&&)
        {
            if (!auth_enabled) {
                return true;
            }

            auto nonce_or_err = generate_client_nonce();
            if (!nonce_or_err) {
                return std::unexpected(nonce_or_err.error());
            }

            auth_client_nonce = std::move(nonce_or_err.value());
            auth_client_first_bare =
                "n=" + escape_scram_username(config.username) + ",r=" + auth_client_nonce;
            const std::string client_first_message = "n,," + auth_client_first_bare;

            MongoValue::Binary payload(client_first_message.begin(), client_first_message.end());

            MongoDocument sasl_start;
            sasl_start.append("saslStart", int32_t(1));
            sasl_start.append("mechanism", "SCRAM-SHA-256");
            sasl_start.append("payload", std::move(payload));
            sasl_start.append("autoAuthorize", int32_t(1));
            sasl_start.append("$db", auth_db);

            encoded_request.clear();
            auto encoded = protocol::MongoProtocol::append_op_msg(
                encoded_request,
                client.next_request_id(),
                sasl_start);
            if (!encoded) {
                return std::unexpected(MongoError(MongoErrorType::kInvalidParam, encoded.error()));
            }
            auth_phase = AuthPhase::SaslStartReply;
            return false;
        }

        std::expected<bool, MongoError> handle_sasl_start_reply(MongoReply&& reply)
        {
            const auto& doc = reply.document();

            auto conversation_id_or_err = read_conversation_id(doc);
            if (!conversation_id_or_err) {
                return std::unexpected(conversation_id_or_err.error());
            }
            auth_conversation_id = conversation_id_or_err.value();

            auto server_first_or_err = read_binary_payload_as_string(doc);
            if (!server_first_or_err) {
                return std::unexpected(server_first_or_err.error());
            }
            const std::string server_first_message = std::move(server_first_or_err.value());

            const auto kv = parse_scram_payload(server_first_message);
            const auto nonce_it = kv.find("r");
            const auto salt_it = kv.find("s");
            const auto iter_it = kv.find("i");
            if (nonce_it == kv.end() || salt_it == kv.end() || iter_it == kv.end()) {
                return std::unexpected(MongoError(MongoErrorType::kAuth,
                                                  "Invalid SCRAM server-first-message"));
            }

            const std::string& server_nonce = nonce_it->second;
            if (server_nonce.rfind(auth_client_nonce, 0) != 0) {
                return std::unexpected(MongoError(MongoErrorType::kAuth,
                                                  "SCRAM server nonce does not include client nonce"));
            }

            int iterations = 0;
            const auto parse_iter_result = std::from_chars(
                iter_it->second.data(),
                iter_it->second.data() + iter_it->second.size(),
                iterations);
            if (parse_iter_result.ec != std::errc{} || iterations <= 0) {
                return std::unexpected(MongoError(MongoErrorType::kAuth,
                                                  "Invalid SCRAM iteration count"));
            }

            auto salt_or_err = base64_decode(salt_it->second);
            if (!salt_or_err) {
                return std::unexpected(MongoError(MongoErrorType::kAuth,
                                                  "Invalid SCRAM salt: " +
                                                      salt_or_err.error().message()));
            }

            const std::string client_final_without_proof = "c=biws,r=" + server_nonce;
            const std::string auth_message = auth_client_first_bare + "," +
                                             server_first_message + "," +
                                             client_final_without_proof;

            auto derived_keys =
                derive_or_lookup_mongo_scram_keys(config.password, salt_or_err.value(), iterations);
            if (!derived_keys) {
                return std::unexpected(derived_keys.error());
            }

            auto client_signature = hmac_sha256(derived_keys->stored_key, auth_message);
            if (!client_signature) {
                return std::unexpected(client_signature.error());
            }

            auto server_signature = hmac_sha256(derived_keys->server_key, auth_message);
            if (!server_signature) {
                return std::unexpected(server_signature.error());
            }

            const auto client_proof = xor_bytes(derived_keys->client_key, client_signature.value());
            auth_expected_server_signature = base64_encode(server_signature.value());
            if (auth_expected_server_signature.empty()) {
                return std::unexpected(MongoError(MongoErrorType::kAuth,
                                                  "Failed to encode SCRAM server signature"));
            }

            const std::string client_final_message =
                client_final_without_proof + ",p=" + base64_encode(client_proof);

            MongoValue::Binary continue_payload(client_final_message.begin(),
                                                client_final_message.end());
            MongoDocument sasl_continue;
            sasl_continue.append("saslContinue", int32_t(1));
            sasl_continue.append("conversationId", auth_conversation_id);
            sasl_continue.append("payload", std::move(continue_payload));
            sasl_continue.append("$db", auth_db);

            encoded_request.clear();
            auto encoded = protocol::MongoProtocol::append_op_msg(
                encoded_request,
                client.next_request_id(),
                sasl_continue);
            if (!encoded) {
                return std::unexpected(MongoError(MongoErrorType::kInvalidParam, encoded.error()));
            }
            auth_phase = AuthPhase::SaslContinueReply;
            return false;
        }

        std::expected<bool, MongoError> handle_sasl_continue_reply(MongoReply&& reply)
        {
            const auto& doc = reply.document();

            auto server_final_or_err = read_binary_payload_as_string(doc);
            if (!server_final_or_err) {
                return std::unexpected(server_final_or_err.error());
            }

            const auto kv = parse_scram_payload(server_final_or_err.value());
            const auto error_it = kv.find("e");
            if (error_it != kv.end()) {
                return std::unexpected(MongoError(MongoErrorType::kAuth,
                                                  "SCRAM server-final-message error: " +
                                                      error_it->second));
            }

            const auto verifier_it = kv.find("v");
            if (verifier_it == kv.end()) {
                return std::unexpected(MongoError(MongoErrorType::kAuth,
                                                  "SCRAM server-final-message missing verifier"));
            }

            if (verifier_it->second != auth_expected_server_signature) {
                return std::unexpected(MongoError(MongoErrorType::kAuth,
                                                  "SCRAM server signature mismatch"));
            }

            if (doc.get_bool("done", false)) {
                return true;
            }

            MongoDocument final_continue;
            final_continue.append("saslContinue", int32_t(1));
            final_continue.append("conversationId", auth_conversation_id);
            final_continue.append("payload", MongoValue::Binary{});
            final_continue.append("$db", auth_db);

            encoded_request.clear();
            auto encoded = protocol::MongoProtocol::append_op_msg(
                encoded_request,
                client.next_request_id(),
                final_continue);
            if (!encoded) {
                return std::unexpected(MongoError(MongoErrorType::kInvalidParam, encoded.error()));
            }
            auth_phase = AuthPhase::SaslFinalReply;
            return false;
        }

        std::expected<bool, MongoError> handle_sasl_final_reply(MongoReply&& reply)
        {
            if (!reply.document().get_bool("done", false)) {
                return std::unexpected(MongoError(MongoErrorType::kAuth,
                                                  "SCRAM authentication not finished"));
            }
            return true;
        }
    };

    static void mark_closed(AsyncMongoClient& client) noexcept
    {
        client.m_is_closed = true;
        client.m_ring_buffer.clear();
        client.m_decode_scratch.clear();
    }

    static void copy_ring_prefix(
        const galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>& ring,
        char* dst,
        size_t len) noexcept
    {
        struct iovec iovecs[2];
        const size_t count = ring.get_read_iovecs(iovecs, 2);
        size_t copied = 0;
        for (size_t i = 0; i < count && copied < len; ++i) {
            const size_t chunk = std::min(iovecs[i].iov_len, len - copied);
            std::memcpy(dst + copied, iovecs[i].iov_base, chunk);
            copied += chunk;
        }
    }

    static Task<std::expected<size_t, IOError>> writev_once(AsyncMongoClient& client,
                                                           std::array<struct iovec, 3>& iovecs,
                                                           size_t count)
    {
        auto awaitable = client.m_socket.writev(iovecs, count);
        if (client.m_config.is_send_timeout_enabled()) {
            co_return co_await awaitable.timeout(client.m_config.send_timeout);
        }
        co_return co_await awaitable;
    }

    static Task<std::expected<size_t, IOError>> readv_once(AsyncMongoClient& client,
                                                          std::array<struct iovec, 2>& iovecs,
                                                          size_t count)
    {
        auto awaitable = client.m_socket.readv(iovecs, count);
        if (client.m_config.is_recv_timeout_enabled()) {
            co_return co_await awaitable.timeout(client.m_config.recv_timeout);
        }
        co_return co_await awaitable;
    }

    static Task<std::expected<void, MongoError>> connect_socket(AsyncMongoClient& client,
                                                               const MongoConfig& config)
    {
        const auto ip_type = (config.host.find(':') != std::string::npos)
            ? galay::kernel::IPType::IPV6
            : galay::kernel::IPType::IPV4;
        if (client.m_socket_used ||
            client.m_socket.handle().fd < 0 ||
            client.m_socket_ip_type != ip_type) {
            if (const int old_fd = client.m_socket.handle().fd; old_fd >= 0) {
                if (::shutdown(old_fd, SHUT_RDWR) != 0 && errno != ENOTCONN && errno != EBADF) {
                    MONGO_LOG_DEBUG("[connect]", "shutdown previous socket failed");
                }
                auto close_prev = co_await client.m_socket.close();
                if (!close_prev.has_value()) {
                    MONGO_LOG_DEBUG("[connect]", "close previous socket returned error");
                }
            }
            auto created = AsyncTcpSocket::create(ip_type);
            if (!created.has_value()) {
                co_return std::unexpected(map_io_error(created.error(), MongoErrorType::kConnection));
            }
            client.m_socket = std::move(*created);
            client.m_socket_ip_type = ip_type;
        }
        client.m_socket_used = true;

        auto non_block_result = client.m_socket.option().handle_non_block();
        if (!non_block_result.has_value()) {
            co_return std::unexpected(map_io_error(non_block_result.error(), MongoErrorType::kConnection));
        }

        galay::kernel::Host host(ip_type, config.host, config.port);
        auto connect_result = (config.connect_timeout_ms > 0)
            ? co_await client.m_socket.connect(host).timeout(
                  std::chrono::milliseconds(config.connect_timeout_ms))
            : co_await client.m_socket.connect(host);
        if (!connect_result.has_value()) {
            co_return std::unexpected(map_io_error(connect_result.error(), MongoErrorType::kConnection));
        }

        if (config.tcp_nodelay) {
            auto nodelay_result = client.m_socket.option().handle_tcp_no_delay();
            if (!nodelay_result.has_value()) {
                co_return std::unexpected(map_io_error(nodelay_result.error(), MongoErrorType::kConnection));
            }
        }
        co_return std::expected<void, MongoError>{};
    }

    static std::expected<std::optional<protocol::MongoMessage>, MongoError>
    try_parse_message(AsyncMongoClient& client)
    {
        struct iovec read_iovecs[2];
        const size_t read_iovecs_count = client.m_ring_buffer.get_read_iovecs(read_iovecs, 2);
        if (read_iovecs_count == 0) {
            return std::optional<protocol::MongoMessage>{};
        }

        auto decode_view_or_err = prepare_decode_view(
            std::span<const struct iovec>(read_iovecs, read_iovecs_count),
            client.m_decode_scratch);
        if (!decode_view_or_err) {
            return std::unexpected(decode_view_or_err.error());
        }
        if (!decode_view_or_err->has_value()) {
            return std::optional<protocol::MongoMessage>{};
        }

        const DecodeView& view = decode_view_or_err->value();
        auto message =
            protocol::MongoProtocol::decode_message(view.data, static_cast<size_t>(view.msg_len));
        if (!message) {
            return std::unexpected(message.error());
        }

        client.m_ring_buffer.consume(static_cast<size_t>(view.msg_len));
        return std::optional<protocol::MongoMessage>(std::move(message.value()));
    }

    static Task<std::expected<protocol::MongoMessage, MongoError>>
    recv_message(AsyncMongoClient& client,
                MongoErrorType io_error_type,
                std::string_view closed_message,
                std::string_view no_space_message)
    {
        while (true) {
            if (client.m_ring_buffer.readable() >= 16) {
                char header_bytes[16]{};
                copy_ring_prefix(client.m_ring_buffer, header_bytes, sizeof(header_bytes));
                const int32_t frame_len = read_int32_le(header_bytes);
                if (frame_len < 16) {
                    mark_closed(client);
                    co_return std::unexpected(MongoError(
                        MongoErrorType::kProtocol,
                        "Invalid Mongo message length in response"));
                }
                if (static_cast<size_t>(frame_len) > kAsyncMaxMessageSize) {
                    mark_closed(client);
                    co_return std::unexpected(MongoError(
                        MongoErrorType::kProtocol,
                        "Mongo message exceeds max supported size"));
                }

                const size_t frame_size = static_cast<size_t>(frame_len);
                if (frame_size > client.m_ring_buffer.capacity()) {
                    const size_t buffered = std::min(client.m_ring_buffer.readable(), frame_size);
                    std::vector<char> large_frame;
                    const size_t initial_alloc = std::min(
                        frame_size,
                        buffered <= frame_size - kLargeFrameInitialChunkBytes
                            ? buffered + kLargeFrameInitialChunkBytes
                            : frame_size);
                    large_frame.resize(initial_alloc);
                    if (buffered > 0) {
                        copy_ring_prefix(client.m_ring_buffer, large_frame.data(), buffered);
                        client.m_ring_buffer.consume(buffered);
                    }

                    size_t got = buffered;
                    while (got < frame_size) {
                        if (got == large_frame.size()) {
                            const size_t doubled = large_frame.size() <= (frame_size / 2)
                                ? large_frame.size() * 2
                                : frame_size;
                            const size_t min_step = got <= frame_size - kLargeFrameInitialChunkBytes
                                ? got + kLargeFrameInitialChunkBytes
                                : frame_size;
                            large_frame.resize(std::min(frame_size, std::max(doubled, min_step)));
                        }
                        std::array<struct iovec, 2> direct_iovecs{};
                        direct_iovecs[0].iov_base = large_frame.data() + got;
                        direct_iovecs[0].iov_len = large_frame.size() - got;
                        auto read_result = flatten_io_task_result(
                            co_await readv_once(client, direct_iovecs, 1),
                            io_error_type);
                        if (!read_result.has_value()) {
                            mark_closed(client);
                            co_return std::unexpected(std::move(read_result.error()));
                        }
                        if (read_result.value() == 0) {
                            mark_closed(client);
                            co_return std::unexpected(
                                MongoError(MongoErrorType::kConnectionClosed,
                                           std::string(closed_message)));
                        }
                        got += read_result.value();
                    }

                    auto decoded = protocol::MongoProtocol::decode_message(
                        large_frame.data(), frame_size);
                    if (!decoded) {
                        mark_closed(client);
                        co_return std::unexpected(std::move(decoded.error()));
                    }
                    co_return std::move(decoded.value());
                }
            }

            auto message_or_err = try_parse_message(client);
            if (!message_or_err) {
                mark_closed(client);
                co_return std::unexpected(std::move(message_or_err.error()));
            }
            if (message_or_err->has_value()) {
                co_return std::move(message_or_err->value());
            }

            struct iovec read_iovecs[2];
            const size_t count = client.m_ring_buffer.get_write_iovecs(read_iovecs, 2);
            if (count == 0) {
                mark_closed(client);
                co_return std::unexpected(
                    MongoError(MongoErrorType::kRecv, std::string(no_space_message)));
            }

            std::array<struct iovec, 2> borrowed_iovecs{};
            for (size_t i = 0; i < count; ++i) {
                borrowed_iovecs[i] = read_iovecs[i];
            }

            auto read_result = flatten_io_task_result(
                co_await readv_once(client, borrowed_iovecs, count),
                io_error_type);
            if (!read_result.has_value()) {
                mark_closed(client);
                co_return std::unexpected(std::move(read_result.error()));
            }
            if (read_result.value() == 0) {
                mark_closed(client);
                co_return std::unexpected(
                    MongoError(MongoErrorType::kConnectionClosed, std::string(closed_message)));
            }
            client.m_ring_buffer.produce(read_result.value());
        }
    }

    static Task<std::expected<bool, MongoError>> send_segments(
        AsyncMongoClient& client,
        std::span<const SendSegment> segments,
        MongoErrorType io_error_type,
        std::string_view closed_message)
    {
        size_t total_len = 0;
        for (const auto& segment : segments) {
            total_len += segment.len;
        }

        size_t sent = 0;
        std::array<struct iovec, 3> borrowed_iovecs{};

        while (sent < total_len) {
            const size_t iov_count = fill_send_iovecs_from_segments(borrowed_iovecs, segments, sent);
            if (iov_count == 0) {
                mark_closed(client);
                co_return std::unexpected(MongoError(MongoErrorType::kInternal,
                                                     "sendSegments produced empty iovecs"));
            }

            auto write_result = flatten_io_task_result(
                co_await writev_once(client, borrowed_iovecs, iov_count),
                io_error_type);
            if (!write_result.has_value()) {
                mark_closed(client);
                co_return std::unexpected(std::move(write_result.error()));
            }
            if (write_result.value() == 0) {
                mark_closed(client);
                co_return std::unexpected(
                    MongoError(MongoErrorType::kConnectionClosed, std::string(closed_message)));
            }

            sent += write_result.value();
        }

        co_return true;
    }

    static MongoConnectAwaitable connect(AsyncMongoClient& client, MongoConfig config)
    {
        if (config.seeds.size() > 1 ||
            !config.topology.replica_set_name.empty() ||
            config.topology.read_preference != MongoReadPreference::kPrimary) {
            co_return std::unexpected(MongoError(
                MongoErrorType::kUnsupported,
                "Async MongoDB replica set server selection is not supported"));
        }
        if (!config.seeds.empty()) {
            config.host = config.seeds.front().host;
            config.port = config.seeds.front().port;
        }

        mark_closed(client);

        ConnectFlowState state(client, std::move(config));
        auto init_result = state.initialize();
        if (!init_result.has_value()) {
            co_return std::unexpected(std::move(init_result.error()));
        }

        auto connect_result = flatten_mongo_task_result(
            co_await connect_socket(client, state.config),
            MongoErrorType::kConnection);
        if (!connect_result.has_value()) {
            mark_closed(client);
            co_return std::unexpected(std::move(connect_result.error()));
        }

        while (true) {
            const std::array<SendSegment, 1> segments{{
                SendSegment{state.encoded_request.data(), state.encoded_request.size()}
            }};
            auto send_result = flatten_mongo_task_result(
                co_await send_segments(
                    client,
                    std::span<const SendSegment>(segments),
                    MongoErrorType::kSend,
                    "Connection closed during connect/auth request send"),
                MongoErrorType::kSend);
            if (!send_result.has_value()) {
                mark_closed(client);
                co_return std::unexpected(std::move(send_result.error()));
            }

            auto message_result = flatten_mongo_task_result(
                co_await recv_message(
                    client,
                    MongoErrorType::kRecv,
                    "Connection closed while receiving connect/auth reply",
                    "No writable ring buffer space while receiving connect/auth reply"),
                MongoErrorType::kRecv);
            if (!message_result.has_value()) {
                mark_closed(client);
                co_return std::unexpected(std::move(message_result.error()));
            }

            MongoReply reply(std::move(message_result->body));
            if (!reply.ok()) {
                mark_closed(client);
                co_return std::unexpected(make_server_error(
                    std::move(reply),
                    "Mongo connect/auth command failed"));
            }

            auto next_result = state.handle_reply(std::move(reply));
            if (!next_result.has_value()) {
                mark_closed(client);
                co_return std::unexpected(std::move(next_result.error()));
            }
            if (next_result.value()) {
                client.m_is_closed = false;
                if (state.auth_enabled) {
                    MONGO_LOG_INFO("[client]", "Mongo connected and authenticated successfully to {}:{}",
                                 state.config.host,
                                 state.config.port);
                } else {
                    MONGO_LOG_INFO("[client]", "Mongo connected successfully to {}:{}",
                                 state.config.host,
                                 state.config.port);
                }
                co_return true;
            }
        }
    }

    static MongoCommandAwaitable command(AsyncMongoClient& client,
                                         std::string database,
                                         MongoDocument command)
    {
        if (database.empty()) {
            co_return std::unexpected(MongoError(MongoErrorType::kInvalidParam,
                                                 "database name must not be empty"));
        }
        if (client.m_is_closed) {
            co_return std::unexpected(MongoError(MongoErrorType::kConnection,
                                                 "Mongo client is not connected"));
        }

        const int32_t request_id = client.next_request_id();
        std::array<char, 4> request_id_le{};
        write_int32_le(request_id_le.data(), request_id);

        std::string encoded_request;
        std::array<SendSegment, 3> send_segments{};
        size_t send_segment_count = 0;

        if (is_simple_ping_command(command, database)) {
            if (client.m_ping_encoded_template.empty() || client.m_ping_template_db != database) {
                client.m_ping_template_db = database;
                client.m_ping_encoded_template.clear();
                auto encoded = protocol::MongoProtocol::append_op_msg_with_database(
                    client.m_ping_encoded_template,
                    0,
                    command,
                    database);
                if (!encoded) {
                    co_return std::unexpected(MongoError(MongoErrorType::kInvalidParam, encoded.error()));
                }
            }

            if (client.m_ping_encoded_template.size() < 8) {
                co_return std::unexpected(MongoError(MongoErrorType::kInternal,
                                                     "Invalid cached ping template"));
            }

            send_segments[0] = SendSegment{client.m_ping_encoded_template.data(), 4};
            send_segments[1] = SendSegment{request_id_le.data(), request_id_le.size()};
            send_segments[2] = SendSegment{
                client.m_ping_encoded_template.data() + 8,
                client.m_ping_encoded_template.size() - 8
            };
            send_segment_count = 3;
        } else {
            auto encoded = protocol::MongoProtocol::append_op_msg_with_database(
                encoded_request,
                request_id,
                command,
                database);
            if (!encoded) {
                co_return std::unexpected(MongoError(MongoErrorType::kInvalidParam, encoded.error()));
            }
            send_segments[0] = SendSegment{encoded_request.data(), encoded_request.size()};
            send_segment_count = 1;
        }

        auto send_result = flatten_mongo_task_result(
            co_await AsyncMongoClientInternals::send_segments(
                client,
                std::span<const SendSegment>(send_segments.data(), send_segment_count),
                MongoErrorType::kSend,
                "Connection closed during command send"),
            MongoErrorType::kSend);
        if (!send_result.has_value()) {
            co_return std::unexpected(std::move(send_result.error()));
        }

        auto message_result = flatten_mongo_task_result(
            co_await recv_message(
                client,
                MongoErrorType::kRecv,
                "Connection closed while receiving command reply",
                "No writable ring buffer space while receiving command reply"),
            MongoErrorType::kRecv);
        if (!message_result.has_value()) {
            mark_closed(client);
            co_return std::unexpected(std::move(message_result.error()));
        }
        if (message_result->header.response_to != request_id) {
            mark_closed(client);
            co_return std::unexpected(MongoError(
                MongoErrorType::kProtocol,
                "Response responseTo does not match sent requestId"));
        }

        MongoReply reply(std::move(message_result->body));
        if (!reply.ok()) {
            co_return std::unexpected(make_server_error(std::move(reply), "Mongo command failed"));
        }

        co_return std::move(reply);
    }

    static MongoPipelineAwaitable pipeline(AsyncMongoClient& client,
                                           std::string database,
                                           std::span<const MongoDocument> commands)
    {
        if (database.empty()) {
            co_return std::unexpected(MongoError(MongoErrorType::kInvalidParam,
                                                 "database name must not be empty"));
        }
        if (client.m_is_closed) {
            co_return std::unexpected(MongoError(MongoErrorType::kConnection,
                                                 "Mongo client is not connected"));
        }
        if (commands.empty()) {
            co_return std::unexpected(MongoError(MongoErrorType::kInvalidParam,
                                                 "Pipeline commands must not be empty"));
        }
        if (commands.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
            co_return std::unexpected(MongoError(MongoErrorType::kInvalidParam,
                                                 "Pipeline commands exceed supported size"));
        }

        std::vector<MongoPipelineResponse> responses(commands.size());
        const int32_t first_request_id = client.reserve_request_id_block(commands.size());
        for (size_t i = 0; i < commands.size(); ++i) {
            responses[i].request_id = static_cast<int32_t>(
                static_cast<int64_t>(first_request_id) + static_cast<int64_t>(i));
        }

        auto encoded_batch = protocol::MongoCommandBuilder::encode_pipeline(
            database,
            first_request_id,
            commands,
            client.m_pipeline_reserve_per_command);
        if (!encoded_batch) {
            co_return std::unexpected(MongoError(MongoErrorType::kInvalidParam, encoded_batch.error()));
        }

        const std::array<SendSegment, 1> send_segments{{
            SendSegment{encoded_batch->data(), encoded_batch->size()}
        }};
        auto send_result = flatten_mongo_task_result(
            co_await AsyncMongoClientInternals::send_segments(
                client,
                std::span<const SendSegment>(send_segments),
                MongoErrorType::kSend,
                "Connection closed during pipeline send"),
            MongoErrorType::kSend);
        if (!send_result.has_value()) {
            co_return std::unexpected(std::move(send_result.error()));
        }

        size_t received = 0;
        while (received < responses.size()) {
            auto message_result = flatten_mongo_task_result(
                co_await recv_message(
                    client,
                    MongoErrorType::kRecv,
                    "Connection closed while receiving pipeline replies",
                    "No writable ring buffer space while receiving pipeline replies"),
                MongoErrorType::kRecv);
            if (!message_result.has_value()) {
                mark_closed(client);
                co_return std::unexpected(std::move(message_result.error()));
            }

            const int32_t response_to = message_result->header.response_to;
            if (response_to <= 0) {
                mark_closed(client);
                co_return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                                     "Pipeline response has invalid responseTo"));
            }

            const int64_t index_i64 =
                static_cast<int64_t>(response_to) - static_cast<int64_t>(first_request_id);
            if (index_i64 < 0 || index_i64 >= static_cast<int64_t>(responses.size())) {
                mark_closed(client);
                co_return std::unexpected(MongoError(
                    MongoErrorType::kProtocol,
                    "Pipeline responseTo does not match any in-flight requestId"));
            }

            auto& slot = responses[static_cast<size_t>(index_i64)];
            if (slot.request_id != response_to) {
                mark_closed(client);
                co_return std::unexpected(MongoError(
                    MongoErrorType::kProtocol,
                    "Pipeline responseTo does not map to expected requestId"));
            }
            if (slot.reply.has_value() || slot.error.has_value()) {
                mark_closed(client);
                co_return std::unexpected(MongoError(
                    MongoErrorType::kProtocol,
                    "Pipeline received duplicate response for the same requestId"));
            }

            MongoReply reply(std::move(message_result->body));
            if (reply.ok()) {
                slot.reply = std::move(reply);
            } else {
                slot.error = make_server_error(std::move(reply), "Mongo pipeline command failed");
            }

            ++received;
        }

        co_return std::move(responses);
    }
};

int32_t AsyncMongoClient::reserve_request_id_block(size_t count)
{
    if (count == 0) {
        count = 1;
    }

    if (m_next_request_id <= 0) {
        m_next_request_id = 1;
    }

    const int64_t max_request_id = std::numeric_limits<int32_t>::max();
    const int64_t first_candidate = static_cast<int64_t>(m_next_request_id);
    if (first_candidate + static_cast<int64_t>(count) - 1 > max_request_id) {
        m_next_request_id = 1;
    }

    const int32_t first = m_next_request_id;
    const int64_t next_candidate = static_cast<int64_t>(first) + static_cast<int64_t>(count);
    if (next_candidate > max_request_id) {
        m_next_request_id = 1;
    } else {
        m_next_request_id = static_cast<int32_t>(next_candidate);
    }

    return first;
}

int32_t AsyncMongoClient::next_request_id()
{
    return reserve_request_id_block(1);
}

AsyncMongoClient::AsyncMongoClient([[maybe_unused]] IOScheduler* scheduler,
                                   AsyncMongoConfig config)
    : m_config(std::move(config))
    , m_ring_buffer(m_config.buffer_size > 0 ? m_config.buffer_size
                                             : galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>::kDefaultCapacity)
    , m_pipeline_reserve_per_command(std::max<size_t>(32, m_config.pipeline_reserve_per_command))
{
}

AsyncMongoClient::AsyncMongoClient(AsyncMongoClient&& other) noexcept
    : m_config(std::move(other.m_config))
    , m_socket(std::move(other.m_socket))
    , m_ring_buffer(std::move(other.m_ring_buffer))
    , m_decode_scratch(std::move(other.m_decode_scratch))
    , m_ping_template_db(std::move(other.m_ping_template_db))
    , m_ping_encoded_template(std::move(other.m_ping_encoded_template))
    , m_pipeline_reserve_per_command(other.m_pipeline_reserve_per_command)
    , m_next_request_id(other.m_next_request_id)
    , m_socket_ip_type(other.m_socket_ip_type)
    , m_socket_used(other.m_socket_used)
    , m_is_closed(other.m_is_closed)
{
    other.m_socket_used = true;
    other.m_is_closed = true;
}

AsyncMongoClient& AsyncMongoClient::operator=(AsyncMongoClient&& other) noexcept
{
    if (this != &other) {
        m_socket_ip_type = other.m_socket_ip_type;
        m_socket_used = other.m_socket_used;
        m_is_closed = other.m_is_closed;
        m_config = std::move(other.m_config);
        m_socket = std::move(other.m_socket);
        m_ring_buffer = std::move(other.m_ring_buffer);
        m_decode_scratch = std::move(other.m_decode_scratch);
        m_ping_template_db = std::move(other.m_ping_template_db);
        m_ping_encoded_template = std::move(other.m_ping_encoded_template);
        m_pipeline_reserve_per_command = other.m_pipeline_reserve_per_command;
        m_next_request_id = other.m_next_request_id;
        other.m_socket_used = true;
        other.m_is_closed = true;
    }
    return *this;
}

MongoConnectAwaitable AsyncMongoClient::connect(MongoConfig config)
{
    return AsyncMongoClientInternals::connect(*this, std::move(config));
}

MongoConnectAwaitable AsyncMongoClient::connect(std::string_view host,
                                                uint16_t port,
                                                std::string_view database)
{
    MongoConfig config;
    config.host.assign(host.data(), host.size());
    config.port = port;
    config.database.assign(database.data(), database.size());
    return connect(std::move(config));
}

MongoCommandAwaitable AsyncMongoClient::command(std::string database, MongoDocument command)
{
    return AsyncMongoClientInternals::command(*this, std::move(database), std::move(command));
}

MongoCommandAwaitable AsyncMongoClient::ping(std::string database)
{
    MongoDocument ping_doc;
    ping_doc.append("ping", int32_t(1));
    return command(std::move(database), std::move(ping_doc));
}

namespace
{

MongoCommandAwaitable immediate_command_error(MongoError error)
{
    co_return std::unexpected(std::move(error));
}

MongoDocument build_update_command(std::string collection,
                                   MongoDocument filter,
                                   MongoDocument update,
                                   bool multi,
                                   bool upsert)
{
    MongoDocument update_item;
    update_item.append("q", std::move(filter));
    update_item.append("u", std::move(update));
    update_item.append("multi", multi);
    update_item.append("upsert", upsert);

    MongoArray updates;
    updates.append(std::move(update_item));

    MongoDocument cmd;
    cmd.append("update", std::move(collection));
    cmd.append("updates", std::move(updates));
    cmd.append("ordered", true);
    return cmd;
}

MongoDocument build_delete_command(std::string collection,
                                   MongoDocument filter,
                                   int32_t limit)
{
    MongoDocument delete_item;
    delete_item.append("q", std::move(filter));
    delete_item.append("limit", limit);

    MongoArray deletes;
    deletes.append(std::move(delete_item));

    MongoDocument cmd;
    cmd.append("delete", std::move(collection));
    cmd.append("deletes", std::move(deletes));
    cmd.append("ordered", true);
    return cmd;
}

} // namespace

MongoCommandAwaitable AsyncMongoClient::find_one(std::string database,
                                                 std::string collection,
                                                 MongoDocument filter,
                                                 MongoDocument projection)
{
    MongoFindOptions options;
    options.projection = std::move(projection);
    options.limit = int64_t(1);
    return find(std::move(database), std::move(collection), std::move(filter), std::move(options));
}

MongoCommandAwaitable AsyncMongoClient::find(std::string database,
                                             std::string collection,
                                             MongoDocument filter,
                                             MongoFindOptions options)
{
    if (collection.empty()) {
        return immediate_command_error(MongoError(MongoErrorType::kInvalidParam,
                                                  "collection name must not be empty"));
    }
    MongoDocument cmd;
    cmd.append("find", std::move(collection));
    cmd.append("filter", std::move(filter));
    if (!options.projection.empty()) {
        cmd.append("projection", std::move(options.projection));
    }
    if (!options.sort.empty()) {
        cmd.append("sort", std::move(options.sort));
    }
    if (options.limit.has_value()) {
        cmd.append("limit", *options.limit);
    }
    if (options.skip.has_value()) {
        cmd.append("skip", *options.skip);
    }
    if (options.batch_size.has_value()) {
        cmd.append("batchSize", *options.batch_size);
    }
    return command(std::move(database), std::move(cmd));
}

MongoCommandAwaitable AsyncMongoClient::insert_one(std::string database,
                                                   std::string collection,
                                                   MongoDocument document)
{
    if (collection.empty()) {
        return immediate_command_error(MongoError(MongoErrorType::kInvalidParam,
                                                  "collection name must not be empty"));
    }
    MongoArray documents;
    documents.append(std::move(document));

    MongoDocument cmd;
    cmd.append("insert", std::move(collection));
    cmd.append("documents", std::move(documents));
    cmd.append("ordered", true);
    return command(std::move(database), std::move(cmd));
}

MongoCommandAwaitable AsyncMongoClient::insert_many(std::string database,
                                                    std::string collection,
                                                    std::vector<MongoDocument> documents,
                                                    bool ordered)
{
    if (collection.empty()) {
        return immediate_command_error(MongoError(MongoErrorType::kInvalidParam,
                                                  "collection name must not be empty"));
    }
    if (documents.empty()) {
        return immediate_command_error(MongoError(MongoErrorType::kInvalidParam,
                                                  "insert_many requires at least one document"));
    }
    MongoArray array;
    for (auto& doc : documents) {
        array.append(std::move(doc));
    }

    MongoDocument cmd;
    cmd.append("insert", std::move(collection));
    cmd.append("documents", std::move(array));
    cmd.append("ordered", ordered);
    return command(std::move(database), std::move(cmd));
}

MongoCommandAwaitable AsyncMongoClient::update_one(std::string database,
                                                   std::string collection,
                                                   MongoDocument filter,
                                                   MongoDocument update,
                                                   bool upsert)
{
    if (collection.empty()) {
        return immediate_command_error(MongoError(MongoErrorType::kInvalidParam,
                                                  "collection name must not be empty"));
    }
    return command(std::move(database),
                   build_update_command(std::move(collection),
                                        std::move(filter),
                                        std::move(update),
                                        false,
                                        upsert));
}

MongoCommandAwaitable AsyncMongoClient::update_many(std::string database,
                                                    std::string collection,
                                                    MongoDocument filter,
                                                    MongoDocument update,
                                                    bool upsert)
{
    if (collection.empty()) {
        return immediate_command_error(MongoError(MongoErrorType::kInvalidParam,
                                                  "collection name must not be empty"));
    }
    return command(std::move(database),
                   build_update_command(std::move(collection),
                                        std::move(filter),
                                        std::move(update),
                                        true,
                                        upsert));
}

MongoCommandAwaitable AsyncMongoClient::delete_one(std::string database,
                                                   std::string collection,
                                                   MongoDocument filter)
{
    if (collection.empty()) {
        return immediate_command_error(MongoError(MongoErrorType::kInvalidParam,
                                                  "collection name must not be empty"));
    }
    return command(std::move(database),
                   build_delete_command(std::move(collection), std::move(filter), int32_t(1)));
}

MongoCommandAwaitable AsyncMongoClient::delete_many(std::string database,
                                                    std::string collection,
                                                    MongoDocument filter)
{
    if (collection.empty()) {
        return immediate_command_error(MongoError(MongoErrorType::kInvalidParam,
                                                  "collection name must not be empty"));
    }
    return command(std::move(database),
                   build_delete_command(std::move(collection), std::move(filter), int32_t(0)));
}

MongoCommandAwaitable AsyncMongoClient::get_more(std::string database,
                                                 std::string collection,
                                                 int64_t cursor_id,
                                                 std::optional<int32_t> batch_size)
{
    if (collection.empty()) {
        return immediate_command_error(MongoError(MongoErrorType::kInvalidParam,
                                                  "collection name must not be empty"));
    }
    if (cursor_id <= 0) {
        return immediate_command_error(MongoError(MongoErrorType::kInvalidParam,
                                                  "get_more requires a positive cursor id"));
    }
    MongoDocument cmd;
    cmd.append("getMore", cursor_id);
    cmd.append("collection", std::move(collection));
    if (batch_size.has_value()) {
        cmd.append("batchSize", *batch_size);
    }
    return command(std::move(database), std::move(cmd));
}

MongoCommandAwaitable AsyncMongoClient::kill_cursors(std::string database,
                                                     std::string collection,
                                                     std::vector<int64_t> cursor_ids)
{
    if (collection.empty()) {
        return immediate_command_error(MongoError(MongoErrorType::kInvalidParam,
                                                  "collection name must not be empty"));
    }
    if (cursor_ids.empty()) {
        return immediate_command_error(MongoError(MongoErrorType::kInvalidParam,
                                                  "kill_cursors requires at least one cursor id"));
    }
    MongoArray cursors;
    for (int64_t id : cursor_ids) {
        cursors.append(id);
    }
    MongoDocument cmd;
    cmd.append("killCursors", std::move(collection));
    cmd.append("cursors", std::move(cursors));
    return command(std::move(database), std::move(cmd));
}

MongoPipelineAwaitable AsyncMongoClient::pipeline(std::string database,
                                                  std::span<const MongoDocument> commands)
{
    return AsyncMongoClientInternals::pipeline(*this, std::move(database), commands);
}

} // namespace galay::mongo
