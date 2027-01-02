#include "mongo_uri.h"
#include "wire_codec.h"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <new>
#include <string>
#include <string_view>

namespace galay::mongo
{
namespace
{

constexpr std::string_view kMongoScheme = "mongodb://";

std::unexpected<MongoError> invalid_param(std::string message)
{
    return std::unexpected(MongoError(MongoErrorType::kInvalidParam, std::move(message)));
}

std::unexpected<MongoError> unsupported(std::string message)
{
    return std::unexpected(MongoError(MongoErrorType::kUnsupported, std::move(message)));
}

bool is_digits(std::string_view text)
{
    return !text.empty() &&
           std::all_of(text.begin(), text.end(), [](unsigned char ch) {
               return std::isdigit(ch) != 0;
           });
}

std::expected<uint16_t, MongoError> parse_port(std::string_view text)
{
    if (!is_digits(text)) {
        return invalid_param("malformed port");
    }

    uint32_t value = 0;
    const auto* first = text.data();
    const auto* last = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(first, last, value);
    if (ec != std::errc() || ptr != last || value == 0 || value > 65535) {
        return invalid_param("port out of range");
    }
    return static_cast<uint16_t>(value);
}

std::expected<MongoEndpoint, MongoError> parse_endpoint(std::string_view text)
{
    if (text.empty()) {
        return invalid_param("empty seed");
    }

    MongoEndpoint endpoint;
    if (text.starts_with('[')) {
        const size_t closing = text.find(']');
        if (closing == std::string_view::npos || closing == 1) {
            return invalid_param("malformed IPv6 seed");
        }
        const std::string_view ipv6_host = text.substr(1, closing - 1);
        if (ipv6_host.find('[') != std::string_view::npos ||
            ipv6_host.find(':') == std::string_view::npos) {
            return invalid_param("malformed IPv6 seed");
        }
        endpoint.host = std::string(ipv6_host);
        const std::string_view after_bracket = text.substr(closing + 1);
        if (after_bracket.empty()) {
            endpoint.port = MongoConfig::kDefaultPort;
        } else if (after_bracket.starts_with(':')) {
            const std::string_view port_text = after_bracket.substr(1);
            if (port_text.empty()) {
                return invalid_param("malformed seed");
            }
            auto port = parse_port(port_text);
            if (!port) {
                return std::unexpected(port.error());
            }
            endpoint.port = *port;
        } else {
            return invalid_param("malformed IPv6 seed");
        }
        return endpoint;
    }

    if (text.find(']') != std::string_view::npos) {
        return invalid_param("malformed seed");
    }

    const auto first_colon = text.find(':');
    const auto colon = text.rfind(':');
    if (first_colon != colon) {
        return invalid_param("IPv6 host must be enclosed in brackets");
    }
    if (colon == std::string_view::npos) {
        endpoint.host = std::string(text);
        endpoint.port = MongoConfig::kDefaultPort;
    } else {
        if (colon == 0 || colon + 1 >= text.size()) {
            return invalid_param("malformed seed");
        }
        endpoint.host = std::string(text.substr(0, colon));
        auto port = parse_port(text.substr(colon + 1));
        if (!port) {
            return std::unexpected(port.error());
        }
        endpoint.port = *port;
    }

    if (endpoint.host.empty()) {
        return invalid_param("empty seed host");
    }
    return endpoint;
}

std::expected<std::vector<MongoEndpoint>, MongoError> parse_seeds(std::string_view authority)
{
    if (authority.empty()) {
        return invalid_param("empty seed list");
    }

    std::vector<MongoEndpoint> seeds;
    size_t begin = 0;
    while (begin <= authority.size()) {
        const size_t comma = authority.find(',', begin);
        const auto token = authority.substr(
            begin,
            comma == std::string_view::npos ? std::string_view::npos : comma - begin);
        auto endpoint = parse_endpoint(token);
        if (!endpoint) {
            return std::unexpected(endpoint.error());
        }
        seeds.push_back(std::move(*endpoint));
        if (comma == std::string_view::npos) {
            break;
        }
        begin = comma + 1;
    }

    if (seeds.empty()) {
        return invalid_param("empty seed list");
    }
    return seeds;
}

std::expected<MongoReadPreference, MongoError> parse_read_preference(std::string_view value)
{
    if (value == "primary") {
        return MongoReadPreference::kPrimary;
    }
    if (value == "primaryPreferred") {
        return MongoReadPreference::kPrimaryPreferred;
    }
    if (value == "secondary") {
        return MongoReadPreference::kSecondary;
    }
    if (value == "secondaryPreferred") {
        return MongoReadPreference::kSecondaryPreferred;
    }
    if (value == "nearest") {
        return MongoReadPreference::kNearest;
    }
    return invalid_param("unsupported readPreference");
}

std::expected<uint32_t, MongoError> parse_uint32(std::string_view value, std::string_view name)
{
    if (!is_digits(value)) {
        return invalid_param(std::string(name) + " must be numeric");
    }

    uint32_t parsed = 0;
    const auto* first = value.data();
    const auto* last = value.data() + value.size();
    const auto [ptr, ec] = std::from_chars(first, last, parsed);
    if (ec != std::errc() || ptr != last) {
        return invalid_param(std::string(name) + " out of range");
    }
    return parsed;
}

bool is_tls_option(std::string_view key)
{
    return key == "tls" || key == "ssl" || key == "tlsCAFile" ||
           key == "tlsCertificateKeyFile" || key == "tlsAllowInvalidCertificates" ||
           key == "tlsAllowInvalidHostnames";
}

std::expected<std::string, MongoError> percent_decode(std::string_view input, std::string_view field_name)
{
    std::string out;
    out.reserve(input.size());
    for (size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '\0') {
            return invalid_param("embedded NUL byte in URI " + std::string(field_name));
        }
        if (input[i] != '%') {
            out.push_back(input[i]);
            continue;
        }
        if (i + 2 >= input.size()) {
            return invalid_param("truncated percent-encoding in URI " + std::string(field_name));
        }
        const int hi = detail::decode_hex_nibble(input[i + 1]);
        const int lo = detail::decode_hex_nibble(input[i + 2]);
        if (hi < 0 || lo < 0) {
            return invalid_param("invalid percent-encoding in URI " + std::string(field_name));
        }
        const unsigned char decoded = static_cast<unsigned char>((hi << 4) | lo);
        if (decoded == 0) {
            return invalid_param("embedded NUL byte in URI " + std::string(field_name));
        }
        out.push_back(static_cast<char>(decoded));
        i += 2;
    }
    return out;
}

std::expected<void, MongoError> apply_query_option(MongoConfig& cfg,
                                                 std::string_view key,
                                                 std::string_view value)
{
    if (key.empty()) {
        return invalid_param("empty URI option");
    }

    if (is_tls_option(key)) {
        return unsupported("TLS URI options are not supported yet");
    }

    if (key == "replicaSet") {
        cfg.topology.replica_set_name = std::string(value);
        return {};
    }
    if (key == "authSource") {
        if (value.empty()) {
            return invalid_param("authSource cannot be empty");
        }
        cfg.auth_database = std::string(value);
        return {};
    }
    if (key == "readPreference") {
        auto read_preference = parse_read_preference(value);
        if (!read_preference) {
            return std::unexpected(read_preference.error());
        }
        cfg.topology.read_preference = *read_preference;
        return {};
    }
    if (key == "serverSelectionTimeoutMS") {
        auto timeout = parse_uint32(value, key);
        if (!timeout) {
            return std::unexpected(timeout.error());
        }
        cfg.topology.server_selection_timeout = std::chrono::milliseconds(*timeout);
        return {};
    }
    if (key == "connectTimeoutMS") {
        auto timeout = parse_uint32(value, key);
        if (!timeout) {
            return std::unexpected(timeout.error());
        }
        cfg.connect_timeout_ms = *timeout;
        return {};
    }
    if (key == "appName") {
        cfg.app_name = std::string(value);
        return {};
    }

    return invalid_param("unsupported URI option: " + std::string(key));
}

std::expected<void, MongoError> apply_query(MongoConfig& cfg, std::string_view query)
{
    size_t begin = 0;
    while (begin < query.size()) {
        const size_t amp = query.find('&', begin);
        const auto pair = query.substr(
            begin,
            amp == std::string_view::npos ? std::string_view::npos : amp - begin);
        if (pair.empty()) {
            return invalid_param("empty URI query parameter");
        }
        const size_t eq = pair.find('=');
        if (eq == std::string_view::npos) {
            return invalid_param("URI option missing '='");
        }

        auto decoded_key = percent_decode(pair.substr(0, eq), "query key");
        if (!decoded_key) {
            return std::unexpected(decoded_key.error());
        }
        auto decoded_val = percent_decode(pair.substr(eq + 1), "query value");
        if (!decoded_val) {
            return std::unexpected(decoded_val.error());
        }
        auto applied = apply_query_option(cfg, *decoded_key, *decoded_val);
        if (!applied) {
            return applied;
        }

        if (amp == std::string_view::npos) {
            break;
        }
        if (amp + 1 == query.size()) {
            return invalid_param("trailing '&' in URI query");
        }
        begin = amp + 1;
    }
    return {};
}

} // namespace

