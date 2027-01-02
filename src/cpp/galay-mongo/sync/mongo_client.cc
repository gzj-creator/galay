#include "mongo_client.h"

#include "../base/wire_codec.h"
#include "../protoc/scram_sha256.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <limits>
#include <new>
#include <optional>
#include <thread>
#include <vector>

namespace galay::mongo
{

namespace
{

struct MongoServerCandidate
{
    MongoEndpoint endpoint;
    std::chrono::steady_clock::duration round_trip_time{};
    bool primary = false;
    bool secondary = false;
};

std::optional<MongoEndpoint> parse_advertised_endpoint(const std::string& text)
{
    if (text.empty()) {
        return std::nullopt;
    }

    std::string host;
    const char* port_begin = nullptr;
    const char* port_end = text.data() + text.size();

    if (text.front() == '[') {
        const size_t close_bracket = text.find(']');
        if (close_bracket == std::string::npos ||
            close_bracket <= 1 ||
            close_bracket + 2 >= text.size() ||
            text[close_bracket + 1] != ':') {
            return std::nullopt;
        }
        host = text.substr(1, close_bracket - 1);
        if (host.find('[') != std::string::npos || host.find(']') != std::string::npos) {
            return std::nullopt;
        }
        port_begin = text.data() + close_bracket + 2;
    } else {
        const size_t colon = text.rfind(':');
        if (colon == std::string::npos ||
            colon == 0 ||
            colon + 1 >= text.size() ||
            text.find(':') != colon) {
            return std::nullopt;
        }
        host = text.substr(0, colon);
        port_begin = text.data() + colon + 1;
    }

    uint32_t port = 0;
    const auto parsed = std::from_chars(port_begin, port_end, port);
    if (parsed.ec != std::errc{} || parsed.ptr != port_end || port == 0 || port > 65535) {
        return std::nullopt;
    }

    MongoEndpoint endpoint;
    endpoint.host = std::move(host);
    endpoint.port = static_cast<uint16_t>(port);
    return endpoint;
}

constexpr size_t kMaxDiscoveredEndpoints = 128;

void append_endpoint_if_missing(std::vector<MongoEndpoint>& endpoints, MongoEndpoint endpoint)
{
    if (endpoints.size() >= kMaxDiscoveredEndpoints) {
        return;
    }
    const auto duplicate = std::find_if(
        endpoints.begin(),
        endpoints.end(),
        [&endpoint](const MongoEndpoint& current) {
            return current.host == endpoint.host && current.port == endpoint.port;
        });
    if (duplicate == endpoints.end()) {
        endpoints.push_back(std::move(endpoint));
    }
}

void append_advertised_endpoints(const MongoDocument& hello,
                               std::vector<MongoEndpoint>& endpoints)
{
    const auto append_text = [&endpoints](const std::string& text) {
        auto endpoint = parse_advertised_endpoint(text);
        if (endpoint) {
            append_endpoint_if_missing(endpoints, std::move(*endpoint));
        }
    };

    if (const MongoValue* hosts = hello.find("hosts"); hosts != nullptr && hosts->is_array()) {
        for (const auto& host : hosts->to_array().values()) {
            if (host.is_string()) {
                append_text(host.to_string());
            }
        }
    }
    if (const MongoValue* passives = hello.find("passives");
        passives != nullptr && passives->is_array()) {
        for (const auto& host : passives->to_array().values()) {
            if (host.is_string()) {
                append_text(host.to_string());
            }
        }
    }

    const std::string primary = hello.get_string("primary");
    if (!primary.empty()) {
        append_text(primary);
    }
}

bool server_matches_preference(const MongoServerCandidate& candidate,
                             MongoReadPreference preference)
{
    switch (preference) {
    case MongoReadPreference::kPrimary:
        return candidate.primary;
    case MongoReadPreference::kPrimaryPreferred:
    case MongoReadPreference::kSecondaryPreferred:
    case MongoReadPreference::kNearest:
        return candidate.primary || candidate.secondary;
    case MongoReadPreference::kSecondary:
        return candidate.secondary;
    }
    return false;
}

const MongoServerCandidate* select_server(
    const std::vector<MongoServerCandidate>& candidates,
    MongoReadPreference preference)
{
    const auto fastest = [&candidates](bool primary, bool secondary) {
        const MongoServerCandidate* selected = nullptr;
        for (const auto& candidate : candidates) {
            if ((primary && candidate.primary) || (secondary && candidate.secondary)) {
                if (selected == nullptr ||
                    candidate.round_trip_time < selected->round_trip_time) {
                    selected = &candidate;
                }
            }
        }
        return selected;
    };

    switch (preference) {
    case MongoReadPreference::kPrimary:
        return fastest(true, false);
    case MongoReadPreference::kPrimaryPreferred:
        if (const auto* primary = fastest(true, false); primary != nullptr) {
            return primary;
        }
        return fastest(false, true);
    case MongoReadPreference::kSecondary:
        return fastest(false, true);
    case MongoReadPreference::kSecondaryPreferred:
        if (const auto* secondary = fastest(false, true); secondary != nullptr) {
            return secondary;
        }
        return fastest(true, false);
    case MongoReadPreference::kNearest:
        return fastest(true, true);
    }
    return nullptr;
}

uint32_t clamp_connect_timeout_to_deadline(uint32_t configured_timeout_ms,
                                           std::chrono::steady_clock::time_point now,
                                           std::chrono::steady_clock::time_point deadline) noexcept
{
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
    const auto remaining_count = std::max<int64_t>(1, remaining.count());
    if (configured_timeout_ms == 0) {
        return static_cast<uint32_t>(
            std::min<int64_t>(remaining_count, std::numeric_limits<uint32_t>::max()));
    }
    return static_cast<uint32_t>(
        std::min<int64_t>(configured_timeout_ms, remaining_count));
}

} // namespace

MongoClient::MongoClient() = default;

MongoClient::~MongoClient()
{
    close();
}

MongoClient::MongoClient(MongoClient&& other) noexcept
    : m_connection(std::move(other.m_connection))
    , m_config(std::move(other.m_config))
    , m_send_buffer(std::move(other.m_send_buffer))
    , m_next_request_id(other.m_next_request_id)
    , m_last_server_request_id(other.m_last_server_request_id)
{
    other.m_next_request_id = 1;
    other.m_last_server_request_id = 0;
}

MongoClient& MongoClient::operator=(MongoClient&& other) noexcept
{
    if (this != &other) {
        close();
        m_connection = std::move(other.m_connection);
        m_config = std::move(other.m_config);
        m_send_buffer = std::move(other.m_send_buffer);
        m_next_request_id = other.m_next_request_id;
        m_last_server_request_id = other.m_last_server_request_id;
        other.m_next_request_id = 1;
        other.m_last_server_request_id = 0;
    }
    return *this;
}

MongoVoidResult MongoClient::connect(const MongoConfig& config)
{
    try {
        const auto connect_and_hello = [this](const MongoConfig& candidate) -> MongoResult {
            m_config = candidate;
            const auto conn_options = protocol::Connection::ConnectOptions::from_mongo_config(candidate);
            auto connected = m_connection.connect(conn_options);
            if (!connected) {
                return std::unexpected(connected.error());
            }

            m_next_request_id = 1;
            MongoDocument hello;
            hello.append("hello", int32_t(1));
            hello.append("helloOk", true);
            hello.append("client", detail::build_mongo_client_metadata(candidate.app_name));
            const std::string hello_db = candidate.hello_database.empty()
                ? "admin"
                : candidate.hello_database;
            return run_command_request(hello_db, hello, true);
        };

        const bool topology_requested =
            !config.seeds.empty() ||
            !config.topology.replica_set_name.empty() ||
            config.topology.read_preference != MongoReadPreference::kPrimary;
        if (!topology_requested) {
            auto hello_result = connect_and_hello(config);
            if (!hello_result) {
                close();
                return std::unexpected(hello_result.error());
            }

            auto auth_result = authenticate_if_needed(config);
            if (!auth_result) {
                close();
                return auth_result;
            }
            return {};
        }

        std::vector<MongoEndpoint> endpoints = config.seeds;
        if (endpoints.empty()) {
            endpoints.push_back({config.host, config.port});
        }

        const auto timeout = std::max(config.topology.server_selection_timeout,
                                      std::chrono::milliseconds(0));
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        std::optional<MongoError> last_error;
        bool first_scan = true;

        while (first_scan || std::chrono::steady_clock::now() < deadline) {
            first_scan = false;
            std::vector<MongoServerCandidate> candidates;

            for (size_t index = 0; index < endpoints.size(); ++index) {
                const auto now = std::chrono::steady_clock::now();
                if (timeout > std::chrono::milliseconds(0) && now >= deadline) {
                    break;
                }

                MongoConfig candidate_config = config;
                candidate_config.host = endpoints[index].host;
                candidate_config.port = endpoints[index].port;

                if (timeout > std::chrono::milliseconds(0)) {
                    candidate_config.connect_timeout_ms = clamp_connect_timeout_to_deadline(
                        candidate_config.connect_timeout_ms, now, deadline);
                }

                const auto started = std::chrono::steady_clock::now();
                auto hello_result = connect_and_hello(candidate_config);
                const auto round_trip_time = std::chrono::steady_clock::now() - started;
                if (!hello_result) {
                    last_error = hello_result.error();
                    close();
                    continue;
                }

                const MongoDocument& hello = hello_result->document();
                const std::string set_name = hello.get_string("setName");
                if (!config.topology.replica_set_name.empty() &&
                    set_name != config.topology.replica_set_name) {
                    last_error = MongoError(
                        MongoErrorType::kServer,
                        "Replica set mismatch for " + candidate_config.host + ":" +
                            std::to_string(candidate_config.port));
                    close();
                    continue;
                }

                append_advertised_endpoints(hello, endpoints);

                MongoServerCandidate candidate;
                candidate.endpoint = endpoints[index];
                candidate.round_trip_time = round_trip_time;
                candidate.primary = hello.get_bool("isWritablePrimary", false) ||
                                    hello.get_bool("ismaster", false);
                candidate.secondary = hello.get_bool("secondary", false);
                if (candidate.primary || candidate.secondary) {
                    candidates.push_back(std::move(candidate));
                }
                close();
            }

            const MongoServerCandidate* selected =
                select_server(candidates, config.topology.read_preference);
            if (selected != nullptr) {
                const auto now = std::chrono::steady_clock::now();
                if (timeout > std::chrono::milliseconds(0) && now >= deadline) {
                    break;
                }
                MongoConfig selected_config = config;
                selected_config.host = selected->endpoint.host;
                selected_config.port = selected->endpoint.port;
                if (timeout > std::chrono::milliseconds(0)) {
                    selected_config.connect_timeout_ms = clamp_connect_timeout_to_deadline(
                        selected_config.connect_timeout_ms, now, deadline);
                }

                auto hello_result = connect_and_hello(selected_config);
                if (hello_result) {
                    const MongoDocument& hello = hello_result->document();
                    const std::string set_name = hello.get_string("setName");
                    MongoServerCandidate confirmed;
                    confirmed.endpoint = selected->endpoint;
                    confirmed.primary = hello.get_bool("isWritablePrimary", false) ||
                                        hello.get_bool("ismaster", false);
                    confirmed.secondary = hello.get_bool("secondary", false);

                    const bool set_matches = config.topology.replica_set_name.empty() ||
                        set_name == config.topology.replica_set_name;
                    if (set_matches &&
                        server_matches_preference(confirmed, config.topology.read_preference)) {
                        auto auth_result = authenticate_if_needed(selected_config);
                        if (!auth_result) {
                            close();
                            return auth_result;
                        }
                        m_config.connect_timeout_ms = config.connect_timeout_ms;
                        m_connection.set_op_timeout_ms(config.connect_timeout_ms);
                        return {};
                    }

                    last_error = MongoError(MongoErrorType::kServer,
                                            "Selected MongoDB server changed role or replica set");
                } else {
                    last_error = hello_result.error();
                }
                close();
            }

            if (std::chrono::steady_clock::now() >= deadline) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }

        std::string message = "MongoDB server selection timed out";
        if (last_error) {
            message += ": " + last_error->message();
        }
        return std::unexpected(MongoError(MongoErrorType::kTimeout, std::move(message)));
    } catch (const std::bad_alloc&) {
        close();
        return std::unexpected(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        close();
        return std::unexpected(detail::make_exception_mongo_error(e));
    } catch (...) {
        close();
        return std::unexpected(detail::make_unknown_mongo_error());
    }
}

MongoVoidResult MongoClient::connect(const std::string& host,
                                      uint16_t port,
                                      const std::string& database)
{
    try {
        MongoConfig config = MongoConfig::create(host, port, database);
        return connect(config);
    } catch (const std::bad_alloc&) {
        close();
        return std::unexpected(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        close();
        return std::unexpected(detail::make_exception_mongo_error(e));
    } catch (...) {
        close();
        return std::unexpected(detail::make_unknown_mongo_error());
    }
}

MongoResult MongoClient::command(const std::string& database, const MongoDocument& command)
{
    try {
        return run_command_request(database, command, true);
    } catch (const std::bad_alloc&) {
        return std::unexpected(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return std::unexpected(detail::make_exception_mongo_error(e));
    } catch (...) {
        return std::unexpected(detail::make_unknown_mongo_error());
    }
}

MongoVoidResult MongoClient::send_more_to_come(const std::string& database,
                                               const MongoDocument& command)
{
    try {
        if (!m_connection.is_connected()) {
            return std::unexpected(MongoError(MongoErrorType::kConnectionClosed, "Not connected"));
        }
        if (database.empty() && !command.has("$db")) {
            return std::unexpected(MongoError(MongoErrorType::kInvalidParam,
                                              "database name must not be empty"));
        }

        const int32_t request_id = detail::allocate_request_id_block(m_next_request_id);

        m_send_buffer.clear();
        auto encoded = protocol::MongoProtocol::append_op_msg_with_database(
            m_send_buffer,
            request_id,
            command,
            database,
            protocol::kOpMsgFlagMoreToCome);
        if (!encoded) {
            return std::unexpected(MongoError(MongoErrorType::kInvalidParam, encoded.error()));
        }

        return m_connection.send(m_send_buffer);
    } catch (const std::bad_alloc&) {
        return std::unexpected(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return std::unexpected(detail::make_exception_mongo_error(e));
    } catch (...) {
        return std::unexpected(detail::make_unknown_mongo_error());
    }
}

MongoResult MongoClient::recv_reply(bool check_ok)
{
    try {
        if (!m_connection.is_connected()) {
            return std::unexpected(MongoError(MongoErrorType::kConnectionClosed, "Not connected"));
        }

        auto message = m_connection.recv_message();
        if (!message) {
            return std::unexpected(message.error());
        }

        if (m_last_server_request_id > 0 &&
            message->header.response_to != 0 &&
            message->header.response_to != m_last_server_request_id) {
            close();
            return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                              "Unexpected continuation responseTo: " +
                                                  std::to_string(message->header.response_to)));
        }
        m_last_server_request_id = message->header.request_id;

        MongoReply reply(std::move(message->body), message->flags);
        if (check_ok && !reply.ok()) {
            return std::unexpected(MongoError(MongoErrorType::kServer,
                                              reply.error_code(),
                                              reply.error_message().empty()
                                                  ? "Mongo command failed"
                                                  : reply.error_message()));
        }
        return std::move(reply);
    } catch (const std::bad_alloc&) {
        return std::unexpected(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return std::unexpected(detail::make_exception_mongo_error(e));
    } catch (...) {
        return std::unexpected(detail::make_unknown_mongo_error());
    }
}

MongoResult MongoClient::ping(const std::string& database)
{
    try {
        MongoDocument command;
        command.append("ping", int32_t(1));
        return run_command_request(database, command, true);
    } catch (const std::bad_alloc&) {
        return std::unexpected(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return std::unexpected(detail::make_exception_mongo_error(e));
    } catch (...) {
        return std::unexpected(detail::make_unknown_mongo_error());
    }
}

MongoResult MongoClient::find_one(const std::string& database,
                                  const std::string& collection,
                                  const MongoDocument& filter,
                                  const MongoDocument& projection)
{
    try {
        if (collection.empty()) {
            return std::unexpected(MongoError(MongoErrorType::kInvalidParam,
                                              "collection name must not be empty"));
        }
        MongoDocument command;
        command.append("find", collection);
        command.append("filter", filter.clone());
        command.append("limit", int32_t(1));
        if (!projection.empty()) {
            command.append("projection", projection.clone());
        }
        return run_command_request(database, command, true);
    } catch (const std::bad_alloc&) {
        return std::unexpected(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return std::unexpected(detail::make_exception_mongo_error(e));
    } catch (...) {
        return std::unexpected(detail::make_unknown_mongo_error());
    }
}

MongoResult MongoClient::insert_one(const std::string& database,
                                    const std::string& collection,
                                    const MongoDocument& document)
{
    try {
        if (collection.empty()) {
            return std::unexpected(MongoError(MongoErrorType::kInvalidParam,
                                              "collection name must not be empty"));
        }
        MongoArray documents;
        documents.append(document.clone());

        MongoDocument command;
        command.append("insert", collection);
        command.append("documents", std::move(documents));
        command.append("ordered", true);
        return run_command_request(database, command, true);
    } catch (const std::bad_alloc&) {
        return std::unexpected(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return std::unexpected(detail::make_exception_mongo_error(e));
    } catch (...) {
        return std::unexpected(detail::make_unknown_mongo_error());
    }
}

MongoResult MongoClient::update_one(const std::string& database,
                                    const std::string& collection,
                                    const MongoDocument& filter,
                                    const MongoDocument& update,
                                    bool upsert)
{
    try {
        if (collection.empty()) {
            return std::unexpected(MongoError(MongoErrorType::kInvalidParam,
                                              "collection name must not be empty"));
        }
        MongoDocument update_item;
        update_item.append("q", filter.clone());
        update_item.append("u", update.clone());
        update_item.append("multi", false);
        update_item.append("upsert", upsert);

        MongoArray updates;
        updates.append(std::move(update_item));

        MongoDocument command;
        command.append("update", collection);
        command.append("updates", std::move(updates));
        command.append("ordered", true);
        return run_command_request(database, command, true);
    } catch (const std::bad_alloc&) {
        return std::unexpected(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return std::unexpected(detail::make_exception_mongo_error(e));
    } catch (...) {
        return std::unexpected(detail::make_unknown_mongo_error());
    }
}

MongoResult MongoClient::delete_one(const std::string& database,
                                    const std::string& collection,
                                    const MongoDocument& filter)
{
    try {
        if (collection.empty()) {
            return std::unexpected(MongoError(MongoErrorType::kInvalidParam,
                                              "collection name must not be empty"));
        }
        MongoDocument delete_item;
        delete_item.append("q", filter.clone());
        delete_item.append("limit", int32_t(1));

        MongoArray deletes;
        deletes.append(std::move(delete_item));

        MongoDocument command;
        command.append("delete", collection);
        command.append("deletes", std::move(deletes));
        command.append("ordered", true);
        return run_command_request(database, command, true);
    } catch (const std::bad_alloc&) {
        return std::unexpected(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return std::unexpected(detail::make_exception_mongo_error(e));
    } catch (...) {
        return std::unexpected(detail::make_unknown_mongo_error());
    }
}

void MongoClient::close()
{
    try {
        m_last_server_request_id = 0;
        m_connection.disconnect();
    } catch (...) {
        m_last_server_request_id = 0;
    }
}

MongoResult MongoClient::run_command_request(const std::string& database,
                                           const MongoDocument& command,
                                           bool check_ok)
{
    if (!m_connection.is_connected()) {
        return std::unexpected(MongoError(MongoErrorType::kConnectionClosed, "Not connected"));
    }
    if (database.empty() && !command.has("$db")) {
        return std::unexpected(MongoError(MongoErrorType::kInvalidParam,
                                          "database name must not be empty"));
    }

    const int32_t request_id = detail::allocate_request_id_block(m_next_request_id);

    m_send_buffer.clear();
    auto encoded = protocol::MongoProtocol::append_op_msg_with_database(
        m_send_buffer,
        request_id,
        command,
        database);
    if (!encoded) {
        return std::unexpected(MongoError(MongoErrorType::kInvalidParam, encoded.error()));
    }

    auto sent = m_connection.send(m_send_buffer);
    if (!sent) {
        return std::unexpected(sent.error());
    }

    auto message = m_connection.recv_message();
    if (!message) {
        return std::unexpected(message.error());
    }

    if (message->header.response_to != request_id) {
        close();
        return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                          "Unexpected responseTo: " +
                                          std::to_string(message->header.response_to) +
                                          ", expected " + std::to_string(request_id)));
    }
    m_last_server_request_id = message->header.request_id;

    MongoReply reply(std::move(message->body), message->flags);
    if (check_ok && !reply.ok()) {
        return std::unexpected(MongoError(MongoErrorType::kServer,
                                          reply.error_code(),
                                          reply.error_message().empty()
                                              ? "Mongo command failed"
                                              : reply.error_message()));
    }

    return std::move(reply);
}

MongoVoidResult MongoClient::authenticate_if_needed(const MongoConfig& config)
{
    if (config.username.empty() && config.password.empty()) {
        return {};
    }

    if (config.username.empty() || config.password.empty()) {
        return std::unexpected(MongoError(MongoErrorType::kInvalidParam,
                                          "Both username and password are required for authentication"));
    }

    return authenticate_scram_sha256(config);
}

MongoVoidResult MongoClient::authenticate_scram_sha256(const MongoConfig& config)
{
    const std::string auth_db =
        !config.auth_database.empty() ? config.auth_database :
        (!config.database.empty() ? config.database : "admin");

    detail::MongoScramConversation scram;
    auto sasl_start = scram.build_sasl_start(config.username, auth_db, false);
    if (!sasl_start) {
        return std::unexpected(sasl_start.error());
    }

    auto start_reply = run_command_request(auth_db, *sasl_start, true);
    if (!start_reply) {
        return std::unexpected(MongoError(MongoErrorType::kAuth, start_reply.error().message()));
    }

    auto parsed = scram.parse_server_first(start_reply->document());
    if (!parsed) {
        return std::unexpected(parsed.error());
    }

    auto derived_keys = detail::derive_or_lookup_mongo_scram_keys_sync(
        config.password, parsed->salt, parsed->iterations);
    if (!derived_keys) {
        return std::unexpected(derived_keys.error());
    }

    auto sasl_continue = scram.build_sasl_continue(*parsed, *derived_keys, auth_db, false);
    if (!sasl_continue) {
        return std::unexpected(sasl_continue.error());
    }

    auto continue_reply = run_command_request(auth_db, *sasl_continue, true);
    if (!continue_reply) {
        return std::unexpected(MongoError(MongoErrorType::kAuth, continue_reply.error().message()));
    }

    auto next_doc = scram.verify_sasl_continue_reply(
        continue_reply->document(), auth_db, false);
    if (!next_doc) {
        return std::unexpected(next_doc.error());
    }
    if (next_doc->has_value()) {
        auto final_reply = run_command_request(auth_db, **next_doc, true);
        if (!final_reply) {
            return std::unexpected(MongoError(MongoErrorType::kAuth, final_reply.error().message()));
        }
        return detail::MongoScramConversation::verify_sasl_final_reply(final_reply->document());
    }
    return {};
}

} // namespace galay::mongo
