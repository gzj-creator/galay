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
        int64_t steady_now_ns() noexcept
        {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                .count();
        }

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
                    m_counter->fetch_add(1, std::memory_order_acq_rel);
                }
            }

            SingleflightCallerGuard(const SingleflightCallerGuard&) = delete;
            SingleflightCallerGuard& operator=(const SingleflightCallerGuard&) = delete;

            ~SingleflightCallerGuard()
            {
                if (m_counter != nullptr) {
                    m_counter->fetch_sub(1, std::memory_order_acq_rel);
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

        template <typename ClientT>
        auto connect_to_address(ClientT* client, const RedisNodeAddress& address)
        {
            std::string target_host = strip_ipv6_brackets(address.host);
            RedisConnectOptions options;
            options.username = address.username;
            options.password = address.password;
            options.db_index = address.db_index;
            options.version = address.version;
            return client->connect(target_host, address.port, std::move(options));
        }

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
                singleflight->completed_epoch.load(std::memory_order_acquire);

            auto lock_res = co_await singleflight->mutex.lock();
            if (!lock_res) {
                co_return std::unexpected(
                    RedisError(RedisErrorType::kInternal, std::string(lock_res.error().message())));
            }
            AsyncMutexUnlockGuard unlock_guard(&singleflight->mutex);

            if (singleflight->completed_epoch.load(std::memory_order_acquire) != observed_epoch) {
                co_return clone_command_result(singleflight->last_result);
            }

            auto result = unwrap_redis_command_task(co_await refresh_fn());
            singleflight->completed_epoch.fetch_add(1, std::memory_order_acq_rel);
            if (singleflight->active_callers.load(std::memory_order_acquire) > 1) {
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
                                        std::atomic<size_t>& read_cursor) noexcept
        {
            if (policy == RedisReadPolicy::MasterOnly) {
                return master;
            }
            if (replicas.empty()) {
                return policy == RedisReadPolicy::ReplicaOnly ? nullptr : master;
            }
            const size_t total = replicas.size();
            const size_t base = total > 1
                ? (read_cursor.fetch_add(1, std::memory_order_relaxed) % total)
                : 0;
            if (policy == RedisReadPolicy::PreferReplica) {
                for (size_t i = 0; i < total; ++i) {
                    const size_t idx = (base + i) % total;
                    const auto& handle = replicas[idx];
                    if (handle && handle->client &&
                        (handle->connected.load(std::memory_order_acquire) || handle->client->is_connected())) {
                        return handle->client.get();
                    }
                }
            }
            for (size_t i = 0; i < total; ++i) {
                const size_t idx = (base + i) % total;
                if (replicas[idx] && replicas[idx]->client) {
                    return replicas[idx]->client.get();
                }
            }
            return policy == RedisReadPolicy::ReplicaOnly ? nullptr : master;
        }

        void assign_atomic_slot_range(std::array<std::atomic<int16_t>, 16384>& slot_owner,
                                      int16_t owner_index,
                                      uint16_t slot_start,
                                      uint16_t slot_end) noexcept
        {
            if (owner_index < 0 || slot_start > slot_end || slot_end > 16383) {
                return;
            }
            for (uint16_t slot = slot_start; slot <= slot_end; ++slot) {
                slot_owner[slot].store(owner_index, std::memory_order_release);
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

        template <typename ClientT>
        const detail::ClusterNodeRoute<ClientT>* select_cluster_route_by_slot(
            const detail::ClusterTopologyState<ClientT>& state,
            const detail::ClusterTopologySnapshot<ClientT>& snapshot,
            uint16_t slot) noexcept
        {
            const auto& routes = snapshot.routes;
            if (routes.empty()) {
                return nullptr;
            }
            const int16_t owner = state.slot_owner[slot].load(std::memory_order_acquire);
            if (owner >= 0 && static_cast<size_t>(owner) < routes.size() &&
                routes[static_cast<size_t>(owner)].node) {
                return &routes[static_cast<size_t>(owner)];
            }
            for (const auto& route : routes) {
                if (!route.node || route.node->is_replica.load(std::memory_order_acquire)) {
                    continue;
                }
                if (slot >= route.slot_start && slot <= route.slot_end) {
                    return &route;
                }
            }
            for (const auto& route : routes) {
                if (route.node && !route.node->is_replica.load(std::memory_order_acquire)) {
                    return &route;
                }
            }
            return &routes.front();
        }

        template <typename ClientT, typename MakeClientFn>
        std::shared_ptr<detail::MasterSlaveNodeHandle<ClientT>> ms_ensure_master_node(
            detail::MasterSlaveTopologyState<ClientT>& state,
            MakeClientFn&& make_client)
        {
            if (const auto snap = state.load_snapshot();
                snap && snap->master_node && snap->master_node->client) {
                return snap->master_node;
            }

            auto candidate_client = make_client();
            detail::TopologyWriterLock::Guard guard(state.writer_lock);
            const auto cur = state.load_snapshot();
            if (cur && cur->master_node && cur->master_node->client) {
                return cur->master_node;
            }
            auto* next = cur
                ? new detail::MasterSlaveTopologySnapshot<ClientT>(*cur)
                : new detail::MasterSlaveTopologySnapshot<ClientT>();
            auto handle = std::make_shared<detail::MasterSlaveNodeHandle<ClientT>>();
            handle->address = next->master_address;
            handle->client = std::move(candidate_client);
            next->master_node = handle;
            state.snapshot.publish(next);
            return handle;
        }

        template <typename ClientT, typename MakeClientFn>
        ClientT* ms_connect_master(
            detail::MasterSlaveTopologyState<ClientT>& state,
            const RedisNodeAddress& master,
            MakeClientFn&& make_client)
        {
            std::shared_ptr<ClientT> reusable_client;
            if (const auto snap = state.load_snapshot();
                snap && snap->master_node && snap->master_node->client &&
                !snap->master_node->connected.load(std::memory_order_acquire) &&
                !snap->master_node->client->is_connected()) {
                reusable_client = snap->master_node->client;
            }
            if (!reusable_client) {
                reusable_client = make_client();
            }

            auto handle = std::make_shared<detail::MasterSlaveNodeHandle<ClientT>>();
            handle->address = master;
            handle->client = std::move(reusable_client);
            handle->connected.store(false, std::memory_order_relaxed);
            ClientT* raw_client = handle->client.get();

            detail::TopologyWriterLock::Guard guard(state.writer_lock);
            const auto cur = state.load_snapshot();
            auto* next = cur
                ? new detail::MasterSlaveTopologySnapshot<ClientT>(*cur)
                : new detail::MasterSlaveTopologySnapshot<ClientT>();
            next->master_address = master;
            next->master_node = std::move(handle);
            state.snapshot.publish(next);
            return raw_client;
        }

        template <typename ClientT, typename MakeClientFn>
        ClientT* ms_append_node(
            detail::MasterSlaveTopologyState<ClientT>& state,
            const RedisNodeAddress& address,
            bool is_sentinel,
            MakeClientFn&& make_client)
        {
            auto handle = std::make_shared<detail::MasterSlaveNodeHandle<ClientT>>();
            handle->address = address;
            handle->client = make_client();
            handle->connected.store(false, std::memory_order_relaxed);
            ClientT* raw_client = handle->client.get();

            detail::TopologyWriterLock::Guard guard(state.writer_lock);
            const auto cur = state.load_snapshot();
            auto* next = cur
                ? new detail::MasterSlaveTopologySnapshot<ClientT>(*cur)
                : new detail::MasterSlaveTopologySnapshot<ClientT>();
            if (is_sentinel) {
                next->sentinels.push_back(std::move(handle));
            } else {
                next->replicas.push_back(std::move(handle));
            }
            state.snapshot.publish(next);
            return raw_client;
        }

        template <typename ClientT>
        std::shared_ptr<detail::ClusterTopologyNode<ClientT>> find_cluster_node_in_snapshot(
            const detail::ClusterTopologySnapshot<ClientT>& snap,
            std::string_view normalized_host,
            int32_t port) noexcept
        {
            for (const auto& route : snap.routes) {
                if (route.node &&
                    strip_ipv6_brackets(route.node->address.host) == normalized_host &&
                    route.node->address.port == port) {
                    return route.node;
                }
            }
            return nullptr;
        }

        template <typename ClientT, typename MakeClientFn>
        std::shared_ptr<detail::ClusterTopologyNode<ClientT>> cluster_find_or_create_node(
            detail::ClusterTopologyState<ClientT>& state,
            const std::string& host,
            int32_t port,
            MakeClientFn&& make_client)
        {
            const std::string normalized_host = strip_ipv6_brackets(host);
            if (const auto snap = state.load_snapshot(); snap) {
                if (auto found = find_cluster_node_in_snapshot(*snap, normalized_host, port)) {
                    return found;
                }
            }

            auto candidate_client = make_client();

            detail::TopologyWriterLock::Guard guard(state.writer_lock);
            const auto cur = state.load_snapshot();
            if (cur) {
                if (auto found = find_cluster_node_in_snapshot(*cur, normalized_host, port)) {
                    return found;
                }
            }
            auto* next = cur
                ? new detail::ClusterTopologySnapshot<ClientT>(*cur)
                : new detail::ClusterTopologySnapshot<ClientT>();
            auto node = std::make_shared<detail::ClusterTopologyNode<ClientT>>();
            if (!next->routes.empty() && next->routes.front().node) {
                const auto& seed_addr = next->routes.front().node->address;
                node->address.username = seed_addr.username;
                node->address.password = seed_addr.password;
                node->address.db_index = seed_addr.db_index;
                node->address.version = seed_addr.version;
            }
            node->address.host = normalized_host;
            node->address.port = port;
            node->address.slot_start = 16383;
            node->address.slot_end = 0;
            node->client = std::move(candidate_client);
            node->node_index = next->routes.size();
            node->connected.store(false, std::memory_order_relaxed);
            next->routes.push_back(detail::ClusterNodeRoute<ClientT>{
                .node = node,
                .slot_start = 16383,
                .slot_end = 0,
                .replica_indices = {},
            });
            state.snapshot.publish(next);
            return node;
        }

        template <typename ClientT>
        void cluster_record_moved_slot(
            detail::ClusterTopologyState<ClientT>& state,
            const std::shared_ptr<detail::ClusterTopologyNode<ClientT>>& target_node,
            uint16_t slot) noexcept
        {
            if (!target_node || slot > 16383 || target_node->node_index > 32767) {
                return;
            }
            target_node->is_replica.store(false, std::memory_order_release);
            state.slot_owner[slot].store(
                static_cast<int16_t>(target_node->node_index),
                std::memory_order_release);
        }

        template <typename ClientT, typename MakeClientFn>
        ClientT* cluster_add_node(
            detail::ClusterTopologyState<ClientT>& state,
            const RedisClusterNodeAddress& address,
            MakeClientFn&& make_client)
        {
            auto cluster_node = std::make_shared<detail::ClusterTopologyNode<ClientT>>();
            cluster_node->address = address;
            cluster_node->client = make_client();
            cluster_node->connected.store(false, std::memory_order_relaxed);
            ClientT* raw_client = cluster_node->client.get();

            detail::TopologyWriterLock::Guard guard(state.writer_lock);
            const auto cur = state.load_snapshot();
            auto* next = cur
                ? new detail::ClusterTopologySnapshot<ClientT>(*cur)
                : new detail::ClusterTopologySnapshot<ClientT>();
            const size_t idx = next->routes.size();
            cluster_node->node_index = idx;
            next->routes.push_back(detail::ClusterNodeRoute<ClientT>{
                .node = std::move(cluster_node),
                .slot_start = address.slot_start,
                .slot_end = address.slot_end,
                .replica_indices = {},
            });
            state.snapshot.publish(next);
            if (idx <= 32767) {
                assign_atomic_slot_range(
                    state.slot_owner, static_cast<int16_t>(idx), address.slot_start, address.slot_end);
            }
            state.slot_cache_ready.store(true, std::memory_order_release);
            return raw_client;
        }

        template <typename ClientT>
        void cluster_set_slot_range(
            detail::ClusterTopologyState<ClientT>& state,
            size_t node_index,
            uint16_t slot_start,
            uint16_t slot_end)
        {
            detail::TopologyWriterLock::Guard guard(state.writer_lock);
            const auto cur = state.load_snapshot();
            if (!cur || node_index >= cur->routes.size() || !cur->routes[node_index].node) {
                return;
            }
            auto* next = new detail::ClusterTopologySnapshot<ClientT>(*cur);
            next->routes[node_index].slot_start = slot_start;
            next->routes[node_index].slot_end = slot_end;
            state.snapshot.publish(next);
            if (node_index <= 32767) {
                assign_atomic_slot_range(
                    state.slot_owner, static_cast<int16_t>(node_index), slot_start, slot_end);
            }
            state.slot_cache_ready.store(true, std::memory_order_release);
        }

        template <typename ClientT, typename MakeClientFn>
        ClientT* cluster_select_batch_client(
            detail::ClusterTopologyState<ClientT>& state,
            uint16_t slot,
            MakeClientFn&& make_client)
        {
            if (const auto snap = state.load_snapshot(); snap) {
                if (const auto* route = select_cluster_route_by_slot(state, *snap, slot);
                    route != nullptr && route->node && route->node->client) {
                    return route->node->client.get();
                }
            }
            if (ClientT* existing_fb = state.fallback_client_raw.load(std::memory_order_acquire)) {
                return existing_fb;
            }
            auto candidate_fb = make_client();
            detail::TopologyWriterLock::Guard guard(state.writer_lock);
            if (ClientT* existing_fb = state.fallback_client_raw.load(std::memory_order_acquire)) {
                return existing_fb;
            }
            ClientT* raw = candidate_fb.get();
            state.fallback_client_owned = std::move(candidate_fb);
            state.fallback_client_raw.store(raw, std::memory_order_release);
            return raw;
        }

        template <typename ClientT, typename MakeClientFn>
        bool cluster_apply_slots_reply(
            detail::ClusterTopologyState<ClientT>& state,
            const std::vector<RedisValue>& values,
            std::string* error_message,
            MakeClientFn&& make_client)
        {
            if (values.empty() || !values[0].is_array()) {
                if (error_message) {
                    *error_message = "CLUSTER SLOTS response is not array";
                }
                return false;
            }

            std::array<int16_t, 16384> new_owner{};
            new_owner.fill(-1);
            std::vector<bool> seen_master;
            std::vector<bool> seen_replica;
            std::vector<uint16_t> min_slot;
            std::vector<uint16_t> max_slot;
            std::vector<std::vector<size_t>> staged_replicas;
            bool has_valid_slot_range = false;

            auto ensure_capacity = [&](size_t needed) {
                if (seen_master.size() < needed) {
                    seen_master.resize(needed, false);
                    seen_replica.resize(needed, false);
                    min_slot.resize(needed, 16383);
                    max_slot.resize(needed, 0);
                    staged_replicas.resize(needed);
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
                auto master_node = cluster_find_or_create_node(state, host, port, make_client);
                if (!master_node || master_node->node_index > 32767) {
                    continue;
                }
                const size_t master_idx = master_node->node_index;
                ensure_capacity(master_idx + 1);

                if (!seen_master[master_idx]) {
                    min_slot[master_idx] = static_cast<uint16_t>(start);
                    max_slot[master_idx] = static_cast<uint16_t>(end);
                    seen_master[master_idx] = true;
                } else {
                    min_slot[master_idx] =
                        static_cast<uint16_t>(std::min<int64_t>(min_slot[master_idx], start));
                    max_slot[master_idx] =
                        static_cast<uint16_t>(std::max<int64_t>(max_slot[master_idx], end));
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
                    auto rep_node = cluster_find_or_create_node(state, rep_host, rep_port, make_client);
                    if (!rep_node || rep_node->node_index == master_idx) {
                        continue;
                    }
                    ensure_capacity(rep_node->node_index + 1);
                    seen_replica[rep_node->node_index] = true;
                    auto& rep_list = staged_replicas[master_idx];
                    if (std::find(rep_list.begin(), rep_list.end(), rep_node->node_index) == rep_list.end()) {
                        rep_list.push_back(rep_node->node_index);
                    }
                }

                const auto owner = static_cast<int16_t>(master_idx);
                for (int64_t slot = start; slot <= end; ++slot) {
                    new_owner[static_cast<size_t>(slot)] = owner;
                }
                has_valid_slot_range = true;
            }

            if (!has_valid_slot_range) {
                if (error_message) {
                    *error_message = "CLUSTER SLOTS response contained no valid slot ranges";
                }
                return false;
            }

            detail::TopologyWriterLock::Guard guard(state.writer_lock);
            const auto cur = state.load_snapshot();
            auto* next = cur
                ? new detail::ClusterTopologySnapshot<ClientT>(*cur)
                : new detail::ClusterTopologySnapshot<ClientT>();
            for (size_t idx = 0; idx < next->routes.size() && idx < seen_master.size(); ++idx) {
                auto& route = next->routes[idx];
                if (!route.node) {
                    continue;
                }
                if (seen_master[idx]) {
                    route.node->is_replica.store(false, std::memory_order_release);
                    route.slot_start = min_slot[idx];
                    route.slot_end = max_slot[idx];
                    route.replica_indices = std::move(staged_replicas[idx]);
                } else if (seen_replica[idx]) {
                    route.node->is_replica.store(true, std::memory_order_release);
                    route.replica_indices.clear();
                }
            }
            state.snapshot.publish(next);
            for (size_t slot = 0; slot < 16384; ++slot) {
                state.slot_owner[slot].store(new_owner[slot], std::memory_order_release);
            }
            state.last_refresh_ns.store(steady_now_ns(), std::memory_order_release);
            state.slot_cache_ready.store(true, std::memory_order_release);
            return true;
        }

        template <typename ClientT, typename MakeClientFn>
        Task<RedisCommandResult> refresh_sentinel_topology(
            detail::MasterSlaveTopologyState<ClientT>& state,
            MakeClientFn make_client)
        {
            std::vector<std::shared_ptr<detail::MasterSlaveNodeHandle<ClientT>>> sentinels_snapshot;
            std::string master_name_snapshot;
            RedisNodeAddress base_master_address;
            {
                const auto initial_snap = state.load_snapshot();
                if (!initial_snap || initial_snap->sentinels.empty()) {
                    co_return std::unexpected(
                        RedisError(RedisErrorType::kConnection, "No available sentinel"));
                }
                sentinels_snapshot = initial_snap->sentinels;
                master_name_snapshot = initial_snap->sentinel_master_name;
                base_master_address = initial_snap->master_address;
            }

            const std::vector<std::string> master_query_args{"get-master-addr-by-name", master_name_snapshot};
            const RedisEncodedCommand master_query_cmd = encode_command("SENTINEL", master_query_args);
            const RedisBorrowedCommand master_query_borrowed(
                master_query_cmd.encoded, master_query_cmd.expected_replies);

            std::shared_ptr<detail::MasterSlaveNodeHandle<ClientT>> selected;
            std::vector<RedisValue> master_values;
            RedisNodeAddress latest_master = base_master_address;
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
                    sentinel->connected.store(true, std::memory_order_release);
                } else {
                    sentinel->connected.store(false, std::memory_order_release);
                    auto connect_result = co_await connect_to_address(sentinel_client.get(), sentinel->address);
                    if (!connect_result) {
                        last_error = connect_result.error();
                        continue;
                    }
                    sentinel->connected.store(true, std::memory_order_release);
                }

                auto master_reply = co_await sentinel_client->command(master_query_borrowed);
                if (!master_reply) {
                    if (!sentinel_client->is_connected() || is_retryable_topology_error(master_reply.error())) {
                        sentinel->connected.store(false, std::memory_order_release);
                    }
                    last_error = master_reply.error();
                    continue;
                }
                if (!master_reply.value().has_value()) {
                    last_error = RedisError(RedisErrorType::kParse, "Sentinel master reply missing");
                    continue;
                }

                RedisNodeAddress parsed_master = base_master_address;
                if (!parse_sentinel_master_reply(master_reply.value().value(), base_master_address, &parsed_master)) {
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
            std::shared_ptr<detail::MasterSlaveNodeHandle<ClientT>> candidate_master;
            if (const auto pre_snap = state.load_snapshot();
                !pre_snap || !pre_snap->master_node ||
                strip_ipv6_brackets(pre_snap->master_address.host) != latest_master.host ||
                pre_snap->master_address.port != latest_master.port) {
                candidate_master = std::make_shared<detail::MasterSlaveNodeHandle<ClientT>>();
                candidate_master->address = latest_master;
                candidate_master->client = make_client();
                candidate_master->connected.store(false, std::memory_order_relaxed);
            }

            std::shared_ptr<detail::MasterSlaveNodeHandle<ClientT>> old_master;
            {
                detail::TopologyWriterLock::Guard guard(state.writer_lock);
                const auto cur = state.load_snapshot();
                auto* next = cur
                    ? new detail::MasterSlaveTopologySnapshot<ClientT>(*cur)
                    : new detail::MasterSlaveTopologySnapshot<ClientT>();
                const bool master_changed =
                    !next->master_node ||
                    strip_ipv6_brackets(next->master_address.host) != latest_master.host ||
                    next->master_address.port != latest_master.port;
                next->master_address = latest_master;
                if (master_changed) {
                    old_master = std::move(next->master_node);
                    next->master_node = std::move(candidate_master);
                }
                state.snapshot.publish(next);
            }
            if (const auto verify_snap = state.load_snapshot();
                !verify_snap || !verify_snap->master_node) {
                (void)ms_ensure_master_node(state, make_client);
            }

            if (old_master && old_master->client) {
                auto old_lock = co_await old_master->io_mutex.lock();
                AsyncMutexUnlockGuard old_guard(old_lock ? &old_master->io_mutex : nullptr);
                old_master->connected.store(false, std::memory_order_release);
                auto closed = co_await old_master->client->close();
                if (!closed) {
                    REDIS_LOG_DEBUG("[sentinel]", "Closing stale master failed: {}", closed.error().message());
                }
            }

            const std::vector<std::string> replicas_query_args{"replicas", master_name_snapshot};
            const RedisEncodedCommand replicas_query_cmd = encode_command("SENTINEL", replicas_query_args);
            const RedisBorrowedCommand replicas_query_borrowed(
                replicas_query_cmd.encoded, replicas_query_cmd.expected_replies);
            const auto selected_client = selected->client;

            std::optional<std::vector<RedisValue>> replicas_values;
            {
                auto lock_res = co_await selected->io_mutex.lock();
                if (lock_res) {
                    AsyncMutexUnlockGuard sentinel_guard(&selected->io_mutex);
                    auto replicas_reply = co_await selected_client->command(replicas_query_borrowed);
                    if (replicas_reply && replicas_reply.value().has_value()) {
                        replicas_values = std::move(replicas_reply.value().value());
                    }
                }
            }

            if (replicas_values.has_value()) {
                std::vector<RedisNodeAddress> parsed_replicas;
                if (parse_sentinel_replicas_reply(*replicas_values, latest_master, &parsed_replicas)) {
                    std::vector<std::shared_ptr<detail::MasterSlaveNodeHandle<ClientT>>> next_replicas;
                    next_replicas.reserve(parsed_replicas.size());
                    for (const auto& addr : parsed_replicas) {
                        auto handle = std::make_shared<detail::MasterSlaveNodeHandle<ClientT>>();
                        handle->address = addr;
                        handle->client = make_client();
                        auto connect_res = co_await connect_to_address(handle->client.get(), addr);
                        handle->connected.store(connect_res.has_value(), std::memory_order_release);
                        next_replicas.push_back(std::move(handle));
                    }
                    detail::TopologyWriterLock::Guard guard(state.writer_lock);
                    const auto cur = state.load_snapshot();
                    auto* next = cur
                        ? new detail::MasterSlaveTopologySnapshot<ClientT>(*cur)
                        : new detail::MasterSlaveTopologySnapshot<ClientT>();
                    next->replicas = std::move(next_replicas);
                    state.snapshot.publish(next);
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
                node->connected.store(true, std::memory_order_release);
            } else {
                node->connected.store(false, std::memory_order_release);
                node->readonly_enabled.store(false, std::memory_order_release);
                auto connect_result = co_await connect_to_address(client.get(), node->address);
                if (!connect_result) {
                    co_return std::unexpected(connect_result.error());
                }
                node->connected.store(true, std::memory_order_release);
            }

            auto exec_result = co_await client->command(borrowed_cmd);
            if (!exec_result) {
                if (!client->is_connected() || is_retryable_topology_error(exec_result.error())) {
                    node->connected.store(false, std::memory_order_release);
                    node->readonly_enabled.store(false, std::memory_order_release);
                }
                co_return std::unexpected(exec_result.error());
            }
            if (!exec_result.value().has_value() || exec_result.value()->empty()) {
                co_return std::unexpected(
                    RedisError(RedisErrorType::kParse, "Empty response from redis command"));
            }

            auto values = std::move(exec_result.value().value());
            if (is_replica_read &&
                !node->readonly_enabled.load(std::memory_order_acquire) &&
                is_moved_error_reply(values.front())) {
                const auto& ro_borrowed = readonly_borrowed_command();
                auto ro_res = co_await client->command(ro_borrowed);
                if (ro_res && ro_res.value().has_value() && !ro_res.value()->empty() &&
                    !ro_res.value()->front().is_error()) {
                    node->readonly_enabled.store(true, std::memory_order_release);
                    auto retry_res = co_await client->command(borrowed_cmd);
                    if (!retry_res) {
                        if (!client->is_connected() || is_retryable_topology_error(retry_res.error())) {
                            node->connected.store(false, std::memory_order_release);
                            node->readonly_enabled.store(false, std::memory_order_release);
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

        template <typename ClientT, typename EnsureMasterNodeFn, typename RefreshSentinelFn>
        Task<RedisCommandResult> run_master_slave_command(
            detail::MasterSlaveTopologyState<ClientT>& state,
            bool prefer_read,
            std::string cmd,
            std::vector<std::string> args,
            size_t max_attempts,
            RedisReadPolicy read_policy,
            EnsureMasterNodeFn ensure_master_node,
            RefreshSentinelFn refresh_sentinel_fn)
        {
            RedisCommandResult final_result = std::unexpected(
                RedisError(RedisErrorType::kConnection, "Command execution not started"));

            max_attempts = std::max<size_t>(1, max_attempts);
            const RedisEncodedCommand encoded_cmd = encode_command(cmd, args);
            const RedisBorrowedCommand borrowed_cmd(encoded_cmd.encoded, encoded_cmd.expected_replies);

            for (size_t attempt = 0; attempt < max_attempts; ++attempt) {
                std::vector<std::shared_ptr<detail::MasterSlaveNodeHandle<ClientT>>> replicas_copy;
                std::shared_ptr<detail::MasterSlaveNodeHandle<ClientT>> snap_master_node;
                bool has_sentinels = false;
                {
                    const auto snap = state.load_snapshot();
                    if (snap) {
                        has_sentinels = !snap->sentinels.empty();
                        replicas_copy = snap->replicas;
                        snap_master_node = snap->master_node;
                    }
                }

                if (prefer_read && read_policy != RedisReadPolicy::MasterOnly) {
                    if (!replicas_copy.empty()) {
                        const size_t total_reps = replicas_copy.size();
                        const size_t start_idx = total_reps > 1
                            ? (state.read_cursor.fetch_add(1, std::memory_order_relaxed) % total_reps)
                            : 0;
                        std::vector<size_t> candidate_order;
                        candidate_order.reserve(total_reps);
                        if (read_policy == RedisReadPolicy::PreferReplica) {
                            for (size_t i = 0; i < total_reps; ++i) {
                                const size_t idx = (start_idx + i) % total_reps;
                                const auto& rep = replicas_copy[idx];
                                if (rep && rep->client &&
                                    (rep->connected.load(std::memory_order_acquire) ||
                                     rep->client->is_connected())) {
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
                        } else {
                            for (size_t i = 0; i < total_reps; ++i) {
                                candidate_order.push_back((start_idx + i) % total_reps);
                            }
                        }

                        for (const size_t rep_idx : candidate_order) {
                            const auto& rep_node = replicas_copy[rep_idx];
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
                }

                const auto master_node = (snap_master_node && snap_master_node->client)
                    ? snap_master_node
                    : ensure_master_node();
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

        template <typename ClientT, typename ApplySlotsFn>
        Task<RedisCommandResult> refresh_cluster_topology(
            detail::ClusterTopologyState<ClientT>& state,
            ApplySlotsFn apply_slots)
        {
            std::vector<detail::ClusterNodeRoute<ClientT>> routes_copy;
            {
                const auto snap = state.load_snapshot();
                if (!snap || snap->routes.empty()) {
                    co_return std::unexpected(
                        RedisError(RedisErrorType::kConnection, "No cluster node configured"));
                }
                routes_copy = snap->routes;
            }

            RedisCommandBuilder command_builder;
            const RedisEncodedCommand slots_cmd = command_builder.cluster_slots();
            const RedisBorrowedCommand slots_borrowed(slots_cmd.encoded, slots_cmd.expected_replies);
            RedisError last_error(RedisErrorType::kConnection, "No valid cluster client");

            for (const auto& route : routes_copy) {
                const auto& seed = route.node;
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
                    seed->connected.store(true, std::memory_order_release);
                } else {
                    seed->connected.store(false, std::memory_order_release);
                    seed->readonly_enabled.store(false, std::memory_order_release);
                    auto connect_result = co_await connect_to_address(seed_client.get(), seed->address);
                    if (!connect_result) {
                        last_error = connect_result.error();
                        continue;
                    }
                    seed->connected.store(true, std::memory_order_release);
                }

                auto slots_result = co_await seed_client->command(slots_borrowed);
                if (!slots_result) {
                    if (!seed_client->is_connected() || is_retryable_topology_error(slots_result.error())) {
                        seed->connected.store(false, std::memory_order_release);
                        seed->readonly_enabled.store(false, std::memory_order_release);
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
                node->connected.store(true, std::memory_order_release);
            } else {
                node->connected.store(false, std::memory_order_release);
                node->readonly_enabled.store(false, std::memory_order_release);
                auto connect_result = co_await connect_to_address(client.get(), node->address);
                if (!connect_result) {
                    co_return std::unexpected(connect_result.error());
                }
                node->connected.store(true, std::memory_order_release);
            }

            if (require_readonly && !node->readonly_enabled.load(std::memory_order_acquire)) {
                const auto& ro_borrowed = readonly_borrowed_command();
                auto ro_res = co_await client->command(ro_borrowed);
                if (!ro_res) {
                    if (!client->is_connected() || is_retryable_topology_error(ro_res.error())) {
                        node->connected.store(false, std::memory_order_release);
                        node->readonly_enabled.store(false, std::memory_order_release);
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
                node->readonly_enabled.store(true, std::memory_order_release);
            }

            auto exec_result = co_await client->command(borrowed_cmd);
            if (!exec_result) {
                if (!client->is_connected() || is_retryable_topology_error(exec_result.error())) {
                    node->connected.store(false, std::memory_order_release);
                    node->readonly_enabled.store(false, std::memory_order_release);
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
                  typename ClientT,
                  typename MakeClientFn,
                  typename ShouldRefreshFn,
                  typename RefreshSlotsFn>
        Task<RedisCommandResult> run_cluster_command(
            detail::ClusterTopologyState<ClientT>& state,
            std::string routing_key,
            std::string cmd,
            std::vector<std::string> args,
            bool force_key_routing,
            bool allow_auto_refresh,
            size_t max_attempts,
            RedisReadPolicy read_policy,
            MakeClientFn make_client,
            ShouldRefreshFn should_refresh,
            RefreshSlotsFn refresh_slots_fn)
        {
            if (const auto initial_snap = state.load_snapshot();
                !initial_snap || initial_snap->routes.empty()) {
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
            const uint16_t target_slot = (force_key_routing && !routing_key.empty())
                ? compute_key_slot(routing_key)
                : (!args.empty() ? compute_key_slot(args.front()) : uint16_t{0});

            using ClusterNodeT = detail::ClusterTopologyNode<ClientT>;
            std::optional<RedisCommandBuilder> asking_builder;
            std::vector<const ClusterNodeT*> failed_replicas;
            std::optional<RedirectInfoT> pending_ask_redirect;
            RedisError last_error(RedisErrorType::kCommand, "Exceeded redirect retry limit");

            for (size_t attempt = 0; attempt < max_attempts; ++attempt) {
                std::optional<RedirectInfoT> redirect;
                if (pending_ask_redirect.has_value()) {
                    redirect = std::move(pending_ask_redirect);
                    pending_ask_redirect.reset();
                } else {
                    std::shared_ptr<ClusterNodeT> master_target;
                    std::vector<std::shared_ptr<ClusterNodeT>> candidate_replicas;
                    bool had_configured_replicas = false;
                    if (const auto snap = state.load_snapshot(); snap) {
                        const auto* route = select_cluster_route_by_slot(state, *snap, target_slot);
                        master_target = route != nullptr ? route->node : nullptr;
                        if (readonly_cmd && read_policy != RedisReadPolicy::MasterOnly && route != nullptr) {
                            const auto& replica_indices = route->replica_indices;
                            had_configured_replicas = !replica_indices.empty();
                            if (had_configured_replicas) {
                                const size_t rep_count = replica_indices.size();
                                const size_t start_pos = rep_count > 1
                                    ? (state.read_cursor.fetch_add(1, std::memory_order_relaxed) % rep_count)
                                    : 0;
                                candidate_replicas.reserve(rep_count);

                                if (read_policy == RedisReadPolicy::PreferReplica) {
                                    for (size_t i = 0; i < rep_count; ++i) {
                                        const size_t node_idx = replica_indices[(start_pos + i) % rep_count];
                                        if (node_idx < snap->routes.size() && snap->routes[node_idx].node) {
                                            const auto& rep = snap->routes[node_idx].node;
                                            if (std::find(failed_replicas.begin(),
                                                          failed_replicas.end(),
                                                          rep.get()) == failed_replicas.end() &&
                                                (rep->connected.load(std::memory_order_acquire) ||
                                                 (rep->client && rep->client->is_connected()))) {
                                                candidate_replicas.push_back(rep);
                                            }
                                        }
                                    }
                                }
                                for (size_t i = 0; i < rep_count; ++i) {
                                    const size_t node_idx = replica_indices[(start_pos + i) % rep_count];
                                    if (node_idx < snap->routes.size() && snap->routes[node_idx].node) {
                                        const auto& rep = snap->routes[node_idx].node;
                                        if (std::find(failed_replicas.begin(),
                                                      failed_replicas.end(),
                                                      rep.get()) == failed_replicas.end() &&
                                            std::find(candidate_replicas.begin(),
                                                      candidate_replicas.end(),
                                                      rep) == candidate_replicas.end()) {
                                            candidate_replicas.push_back(rep);
                                        }
                                    }
                                }
                            }
                        }
                    }

                    std::optional<RedisCommandResult> attempt_result;

                    if (readonly_cmd && read_policy != RedisReadPolicy::MasterOnly && master_target) {
                        for (const auto& rep_node : candidate_replicas) {
                            auto rep_res = unwrap_redis_command_task(
                                co_await execute_on_cluster_node(rep_node, borrowed_cmd, true));
                            if (rep_res.has_value()) {
                                attempt_result.emplace(std::move(rep_res));
                                break;
                            }
                            failed_replicas.push_back(rep_node.get());
                            last_error = rep_res.error();
                        }

                        if (!attempt_result.has_value() && read_policy == RedisReadPolicy::ReplicaOnly) {
                            if (!had_configured_replicas) {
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
                    redirect = parse_redirect_reply<RedirectInfoT>(values.front());
                    if (!redirect.has_value()) {
                        co_return std::move(values);
                    }
                }

                auto redirect_node = cluster_find_or_create_node(
                    state, redirect->host, redirect->port, make_client);
                if (redirect_node && redirect->type == RedirectInfoT::Type::Moved) {
                    cluster_record_moved_slot(state, redirect_node, redirect->slot);
                }
                if (!redirect_node || !redirect_node->client) {
                    co_return std::unexpected(
                        RedisError(RedisErrorType::kConnection, "Redirect target node unavailable"));
                }

                if (redirect->type == RedirectInfoT::Type::Moved) {
                    {
                        const auto redirect_client = redirect_node->client;
                        auto lock_res = co_await redirect_node->io_mutex.lock();
                        if (!lock_res) {
                            co_return std::unexpected(
                                RedisError(RedisErrorType::kInternal, std::string(lock_res.error().message())));
                        }
                        AsyncMutexUnlockGuard redirect_guard(&redirect_node->io_mutex);
                        if (redirect_client->is_connected()) {
                            redirect_node->connected.store(true, std::memory_order_release);
                        } else {
                            redirect_node->connected.store(false, std::memory_order_release);
                            redirect_node->readonly_enabled.store(false, std::memory_order_release);
                            if (auto connect_result = co_await connect_to_address(
                                    redirect_client.get(), redirect_node->address);
                                !connect_result) {
                                co_return std::unexpected(connect_result.error());
                            }
                            redirect_node->connected.store(true, std::memory_order_release);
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
                            redirect_node->connected.store(true, std::memory_order_release);
                        } else {
                            redirect_node->connected.store(false, std::memory_order_release);
                            redirect_node->readonly_enabled.store(false, std::memory_order_release);
                            if (auto connect_result = co_await connect_to_address(
                                    redirect_client.get(), redirect_node->address);
                                !connect_result) {
                                co_return std::unexpected(connect_result.error());
                            }
                            redirect_node->connected.store(true, std::memory_order_release);
                        }

                        auto asking_result = co_await redirect_client->batch(asking_builder->commands());
                        if (!asking_result) {
                            if (!redirect_client->is_connected() ||
                                is_retryable_topology_error(asking_result.error())) {
                                redirect_node->connected.store(false, std::memory_order_release);
                                redirect_node->readonly_enabled.store(false, std::memory_order_release);
                            }
                            co_return std::unexpected(asking_result.error());
                        }
                        if (!asking_result.value().has_value() || asking_result.value()->size() < 2) {
                            co_return std::unexpected(
                                RedisError(RedisErrorType::kParse, "ASK redirect response invalid"));
                        }
                        ask_values = std::move(asking_result.value().value());
                    }

                    if (ask_values[0].is_error()) {
                        co_return std::unexpected(
                            RedisError(RedisErrorType::kCommand, ask_values[0].to_error()));
                    }

                    std::vector<RedisValue> final_values;
                    final_values.push_back(std::move(ask_values[1]));
                    const auto chained = parse_redirect_reply<RedirectInfoT>(final_values.front());
                    if (chained.has_value()) {
                        if (chained->type == RedirectInfoT::Type::Moved) {
                            if (auto chained_node = cluster_find_or_create_node(
                                    state, chained->host, chained->port, make_client);
                                chained_node != nullptr) {
                                cluster_record_moved_slot(state, chained_node, chained->slot);
                            }
                            if (allow_auto_refresh) {
                                if (auto refresh_result = unwrap_redis_command_task(co_await refresh_slots_fn());
                                    !refresh_result) {
                                    REDIS_LOG_DEBUG("[cluster]",
                                                    "Best-effort chained MOVED slot refresh failed: {}",
                                                    refresh_result.error().message());
                                }
                            }
                        } else if (chained->type == RedirectInfoT::Type::Ask) {
                            pending_ask_redirect = *chained;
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

    // ======================== BasicRedisMasterSlaveClient ========================

    template <typename ClientT>
    BasicRedisMasterSlaveClient<ClientT>::BasicRedisMasterSlaveClient(
        IOScheduler* scheduler,
        AsyncRedisConfig config)
        requires (!detail::kIsTlsRedisClient<ClientT>)
        : m_scheduler(scheduler)
        , m_config(std::move(config))
    {
    }

    template <typename ClientT>
    BasicRedisMasterSlaveClient<ClientT>::BasicRedisMasterSlaveClient(
        IOScheduler* scheduler,
        AsyncRedisConfig config,
        RedisTopologyRetryConfig retry_config,
        RedisTopologyRefreshConfig refresh_config,
        RedisReadPolicy read_policy)
        requires (!detail::kIsTlsRedisClient<ClientT>)
        : m_scheduler(scheduler)
        , m_config(std::move(config))
        , m_refresh_config(refresh_config)
        , m_read_policy(read_policy)
    {
        m_state->auto_retry_attempts.store(
            retry_config.max_attempts == 0 ? 1 : retry_config.max_attempts,
            std::memory_order_relaxed);
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    template <typename ClientT>
    BasicRedisMasterSlaveClient<ClientT>::BasicRedisMasterSlaveClient(
        IOScheduler* scheduler,
        AsyncRedisConfig config,
        RedissClientConfig tls_config)
        requires (detail::kIsTlsRedisClient<ClientT>)
        : m_scheduler(scheduler)
        , m_config(std::move(config))
        , m_tls_extra{std::move(tls_config)}
    {
    }

    template <typename ClientT>
    BasicRedisMasterSlaveClient<ClientT>::BasicRedisMasterSlaveClient(
        IOScheduler* scheduler,
        AsyncRedisConfig config,
        RedissClientConfig tls_config,
        RedisTopologyRetryConfig retry_config,
        RedisTopologyRefreshConfig refresh_config,
        RedisReadPolicy read_policy)
        requires (detail::kIsTlsRedisClient<ClientT>)
        : m_scheduler(scheduler)
        , m_config(std::move(config))
        , m_tls_extra{std::move(tls_config)}
        , m_refresh_config(refresh_config)
        , m_read_policy(read_policy)
    {
        m_state->auto_retry_attempts.store(
            retry_config.max_attempts == 0 ? 1 : retry_config.max_attempts,
            std::memory_order_relaxed);
    }
#endif

    template <typename ClientT>
    std::shared_ptr<ClientT> BasicRedisMasterSlaveClient<ClientT>::make_node_client() const
    {
        if constexpr (detail::kIsTlsRedisClient<ClientT>) {
            return std::make_shared<ClientT>(m_scheduler, m_config, m_tls_extra.tls_config);
        } else {
            return std::make_shared<ClientT>(m_scheduler, m_config);
        }
    }

    template <typename ClientT>
    auto BasicRedisMasterSlaveClient<ClientT>::ensure_master_node() -> std::shared_ptr<NodeHandle>
    {
        return ms_ensure_master_node(*m_state, [this] { return make_node_client(); });
    }

    template <typename ClientT>
    ClientT* BasicRedisMasterSlaveClient<ClientT>::ensure_master()
    {
        return ensure_master_node()->client.get();
    }

    template <typename ClientT>
    auto BasicRedisMasterSlaveClient<ClientT>::connect_master(const RedisNodeAddress& master)
        -> ConnectOperationType
    {
        auto* raw_client = ms_connect_master(*m_state, master, [this] { return make_node_client(); });
        return connect_to_address(raw_client, master);
    }

    template <typename ClientT>
    auto BasicRedisMasterSlaveClient<ClientT>::add_replica(const RedisNodeAddress& replica)
        -> ConnectOperationType
    {
        auto* raw_client = ms_append_node(*m_state, replica, false, [this] { return make_node_client(); });
        return connect_to_address(raw_client, replica);
    }

    template <typename ClientT>
    auto BasicRedisMasterSlaveClient<ClientT>::add_sentinel(const RedisNodeAddress& sentinel)
        -> ConnectOperationType
    {
        auto* raw_client = ms_append_node(*m_state, sentinel, true, [this] { return make_node_client(); });
        return connect_to_address(raw_client, sentinel);
    }

    template <typename ClientT>
    void BasicRedisMasterSlaveClient<ClientT>::set_sentinel_master_name(std::string master_name)
    {
        if (!master_name.empty()) {
            detail::TopologyWriterLock::Guard guard(m_state->writer_lock);
            const auto cur = m_state->load_snapshot();
            auto* next = cur
                ? new typename State::Snapshot(*cur)
                : new typename State::Snapshot();
            next->sentinel_master_name = std::move(master_name);
            m_state->snapshot.publish(next);
        }
    }

    template <typename ClientT>
    void BasicRedisMasterSlaveClient<ClientT>::set_auto_retry_attempts(size_t attempts) noexcept
    {
        m_state->auto_retry_attempts.store(std::max<size_t>(1, attempts), std::memory_order_relaxed);
    }

    template <typename ClientT>
    Task<RedisCommandResult> BasicRedisMasterSlaveClient<ClientT>::refresh_from_sentinel()
    {
        co_return unwrap_redis_command_task(co_await refresh_sentinel_task());
    }

    template <typename ClientT>
    Task<RedisCommandResult> BasicRedisMasterSlaveClient<ClientT>::execute(
        const std::string& cmd,
        const std::vector<std::string>& args,
        bool prefer_read,
        bool auto_retry)
    {
        const size_t configured = m_state->auto_retry_attempts.load(std::memory_order_relaxed);
        const size_t max_attempts = auto_retry ? std::max<size_t>(1, configured) : size_t(1);
        co_return unwrap_redis_command_task(co_await run_auto_task(prefer_read, cmd, args, max_attempts));
    }

    template <typename ClientT>
    auto BasicRedisMasterSlaveClient<ClientT>::batch(
        std::span<const RedisCommandView> commands,
        bool prefer_read) -> ExchangeOperationType
    {
        ClientT* client = prefer_read ? choose_read_client() : ensure_master();
        if (client == nullptr) {
            return ensure_master()->make_error_exchange(
                RedisError(RedisErrorType::kConnection, "No replica available for ReplicaOnly policy"));
        }
        return client->batch(commands);
    }

    template <typename ClientT>
    ClientT* BasicRedisMasterSlaveClient<ClientT>::choose_read_client()
    {
        const auto master_node = ensure_master_node();
        const auto snap = m_state->load_snapshot();
        static const std::vector<std::shared_ptr<NodeHandle>> kEmpty;
        return choose_read_client_raw(
            m_read_policy,
            master_node->client.get(),
            snap ? snap->replicas : kEmpty,
            m_state->read_cursor);
    }

    template <typename ClientT>
    ClientT& BasicRedisMasterSlaveClient<ClientT>::master()
    {
        return *ensure_master();
    }

    template <typename ClientT>
    std::optional<std::reference_wrapper<ClientT>> BasicRedisMasterSlaveClient<ClientT>::replica(size_t index)
    {
        const auto snap = m_state->load_snapshot();
        if (!snap || index >= snap->replicas.size() ||
            !snap->replicas[index] || !snap->replicas[index]->client) {
            return std::nullopt;
        }
        return *snap->replicas[index]->client;
    }

    template <typename ClientT>
    size_t BasicRedisMasterSlaveClient<ClientT>::replica_count() const noexcept
    {
        const auto snap = m_state->load_snapshot();
        return snap ? snap->replicas.size() : 0;
    }

    template <typename ClientT>
    RedisTopologyStats BasicRedisMasterSlaveClient<ClientT>::get_stats() const noexcept
    {
        RedisTopologyStats stats;
        stats.read_policy = m_read_policy;
        stats.refresh_config = m_refresh_config;
        if (!m_state) {
            return stats;
        }
        const auto snap = m_state->load_snapshot();
        if (snap) {
            stats.master_count = (snap->master_node && snap->master_node->client) ? 1 : 0;
            stats.replica_count = snap->replicas.size();
            stats.sentinel_count = snap->sentinels.size();
            stats.master_connected = snap->master_node &&
                                     (snap->master_node->connected.load(std::memory_order_acquire) ||
                                      (snap->master_node->client && snap->master_node->client->is_connected()));
            stats.connected_node_count = stats.master_connected ? 1 : 0;
            for (const auto& replica : snap->replicas) {
                if (replica && (replica->connected.load(std::memory_order_acquire) ||
                                (replica->client && replica->client->is_connected()))) {
                    ++stats.connected_node_count;
                }
            }
            for (const auto& sentinel : snap->sentinels) {
                if (sentinel && (sentinel->connected.load(std::memory_order_acquire) ||
                                 (sentinel->client && sentinel->client->is_connected()))) {
                    ++stats.connected_node_count;
                }
            }
        }
        stats.retry_config.max_attempts = m_state->auto_retry_attempts.load(std::memory_order_relaxed);
        return stats;
    }

    template <typename ClientT>
    bool BasicRedisMasterSlaveClient<ClientT>::is_retryable_connection_error(
        const RedisError& error) const noexcept
    {
        return is_retryable_topology_error(error);
    }

    template <typename ClientT>
    ClientT* BasicRedisMasterSlaveClient<ClientT>::choose_available_sentinel()
    {
        const auto snap = m_state->load_snapshot();
        if (!snap) {
            return nullptr;
        }
        for (const auto& sentinel : snap->sentinels) {
            if (sentinel && sentinel->client) {
                return sentinel->client.get();
            }
        }
        return nullptr;
    }

    template <typename ClientT>
    bool BasicRedisMasterSlaveClient<ClientT>::parse_master_address_reply(
        const std::vector<RedisValue>& values,
        RedisNodeAddress* out_addr) const
    {
        const auto snap = m_state->load_snapshot();
        const RedisNodeAddress base_addr = snap ? snap->master_address : RedisNodeAddress{};
        return parse_sentinel_master_reply(values, base_addr, out_addr);
    }

    template <typename ClientT>
    bool BasicRedisMasterSlaveClient<ClientT>::parse_replica_list_reply(
        const std::vector<RedisValue>& values,
        std::vector<RedisNodeAddress>* replicas) const
    {
        const auto snap = m_state->load_snapshot();
        const RedisNodeAddress base_addr = snap ? snap->master_address : RedisNodeAddress{};
        return parse_sentinel_replicas_reply(values, base_addr, replicas);
    }

    template <typename ClientT>
    Task<RedisCommandResult> BasicRedisMasterSlaveClient<ClientT>::refresh_sentinel_task()
    {
        return run_singleflight_refresh(m_sentinel_singleflight.get(), [this] {
            return refresh_sentinel_topology(*m_state, [this] { return make_node_client(); });
        });
    }

    template <typename ClientT>
    Task<RedisCommandResult> BasicRedisMasterSlaveClient<ClientT>::run_auto_task(
        bool prefer_read,
        std::string cmd,
        std::vector<std::string> args,
        size_t max_attempts)
    {
        return run_master_slave_command(
            *m_state,
            prefer_read, std::move(cmd), std::move(args), max_attempts,
            m_read_policy,
            [this] { return ensure_master_node(); },
            [this] { return refresh_sentinel_task(); });
    }

    // ======================== BasicRedisClusterClient ========================

    template <typename ClientT>
    BasicRedisClusterClient<ClientT>::BasicRedisClusterClient(
        IOScheduler* scheduler,
        AsyncRedisConfig config)
        requires (!detail::kIsTlsRedisClient<ClientT>)
        : m_scheduler(scheduler)
        , m_config(std::move(config))
    {
    }

    template <typename ClientT>
    BasicRedisClusterClient<ClientT>::BasicRedisClusterClient(
        IOScheduler* scheduler,
        AsyncRedisConfig config,
        RedisTopologyRetryConfig retry_config,
        RedisTopologyRefreshConfig refresh_config,
        RedisReadPolicy read_policy)
        requires (!detail::kIsTlsRedisClient<ClientT>)
        : m_scheduler(scheduler)
        , m_config(std::move(config))
        , m_read_policy(read_policy)
    {
        m_state->max_retry_attempts.store(
            retry_config.max_attempts == 0 ? 1 : retry_config.max_attempts,
            std::memory_order_relaxed);
        const int64_t interval_ms = refresh_config.refresh_interval.count() > 0
            ? refresh_config.refresh_interval.count()
            : 5000;
        m_state->auto_refresh_interval_ms.store(interval_ms, std::memory_order_relaxed);
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    template <typename ClientT>
    BasicRedisClusterClient<ClientT>::BasicRedisClusterClient(
        IOScheduler* scheduler,
        AsyncRedisConfig config,
        RedissClientConfig tls_config)
        requires (detail::kIsTlsRedisClient<ClientT>)
        : m_scheduler(scheduler)
        , m_config(std::move(config))
        , m_tls_extra{std::move(tls_config)}
    {
    }

    template <typename ClientT>
    BasicRedisClusterClient<ClientT>::BasicRedisClusterClient(
        IOScheduler* scheduler,
        AsyncRedisConfig config,
        RedissClientConfig tls_config,
        RedisTopologyRetryConfig retry_config,
        RedisTopologyRefreshConfig refresh_config,
        RedisReadPolicy read_policy)
        requires (detail::kIsTlsRedisClient<ClientT>)
        : m_scheduler(scheduler)
        , m_config(std::move(config))
        , m_tls_extra{std::move(tls_config)}
        , m_read_policy(read_policy)
    {
        m_state->max_retry_attempts.store(
            retry_config.max_attempts == 0 ? 1 : retry_config.max_attempts,
            std::memory_order_relaxed);
        const int64_t interval_ms = refresh_config.refresh_interval.count() > 0
            ? refresh_config.refresh_interval.count()
            : 5000;
        m_state->auto_refresh_interval_ms.store(interval_ms, std::memory_order_relaxed);
    }
#endif

    template <typename ClientT>
    std::shared_ptr<ClientT> BasicRedisClusterClient<ClientT>::make_node_client() const
    {
        if constexpr (detail::kIsTlsRedisClient<ClientT>) {
            return std::make_shared<ClientT>(m_scheduler, m_config, m_tls_extra.tls_config);
        } else {
            return std::make_shared<ClientT>(m_scheduler, m_config);
        }
    }

    template <typename ClientT>
    auto BasicRedisClusterClient<ClientT>::add_node(const RedisClusterNodeAddress& node)
        -> ConnectOperationType
    {
        auto* raw_client = cluster_add_node(*m_state, node, [this] { return make_node_client(); });
        return connect_to_address(raw_client, node);
    }

    template <typename ClientT>
    void BasicRedisClusterClient<ClientT>::set_slot_range(
        size_t node_index, uint16_t slot_start, uint16_t slot_end)
    {
        cluster_set_slot_range(*m_state, node_index, slot_start, slot_end);
    }

    template <typename ClientT>
    void BasicRedisClusterClient<ClientT>::set_auto_refresh_interval(std::chrono::milliseconds interval)
    {
        if (interval.count() > 0) {
            m_state->auto_refresh_interval_ms.store(interval.count(), std::memory_order_relaxed);
        }
    }

    template <typename ClientT>
    void BasicRedisClusterClient<ClientT>::set_auto_retry_attempts(size_t attempts) noexcept
    {
        m_state->max_retry_attempts.store(std::max<size_t>(1, attempts), std::memory_order_relaxed);
    }

    template <typename ClientT>
    Task<RedisCommandResult> BasicRedisClusterClient<ClientT>::refresh_slots()
    {
        co_return unwrap_redis_command_task(co_await refresh_slots_task());
    }

    template <typename ClientT>
    Task<RedisCommandResult> BasicRedisClusterClient<ClientT>::execute(
        const std::string& cmd,
        const std::vector<std::string>& args,
        std::string routing_key,
        bool auto_retry)
    {
        if (routing_key.empty() && !args.empty()) {
            routing_key = args.front();
        }
        const bool force_key_routing = !routing_key.empty();
        const size_t configured_attempts = m_state->max_retry_attempts.load(std::memory_order_relaxed);
        const size_t max_attempts = auto_retry ? std::max<size_t>(1, configured_attempts) : size_t(1);
        co_return unwrap_redis_command_task(co_await run_auto_task(
            routing_key, cmd, args, force_key_routing, auto_retry, max_attempts));
    }

    template <typename ClientT>
    auto BasicRedisClusterClient<ClientT>::batch(
        std::span<const RedisCommandView> commands,
        std::string routing_key) -> ExchangeOperationType
    {
        if (routing_key.empty() && !commands.empty() && !commands.front().args.empty()) {
            routing_key.assign(commands.front().args.front());
        }
        const uint16_t slot = routing_key.empty() ? uint16_t{0} : key_slot(routing_key);
        auto* target_client = cluster_select_batch_client(*m_state, slot, [this] {
            return make_node_client();
        });
        return target_client->batch(commands);
    }

    template <typename ClientT>
    uint16_t BasicRedisClusterClient<ClientT>::key_slot(const std::string& key) const
    {
        return compute_key_slot(key);
    }

    template <typename ClientT>
    size_t BasicRedisClusterClient<ClientT>::node_count() const noexcept
    {
        const auto snap = m_state->load_snapshot();
        return snap ? snap->routes.size() : 0;
    }

    template <typename ClientT>
    std::optional<std::reference_wrapper<ClientT>> BasicRedisClusterClient<ClientT>::node(size_t index)
    {
        const auto snap = m_state->load_snapshot();
        if (!snap || index >= snap->routes.size() ||
            !snap->routes[index].node || !snap->routes[index].node->client) {
            return std::nullopt;
        }
        return *snap->routes[index].node->client;
    }

    template <typename ClientT>
    RedisTopologyStats BasicRedisClusterClient<ClientT>::get_stats() const noexcept
    {
        RedisTopologyStats stats;
        stats.read_policy = m_read_policy;
        if (!m_state) {
            return stats;
        }
        const auto snap = m_state->load_snapshot();
        if (snap) {
            stats.cluster_node_count = snap->routes.size();
            for (const auto& route : snap->routes) {
                const auto& node_ptr = route.node;
                if (!node_ptr) {
                    continue;
                }
                if (node_ptr->is_replica.load(std::memory_order_acquire)) {
                    ++stats.replica_count;
                } else {
                    ++stats.master_count;
                }
                if (node_ptr->connected.load(std::memory_order_acquire) ||
                    (node_ptr->client && node_ptr->client->is_connected())) {
                    ++stats.connected_node_count;
                }
            }
        }
        stats.slot_cache_ready = m_state->slot_cache_ready.load(std::memory_order_acquire);
        stats.retry_config.max_attempts = m_state->max_retry_attempts.load(std::memory_order_relaxed);
        stats.refresh_config.refresh_interval = std::chrono::milliseconds(
            m_state->auto_refresh_interval_ms.load(std::memory_order_relaxed));
        return stats;
    }

    template <typename ClientT>
    auto BasicRedisClusterClient<ClientT>::parse_redirect(const RedisValue& value)
        -> std::optional<RedirectInfo>
    {
        return parse_redirect_reply<RedirectInfo>(value);
    }

    template <typename ClientT>
    auto BasicRedisClusterClient<ClientT>::choose_node_handle_by_slot(uint16_t slot) noexcept
        -> std::shared_ptr<ClusterNode>
    {
        const auto snap = m_state->load_snapshot();
        if (!snap) {
            return nullptr;
        }
        const auto* route = select_cluster_route_by_slot(*m_state, *snap, slot);
        return route != nullptr ? route->node : nullptr;
    }

    template <typename ClientT>
    auto BasicRedisClusterClient<ClientT>::choose_node_handle_by_key(const std::string& key) noexcept
        -> std::shared_ptr<ClusterNode>
    {
        return choose_node_handle_by_slot(key_slot(key));
    }

    template <typename ClientT>
    ClientT* BasicRedisClusterClient<ClientT>::choose_node_by_slot(uint16_t slot) noexcept
    {
        auto node_ptr = choose_node_handle_by_slot(slot);
        return node_ptr ? node_ptr->client.get() : nullptr;
    }

    template <typename ClientT>
    ClientT* BasicRedisClusterClient<ClientT>::choose_node_by_key(const std::string& key) noexcept
    {
        auto node_ptr = choose_node_handle_by_key(key);
        return node_ptr ? node_ptr->client.get() : nullptr;
    }

    template <typename ClientT>
    auto BasicRedisClusterClient<ClientT>::find_or_create_node(const std::string& host, int32_t port)
        -> std::shared_ptr<ClusterNode>
    {
        return cluster_find_or_create_node(*m_state, host, port, [this] { return make_node_client(); });
    }

    template <typename ClientT>
    bool BasicRedisClusterClient<ClientT>::apply_cluster_slots(
        const std::vector<RedisValue>& values, std::string* error_message)
    {
        return cluster_apply_slots_reply(*m_state, values, error_message, [this] {
            return make_node_client();
        });
    }

    template <typename ClientT>
    bool BasicRedisClusterClient<ClientT>::should_auto_refresh() const noexcept
    {
        if (!m_state->slot_cache_ready.load(std::memory_order_acquire)) {
            return true;
        }
        const int64_t last_ns = m_state->last_refresh_ns.load(std::memory_order_relaxed);
        const int64_t interval_ns =
            m_state->auto_refresh_interval_ms.load(std::memory_order_relaxed) * 1'000'000LL;
        return (steady_now_ns() - last_ns) >= interval_ns;
    }

    template <typename ClientT>
    Task<RedisCommandResult> BasicRedisClusterClient<ClientT>::refresh_slots_task()
    {
        return run_singleflight_refresh(m_slots_singleflight.get(), [this] {
            return refresh_cluster_topology(
                *m_state,
                [this](const std::vector<RedisValue>& values, std::string* err) {
                    return apply_cluster_slots(values, err);
                });
        });
    }

    template <typename ClientT>
    Task<RedisCommandResult> BasicRedisClusterClient<ClientT>::run_auto_task(
        std::string routing_key,
        std::string cmd,
        std::vector<std::string> args,
        bool force_key_routing,
        bool allow_auto_refresh,
        size_t max_attempts)
    {
        return run_cluster_command<RedirectInfo>(
            *m_state,
            std::move(routing_key), std::move(cmd), std::move(args),
            force_key_routing, allow_auto_refresh, max_attempts,
            m_read_policy,
            [this] { return make_node_client(); },
            [this] { return should_auto_refresh(); },
            [this] { return refresh_slots_task(); });
    }

    template <typename ClientT>
    uint16_t BasicRedisClusterClient<ClientT>::crc16(const uint8_t* data, size_t len)
    {
        return compute_crc16(data, len);
    }

    template <typename ClientT>
    std::string BasicRedisClusterClient<ClientT>::extract_hash_tag(const std::string& key)
    {
        return std::string(extract_hash_tag_view(key));
    }

    template class BasicRedisMasterSlaveClient<RedisClient<>>;
    template class BasicRedisClusterClient<RedisClient<>>;
#ifdef GALAY_SSL_FEATURE_ENABLED
    template class BasicRedisMasterSlaveClient<RedissClient>;
    template class BasicRedisClusterClient<RedissClient>;
#endif

} // namespace galay::redis