std::expected<MongoConfig, MongoError> parse_mongo_uri(std::string_view uri)
{
    try {
        if (uri.find('\0') != std::string_view::npos) {
            return invalid_param("URI must not contain embedded NUL bytes");
        }
        if (!uri.starts_with(kMongoScheme)) {
            return invalid_param("URI scheme must be mongodb://");
        }

        MongoConfig cfg;
        std::string_view rest = uri.substr(kMongoScheme.size());
        const size_t query_pos = rest.find('?');
        const std::string_view before_query =
            query_pos == std::string_view::npos ? rest : rest.substr(0, query_pos);
        const std::string_view query =
            query_pos == std::string_view::npos ? std::string_view{} : rest.substr(query_pos + 1);

        const size_t slash = before_query.find('/');
        std::string_view authority =
            slash == std::string_view::npos ? before_query : before_query.substr(0, slash);
        const std::string_view database =
            slash == std::string_view::npos ? std::string_view{} : before_query.substr(slash + 1);

        const size_t at = authority.rfind('@');
        if (at != std::string_view::npos) {
            const std::string_view credential = authority.substr(0, at);
            if (credential.find('@') != std::string_view::npos) {
                return invalid_param("unescaped '@' in URI credentials");
            }
            const size_t colon = credential.find(':');
            if (colon == std::string_view::npos) {
                return invalid_param("URI credentials must be user:password");
            }
            auto decoded_user = percent_decode(credential.substr(0, colon), "username");
            if (!decoded_user) {
                return std::unexpected(decoded_user.error());
            }
            auto decoded_pass = percent_decode(credential.substr(colon + 1), "password");
            if (!decoded_pass) {
                return std::unexpected(decoded_pass.error());
            }
            if (decoded_user->empty() || decoded_pass->empty()) {
                return invalid_param("URI credentials must contain non-empty username and password");
            }
            cfg.username = std::move(*decoded_user);
            cfg.password = std::move(*decoded_pass);
            authority = authority.substr(at + 1);
        }

        auto seeds = parse_seeds(authority);
        if (!seeds) {
            return std::unexpected(seeds.error());
        }

        cfg.seeds = std::move(*seeds);
        cfg.host = cfg.seeds.front().host;
        cfg.port = cfg.seeds.front().port;

        if (!database.empty()) {
            if (database.find('/') != std::string_view::npos) {
                return invalid_param("URI database path must not contain '/'");
            }
            auto decoded_db = percent_decode(database, "database");
            if (!decoded_db) {
                return std::unexpected(decoded_db.error());
            }
            if (decoded_db->find('/') != std::string_view::npos) {
                return invalid_param("URI database name must not contain '/'");
            }
            cfg.database = std::move(*decoded_db);
            cfg.auth_database = cfg.database;
        }

        if (!query.empty()) {
            auto applied = apply_query(cfg, query);
            if (!applied) {
                return std::unexpected(applied.error());
            }
        }

        return cfg;
    } catch (const std::bad_alloc&) {
        return std::unexpected(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return std::unexpected(detail::make_exception_mongo_error(e));
    } catch (...) {
        return std::unexpected(detail::make_unknown_mongo_error());
    }
}

} // namespace galay::mongo
