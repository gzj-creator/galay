#include "topology_client.h"
#include "../base/redis_log.h"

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
        const std::string& readonly_wire_command()
        {
            static const std::string kCmd("*1\r\n$8\r\nREADONLY\r\n");
            return kCmd;
        }

        const RedisBorrowedCommand& readonly_borrowed_command()
        {
            static const RedisBorrowedCommand kBorrowed(readonly_wire_command(), 1);
            return kBorrowed;
        }

        class AsyncMutexUnlockGuard
        {
        public:
            explicit AsyncMutexUnlockGuard(galay::kernel::AsyncMutex* mutex = nullptr) noexcept
                : m_mutex(mutex)
            {
            }

            AsyncMutexUnlockGuard(const AsyncMutexUnlockGuard&) = delete;
            AsyncMutexUnlockGuard& operator=(const AsyncMutexUnlockGuard&) = delete;

            AsyncMutexUnlockGuard(AsyncMutexUnlockGuard&& other) noexcept
                : m_mutex(std::exchange(other.m_mutex, nullptr))
            {
            }

            AsyncMutexUnlockGuard& operator=(AsyncMutexUnlockGuard&& other) noexcept
            {
                if (this != &other) {
                    unlock();
                    m_mutex = std::exchange(other.m_mutex, nullptr);
                }
                return *this;
            }

            ~AsyncMutexUnlockGuard()
            {
                unlock();
            }

            void unlock() noexcept
            {
                if (m_mutex != nullptr) {
                    std::exchange(m_mutex, nullptr)->unlock();
                }
            }

        private:
            galay::kernel::AsyncMutex* m_mutex = nullptr;
        };

        class SingleflightCallerGuard
        {
        public:
            explicit SingleflightCallerGuard(std::atomic<size_t>* counter) noexcept
                : m_counter(counter)
            {
                if (m_counter != nullptr) {
                    m_counter->fetch_add(1, std::memory_order_seq_cst);
                }
            }

            SingleflightCallerGuard(const SingleflightCallerGuard&) = delete;
            SingleflightCallerGuard& operator=(const SingleflightCallerGuard&) = delete;

            ~SingleflightCallerGuard()
            {
                if (m_counter != nullptr) {
                    m_counter->fetch_sub(1, std::memory_order_seq_cst);
                }
            }

        private:
            std::atomic<size_t>* m_counter = nullptr;
        };

        RedisCommandResult clone_command_result(const RedisCommandResult& src)
        {
            if (!src.has_value()) {
                return std::unexpected(src.error());
            }
            std::vector<RedisValue> cloned;
            cloned.reserve(src->size());
            for (const auto& item : *src) {
                cloned.push_back(item.clone());
            }
            return cloned;
        }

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

        constexpr char ascii_upper(char ch) noexcept
        {
            return (ch >= 'a' && ch <= 'z') ? static_cast<char>(ch - ('a' - 'A')) : ch;
        }

        constexpr bool ascii_iequals(std::string_view lhs, std::string_view rhs) noexcept
        {
            if (lhs.size() != rhs.size()) {
                return false;
            }
            for (size_t i = 0; i < lhs.size(); ++i) {
                if (ascii_upper(lhs[i]) != ascii_upper(rhs[i])) {
                    return false;
                }
            }
            return true;
        }

        bool is_readonly_redis_command(std::string_view cmd) noexcept
        {
            static constexpr std::array<std::string_view, 56> kReadonlyCommands = {
                "GET", "MGET", "STRLEN", "GETRANGE", "SUBSTR", "GETBIT", "BITCOUNT", "BITPOS",
                "EXISTS", "TYPE", "TTL", "PTTL", "EXPIRETIME", "PEXPIRETIME", "DUMP",
                "HGET", "HMGET", "HGETALL", "HEXISTS", "HLEN", "HKEYS", "HVALS", "HSTRLEN", "HRANDFIELD", "HSCAN",
                "LLEN", "LINDEX", "LRANGE", "LPOS",
                "SCARD", "SISMEMBER", "SMISMEMBER", "SMEMBERS", "SRANDMEMBER", "SDIFF", "SINTER", "SUNION", "SSCAN",
                "ZCARD", "ZCOUNT", "ZLEXCOUNT", "ZSCORE", "ZMSCORE", "ZRANK", "ZREVRANK",
                "ZRANGE", "ZREVRANGE", "ZRANGEBYSCORE", "ZREVRANGEBYSCORE", "ZRANGEBYLEX", "ZREVRANGEBYLEX",
                "ZRANDMEMBER", "ZSCAN",
                "PFCOUNT", "XLEN", "XRANGE",
            };
            for (const auto candidate : kReadonlyCommands) {
                if (ascii_iequals(cmd, candidate)) {
                    return true;
                }
            }
            return ascii_iequals(cmd, "XREVRANGE") ||
                   ascii_iequals(cmd, "XINFO") ||
                   ascii_iequals(cmd, "GEOPOS") ||
                   ascii_iequals(cmd, "GEODIST") ||
                   ascii_iequals(cmd, "GEOHASH") ||
                   ascii_iequals(cmd, "GEOSEARCH") ||
                   ascii_iequals(cmd, "SCAN");
        }

        template <typename ValueLike>
        std::string value_to_string(const ValueLike& value)
        {
            if (value.is_string()) {
                return std::string(value.to_string_view());
            }
            if (value.is_status()) {
                return std::string(value.to_status_view());
            }
            if (value.is_integer()) {
                char buf[32];
                const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value.to_integer());
                return ec == std::errc() ? std::string(buf, ptr) : std::string{};
            }
            return {};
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
            std::string target_host = strip_ipv6_brackets(address.host);
            RedisConnectOptions options;
            options.username = address.username;
            options.password = address.password;
            options.db_index = address.db_index;
            options.version = address.version;
            return client->connect(target_host, address.port, std::move(options));
        }

