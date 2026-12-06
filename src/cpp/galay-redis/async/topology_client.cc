#include "topology_client.h"
#include "../base/redis_log.h"
#include "../../galay-utils/system/system.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace galay::redis
{
    namespace
    {
        constexpr std::array<uint16_t, 256> make_crc16_table() noexcept
        {
            std::array<uint16_t, 256> table{};
            for (uint32_t byte = 0; byte < 256; ++byte) {
                uint16_t crc = static_cast<uint16_t>(byte << 8);
                for (int bit = 0; bit < 8; ++bit) {
                    crc = (crc & 0x8000u) != 0
                        ? static_cast<uint16_t>((crc << 1) ^ 0x1021u)
                        : static_cast<uint16_t>(crc << 1);
                }
                table[byte] = crc;
            }
            return table;
        }

        inline constexpr auto kCrc16Table = make_crc16_table();

        constexpr uint16_t compute_crc16(const uint8_t* data, size_t len) noexcept
        {
            uint16_t crc = 0;
            for (size_t i = 0; i < len; ++i) {
                crc = static_cast<uint16_t>(
                    (crc << 8) ^ kCrc16Table[static_cast<uint8_t>((crc >> 8) ^ data[i])]);
            }
            return crc;
        }

        constexpr std::string_view extract_hash_tag_view(std::string_view key) noexcept
        {
            const auto left = key.find('{');
            if (left == std::string_view::npos) {
                return key;
            }
            const auto right = key.find('}', left + 1);
            if (right == std::string_view::npos || right == left + 1) {
                return key;
            }
            return key.substr(left + 1, right - left - 1);
        }

        uint16_t compute_key_slot(std::string_view key) noexcept
        {
            const std::string_view hash_key = extract_hash_tag_view(key);
            return compute_crc16(reinterpret_cast<const uint8_t*>(hash_key.data()), hash_key.size()) & 0x3FFFu;
        }

        std::string value_to_string(const RedisValue& value)
        {
            if (value.is_string()) {
                return value.to_string();
            }
            if (value.is_status()) {
                return value.to_status();
            }
            if (value.is_integer()) {
                return std::to_string(value.to_integer());
            }
            return "";
        }

        bool parse_int32(std::string_view input, int32_t* out)
        {
            if (!out || input.empty()) {
                return false;
            }
            int32_t value = 0;
            const auto* begin = input.data();
            const auto* end = begin + input.size();
            const auto result = std::from_chars(begin, end, value);
            if (result.ec != std::errc() || result.ptr != end) {
                return false;
            }
            *out = value;
            return true;
        }

        std::string strip_ipv6_brackets(std::string_view host)
        {
            if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
                return std::string(host.substr(1, host.size() - 2));
            }
            return std::string(host);
        }

        std::optional<std::pair<std::string, int32_t>> parse_host_port(const std::string& host_port)
        {
            if (host_port.empty()) {
                return std::nullopt;
            }
            const auto at_pos = host_port.find('@');
            const std::string_view endpoint = (at_pos == std::string::npos)
                ? std::string_view(host_port)
                : std::string_view(host_port).substr(0, at_pos);
            if (endpoint.empty()) {
                return std::nullopt;
            }

            std::string_view host_view;
            std::string_view port_view;
            if (endpoint.front() == '[') {
                const auto close_bracket = endpoint.find(']');
                if (close_bracket == std::string_view::npos ||
                    close_bracket <= 1 ||
                    close_bracket + 2 >= endpoint.size() ||
                    endpoint[close_bracket + 1] != ':') {
                    return std::nullopt;
                }
                host_view = endpoint.substr(1, close_bracket - 1);
                if (host_view.find('[') != std::string_view::npos ||
                    host_view.find(']') != std::string_view::npos) {
                    return std::nullopt;
                }
                port_view = endpoint.substr(close_bracket + 2);
            } else {
                if (endpoint.find('[') != std::string_view::npos ||
                    endpoint.find(']') != std::string_view::npos) {
                    return std::nullopt;
                }
                const auto colon_pos = endpoint.rfind(':');
                if (colon_pos == std::string_view::npos ||
                    colon_pos == 0 ||
                    colon_pos + 1 >= endpoint.size()) {
                    return std::nullopt;
                }
                host_view = endpoint.substr(0, colon_pos);
                port_view = endpoint.substr(colon_pos + 1);
            }

            int32_t port = 0;
            if (!parse_int32(port_view, &port) || port <= 0 || port > 65535) {
                return std::nullopt;
            }
            return std::make_pair(std::string(host_view), port);
        }

        RedisEncodedCommand encode_command(std::string_view cmd,
                                           const std::vector<std::string>& args,
                                           size_t expected_replies = 1)
        {
            RedisCommandBuilder builder;
            return builder.command(cmd, args, expected_replies);
        }

        RedisConnectOperation connect_to_address(RedisClient<>* client, const RedisNodeAddress& address)
        {
            std::string target_ip = strip_ipv6_brackets(address.host);
            using galay::utils::System;
            if (!target_ip.empty() && System::check_address_type(target_ip) == System::AddressType::Domain) {
                std::string resolved = System::resolve_host_ipv4(target_ip);
                if (resolved.empty()) {
                    resolved = System::resolve_host_ipv6(target_ip);
                }
                if (!resolved.empty()) {
                    target_ip = std::move(resolved);
                }
            }
            RedisConnectOptions options;
            options.username = address.username;
            options.password = address.password;
            options.db_index = address.db_index;
            options.version = address.version;
            return client->connect(target_ip, address.port, std::move(options));
        }

#ifdef GALAY_SSL_FEATURE_ENABLED
        detail::RedissConnectOperation connect_to_address(RedissClient* client, const RedisNodeAddress& address)
        {
            RedisConnectOptions options;
            options.username = address.username;
            options.password = address.password;
            options.db_index = address.db_index;
            options.version = address.version;
            return client->connect(address.host, address.port, std::move(options));
        }
#endif

        template <typename AwaitResult>
        RedisCommandResult unwrap_redis_command_task(AwaitResult&& result)
        {
            if (!result) {
                return std::unexpected(RedisError(
                    RedisErrorType::kInternal, std::string(result.error().message())));
            }
            return std::move(result.value());
        }

        bool is_retryable_topology_error(const RedisError& error) noexcept
        {
            switch (error.type()) {
            case RedisErrorType::kConnection:
            case RedisErrorType::kTimeout:
            case RedisErrorType::kSend:
            case RedisErrorType::kRecv:
            case RedisErrorType::kNetwork:
            case RedisErrorType::kConnectionClosed:
                return true;
            default:
                return false;
            }
        }

        bool parse_sentinel_master_reply(const std::vector<RedisValue>& values,
                                         const RedisNodeAddress& base_address,
                                         RedisNodeAddress* out_addr)
        {
            if (!out_addr || values.empty() || !values[0].is_array()) {
                return false;
            }
            const auto parts = values[0].to_array();
            if (parts.size() < 2) {
                return false;
            }
            const auto host = value_to_string(parts[0]);
            int32_t port = 0;
            if (host.empty() || !parse_int32(value_to_string(parts[1]), &port)) {
                return false;
            }
            *out_addr = base_address;
            out_addr->host = host;
            out_addr->port = port;
            return true;
        }

        bool parse_sentinel_replicas_reply(const std::vector<RedisValue>& values,
                                           const RedisNodeAddress& base_address,
                                           std::vector<RedisNodeAddress>* replicas)
        {
            if (!replicas || values.empty() || !values[0].is_array()) {
                return false;
            }
            replicas->clear();
            for (const auto& row : values[0].to_array()) {
                if (!row.is_array()) {
                    continue;
                }
                const auto kvs = row.to_array();
                std::unordered_map<std::string, std::string> fields;
                for (size_t i = 0; i + 1 < kvs.size(); i += 2) {
                    const auto key = value_to_string(kvs[i]);
                    if (!key.empty()) {
                        fields[key] = value_to_string(kvs[i + 1]);
                    }
                }
                const auto it_ip = fields.find("ip");
                const auto it_port = fields.find("port");
                if (it_ip == fields.end() || it_port == fields.end()) {
                    continue;
                }
                const auto& flags = fields["flags"];
                if (flags.find("s_down") != std::string::npos ||
                    flags.find("o_down") != std::string::npos ||
                    flags.find("disconnected") != std::string::npos) {
                    continue;
                }
                int32_t port = 0;
                if (!parse_int32(it_port->second, &port)) {
                    continue;
                }
                RedisNodeAddress replica = base_address;
                replica.host = it_ip->second;
                replica.port = port;
                replicas->push_back(std::move(replica));
            }
            return true;
        }

        template <typename ClientT>
        ClientT* choose_read_target(RedisReadPolicy policy,
                                    ClientT* master,
                                    const std::vector<std::unique_ptr<ClientT>>& replicas,
                                    size_t& read_cursor)
        {
            if (policy == RedisReadPolicy::MasterOnly) {
                return master;
            }
            if (replicas.empty()) {
                return policy == RedisReadPolicy::ReplicaOnly ? nullptr : master;
            }
            const size_t base_index = read_cursor % replicas.size();
            for (size_t i = 0; i < replicas.size(); ++i) {
                const size_t idx = (base_index + i) % replicas.size();
                if (auto* replica = replicas[idx].get(); replica != nullptr) {
                    read_cursor = idx + 1;
                    return replica;
                }
            }
            return policy == RedisReadPolicy::ReplicaOnly ? nullptr : master;
        }

        void assign_slot_range(std::array<int, 16384>& slot_owner,
                               int owner_index,
                               uint16_t slot_start,
                               uint16_t slot_end) noexcept
        {
            if (slot_start > slot_end || slot_end > 16383) {
                return;
            }
            for (uint16_t slot = slot_start; slot <= slot_end; ++slot) {
                slot_owner[slot] = owner_index;
                if (slot == 16383) {
                    break;
                }
            }
        }

        template <typename RedirectInfoT>
        std::optional<RedirectInfoT> parse_redirect_reply(const RedisValue& value)
        {
            if (!value.is_error()) {
                return std::nullopt;
            }
            const auto msg = value.to_error();
            if (msg.empty()) {
                return std::nullopt;
            }

            std::vector<std::string> parts;
            size_t start = 0;
            while (start < msg.size()) {
                while (start < msg.size() && std::isspace(static_cast<unsigned char>(msg[start])) != 0) {
                    ++start;
                }
                if (start >= msg.size()) {
                    break;
                }
                size_t end = start;
                while (end < msg.size() && std::isspace(static_cast<unsigned char>(msg[end])) == 0) {
                    ++end;
                }
                parts.push_back(msg.substr(start, end - start));
                start = end;
            }
            if (parts.size() < 3) {
                return std::nullopt;
            }

            RedirectInfoT info;
            if (parts[0] == "MOVED") {
                info.type = RedirectInfoT::Type::Moved;
            } else if (parts[0] == "ASK") {
                info.type = RedirectInfoT::Type::Ask;
            } else {
                return std::nullopt;
            }

            int32_t slot = 0;
            if (!parse_int32(parts[1], &slot) || slot < 0 || slot > 16383) {
                return std::nullopt;
            }
            info.slot = static_cast<uint16_t>(slot);

            auto endpoint = parse_host_port(parts[2]);
            if (!endpoint.has_value()) {
                return std::nullopt;
            }
            info.host = endpoint->first;
            info.port = endpoint->second;
            return info;
        }

        template <typename ClusterNodeT>
        ClusterNodeT* select_cluster_node_by_slot(std::vector<ClusterNodeT>& nodes,
                                                  const std::array<int, 16384>& slot_owner,
                                                  uint16_t slot) noexcept
        {
            if (nodes.empty()) {
                return nullptr;
            }
            const int owner = slot_owner[slot];
            if (owner >= 0 && static_cast<size_t>(owner) < nodes.size()) {
                return &nodes[owner];
            }
            for (auto& node : nodes) {
                if (slot >= node.address.slot_start && slot <= node.address.slot_end) {
                    return &node;
                }
            }
            return &nodes.front();
        }

        template <typename ClusterNodeT, typename MakeClientFn>
        ClusterNodeT* find_or_append_cluster_node(std::vector<ClusterNodeT>& nodes,
                                                  const std::string& host,
                                                  int32_t port,
                                                  MakeClientFn&& make_client)
        {
            const std::string normalized_host = strip_ipv6_brackets(host);
            for (auto& node : nodes) {
                if (strip_ipv6_brackets(node.address.host) == normalized_host &&
                    node.address.port == port) {
                    return &node;
                }
            }
            ClusterNodeT node;
            if (!nodes.empty()) {
                node.address.username = nodes.front().address.username;
                node.address.password = nodes.front().address.password;
                node.address.db_index = nodes.front().address.db_index;
                node.address.version = nodes.front().address.version;
            }
            node.address.host = normalized_host;
            node.address.port = port;
            node.address.slot_start = 16383;
            node.address.slot_end = 0;
            node.client = make_client();
            node.connected = false;
            nodes.push_back(std::move(node));
            return &nodes.back();
        }

        template <typename ClusterNodeT, typename FindOrCreateFn>
        bool apply_cluster_slots_reply(const std::vector<RedisValue>& values,
                                       std::vector<ClusterNodeT>& nodes,
                                       std::array<int, 16384>& slot_owner,
                                       bool& slot_cache_ready,
                                       std::chrono::steady_clock::time_point& last_refresh_time,
                                       std::string* error_message,
                                       FindOrCreateFn&& find_or_create)
        {
            if (values.empty() || !values[0].is_array()) {
                if (error_message) {
                    *error_message = "CLUSTER SLOTS response is not array";
                }
                return false;
            }

            std::array<int, 16384> new_owner{};
            new_owner.fill(-1);
            std::vector<bool> seen_in_reply(nodes.size(), false);
            bool has_valid_slot_range = false;

            for (const auto& row : values[0].to_array()) {
                if (!row.is_array()) {
                    continue;
                }
                const auto row_values = row.to_array();
                if (row_values.size() < 3 || !row_values[0].is_integer() ||
                    !row_values[1].is_integer() || !row_values[2].is_array()) {
                    continue;
                }
                const int64_t start = row_values[0].to_integer();
                const int64_t end = row_values[1].to_integer();
                if (start < 0 || end < 0 || start > end || end > 16383) {
                    continue;
                }
                const auto master_node = row_values[2].to_array();
                if (master_node.size() < 2) {
                    continue;
                }
                const std::string host = strip_ipv6_brackets(value_to_string(master_node[0]));
                int32_t port = 0;
                if (host.empty() || !parse_int32(value_to_string(master_node[1]), &port) ||
                    port <= 0 || port > 65535) {
                    continue;
                }
                auto* node = find_or_create(host, port);
                if (!node) {
                    continue;
                }

                const size_t node_idx = static_cast<size_t>(node - nodes.data());
                if (seen_in_reply.size() < nodes.size()) {
                    seen_in_reply.resize(nodes.size(), false);
                }
                if (!seen_in_reply[node_idx]) {
                    node->address.slot_start = static_cast<uint16_t>(start);
                    node->address.slot_end = static_cast<uint16_t>(end);
                    seen_in_reply[node_idx] = true;
                } else {
                    node->address.slot_start =
                        static_cast<uint16_t>(std::min<int64_t>(node->address.slot_start, start));
                    node->address.slot_end =
                        static_cast<uint16_t>(std::max<int64_t>(node->address.slot_end, end));
                }

                const int owner = static_cast<int>(node_idx);
                for (int64_t slot = start; slot <= end; ++slot) {
                    new_owner[slot] = owner;
                }
                has_valid_slot_range = true;
            }

            if (!has_valid_slot_range) {
                if (error_message) {
                    *error_message = "CLUSTER SLOTS response contained no valid slot ranges";
                }
                return false;
            }

            slot_owner = new_owner;
            slot_cache_ready = true;
            last_refresh_time = std::chrono::steady_clock::now();
            return true;
        }

        template <typename NodeHandleT, typename ClientPtrT, typename MakeClientFn>
        Task<RedisCommandResult> refresh_sentinel_topology(
            std::vector<NodeHandleT>& sentinels,
            const std::string& sentinel_master_name,
            ClientPtrT& master,
            RedisNodeAddress& master_address,
            bool& master_connected,
            std::vector<ClientPtrT>& replicas,
            std::vector<RedisNodeAddress>& replica_addresses,
            std::vector<bool>& replica_connected,
            MakeClientFn make_client)
        {
            if (sentinels.empty()) {
                co_return std::unexpected(
                    RedisError(RedisErrorType::kConnection, "No available sentinel"));
            }

            const std::vector<std::string> master_query_args{"get-master-addr-by-name", sentinel_master_name};
            const RedisEncodedCommand master_query_cmd = encode_command("SENTINEL", master_query_args);

            NodeHandleT* selected = nullptr;
            std::vector<RedisValue> master_values;
            RedisNodeAddress latest_master = master_address;
            RedisError last_error(RedisErrorType::kConnection, "No available sentinel");

            for (auto& sentinel : sentinels) {
                if (!sentinel.client) {
                    continue;
                }
                if (sentinel.client->is_connected()) {
                    sentinel.connected = true;
                } else {
                    sentinel.connected = false;
                    auto connect_result = co_await connect_to_address(sentinel.client.get(), sentinel.address);
                    if (!connect_result) {
                        last_error = connect_result.error();
                        continue;
                    }
                    sentinel.connected = true;
                }

                auto master_reply = co_await sentinel.client->command(master_query_cmd.clone());
                if (!master_reply) {
                    if (!sentinel.client->is_connected() || is_retryable_topology_error(master_reply.error())) {
                        sentinel.connected = false;
                    }
                    last_error = master_reply.error();
                    continue;
                }
                if (!master_reply.value().has_value()) {
                    last_error = RedisError(RedisErrorType::kParse, "Sentinel master reply missing");
                    continue;
                }

                RedisNodeAddress parsed_master = master_address;
                if (!parse_sentinel_master_reply(master_reply.value().value(), master_address, &parsed_master)) {
                    last_error = RedisError(RedisErrorType::kParse, "Failed to parse sentinel master address");
                    continue;
                }

                selected = &sentinel;
                latest_master = std::move(parsed_master);
                master_values = std::move(master_reply.value().value());
                break;
            }

            if (!selected) {
                co_return std::unexpected(std::move(last_error));
            }

            latest_master.host = strip_ipv6_brackets(latest_master.host);
            const bool master_changed = strip_ipv6_brackets(master_address.host) != latest_master.host ||
                                        master_address.port != latest_master.port;
            master_address = latest_master;
            if (master_changed) {
                master_connected = false;
                if (master) {
                    auto closed = co_await master->close();
                    if (!closed) {
                        REDIS_LOG_DEBUG("[sentinel]", "Closing stale master failed: {}", closed.error().message());
                    }
                }
                master = make_client();
            }

            const std::vector<std::string> replicas_query_args{"replicas", sentinel_master_name};
            auto replicas_reply = co_await selected->client->command(
                encode_command("SENTINEL", replicas_query_args));
            if (replicas_reply && replicas_reply.value().has_value()) {
                std::vector<RedisNodeAddress> parsed_replicas;
                if (parse_sentinel_replicas_reply(
                        replicas_reply.value().value(), master_address, &parsed_replicas)) {
                    std::vector<ClientPtrT> next_replicas;
                    std::vector<bool> next_replica_connected;
                    next_replicas.reserve(parsed_replicas.size());
                    next_replica_connected.reserve(parsed_replicas.size());
                    for (const auto& addr : parsed_replicas) {
                        auto client = make_client();
                        auto connect_res = co_await connect_to_address(client.get(), addr);
                        next_replica_connected.push_back(connect_res.has_value());
                        next_replicas.push_back(std::move(client));
                    }
                    replica_addresses = std::move(parsed_replicas);
                    replica_connected = std::move(next_replica_connected);
                    replicas = std::move(next_replicas);
                }
            }

            co_return std::move(master_values);
        }

        template <typename ClientT, typename ChooseTargetFn, typename EnsureMasterFn, typename RefreshSentinelFn>
        Task<RedisCommandResult> run_master_slave_command(
            bool prefer_read,
            std::string cmd,
            std::vector<std::string> args,
            size_t max_attempts,
            const RedisNodeAddress& master_address,
            bool& master_connected,
            const std::vector<std::unique_ptr<ClientT>>& replicas,
            const std::vector<RedisNodeAddress>& replica_addresses,
            std::vector<bool>& replica_connected,
            bool has_sentinels,
            ChooseTargetFn choose_target,
            EnsureMasterFn ensure_master_fn,
            RefreshSentinelFn refresh_sentinel_fn)
        {
            RedisCommandResult final_result = std::unexpected(
                RedisError(RedisErrorType::kConnection, "Command execution not started"));

            max_attempts = std::max<size_t>(1, max_attempts);
            RedisEncodedCommand encoded_cmd = encode_command(cmd, args);
            for (size_t attempt = 0; attempt < max_attempts; ++attempt) {
                ClientT* target = prefer_read ? choose_target() : ensure_master_fn();
                if (!target) {
                    final_result = std::unexpected(
                        RedisError(RedisErrorType::kConnection, "No replica available for ReplicaOnly policy"));
                    break;
                }
                const bool is_master_target = (target == ensure_master_fn());
                size_t replica_index = static_cast<size_t>(-1);
                if (!is_master_target) {
                    for (size_t i = 0; i < replicas.size(); ++i) {
                        if (replicas[i].get() == target) {
                            replica_index = i;
                            break;
                        }
                    }
                }

                if (is_master_target) {
                    if (target->is_connected()) {
                        master_connected = true;
                    } else {
                        master_connected = false;
                        auto connect_result = co_await connect_to_address(target, master_address);
                        if (!connect_result) {
                            final_result = std::unexpected(connect_result.error());
                            if (has_sentinels && (attempt + 1) < max_attempts &&
                                unwrap_redis_command_task(co_await refresh_sentinel_fn()).has_value()) {
                                continue;
                            }
                            break;
                        }
                        master_connected = true;
                    }
                } else if (replica_index < replica_addresses.size() &&
                           replica_index < replica_connected.size()) {
                    if (target->is_connected()) {
                        replica_connected[replica_index] = true;
                    } else {
                        replica_connected[replica_index] = false;
                        auto connect_result = co_await connect_to_address(target, replica_addresses[replica_index]);
                        if (!connect_result) {
                            final_result = std::unexpected(connect_result.error());
                            if (has_sentinels && (attempt + 1) < max_attempts &&
                                unwrap_redis_command_task(co_await refresh_sentinel_fn()).has_value()) {
                                continue;
                            }
                            break;
                        }
                        replica_connected[replica_index] = true;
                    }
                }

                auto exec_result = co_await target->command(
                    (attempt + 1 == max_attempts) ? std::move(encoded_cmd) : encoded_cmd.clone());
                if (exec_result && exec_result.value().has_value()) {
                    final_result = std::move(exec_result.value().value());
                    break;
                }

                final_result = !exec_result
                    ? std::unexpected(exec_result.error())
                    : std::unexpected(RedisError(RedisErrorType::kParse, "Empty response from redis command"));

                if (is_retryable_topology_error(final_result.error())) {
                    if (is_master_target) {
                        master_connected = false;
                    } else if (replica_index < replica_connected.size()) {
                        replica_connected[replica_index] = false;
                    }
                    if (has_sentinels && (attempt + 1) < max_attempts &&
                        unwrap_redis_command_task(co_await refresh_sentinel_fn()).has_value()) {
                        continue;
                    }
                }
                break;
            }

            co_return final_result;
        }

        template <typename ClusterNodeT, typename ApplySlotsFn>
        Task<RedisCommandResult> refresh_cluster_topology(
            std::vector<ClusterNodeT>& nodes,
            ApplySlotsFn apply_slots)
        {
            if (nodes.empty()) {
                co_return std::unexpected(
                    RedisError(RedisErrorType::kConnection, "No cluster node configured"));
            }

            RedisCommandBuilder command_builder;
            const RedisEncodedCommand slots_cmd = command_builder.cluster_slots();
            RedisError last_error(RedisErrorType::kConnection, "No valid cluster client");
            const size_t candidate_count = nodes.size();

            for (size_t i = 0; i < candidate_count; ++i) {
                auto& seed = nodes[i];
                if (!seed.client) {
                    continue;
                }

                if (seed.client->is_connected()) {
                    seed.connected = true;
                } else {
                    seed.connected = false;
                    auto connect_result = co_await connect_to_address(seed.client.get(), seed.address);
                    if (!connect_result) {
                        last_error = connect_result.error();
                        continue;
                    }
                    seed.connected = true;
                }

                auto slots_result = co_await seed.client->command(slots_cmd.clone());
                if (!slots_result) {
                    if (!seed.client->is_connected() || is_retryable_topology_error(slots_result.error())) {
                        seed.connected = false;
                    }
                    last_error = slots_result.error();
                    continue;
                }
                if (!slots_result.value().has_value()) {
                    last_error = RedisError(RedisErrorType::kParse, "CLUSTER SLOTS returned empty payload");
                    continue;
                }

                std::string parse_error;
                auto values = std::move(slots_result.value().value());
                if (!apply_slots(values, &parse_error)) {
                    last_error = RedisError(RedisErrorType::kParse, std::move(parse_error));
                    continue;
                }
                co_return std::move(values);
            }

            co_return std::unexpected(std::move(last_error));
        }

        template <typename RedirectInfoT,
                  typename ClusterNodeT,
                  typename ChooseByKeyFn,
                  typename ChooseBySlotFn,
                  typename FindOrCreateFn,
                  typename ShouldRefreshFn,
                  typename RefreshSlotsFn>
        Task<RedisCommandResult> run_cluster_command(
            std::string routing_key,
            std::string cmd,
            std::vector<std::string> args,
            bool force_key_routing,
            bool allow_auto_refresh,
            size_t max_attempts,
            std::vector<ClusterNodeT>& nodes,
            std::array<int, 16384>& slot_owner,
            ChooseByKeyFn choose_by_key,
            ChooseBySlotFn choose_by_slot,
            FindOrCreateFn find_or_create,
            ShouldRefreshFn should_refresh,
            RefreshSlotsFn refresh_slots_fn)
        {
            if (nodes.empty()) {
                co_return std::unexpected(
                    RedisError(RedisErrorType::kConnection, "No cluster node configured"));
            }

            if (allow_auto_refresh && should_refresh()) {
                if (auto refresh_result = unwrap_redis_command_task(co_await refresh_slots_fn()); !refresh_result) {
                    REDIS_LOG_DEBUG("[cluster]", "Best-effort initial slot refresh failed: {}",
                                    refresh_result.error().message());
                }
            }

            max_attempts = std::max<size_t>(1, max_attempts);
            const RedisEncodedCommand encoded_cmd = encode_command(cmd, args);
            std::optional<RedisCommandBuilder> asking_builder;
            for (size_t attempt = 0; attempt < max_attempts; ++attempt) {
                ClusterNodeT* target = nullptr;
                if (force_key_routing && !routing_key.empty()) {
                    target = choose_by_key(routing_key);
                } else if (!args.empty()) {
                    target = choose_by_key(args.front());
                } else {
                    target = choose_by_slot(0);
                }
                if (!target || !target->client) {
                    co_return std::unexpected(
                        RedisError(RedisErrorType::kConnection, "No target cluster node"));
                }

                if (target->client->is_connected()) {
                    target->connected = true;
                } else {
                    target->connected = false;
                    if (auto connect_result = co_await connect_to_address(target->client.get(), target->address);
                        !connect_result) {
                        co_return std::unexpected(connect_result.error());
                    }
                    target->connected = true;
                }

                auto exec_result = co_await target->client->command(encoded_cmd.clone());
                if (!exec_result) {
                    if (!target->client->is_connected()) {
                        target->connected = false;
                    }
                    co_return std::unexpected(exec_result.error());
                }
                if (!exec_result.value().has_value() || exec_result.value()->empty()) {
                    co_return std::unexpected(
                        RedisError(RedisErrorType::kParse, "Cluster command returned empty payload"));
                }

                auto values = std::move(exec_result.value().value());
                const auto redirect = parse_redirect_reply<RedirectInfoT>(values.front());
                if (!redirect.has_value()) {
                    co_return std::move(values);
                }

                auto* redirect_node = find_or_create(redirect->host, redirect->port);
                if (!redirect_node || !redirect_node->client) {
                    co_return std::unexpected(
                        RedisError(RedisErrorType::kConnection, "Redirect target node unavailable"));
                }

                if (redirect_node->client->is_connected()) {
                    redirect_node->connected = true;
                } else {
                    redirect_node->connected = false;
                    if (auto connect_result = co_await connect_to_address(
                            redirect_node->client.get(), redirect_node->address);
                        !connect_result) {
                        co_return std::unexpected(connect_result.error());
                    }
                    redirect_node->connected = true;
                }

                if (redirect->type == RedirectInfoT::Type::Moved) {
                    slot_owner[redirect->slot] = static_cast<int>(redirect_node - nodes.data());
                    if (allow_auto_refresh) {
                        if (auto refresh_result = unwrap_redis_command_task(co_await refresh_slots_fn());
                            !refresh_result) {
                            REDIS_LOG_DEBUG("[cluster]", "Best-effort MOVED slot refresh failed: {}",
                                            refresh_result.error().message());
                        }
                    }
                    continue;
                }

                if (redirect->type == RedirectInfoT::Type::Ask) {
                    if (!asking_builder.has_value()) {
                        auto& builder = asking_builder.emplace();
                        builder.reserve(2, 2 + args.size(), 64 + cmd.size());
                        builder.append("ASKING");

                        std::vector<std::string_view> cmd_args;
                        cmd_args.reserve(args.size());
                        for (const auto& arg : args) {
                            cmd_args.emplace_back(arg);
                        }
                        builder.append(cmd, std::span<const std::string_view>(cmd_args));
                    }

                    auto asking_result = co_await redirect_node->client->batch(asking_builder->commands());
                    if (!asking_result) {
                        if (!redirect_node->client->is_connected()) {
                            redirect_node->connected = false;
                        }
                        co_return std::unexpected(asking_result.error());
                    }
                    if (!asking_result.value().has_value() || asking_result.value()->size() < 2) {
                        co_return std::unexpected(
                            RedisError(RedisErrorType::kParse, "ASK redirect response invalid"));
                    }

                    auto ask_values = std::move(asking_result.value().value());
                    std::vector<RedisValue> final_values;
                    final_values.push_back(std::move(ask_values[1]));
                    const auto chained = parse_redirect_reply<RedirectInfoT>(final_values.front());
                    if (chained.has_value()) {
                        if (chained->type == RedirectInfoT::Type::Moved) {
                            if (auto* chained_node = find_or_create(chained->host, chained->port);
                                chained_node != nullptr) {
                                slot_owner[chained->slot] = static_cast<int>(chained_node - nodes.data());
                            }
                            if (allow_auto_refresh) {
                                if (auto refresh_result = unwrap_redis_command_task(co_await refresh_slots_fn());
                                    !refresh_result) {
                                    REDIS_LOG_DEBUG("[cluster]",
                                                    "Best-effort chained MOVED slot refresh failed: {}",
                                                    refresh_result.error().message());
                                }
                            }
                        }
                        continue;
                    }
                    co_return std::move(final_values);
                }
            }

            co_return std::unexpected(
                RedisError(RedisErrorType::kCommand, "Exceeded redirect retry limit"));
        }
    } // namespace

    // ======================== RedisMasterSlaveClient ========================

    RedisMasterSlaveClient::RedisMasterSlaveClient(IOScheduler* scheduler, AsyncRedisConfig config)
        : m_scheduler(scheduler)
        , m_config(std::move(config))
    {
    }

    RedisClient<>* RedisMasterSlaveClient::ensure_master()
    {
        if (!m_master) {
            m_master = std::make_unique<RedisClient<>>(m_scheduler, m_config);
        }
        return m_master.get();
    }

    RedisConnectOperation RedisMasterSlaveClient::connect_master(const RedisNodeAddress& master)
    {
        m_master_address = master;
        m_master_connected = false;
        return connect_to_address(ensure_master(), master);
    }

    RedisConnectOperation RedisMasterSlaveClient::add_replica(const RedisNodeAddress& replica)
    {
        auto client = std::make_unique<RedisClient<>>(m_scheduler, m_config);
        auto* raw_client = client.get();
        m_replicas.push_back(std::move(client));
        m_replica_addresses.push_back(replica);
        m_replica_connected.push_back(false);
        return connect_to_address(raw_client, replica);
    }

    RedisConnectOperation RedisMasterSlaveClient::add_sentinel(const RedisNodeAddress& sentinel)
    {
        NodeHandle node{sentinel, std::make_unique<RedisClient<>>(m_scheduler, m_config), false};
        auto* raw_client = node.client.get();
        m_sentinels.push_back(std::move(node));
        return connect_to_address(raw_client, sentinel);
    }

    void RedisMasterSlaveClient::set_sentinel_master_name(std::string master_name)
    {
        if (!master_name.empty()) {
            m_sentinel_master_name = std::move(master_name);
        }
    }

    void RedisMasterSlaveClient::set_auto_retry_attempts(size_t attempts) noexcept
    {
        m_auto_retry_attempts = std::max<size_t>(1, attempts);
    }

    Task<RedisCommandResult> RedisMasterSlaveClient::refresh_from_sentinel()
    {
        co_return unwrap_redis_command_task(co_await refresh_sentinel_task());
    }

    Task<RedisCommandResult> RedisMasterSlaveClient::execute(
        const std::string& cmd,
        const std::vector<std::string>& args,
        bool prefer_read,
        bool auto_retry)
    {
        const size_t max_attempts = auto_retry ? std::max<size_t>(1, m_auto_retry_attempts) : size_t(1);
        co_return unwrap_redis_command_task(co_await run_auto_task(prefer_read, cmd, args, max_attempts));
    }

    RedisExchangeOperation RedisMasterSlaveClient::batch(
        std::span<const RedisCommandView> commands,
        bool prefer_read)
    {
        RedisClient<>* client = prefer_read ? choose_read_client() : ensure_master();
        if (client == nullptr) {
            return ensure_master()->make_error_exchange(
                RedisError(RedisErrorType::kConnection, "No replica available for ReplicaOnly policy"));
        }
        return client->batch(commands);
    }

    RedisClient<>* RedisMasterSlaveClient::choose_read_client()
    {
        return choose_read_target(m_read_policy, ensure_master(), m_replicas, m_read_cursor);
    }

    RedisClient<>& RedisMasterSlaveClient::master() { return *ensure_master(); }

    std::optional<std::reference_wrapper<RedisClient<>>> RedisMasterSlaveClient::replica(size_t index)
    {
        if (index >= m_replicas.size() || !m_replicas[index]) {
            return std::nullopt;
        }
        return *m_replicas[index];
    }

    size_t RedisMasterSlaveClient::replica_count() const noexcept { return m_replicas.size(); }

    bool RedisMasterSlaveClient::is_retryable_connection_error(const RedisError& error) const noexcept
    {
        return is_retryable_topology_error(error);
    }

    RedisClient<>* RedisMasterSlaveClient::choose_available_sentinel()
    {
        for (auto& sentinel : m_sentinels) {
            if (sentinel.client) {
                return sentinel.client.get();
            }
        }
        return nullptr;
    }

    bool RedisMasterSlaveClient::parse_master_address_reply(const std::vector<RedisValue>& values,
                                                            RedisNodeAddress* out_addr) const
    {
        return parse_sentinel_master_reply(values, m_master_address, out_addr);
    }

    bool RedisMasterSlaveClient::parse_replica_list_reply(const std::vector<RedisValue>& values,
                                                          std::vector<RedisNodeAddress>* replicas) const
    {
        return parse_sentinel_replicas_reply(values, m_master_address, replicas);
    }

    Task<RedisCommandResult> RedisMasterSlaveClient::refresh_sentinel_task()
    {
        return refresh_sentinel_topology(
            m_sentinels, m_sentinel_master_name, m_master, m_master_address, m_master_connected,
            m_replicas, m_replica_addresses, m_replica_connected,
            [this] { return std::make_unique<RedisClient<>>(m_scheduler, m_config); });
    }

    Task<RedisCommandResult> RedisMasterSlaveClient::run_auto_task(
        bool prefer_read,
        std::string cmd,
        std::vector<std::string> args,
        size_t max_attempts)
    {
        return run_master_slave_command(
            prefer_read, std::move(cmd), std::move(args), max_attempts,
            m_master_address, m_master_connected, m_replicas, m_replica_addresses, m_replica_connected,
            !m_sentinels.empty(),
            [this] { return choose_read_client(); },
            [this] { return ensure_master(); },
            [this] { return refresh_sentinel_task(); });
    }

    // ======================== RedisClusterClient ========================

    RedisClusterClient::RedisClusterClient(IOScheduler* scheduler, AsyncRedisConfig config)
        : m_scheduler(scheduler)
        , m_config(std::move(config))
    {
        m_slot_owner.fill(-1);
    }

    RedisConnectOperation RedisClusterClient::add_node(const RedisClusterNodeAddress& node)
    {
        ClusterNode cluster_node{node, std::make_unique<RedisClient<>>(m_scheduler, m_config), false};
        auto* raw_client = cluster_node.client.get();
        m_nodes.push_back(std::move(cluster_node));
        assign_slot_range(m_slot_owner, static_cast<int>(m_nodes.size() - 1), node.slot_start, node.slot_end);
        m_slot_cache_ready = true;
        return connect_to_address(raw_client, node);
    }

    void RedisClusterClient::set_slot_range(size_t node_index, uint16_t slot_start, uint16_t slot_end)
    {
        if (node_index >= m_nodes.size()) {
            return;
        }
        m_nodes[node_index].address.slot_start = slot_start;
        m_nodes[node_index].address.slot_end = slot_end;
        assign_slot_range(m_slot_owner, static_cast<int>(node_index), slot_start, slot_end);
        m_slot_cache_ready = true;
    }

    void RedisClusterClient::set_auto_refresh_interval(std::chrono::milliseconds interval)
    {
        if (interval.count() > 0) {
            m_auto_refresh_interval = interval;
        }
    }

    Task<RedisCommandResult> RedisClusterClient::refresh_slots()
    {
        co_return unwrap_redis_command_task(co_await refresh_slots_task());
    }

    Task<RedisCommandResult> RedisClusterClient::execute(
        const std::string& cmd,
        const std::vector<std::string>& args,
        std::string routing_key,
        bool auto_retry)
    {
        if (routing_key.empty() && !args.empty()) {
            routing_key = args.front();
        }
        const bool force_key_routing = !routing_key.empty();
        const size_t max_attempts = auto_retry ? size_t(5) : size_t(1);
        co_return unwrap_redis_command_task(co_await run_auto_task(
            routing_key, cmd, args, force_key_routing, auto_retry, max_attempts));
    }

    RedisExchangeOperation RedisClusterClient::batch(
        std::span<const RedisCommandView> commands,
        std::string routing_key)
    {
        if (routing_key.empty() && !commands.empty() && !commands.front().args.empty()) {
            routing_key.assign(commands.front().args.front());
        }
        RedisClient<>* node = routing_key.empty() ? choose_node_by_slot(0) : choose_node_by_key(routing_key);
        if (!node) {
            if (!m_fallback_client) {
                m_fallback_client = std::make_unique<RedisClient<>>(m_scheduler, m_config);
            }
            return m_fallback_client->batch(commands);
        }
        return node->batch(commands);
    }

    uint16_t RedisClusterClient::key_slot(const std::string& key) const { return compute_key_slot(key); }
    size_t RedisClusterClient::node_count() const noexcept { return m_nodes.size(); }

    std::optional<std::reference_wrapper<RedisClient<>>> RedisClusterClient::node(size_t index)
    {
        if (index >= m_nodes.size() || !m_nodes[index].client) {
            return std::nullopt;
        }
        return *m_nodes[index].client;
    }

    std::optional<RedisClusterClient::RedirectInfo> RedisClusterClient::parse_redirect(const RedisValue& value)
    {
        return parse_redirect_reply<RedirectInfo>(value);
    }

    RedisClusterClient::ClusterNode* RedisClusterClient::choose_node_handle_by_slot(uint16_t slot) noexcept
    {
        return select_cluster_node_by_slot(m_nodes, m_slot_owner, slot);
    }

    RedisClusterClient::ClusterNode* RedisClusterClient::choose_node_handle_by_key(const std::string& key) noexcept
    {
        return choose_node_handle_by_slot(key_slot(key));
    }

    RedisClient<>* RedisClusterClient::choose_node_by_slot(uint16_t slot) noexcept
    {
        auto* node = choose_node_handle_by_slot(slot);
        return node ? node->client.get() : nullptr;
    }

    RedisClient<>* RedisClusterClient::choose_node_by_key(const std::string& key) noexcept
    {
        auto* node = choose_node_handle_by_key(key);
        return node ? node->client.get() : nullptr;
    }

    RedisClusterClient::ClusterNode* RedisClusterClient::find_or_create_node(const std::string& host, int32_t port)
    {
        return find_or_append_cluster_node(m_nodes, host, port, [this] {
            return std::make_unique<RedisClient<>>(m_scheduler, m_config);
        });
    }

    bool RedisClusterClient::apply_cluster_slots(const std::vector<RedisValue>& values, std::string* error_message)
    {
        return apply_cluster_slots_reply(
            values, m_nodes, m_slot_owner, m_slot_cache_ready, m_last_refresh_time, error_message,
            [this](const std::string& host, int32_t port) { return find_or_create_node(host, port); });
    }

    bool RedisClusterClient::should_auto_refresh() const noexcept
    {
        return !m_slot_cache_ready ||
               (std::chrono::steady_clock::now() - m_last_refresh_time) >= m_auto_refresh_interval;
    }

    Task<RedisCommandResult> RedisClusterClient::refresh_slots_task()
    {
        return refresh_cluster_topology(
            m_nodes,
            [this](const std::vector<RedisValue>& values, std::string* err) {
                return apply_cluster_slots(values, err);
            });
    }

    Task<RedisCommandResult> RedisClusterClient::run_auto_task(
        std::string routing_key,
        std::string cmd,
        std::vector<std::string> args,
        bool force_key_routing,
        bool allow_auto_refresh,
        size_t max_attempts)
    {
        return run_cluster_command<RedirectInfo>(
            std::move(routing_key), std::move(cmd), std::move(args),
            force_key_routing, allow_auto_refresh, max_attempts,
            m_nodes, m_slot_owner,
            [this](const std::string& key) { return choose_node_handle_by_key(key); },
            [this](uint16_t slot) { return choose_node_handle_by_slot(slot); },
            [this](const std::string& host, int32_t port) { return find_or_create_node(host, port); },
            [this] { return should_auto_refresh(); },
            [this] { return refresh_slots_task(); });
    }

    uint16_t RedisClusterClient::crc16(const uint8_t* data, size_t len) { return compute_crc16(data, len); }

    std::string RedisClusterClient::extract_hash_tag(const std::string& key)
    {
        return std::string(extract_hash_tag_view(key));
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    // ======================== RedissMasterSlaveClient ========================

    RedissMasterSlaveClient::RedissMasterSlaveClient(IOScheduler* scheduler,
                                                     AsyncRedisConfig config,
                                                     RedissClientConfig tls_config)
        : m_scheduler(scheduler)
        , m_config(std::move(config))
        , m_tls_config(std::move(tls_config))
    {
    }

    RedissClient* RedissMasterSlaveClient::ensure_master()
    {
        if (!m_master) {
            m_master = std::make_unique<RedissClient>(m_scheduler, m_config, m_tls_config);
        }
        return m_master.get();
    }

    detail::RedissConnectOperation RedissMasterSlaveClient::connect_master(const RedisNodeAddress& master)
    {
        m_master_address = master;
        m_master_connected = false;
        return connect_to_address(ensure_master(), master);
    }

    detail::RedissConnectOperation RedissMasterSlaveClient::add_replica(const RedisNodeAddress& replica)
    {
        auto client = std::make_unique<RedissClient>(m_scheduler, m_config, m_tls_config);
        auto* raw_client = client.get();
        m_replicas.push_back(std::move(client));
        m_replica_addresses.push_back(replica);
        m_replica_connected.push_back(false);
        return connect_to_address(raw_client, replica);
    }

    detail::RedissConnectOperation RedissMasterSlaveClient::add_sentinel(const RedisNodeAddress& sentinel)
    {
        NodeHandle node{sentinel, std::make_unique<RedissClient>(m_scheduler, m_config, m_tls_config), false};
        auto* raw_client = node.client.get();
        m_sentinels.push_back(std::move(node));
        return connect_to_address(raw_client, sentinel);
    }

    void RedissMasterSlaveClient::set_sentinel_master_name(std::string master_name)
    {
        if (!master_name.empty()) {
            m_sentinel_master_name = std::move(master_name);
        }
    }

    void RedissMasterSlaveClient::set_auto_retry_attempts(size_t attempts) noexcept
    {
        m_auto_retry_attempts = std::max<size_t>(1, attempts);
    }

    Task<RedisCommandResult> RedissMasterSlaveClient::refresh_from_sentinel()
    {
        co_return unwrap_redis_command_task(co_await refresh_sentinel_task());
    }

    Task<RedisCommandResult> RedissMasterSlaveClient::execute(
        const std::string& cmd,
        const std::vector<std::string>& args,
        bool prefer_read,
        bool auto_retry)
    {
        const size_t max_attempts = auto_retry ? std::max<size_t>(1, m_auto_retry_attempts) : size_t(1);
        co_return unwrap_redis_command_task(co_await run_auto_task(prefer_read, cmd, args, max_attempts));
    }

    detail::RedissExchangeOperation RedissMasterSlaveClient::batch(
        std::span<const RedisCommandView> commands,
        bool prefer_read)
    {
        RedissClient* client = prefer_read ? choose_read_client() : ensure_master();
        if (client == nullptr) {
            return ensure_master()->make_error_exchange(
                RedisError(RedisErrorType::kConnection, "No TLS replica available for ReplicaOnly policy"));
        }
        return client->batch(commands);
    }

    RedissClient* RedissMasterSlaveClient::choose_read_client()
    {
        return choose_read_target(m_read_policy, ensure_master(), m_replicas, m_read_cursor);
    }

    RedissClient& RedissMasterSlaveClient::master() { return *ensure_master(); }

    std::optional<std::reference_wrapper<RedissClient>> RedissMasterSlaveClient::replica(size_t index)
    {
        if (index >= m_replicas.size() || !m_replicas[index]) {
            return std::nullopt;
        }
        return *m_replicas[index];
    }

    size_t RedissMasterSlaveClient::replica_count() const noexcept { return m_replicas.size(); }

    bool RedissMasterSlaveClient::is_retryable_connection_error(const RedisError& error) const noexcept
    {
        return is_retryable_topology_error(error);
    }

    bool RedissMasterSlaveClient::parse_master_address_reply(const std::vector<RedisValue>& values,
                                                             RedisNodeAddress* out_addr) const
    {
        return parse_sentinel_master_reply(values, m_master_address, out_addr);
    }

    bool RedissMasterSlaveClient::parse_replica_list_reply(const std::vector<RedisValue>& values,
                                                           std::vector<RedisNodeAddress>* replicas) const
    {
        return parse_sentinel_replicas_reply(values, m_master_address, replicas);
    }

    Task<RedisCommandResult> RedissMasterSlaveClient::refresh_sentinel_task()
    {
        return refresh_sentinel_topology(
            m_sentinels, m_sentinel_master_name, m_master, m_master_address, m_master_connected,
            m_replicas, m_replica_addresses, m_replica_connected,
            [this] { return std::make_unique<RedissClient>(m_scheduler, m_config, m_tls_config); });
    }

    Task<RedisCommandResult> RedissMasterSlaveClient::run_auto_task(
        bool prefer_read,
        std::string cmd,
        std::vector<std::string> args,
        size_t max_attempts)
    {
        return run_master_slave_command(
            prefer_read, std::move(cmd), std::move(args), max_attempts,
            m_master_address, m_master_connected, m_replicas, m_replica_addresses, m_replica_connected,
            !m_sentinels.empty(),
            [this] { return choose_read_client(); },
            [this] { return ensure_master(); },
            [this] { return refresh_sentinel_task(); });
    }

    // ======================== RedissClusterClient ========================

    RedissClusterClient::RedissClusterClient(IOScheduler* scheduler,
                                             AsyncRedisConfig config,
                                             RedissClientConfig tls_config)
        : m_scheduler(scheduler)
        , m_config(std::move(config))
        , m_tls_config(std::move(tls_config))
    {
        m_slot_owner.fill(-1);
    }

    detail::RedissConnectOperation RedissClusterClient::add_node(const RedisClusterNodeAddress& node)
    {
        ClusterNode cluster_node{
            node, std::make_unique<RedissClient>(m_scheduler, m_config, m_tls_config), false};
        auto* raw_client = cluster_node.client.get();
        m_nodes.push_back(std::move(cluster_node));
        assign_slot_range(m_slot_owner, static_cast<int>(m_nodes.size() - 1), node.slot_start, node.slot_end);
        m_slot_cache_ready = true;
        return connect_to_address(raw_client, node);
    }

    void RedissClusterClient::set_slot_range(size_t node_index, uint16_t slot_start, uint16_t slot_end)
    {
        if (node_index >= m_nodes.size()) {
            return;
        }
        m_nodes[node_index].address.slot_start = slot_start;
        m_nodes[node_index].address.slot_end = slot_end;
        assign_slot_range(m_slot_owner, static_cast<int>(node_index), slot_start, slot_end);
        m_slot_cache_ready = true;
    }

    void RedissClusterClient::set_auto_refresh_interval(std::chrono::milliseconds interval)
    {
        if (interval.count() > 0) {
            m_auto_refresh_interval = interval;
        }
    }

    Task<RedisCommandResult> RedissClusterClient::refresh_slots()
    {
        co_return unwrap_redis_command_task(co_await refresh_slots_task());
    }

    Task<RedisCommandResult> RedissClusterClient::execute(
        const std::string& cmd,
        const std::vector<std::string>& args,
        std::string routing_key,
        bool auto_retry)
    {
        if (routing_key.empty() && !args.empty()) {
            routing_key = args.front();
        }
        const bool force_key_routing = !routing_key.empty();
        const size_t max_attempts = auto_retry ? size_t(5) : size_t(1);
        co_return unwrap_redis_command_task(co_await run_auto_task(
            routing_key, cmd, args, force_key_routing, auto_retry, max_attempts));
    }

    detail::RedissExchangeOperation RedissClusterClient::batch(
        std::span<const RedisCommandView> commands,
        std::string routing_key)
    {
        if (routing_key.empty() && !commands.empty() && !commands.front().args.empty()) {
            routing_key.assign(commands.front().args.front());
        }
        RedissClient* node = routing_key.empty() ? choose_node_by_slot(0) : choose_node_by_key(routing_key);
        if (!node) {
            if (!m_fallback_client) {
                m_fallback_client = std::make_unique<RedissClient>(m_scheduler, m_config, m_tls_config);
            }
            return m_fallback_client->batch(commands);
        }
        return node->batch(commands);
    }

    uint16_t RedissClusterClient::key_slot(const std::string& key) const { return compute_key_slot(key); }
    size_t RedissClusterClient::node_count() const noexcept { return m_nodes.size(); }

    std::optional<std::reference_wrapper<RedissClient>> RedissClusterClient::node(size_t index)
    {
        if (index >= m_nodes.size() || !m_nodes[index].client) {
            return std::nullopt;
        }
        return *m_nodes[index].client;
    }

    std::optional<RedissClusterClient::RedirectInfo> RedissClusterClient::parse_redirect(const RedisValue& value)
    {
        return parse_redirect_reply<RedirectInfo>(value);
    }

    RedissClusterClient::ClusterNode* RedissClusterClient::choose_node_handle_by_slot(uint16_t slot) noexcept
    {
        return select_cluster_node_by_slot(m_nodes, m_slot_owner, slot);
    }

    RedissClusterClient::ClusterNode* RedissClusterClient::choose_node_handle_by_key(const std::string& key) noexcept
    {
        return choose_node_handle_by_slot(key_slot(key));
    }

    RedissClient* RedissClusterClient::choose_node_by_slot(uint16_t slot) noexcept
    {
        auto* node = choose_node_handle_by_slot(slot);
        return node ? node->client.get() : nullptr;
    }

    RedissClient* RedissClusterClient::choose_node_by_key(const std::string& key) noexcept
    {
        auto* node = choose_node_handle_by_key(key);
        return node ? node->client.get() : nullptr;
    }

    RedissClusterClient::ClusterNode* RedissClusterClient::find_or_create_node(const std::string& host, int32_t port)
    {
        return find_or_append_cluster_node(m_nodes, host, port, [this] {
            return std::make_unique<RedissClient>(m_scheduler, m_config, m_tls_config);
        });
    }

    bool RedissClusterClient::apply_cluster_slots(const std::vector<RedisValue>& values, std::string* error_message)
    {
        return apply_cluster_slots_reply(
            values, m_nodes, m_slot_owner, m_slot_cache_ready, m_last_refresh_time, error_message,
            [this](const std::string& host, int32_t port) { return find_or_create_node(host, port); });
    }

    bool RedissClusterClient::should_auto_refresh() const noexcept
    {
        return !m_slot_cache_ready ||
               (std::chrono::steady_clock::now() - m_last_refresh_time) >= m_auto_refresh_interval;
    }

    Task<RedisCommandResult> RedissClusterClient::refresh_slots_task()
    {
        return refresh_cluster_topology(
            m_nodes,
            [this](const std::vector<RedisValue>& values, std::string* err) {
                return apply_cluster_slots(values, err);
            });
    }

    Task<RedisCommandResult> RedissClusterClient::run_auto_task(
        std::string routing_key,
        std::string cmd,
        std::vector<std::string> args,
        bool force_key_routing,
        bool allow_auto_refresh,
        size_t max_attempts)
    {
        return run_cluster_command<RedirectInfo>(
            std::move(routing_key), std::move(cmd), std::move(args),
            force_key_routing, allow_auto_refresh, max_attempts,
            m_nodes, m_slot_owner,
            [this](const std::string& key) { return choose_node_handle_by_key(key); },
            [this](uint16_t slot) { return choose_node_handle_by_slot(slot); },
            [this](const std::string& host, int32_t port) { return find_or_create_node(host, port); },
            [this] { return should_auto_refresh(); },
            [this] { return refresh_slots_task(); });
    }

    uint16_t RedissClusterClient::crc16(const uint8_t* data, size_t len) { return compute_crc16(data, len); }

    std::string RedissClusterClient::extract_hash_tag(const std::string& key)
    {
        return std::string(extract_hash_tag_view(key));
    }
#endif
} // namespace galay::redis