#ifdef GALAY_SSL_FEATURE_ENABLED
        detail::RedissConnectOperation connect_to_address(RedissClient* client, const RedisNodeAddress& address)
        {
            std::string target_host = strip_ipv6_brackets(address.host);
            RedisConnectOptions options;
            options.username = address.username;
            options.password = address.password;
            options.db_index = address.db_index;
            options.version = address.version;
            return client->connect(target_host, address.port, std::move(options));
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

        template <typename RefreshFn>
        Task<RedisCommandResult> run_singleflight_refresh(detail::TopologySingleflight* singleflight,
                                                          RefreshFn refresh_fn)
        {
            if (singleflight == nullptr) {
                co_return unwrap_redis_command_task(co_await refresh_fn());
            }

            SingleflightCallerGuard caller_guard(&singleflight->active_callers);
            const uint64_t observed_epoch =
                singleflight->completed_epoch.load(std::memory_order_seq_cst);

            auto lock_res = co_await singleflight->mutex.lock();
            if (!lock_res) {
                co_return std::unexpected(
                    RedisError(RedisErrorType::kInternal, std::string(lock_res.error().message())));
            }
            AsyncMutexUnlockGuard unlock_guard(&singleflight->mutex);

            if (singleflight->completed_epoch.load(std::memory_order_seq_cst) != observed_epoch) {
                co_return clone_command_result(singleflight->last_result);
            }

            auto result = unwrap_redis_command_task(co_await refresh_fn());
            singleflight->completed_epoch.fetch_add(1, std::memory_order_seq_cst);
            if (singleflight->active_callers.load(std::memory_order_seq_cst) > 1) {
                singleflight->last_result = clone_command_result(result);
            }
            co_return std::move(result);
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

        bool is_moved_error_reply(const RedisValue& value) noexcept
        {
            if (!value.is_error()) {
                return false;
            }
            const std::string_view err = value.to_error_view();
            return err.starts_with("MOVED ") || err.starts_with("MOVED\t");
        }

        bool is_readonly_write_error_reply(const RedisValue& value) noexcept
        {
            if (!value.is_error()) {
                return false;
            }
            const std::string_view err = value.to_error_view();
            return err.starts_with("READONLY");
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

        template <typename NodeHandleT, typename ClientT>
        ClientT* choose_read_client_raw(RedisReadPolicy policy,
                                        ClientT* master,
                                        const std::vector<std::shared_ptr<NodeHandleT>>& replicas,
                                        size_t& read_cursor)
        {
            if (policy == RedisReadPolicy::MasterOnly) {
                return master;
            }
            if (replicas.empty()) {
                return policy == RedisReadPolicy::ReplicaOnly ? nullptr : master;
            }
            if (policy == RedisReadPolicy::PreferReplica) {
                const size_t base = read_cursor % replicas.size();
                for (size_t i = 0; i < replicas.size(); ++i) {
                    const size_t idx = (base + i) % replicas.size();
                    const auto& handle = replicas[idx];
                    if (handle && handle->client && (handle->connected || handle->client->is_connected())) {
                        read_cursor = idx + 1;
                        return handle->client.get();
                    }
                }
            }
            const size_t base_index = read_cursor % replicas.size();
            for (size_t i = 0; i < replicas.size(); ++i) {
                const size_t idx = (base_index + i) % replicas.size();
                if (replicas[idx] && replicas[idx]->client) {
                    read_cursor = idx + 1;
                    return replicas[idx]->client.get();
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
            const std::string_view msg = value.to_error_view();
            if (msg.empty()) {
                return std::nullopt;
            }

            std::array<std::string_view, 3> parts{};
            size_t part_count = 0;
            size_t start = 0;
            while (start < msg.size() && part_count < parts.size()) {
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
                parts[part_count++] = msg.substr(start, end - start);
                start = end;
            }
            if (part_count < 3) {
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

            auto endpoint = parse_host_port(std::string(parts[2]));
            if (!endpoint.has_value()) {
                return std::nullopt;
            }
            info.host = std::move(endpoint->first);
            info.port = endpoint->second;
            return info;
        }

        template <typename ClusterNodeT>
        std::shared_ptr<ClusterNodeT> select_cluster_node_by_slot(
            const std::vector<std::shared_ptr<ClusterNodeT>>& nodes,
            const std::array<int, 16384>& slot_owner,
            uint16_t slot) noexcept
        {
            if (nodes.empty()) {
                return nullptr;
            }
            const int owner = slot_owner[slot];
            if (owner >= 0 && static_cast<size_t>(owner) < nodes.size() && nodes[owner]) {
                return nodes[owner];
            }
            for (const auto& node : nodes) {
                if (!node || node->is_replica) {
                    continue;
                }
                if (slot >= node->address.slot_start && slot <= node->address.slot_end) {
                    return node;
                }
            }
            for (const auto& node : nodes) {
                if (node && !node->is_replica) {
                    return node;
                }
            }
            return nodes.front();
        }

        template <typename ClusterNodeT, typename MakeClientFn>
        std::shared_ptr<ClusterNodeT> find_or_append_cluster_node(
            std::vector<std::shared_ptr<ClusterNodeT>>& nodes,
            const std::string& host,
            int32_t port,
            MakeClientFn&& make_client)
        {
            const std::string normalized_host = strip_ipv6_brackets(host);
            for (const auto& node : nodes) {
                if (node &&
                    strip_ipv6_brackets(node->address.host) == normalized_host &&
                    node->address.port == port) {
                    return node;
                }
            }
            auto node = std::make_shared<ClusterNodeT>();
            if (!nodes.empty() && nodes.front()) {
                node->address.username = nodes.front()->address.username;
                node->address.password = nodes.front()->address.password;
                node->address.db_index = nodes.front()->address.db_index;
                node->address.version = nodes.front()->address.version;
            }
            node->address.host = normalized_host;
            node->address.port = port;
            node->address.slot_start = 16383;
            node->address.slot_end = 0;
            node->client = make_client();
            node->node_index = nodes.size();
            node->connected = false;
            nodes.push_back(node);
            return node;
        }

        template <typename ClusterNodeT, typename FindOrCreateFn>
        bool apply_cluster_slots_reply(const std::vector<RedisValue>& values,
                                       std::vector<std::shared_ptr<ClusterNodeT>>& nodes,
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
            std::vector<bool> seen_master(nodes.size(), false);
            std::vector<bool> seen_replica(nodes.size(), false);
            std::vector<std::vector<size_t>> staged_replicas(nodes.size());
            bool has_valid_slot_range = false;

            auto ensure_staging_capacity = [&]() {
                if (seen_master.size() < nodes.size()) {
                    seen_master.resize(nodes.size(), false);
                    seen_replica.resize(nodes.size(), false);
                    staged_replicas.resize(nodes.size());
                }
            };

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
                const auto master_arr = row_values[2].to_array();
                if (master_arr.size() < 2) {
                    continue;
                }
                const std::string host = strip_ipv6_brackets(value_to_string(master_arr[0]));
                int32_t port = 0;
                if (host.empty() || !parse_int32(value_to_string(master_arr[1]), &port) ||
                    port <= 0 || port > 65535) {
                    continue;
                }
                auto master_node = find_or_create(host, port);
                if (!master_node) {
                    continue;
                }
                ensure_staging_capacity();

                const size_t master_idx = master_node->node_index;
                if (!seen_master[master_idx]) {
                    master_node->address.slot_start = static_cast<uint16_t>(start);
                    master_node->address.slot_end = static_cast<uint16_t>(end);
                    seen_master[master_idx] = true;
                } else {
                    master_node->address.slot_start =
                        static_cast<uint16_t>(std::min<int64_t>(master_node->address.slot_start, start));
                    master_node->address.slot_end =
                        static_cast<uint16_t>(std::max<int64_t>(master_node->address.slot_end, end));
                }

                for (size_t r = 3; r < row_values.size(); ++r) {
                    if (!row_values[r].is_array()) {
                        continue;
                    }
                    const auto rep_arr = row_values[r].to_array();
                    if (rep_arr.size() < 2) {
                        continue;
                    }
                    const std::string rep_host = strip_ipv6_brackets(value_to_string(rep_arr[0]));
                    int32_t rep_port = 0;
                    if (rep_host.empty() || !parse_int32(value_to_string(rep_arr[1]), &rep_port) ||
                        rep_port <= 0 || rep_port > 65535) {
                        continue;
                    }
                    auto rep_node = find_or_create(rep_host, rep_port);
                    if (!rep_node || rep_node->node_index == master_idx) {
                        continue;
                    }
                    ensure_staging_capacity();
                    seen_replica[rep_node->node_index] = true;
                    auto& rep_list = staged_replicas[master_idx];
                    if (std::find(rep_list.begin(), rep_list.end(), rep_node->node_index) == rep_list.end()) {
                        rep_list.push_back(rep_node->node_index);
                    }
                }

                const int owner = static_cast<int>(master_idx);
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

            for (size_t idx = 0; idx < nodes.size() && idx < seen_master.size(); ++idx) {
                if (!nodes[idx]) {
                    continue;
                }
                if (seen_master[idx]) {
                    nodes[idx]->is_replica = false;
                    nodes[idx]->replica_indices = std::move(staged_replicas[idx]);
                } else if (seen_replica[idx]) {
                    nodes[idx]->is_replica = true;
                    nodes[idx]->replica_indices.clear();
                }
            }

            slot_owner = new_owner;
            slot_cache_ready = true;
            last_refresh_time = std::chrono::steady_clock::now();
            return true;
        }

        template <typename NodeHandleT, typename MakeClientFn>
        Task<RedisCommandResult> refresh_sentinel_topology(
            std::vector<std::shared_ptr<NodeHandleT>>& sentinels,
            const std::string& sentinel_master_name,
            std::shared_ptr<NodeHandleT>& master_node,
            RedisNodeAddress& master_address,
            std::vector<std::shared_ptr<NodeHandleT>>& replicas,
            MakeClientFn make_client)
        {
            if (sentinels.empty()) {
                co_return std::unexpected(
                    RedisError(RedisErrorType::kConnection, "No available sentinel"));
            }

            const std::vector<std::string> master_query_args{"get-master-addr-by-name", sentinel_master_name};
            const RedisEncodedCommand master_query_cmd = encode_command("SENTINEL", master_query_args);
            const RedisBorrowedCommand master_query_borrowed(
                master_query_cmd.encoded, master_query_cmd.expected_replies);
            const auto sentinels_snapshot = sentinels;

            std::shared_ptr<NodeHandleT> selected;
            std::vector<RedisValue> master_values;
            RedisNodeAddress latest_master = master_address;
            RedisError last_error(RedisErrorType::kConnection, "No available sentinel");

            for (const auto& sentinel : sentinels_snapshot) {
                if (!sentinel || !sentinel->client) {
                    continue;
                }
                const auto sentinel_client = sentinel->client;

                auto lock_res = co_await sentinel->io_mutex.lock();
                if (!lock_res) {
                    last_error = RedisError(RedisErrorType::kInternal, std::string(lock_res.error().message()));
                    continue;
                }
                AsyncMutexUnlockGuard sentinel_guard(&sentinel->io_mutex);

                if (sentinel_client->is_connected()) {
                    sentinel->connected = true;
                } else {
                    sentinel->connected = false;
                    auto connect_result = co_await connect_to_address(sentinel_client.get(), sentinel->address);
                    if (!connect_result) {
                        last_error = connect_result.error();
                        continue;
                    }
                    sentinel->connected = true;
                }

                auto master_reply = co_await sentinel_client->command_borrowed(master_query_borrowed);
                if (!master_reply) {
                    if (!sentinel_client->is_connected() || is_retryable_topology_error(master_reply.error())) {
                        sentinel->connected = false;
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

                selected = sentinel;
                latest_master = std::move(parsed_master);
                master_values = std::move(master_reply.value().value());
                break;
            }

            if (!selected || !selected->client) {
                co_return std::unexpected(std::move(last_error));
            }

            latest_master.host = strip_ipv6_brackets(latest_master.host);
            const bool master_changed = !master_node ||
                                        strip_ipv6_brackets(master_address.host) != latest_master.host ||
                                        master_address.port != latest_master.port;
            master_address = latest_master;
            if (master_changed) {
                auto old_master = std::exchange(master_node, nullptr);
                auto next_master = std::make_shared<NodeHandleT>();
                next_master->address = latest_master;
                next_master->client = make_client();
                next_master->connected = false;
                master_node = std::move(next_master);

                if (old_master && old_master->client) {
                    auto old_lock = co_await old_master->io_mutex.lock();
                    AsyncMutexUnlockGuard old_guard(old_lock ? &old_master->io_mutex : nullptr);
                    old_master->connected = false;
                    auto closed = co_await old_master->client->close();
                    if (!closed) {
                        REDIS_LOG_DEBUG("[sentinel]", "Closing stale master failed: {}", closed.error().message());
                    }
                }
            } else if (master_node) {
                master_node->address = latest_master;
            }

            const std::vector<std::string> replicas_query_args{"replicas", sentinel_master_name};
            const RedisEncodedCommand replicas_query_cmd = encode_command("SENTINEL", replicas_query_args);
            const RedisBorrowedCommand replicas_query_borrowed(
                replicas_query_cmd.encoded, replicas_query_cmd.expected_replies);
            const auto selected_client = selected->client;

            std::optional<std::vector<RedisValue>> replicas_values;
            {
                auto lock_res = co_await selected->io_mutex.lock();
                if (lock_res) {
                    AsyncMutexUnlockGuard sentinel_guard(&selected->io_mutex);
                    auto replicas_reply = co_await selected_client->command_borrowed(replicas_query_borrowed);
                    if (replicas_reply && replicas_reply.value().has_value()) {
                        replicas_values = std::move(replicas_reply.value().value());
                    }
                }
            }

            if (replicas_values.has_value()) {
                std::vector<RedisNodeAddress> parsed_replicas;
                if (parse_sentinel_replicas_reply(*replicas_values, master_address, &parsed_replicas)) {
                    std::vector<std::shared_ptr<NodeHandleT>> next_replicas;
                    next_replicas.reserve(parsed_replicas.size());
                    for (const auto& addr : parsed_replicas) {
                        auto handle = std::make_shared<NodeHandleT>();
                        handle->address = addr;
                        handle->client = make_client();
                        auto connect_res = co_await connect_to_address(handle->client.get(), addr);
                        handle->connected = connect_res.has_value();
                        next_replicas.push_back(std::move(handle));
                    }
                    replicas = std::move(next_replicas);
                }
            }

            co_return std::move(master_values);
        }

        template <typename NodeHandleT>
        Task<RedisCommandResult> execute_on_ms_node(const std::shared_ptr<NodeHandleT>& node,
                                                    const RedisBorrowedCommand& borrowed_cmd,
                                                    bool is_replica_read)
        {
            if (!node || !node->client) {
                co_return std::unexpected(
                    RedisError(RedisErrorType::kConnection, "Target Redis node unavailable"));
            }
            const auto client = node->client;

            auto lock_res = co_await node->io_mutex.lock();
            if (!lock_res) {
                co_return std::unexpected(
                    RedisError(RedisErrorType::kInternal, std::string(lock_res.error().message())));
            }
            AsyncMutexUnlockGuard io_guard(&node->io_mutex);

            if (client->is_connected()) {
                node->connected = true;
            } else {
                node->connected = false;
                node->readonly_enabled = false;
                auto connect_result = co_await connect_to_address(client.get(), node->address);
                if (!connect_result) {
                    co_return std::unexpected(connect_result.error());
                }
                node->connected = true;
            }

            auto exec_result = co_await client->command_borrowed(borrowed_cmd);
            if (!exec_result) {
                if (!client->is_connected() || is_retryable_topology_error(exec_result.error())) {
                    node->connected = false;
                    node->readonly_enabled = false;
                }
                co_return std::unexpected(exec_result.error());
            }
            if (!exec_result.value().has_value() || exec_result.value()->empty()) {
                co_return std::unexpected(
                    RedisError(RedisErrorType::kParse, "Empty response from redis command"));
            }

            auto values = std::move(exec_result.value().value());
            if (is_replica_read && !node->readonly_enabled && is_moved_error_reply(values.front())) {
                const auto& ro_borrowed = readonly_borrowed_command();
                auto ro_res = co_await client->command_borrowed(ro_borrowed);
                if (ro_res && ro_res.value().has_value() && !ro_res.value()->empty() &&
                    !ro_res.value()->front().is_error()) {
                    node->readonly_enabled = true;
                    auto retry_res = co_await client->command_borrowed(borrowed_cmd);
                    if (!retry_res) {
                        if (!client->is_connected() || is_retryable_topology_error(retry_res.error())) {
                            node->connected = false;
                            node->readonly_enabled = false;
                        }
                        co_return std::unexpected(retry_res.error());
                    }
                    if (!retry_res.value().has_value() || retry_res.value()->empty()) {
                        co_return std::unexpected(
                            RedisError(RedisErrorType::kParse, "Empty response after READONLY handshake"));
                    }
                    values = std::move(retry_res.value().value());
                }
            }

            co_return std::move(values);
        }

        template <typename NodeHandleT, typename EnsureMasterNodeFn, typename RefreshSentinelFn>
        Task<RedisCommandResult> run_master_slave_command(
            bool prefer_read,
            std::string cmd,
            std::vector<std::string> args,
            size_t max_attempts,
            RedisReadPolicy read_policy,
            size_t& read_cursor,
            const std::vector<std::shared_ptr<NodeHandleT>>& replicas,
            bool has_sentinels,
            EnsureMasterNodeFn ensure_master_node,
            RefreshSentinelFn refresh_sentinel_fn)
        {
            RedisCommandResult final_result = std::unexpected(
                RedisError(RedisErrorType::kConnection, "Command execution not started"));

            max_attempts = std::max<size_t>(1, max_attempts);
            const RedisEncodedCommand encoded_cmd = encode_command(cmd, args);
            const RedisBorrowedCommand borrowed_cmd(encoded_cmd.encoded, encoded_cmd.expected_replies);

            for (size_t attempt = 0; attempt < max_attempts; ++attempt) {
                if (prefer_read && read_policy != RedisReadPolicy::MasterOnly) {
                    const auto replicas_snapshot = replicas;
                    if (!replicas_snapshot.empty()) {
                        const size_t total_reps = replicas_snapshot.size();
                        const size_t start_idx = read_cursor % total_reps;
                        if (read_policy == RedisReadPolicy::RoundRobinReplica ||
                            read_policy == RedisReadPolicy::ReplicaOnly) {
                            read_cursor = (start_idx + 1) % total_reps;
                        }

                        std::vector<size_t> candidate_order;
                        candidate_order.reserve(total_reps);
                        if (read_policy == RedisReadPolicy::PreferReplica) {
                            for (size_t i = 0; i < total_reps; ++i) {
                                const size_t idx = (start_idx + i) % total_reps;
                                const auto& rep = replicas_snapshot[idx];
                                if (rep && rep->client && (rep->connected || rep->client->is_connected())) {
                                    candidate_order.push_back(idx);
                                }
                            }
                            for (size_t i = 0; i < total_reps; ++i) {
                                const size_t idx = (start_idx + i) % total_reps;
                                if (std::find(candidate_order.begin(), candidate_order.end(), idx) ==
                                    candidate_order.end()) {
                                    candidate_order.push_back(idx);
                                }
                            }
                            read_cursor = (start_idx + 1) % total_reps;
                        } else {
                            for (size_t i = 0; i < total_reps; ++i) {
                                candidate_order.push_back((start_idx + i) % total_reps);
                            }
                        }

                        for (const size_t rep_idx : candidate_order) {
                            const auto rep_node = replicas_snapshot[rep_idx];
                            if (!rep_node || !rep_node->client) {
                                continue;
                            }
                            auto rep_res = unwrap_redis_command_task(
                                co_await execute_on_ms_node(rep_node, borrowed_cmd, true));
                            if (rep_res.has_value()) {
                                if (!is_moved_error_reply(rep_res->front())) {
                                    co_return std::move(rep_res);
                                }
                                final_result = std::unexpected(
                                    RedisError(RedisErrorType::kCommand, rep_res->front().to_error()));
                                continue;
                            }
                            final_result = std::move(rep_res);
                            if (!is_retryable_topology_error(final_result.error())) {
                                co_return final_result;
                            }
                        }
                    } else if (read_policy == RedisReadPolicy::ReplicaOnly) {
                        final_result = std::unexpected(
                            RedisError(RedisErrorType::kConnection, "No replica available for ReplicaOnly policy"));
                    }

                    if (read_policy == RedisReadPolicy::ReplicaOnly) {
                        if (has_sentinels && (attempt + 1) < max_attempts &&
                            unwrap_redis_command_task(co_await refresh_sentinel_fn()).has_value()) {
                            continue;
                        }
                        break;
                    }
                    // PreferReplica / RoundRobinReplica: all replicas unavailable -> fall back to master!
                }

                const auto master_node = ensure_master_node();
                auto master_res = unwrap_redis_command_task(
                    co_await execute_on_ms_node(master_node, borrowed_cmd, false));
                if (master_res.has_value()) {
                    if (!prefer_read && is_readonly_write_error_reply(master_res->front()) &&
                        has_sentinels && (attempt + 1) < max_attempts &&
                        unwrap_redis_command_task(co_await refresh_sentinel_fn()).has_value()) {
                        continue;
                    }
                    co_return std::move(master_res);
                }

                final_result = std::move(master_res);
                if (is_retryable_topology_error(final_result.error()) && (attempt + 1) < max_attempts) {
                    if (has_sentinels) {
                        if (unwrap_redis_command_task(co_await refresh_sentinel_fn()).has_value()) {
                            continue;
                        }
                        break;
                    }
                    continue;
                }
                break;
            }

            co_return final_result;
        }

        template <typename ClusterNodeT, typename ApplySlotsFn>
        Task<RedisCommandResult> refresh_cluster_topology(
            std::vector<std::shared_ptr<ClusterNodeT>>& nodes,
            ApplySlotsFn apply_slots)
        {
            if (nodes.empty()) {
                co_return std::unexpected(
                    RedisError(RedisErrorType::kConnection, "No cluster node configured"));
            }

            RedisCommandBuilder command_builder;
            const RedisEncodedCommand slots_cmd = command_builder.cluster_slots();
            const RedisBorrowedCommand slots_borrowed(slots_cmd.encoded, slots_cmd.expected_replies);
            RedisError last_error(RedisErrorType::kConnection, "No valid cluster client");
            const auto seeds_snapshot = nodes;

            for (const auto& seed : seeds_snapshot) {
                if (!seed || !seed->client) {
                    continue;
                }
                const auto seed_client = seed->client;

                auto lock_res = co_await seed->io_mutex.lock();
                if (!lock_res) {
                    last_error = RedisError(RedisErrorType::kInternal, std::string(lock_res.error().message()));
                    continue;
                }
                AsyncMutexUnlockGuard seed_guard(&seed->io_mutex);

                if (seed_client->is_connected()) {
                    seed->connected = true;
                } else {
                    seed->connected = false;
                    seed->readonly_enabled = false;
                    auto connect_result = co_await connect_to_address(seed_client.get(), seed->address);
                    if (!connect_result) {
                        last_error = connect_result.error();
                        continue;
                    }
                    seed->connected = true;
                }

                auto slots_result = co_await seed_client->command_borrowed(slots_borrowed);
                if (!slots_result) {
                    if (!seed_client->is_connected() || is_retryable_topology_error(slots_result.error())) {
                        seed->connected = false;
                        seed->readonly_enabled = false;
                    }
                    last_error = slots_result.error();
                    continue;
                }
                if (!slots_result.value().has_value()) {
                    last_error = RedisError(RedisErrorType::kParse, "CLUSTER SLOTS returned empty payload");
                    continue;
                }

                seed_guard.unlock();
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

        template <typename ClusterNodeT>
        Task<RedisCommandResult> execute_on_cluster_node(const std::shared_ptr<ClusterNodeT>& node,
                                                         const RedisBorrowedCommand& borrowed_cmd,
                                                         bool require_readonly)
        {
            if (!node || !node->client) {
                co_return std::unexpected(
                    RedisError(RedisErrorType::kConnection, "No target cluster node"));
            }
            const auto client = node->client;

            auto lock_res = co_await node->io_mutex.lock();
            if (!lock_res) {
                co_return std::unexpected(
                    RedisError(RedisErrorType::kInternal, std::string(lock_res.error().message())));
            }
            AsyncMutexUnlockGuard io_guard(&node->io_mutex);

            if (client->is_connected()) {
                node->connected = true;
            } else {
                node->connected = false;
                node->readonly_enabled = false;
                auto connect_result = co_await connect_to_address(client.get(), node->address);
                if (!connect_result) {
                    co_return std::unexpected(connect_result.error());
                }
                node->connected = true;
            }

            if (require_readonly && !node->readonly_enabled) {
                const auto& ro_borrowed = readonly_borrowed_command();
                auto ro_res = co_await client->command_borrowed(ro_borrowed);
                if (!ro_res) {
                    if (!client->is_connected() || is_retryable_topology_error(ro_res.error())) {
                        node->connected = false;
                        node->readonly_enabled = false;
                    }
                    co_return std::unexpected(ro_res.error());
                }
                if (!ro_res.value().has_value() || ro_res.value()->empty()) {
                    co_return std::unexpected(
                        RedisError(RedisErrorType::kParse, "Cluster replica READONLY returned empty payload"));
                }
                if (ro_res.value()->front().is_error()) {
                    co_return std::unexpected(
                        RedisError(RedisErrorType::kCommand, ro_res.value()->front().to_error()));
                }
                node->readonly_enabled = true;
            }

            auto exec_result = co_await client->command_borrowed(borrowed_cmd);
            if (!exec_result) {
                if (!client->is_connected() || is_retryable_topology_error(exec_result.error())) {
                    node->connected = false;
                    node->readonly_enabled = false;
                }
                co_return std::unexpected(exec_result.error());
            }
            if (!exec_result.value().has_value() || exec_result.value()->empty()) {
                co_return std::unexpected(
                    RedisError(RedisErrorType::kParse, "Cluster command returned empty payload"));
            }

            co_return std::move(exec_result.value().value());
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
            RedisReadPolicy read_policy,
            size_t& read_cursor,
            std::vector<std::shared_ptr<ClusterNodeT>>& nodes,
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
            const RedisBorrowedCommand borrowed_cmd(encoded_cmd.encoded, encoded_cmd.expected_replies);
            const bool readonly_cmd = is_readonly_redis_command(cmd);

            std::optional<RedisCommandBuilder> asking_builder;
            std::vector<size_t> failed_replicas;
            RedisError last_error(RedisErrorType::kCommand, "Exceeded redirect retry limit");

            for (size_t attempt = 0; attempt < max_attempts; ++attempt) {
                std::shared_ptr<ClusterNodeT> master_target;
                if (force_key_routing && !routing_key.empty()) {
                    master_target = choose_by_key(routing_key);
                } else if (!args.empty()) {
                    master_target = choose_by_key(args.front());
                } else {
                    master_target = choose_by_slot(0);
                }

                std::optional<RedisCommandResult> attempt_result;

                if (readonly_cmd && read_policy != RedisReadPolicy::MasterOnly && master_target) {
                    const auto replica_indices = master_target->replica_indices;
                    if (!replica_indices.empty()) {
                        const size_t rep_count = replica_indices.size();
                        const size_t start_pos = read_cursor % rep_count;
                        std::vector<size_t> candidate_indices;
                        candidate_indices.reserve(rep_count);

                        if (read_policy == RedisReadPolicy::PreferReplica) {
                            for (size_t i = 0; i < rep_count; ++i) {
                                const size_t node_idx = replica_indices[(start_pos + i) % rep_count];
                                if (node_idx < nodes.size() && nodes[node_idx] &&
                                    std::find(failed_replicas.begin(), failed_replicas.end(), node_idx) ==
                                        failed_replicas.end() &&
                                    (nodes[node_idx]->connected ||
                                     (nodes[node_idx]->client && nodes[node_idx]->client->is_connected()))) {
                                    candidate_indices.push_back(node_idx);
                                }
                            }
                        }
                        for (size_t i = 0; i < rep_count; ++i) {
                            const size_t node_idx = replica_indices[(start_pos + i) % rep_count];
                            if (node_idx < nodes.size() && nodes[node_idx] &&
                                std::find(failed_replicas.begin(), failed_replicas.end(), node_idx) ==
                                    failed_replicas.end() &&
                                std::find(candidate_indices.begin(), candidate_indices.end(), node_idx) ==
                                    candidate_indices.end()) {
                                candidate_indices.push_back(node_idx);
                            }
                        }
                        read_cursor = (start_pos + 1) % rep_count;

                        for (const size_t rep_node_idx : candidate_indices) {
                            const auto rep_node = nodes[rep_node_idx];
                            auto rep_res = unwrap_redis_command_task(
                                co_await execute_on_cluster_node(rep_node, borrowed_cmd, true));
                            if (rep_res.has_value()) {
                                attempt_result.emplace(std::move(rep_res));
                                break;
                            }
                            failed_replicas.push_back(rep_node_idx);
                            last_error = rep_res.error();
                        }
                    }

                    if (!attempt_result.has_value() && read_policy == RedisReadPolicy::ReplicaOnly) {
                        if (replica_indices.empty()) {
                            last_error = RedisError(
                                RedisErrorType::kConnection, "No cluster replica available for ReplicaOnly policy");
                        }
                        if (allow_auto_refresh && (attempt + 1) < max_attempts &&
                            unwrap_redis_command_task(co_await refresh_slots_fn()).has_value()) {
                            failed_replicas.clear();
                            continue;
                        }
                        co_return std::unexpected(std::move(last_error));
                    }
                }

                if (!attempt_result.has_value()) {
                    if (!master_target || !master_target->client) {
                        co_return std::unexpected(
                            RedisError(RedisErrorType::kConnection, "No target cluster node"));
                    }
                    attempt_result.emplace(unwrap_redis_command_task(
                        co_await execute_on_cluster_node(master_target, borrowed_cmd, false)));
                }

                if (!attempt_result->has_value()) {
                    last_error = attempt_result->error();
                    if (is_retryable_topology_error(last_error) && (attempt + 1) < max_attempts) {
                        if (allow_auto_refresh) {
                            if (auto refresh_res = unwrap_redis_command_task(co_await refresh_slots_fn());
                                !refresh_res) {
                                REDIS_LOG_DEBUG("[cluster]", "Slot refresh after node error failed: {}",
                                                refresh_res.error().message());
                            }
                        }
                        continue;
                    }
                    co_return std::unexpected(std::move(last_error));
                }

                auto values = std::move(attempt_result->value());
                const auto redirect = parse_redirect_reply<RedirectInfoT>(values.front());
                if (!redirect.has_value()) {
                    co_return std::move(values);
                }

                auto redirect_node = find_or_create(redirect->host, redirect->port);
                if (!redirect_node || !redirect_node->client) {
                    co_return std::unexpected(
                        RedisError(RedisErrorType::kConnection, "Redirect target node unavailable"));
                }

                if (redirect->type == RedirectInfoT::Type::Moved) {
                    redirect_node->is_replica = false;
                    slot_owner[redirect->slot] = static_cast<int>(redirect_node->node_index);
                    {
                        const auto redirect_client = redirect_node->client;
                        auto lock_res = co_await redirect_node->io_mutex.lock();
                        if (!lock_res) {
                            co_return std::unexpected(
                                RedisError(RedisErrorType::kInternal, std::string(lock_res.error().message())));
                        }
                        AsyncMutexUnlockGuard redirect_guard(&redirect_node->io_mutex);
                        if (redirect_client->is_connected()) {
                            redirect_node->connected = true;
                        } else {
                            redirect_node->connected = false;
                            redirect_node->readonly_enabled = false;
                            if (auto connect_result = co_await connect_to_address(
                                    redirect_client.get(), redirect_node->address);
                                !connect_result) {
                                co_return std::unexpected(connect_result.error());
                            }
                            redirect_node->connected = true;
                        }
                    }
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

                    std::vector<RedisValue> ask_values;
                    {
                        const auto redirect_client = redirect_node->client;
                        auto lock_res = co_await redirect_node->io_mutex.lock();
                        if (!lock_res) {
                            co_return std::unexpected(
                                RedisError(RedisErrorType::kInternal, std::string(lock_res.error().message())));
                        }
                        AsyncMutexUnlockGuard redirect_guard(&redirect_node->io_mutex);
                        if (redirect_client->is_connected()) {
                            redirect_node->connected = true;
                        } else {
                            redirect_node->connected = false;
                            redirect_node->readonly_enabled = false;
                            if (auto connect_result = co_await connect_to_address(
                                    redirect_client.get(), redirect_node->address);
                                !connect_result) {
                                co_return std::unexpected(connect_result.error());
                            }
                            redirect_node->connected = true;
                        }

                        auto asking_result = co_await redirect_client->batch(asking_builder->commands());
                        if (!asking_result) {
                            if (!redirect_client->is_connected() ||
                                is_retryable_topology_error(asking_result.error())) {
                                redirect_node->connected = false;
                                redirect_node->readonly_enabled = false;
                            }
                            co_return std::unexpected(asking_result.error());
                        }
                        if (!asking_result.value().has_value() || asking_result.value()->size() < 2) {
                            co_return std::unexpected(
                                RedisError(RedisErrorType::kParse, "ASK redirect response invalid"));
                        }
                        ask_values = std::move(asking_result.value().value());
                    }

                    std::vector<RedisValue> final_values;
                    final_values.push_back(std::move(ask_values[1]));
                    const auto chained = parse_redirect_reply<RedirectInfoT>(final_values.front());
                    if (chained.has_value()) {
                        if (chained->type == RedirectInfoT::Type::Moved) {
                            if (auto chained_node = find_or_create(chained->host, chained->port);
                                chained_node != nullptr) {
                                chained_node->is_replica = false;
                                slot_owner[chained->slot] = static_cast<int>(chained_node->node_index);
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

    std::shared_ptr<RedisMasterSlaveClient::NodeHandle> RedisMasterSlaveClient::ensure_master_node()
    {
        if (!m_master_node) {
            m_master_node = std::make_shared<NodeHandle>();
            m_master_node->address = m_master_address;
            m_master_node->client = std::make_shared<RedisClient<>>(m_scheduler, m_config);
        } else if (!m_master_node->client) {
            m_master_node->client = std::make_shared<RedisClient<>>(m_scheduler, m_config);
        }
        return m_master_node;
    }

    RedisClient<>* RedisMasterSlaveClient::ensure_master()
    {
        return ensure_master_node()->client.get();
    }

    RedisConnectOperation RedisMasterSlaveClient::connect_master(const RedisNodeAddress& master)
    {
        m_master_address = master;
        auto node = ensure_master_node();
        node->address = master;
        node->connected = false;
        node->readonly_enabled = false;
        return connect_to_address(node->client.get(), master);
    }

    RedisConnectOperation RedisMasterSlaveClient::add_replica(const RedisNodeAddress& replica)
    {
        auto handle = std::make_shared<NodeHandle>();
        handle->address = replica;
        handle->client = std::make_shared<RedisClient<>>(m_scheduler, m_config);
        handle->connected = false;
        auto* raw_client = handle->client.get();
        m_replicas.push_back(std::move(handle));
        return connect_to_address(raw_client, replica);
    }

    RedisConnectOperation RedisMasterSlaveClient::add_sentinel(const RedisNodeAddress& sentinel)
    {
        auto node = std::make_shared<NodeHandle>();
        node->address = sentinel;
        node->client = std::make_shared<RedisClient<>>(m_scheduler, m_config);
        node->connected = false;
        auto* raw_client = node->client.get();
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
        m_retry_config.max_attempts = m_auto_retry_attempts;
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
        const size_t configured = std::max(m_auto_retry_attempts, m_retry_config.max_attempts);
        const size_t max_attempts = auto_retry ? std::max<size_t>(1, configured) : size_t(1);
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
        return choose_read_client_raw(m_read_policy, ensure_master(), m_replicas, m_read_cursor);
    }

    RedisClient<>& RedisMasterSlaveClient::master() { return *ensure_master(); }

    std::optional<std::reference_wrapper<RedisClient<>>> RedisMasterSlaveClient::replica(size_t index)
    {
        if (index >= m_replicas.size() || !m_replicas[index] || !m_replicas[index]->client) {
            return std::nullopt;
        }
        return *m_replicas[index]->client;
    }

    size_t RedisMasterSlaveClient::replica_count() const noexcept { return m_replicas.size(); }

    bool RedisMasterSlaveClient::is_retryable_connection_error(const RedisError& error) const noexcept
    {
        return is_retryable_topology_error(error);
    }

    RedisClient<>* RedisMasterSlaveClient::choose_available_sentinel()
    {
        for (const auto& sentinel : m_sentinels) {
            if (sentinel && sentinel->client) {
                return sentinel->client.get();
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
        return run_singleflight_refresh(m_sentinel_singleflight.get(), [this] {
            return refresh_sentinel_topology(
                m_sentinels, m_sentinel_master_name, m_master_node, m_master_address, m_replicas,
                [this] { return std::make_shared<RedisClient<>>(m_scheduler, m_config); });
        });
    }

    Task<RedisCommandResult> RedisMasterSlaveClient::run_auto_task(
        bool prefer_read,
        std::string cmd,
        std::vector<std::string> args,
        size_t max_attempts)
    {
        return run_master_slave_command(
            prefer_read, std::move(cmd), std::move(args), max_attempts,
            m_read_policy, m_read_cursor, m_replicas, !m_sentinels.empty(),
            [this] { return ensure_master_node(); },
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
        auto cluster_node = std::make_shared<ClusterNode>();
        cluster_node->address = node;
        cluster_node->client = std::make_shared<RedisClient<>>(m_scheduler, m_config);
        cluster_node->node_index = m_nodes.size();
        cluster_node->connected = false;
        auto* raw_client = cluster_node->client.get();
        m_nodes.push_back(std::move(cluster_node));
        assign_slot_range(m_slot_owner, static_cast<int>(m_nodes.size() - 1), node.slot_start, node.slot_end);
        m_slot_cache_ready = true;
        return connect_to_address(raw_client, node);
    }

    void RedisClusterClient::set_slot_range(size_t node_index, uint16_t slot_start, uint16_t slot_end)
    {
        if (node_index >= m_nodes.size() || !m_nodes[node_index]) {
            return;
        }
        m_nodes[node_index]->address.slot_start = slot_start;
        m_nodes[node_index]->address.slot_end = slot_end;
        assign_slot_range(m_slot_owner, static_cast<int>(node_index), slot_start, slot_end);
        m_slot_cache_ready = true;
    }

    void RedisClusterClient::set_auto_refresh_interval(std::chrono::milliseconds interval)
    {
        if (interval.count() > 0) {
            m_auto_refresh_interval = interval;
            m_refresh_config.refresh_interval = interval;
        }
    }

    void RedisClusterClient::set_auto_retry_attempts(size_t attempts) noexcept
    {
        m_retry_config.max_attempts = std::max<size_t>(1, attempts);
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
        const size_t max_attempts = auto_retry ? std::max<size_t>(1, m_retry_config.max_attempts) : size_t(1);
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
        if (index >= m_nodes.size() || !m_nodes[index] || !m_nodes[index]->client) {
            return std::nullopt;
        }
        return *m_nodes[index]->client;
    }

    std::optional<RedisClusterClient::RedirectInfo> RedisClusterClient::parse_redirect(const RedisValue& value)
    {
        return parse_redirect_reply<RedirectInfo>(value);
    }

    std::shared_ptr<RedisClusterClient::ClusterNode> RedisClusterClient::choose_node_handle_by_slot(uint16_t slot) noexcept
    {
        return select_cluster_node_by_slot(m_nodes, m_slot_owner, slot);
    }

    std::shared_ptr<RedisClusterClient::ClusterNode> RedisClusterClient::choose_node_handle_by_key(const std::string& key) noexcept
    {
        return choose_node_handle_by_slot(key_slot(key));
    }

    RedisClient<>* RedisClusterClient::choose_node_by_slot(uint16_t slot) noexcept
    {
        auto node = choose_node_handle_by_slot(slot);
        return node ? node->client.get() : nullptr;
    }

    RedisClient<>* RedisClusterClient::choose_node_by_key(const std::string& key) noexcept
    {
        auto node = choose_node_handle_by_key(key);
        return node ? node->client.get() : nullptr;
    }

    std::shared_ptr<RedisClusterClient::ClusterNode> RedisClusterClient::find_or_create_node(
        const std::string& host, int32_t port)
    {
        return find_or_append_cluster_node(m_nodes, host, port, [this] {
            return std::make_shared<RedisClient<>>(m_scheduler, m_config);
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
        return run_singleflight_refresh(m_slots_singleflight.get(), [this] {
            return refresh_cluster_topology(
                m_nodes,
                [this](const std::vector<RedisValue>& values, std::string* err) {
                    return apply_cluster_slots(values, err);
                });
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
            m_read_policy, m_read_cursor, m_nodes, m_slot_owner,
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

    std::shared_ptr<RedissMasterSlaveClient::NodeHandle> RedissMasterSlaveClient::ensure_master_node()
    {
        if (!m_master_node) {
            m_master_node = std::make_shared<NodeHandle>();
            m_master_node->address = m_master_address;
            m_master_node->client = std::make_shared<RedissClient>(m_scheduler, m_config, m_tls_config);
        } else if (!m_master_node->client) {
            m_master_node->client = std::make_shared<RedissClient>(m_scheduler, m_config, m_tls_config);
        }
        return m_master_node;
    }

    RedissClient* RedissMasterSlaveClient::ensure_master()
    {
        return ensure_master_node()->client.get();
    }

    detail::RedissConnectOperation RedissMasterSlaveClient::connect_master(const RedisNodeAddress& master)
    {
        m_master_address = master;
        auto node = ensure_master_node();
        node->address = master;
        node->connected = false;
        node->readonly_enabled = false;
        return connect_to_address(node->client.get(), master);
    }

    detail::RedissConnectOperation RedissMasterSlaveClient::add_replica(const RedisNodeAddress& replica)
    {
        auto handle = std::make_shared<NodeHandle>();
        handle->address = replica;
        handle->client = std::make_shared<RedissClient>(m_scheduler, m_config, m_tls_config);
        handle->connected = false;
        auto* raw_client = handle->client.get();
        m_replicas.push_back(std::move(handle));
        return connect_to_address(raw_client, replica);
    }

    detail::RedissConnectOperation RedissMasterSlaveClient::add_sentinel(const RedisNodeAddress& sentinel)
    {
        auto node = std::make_shared<NodeHandle>();
        node->address = sentinel;
        node->client = std::make_shared<RedissClient>(m_scheduler, m_config, m_tls_config);
        node->connected = false;
        auto* raw_client = node->client.get();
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
        m_retry_config.max_attempts = m_auto_retry_attempts;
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
        const size_t configured = std::max(m_auto_retry_attempts, m_retry_config.max_attempts);
        const size_t max_attempts = auto_retry ? std::max<size_t>(1, configured) : size_t(1);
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
        return choose_read_client_raw(m_read_policy, ensure_master(), m_replicas, m_read_cursor);
    }

    RedissClient& RedissMasterSlaveClient::master() { return *ensure_master(); }

    std::optional<std::reference_wrapper<RedissClient>> RedissMasterSlaveClient::replica(size_t index)
    {
        if (index >= m_replicas.size() || !m_replicas[index] || !m_replicas[index]->client) {
            return std::nullopt;
        }
        return *m_replicas[index]->client;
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
        return run_singleflight_refresh(m_sentinel_singleflight.get(), [this] {
            return refresh_sentinel_topology(
                m_sentinels, m_sentinel_master_name, m_master_node, m_master_address, m_replicas,
                [this] { return std::make_shared<RedissClient>(m_scheduler, m_config, m_tls_config); });
        });
    }

    Task<RedisCommandResult> RedissMasterSlaveClient::run_auto_task(
        bool prefer_read,
        std::string cmd,
        std::vector<std::string> args,
        size_t max_attempts)
    {
        return run_master_slave_command(
            prefer_read, std::move(cmd), std::move(args), max_attempts,
            m_read_policy, m_read_cursor, m_replicas, !m_sentinels.empty(),
            [this] { return ensure_master_node(); },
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
        auto cluster_node = std::make_shared<ClusterNode>();
        cluster_node->address = node;
        cluster_node->client = std::make_shared<RedissClient>(m_scheduler, m_config, m_tls_config);
        cluster_node->node_index = m_nodes.size();
        cluster_node->connected = false;
        auto* raw_client = cluster_node->client.get();
        m_nodes.push_back(std::move(cluster_node));
        assign_slot_range(m_slot_owner, static_cast<int>(m_nodes.size() - 1), node.slot_start, node.slot_end);
        m_slot_cache_ready = true;
        return connect_to_address(raw_client, node);
    }

    void RedissClusterClient::set_slot_range(size_t node_index, uint16_t slot_start, uint16_t slot_end)
    {
        if (node_index >= m_nodes.size() || !m_nodes[node_index]) {
            return;
        }
        m_nodes[node_index]->address.slot_start = slot_start;
        m_nodes[node_index]->address.slot_end = slot_end;
        assign_slot_range(m_slot_owner, static_cast<int>(node_index), slot_start, slot_end);
        m_slot_cache_ready = true;
    }

    void RedissClusterClient::set_auto_refresh_interval(std::chrono::milliseconds interval)
    {
        if (interval.count() > 0) {
            m_auto_refresh_interval = interval;
            m_refresh_config.refresh_interval = interval;
        }
    }

    void RedissClusterClient::set_auto_retry_attempts(size_t attempts) noexcept
    {
        m_retry_config.max_attempts = std::max<size_t>(1, attempts);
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
        const size_t max_attempts = auto_retry ? std::max<size_t>(1, m_retry_config.max_attempts) : size_t(1);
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
        if (index >= m_nodes.size() || !m_nodes[index] || !m_nodes[index]->client) {
            return std::nullopt;
        }
        return *m_nodes[index]->client;
    }

    std::optional<RedissClusterClient::RedirectInfo> RedissClusterClient::parse_redirect(const RedisValue& value)
    {
        return parse_redirect_reply<RedirectInfo>(value);
    }

    std::shared_ptr<RedissClusterClient::ClusterNode> RedissClusterClient::choose_node_handle_by_slot(uint16_t slot) noexcept
    {
        return select_cluster_node_by_slot(m_nodes, m_slot_owner, slot);
    }

    std::shared_ptr<RedissClusterClient::ClusterNode> RedissClusterClient::choose_node_handle_by_key(const std::string& key) noexcept
    {
        return choose_node_handle_by_slot(key_slot(key));
    }

    RedissClient* RedissClusterClient::choose_node_by_slot(uint16_t slot) noexcept
    {
        auto node = choose_node_handle_by_slot(slot);
        return node ? node->client.get() : nullptr;
    }

    RedissClient* RedissClusterClient::choose_node_by_key(const std::string& key) noexcept
    {
        auto node = choose_node_handle_by_key(key);
        return node ? node->client.get() : nullptr;
    }

    std::shared_ptr<RedissClusterClient::ClusterNode> RedissClusterClient::find_or_create_node(
        const std::string& host, int32_t port)
    {
        return find_or_append_cluster_node(m_nodes, host, port, [this] {
            return std::make_shared<RedissClient>(m_scheduler, m_config, m_tls_config);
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
        return run_singleflight_refresh(m_slots_singleflight.get(), [this] {
            return refresh_cluster_topology(
                m_nodes,
                [this](const std::vector<RedisValue>& values, std::string* err) {
                    return apply_cluster_slots(values, err);
                });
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
            m_read_policy, m_read_cursor, m_nodes, m_slot_owner,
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
