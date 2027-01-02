#include "topology_client.h"
#include "../base/redis_log.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <limits>
#include <string_view>
#include <type_traits>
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
            static const RedisBorrowedCommand kBorrowed(readonly_wire_command(), 1, kRedisCmdFlagKnown);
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
            switch (cmd.size()) {
            case 3:
                return ascii_iequals(cmd, "GET") || ascii_iequals(cmd, "TTL");
            case 4:
                return ascii_iequals(cmd, "MGET") || ascii_iequals(cmd, "TYPE") ||
                       ascii_iequals(cmd, "PTTL") || ascii_iequals(cmd, "DUMP") ||
                       ascii_iequals(cmd, "HGET") || ascii_iequals(cmd, "HLEN") ||
                       ascii_iequals(cmd, "LLEN") || ascii_iequals(cmd, "LPOS") ||
                       ascii_iequals(cmd, "XLEN") || ascii_iequals(cmd, "SCAN");
            case 5:
                return ascii_iequals(cmd, "HMGET") || ascii_iequals(cmd, "HKEYS") ||
                       ascii_iequals(cmd, "HVALS") || ascii_iequals(cmd, "HSCAN") ||
                       ascii_iequals(cmd, "SCARD") || ascii_iequals(cmd, "SDIFF") ||
                       ascii_iequals(cmd, "SSCAN") || ascii_iequals(cmd, "ZCARD") ||
                       ascii_iequals(cmd, "ZRANK") || ascii_iequals(cmd, "ZSCAN") ||
                       ascii_iequals(cmd, "XINFO");
            case 6:
                return ascii_iequals(cmd, "STRLEN") || ascii_iequals(cmd, "SUBSTR") ||
                       ascii_iequals(cmd, "GETBIT") || ascii_iequals(cmd, "BITPOS") ||
                       ascii_iequals(cmd, "EXISTS") || ascii_iequals(cmd, "LINDEX") ||
                       ascii_iequals(cmd, "LRANGE") || ascii_iequals(cmd, "SINTER") ||
                       ascii_iequals(cmd, "SUNION") || ascii_iequals(cmd, "ZCOUNT") ||
                       ascii_iequals(cmd, "ZSCORE") || ascii_iequals(cmd, "ZRANGE") ||
                       ascii_iequals(cmd, "XRANGE") || ascii_iequals(cmd, "GEOPOS");
            case 7:
                return ascii_iequals(cmd, "HGETALL") || ascii_iequals(cmd, "HEXISTS") ||
                       ascii_iequals(cmd, "HSTRLEN") || ascii_iequals(cmd, "ZMSCORE") ||
                       ascii_iequals(cmd, "PFCOUNT") || ascii_iequals(cmd, "GEODIST") ||
                       ascii_iequals(cmd, "GEOHASH");
            case 8:
                return ascii_iequals(cmd, "GETRANGE") || ascii_iequals(cmd, "BITCOUNT") ||
                       ascii_iequals(cmd, "SMEMBERS") || ascii_iequals(cmd, "ZREVRANK");
            case 9:
                return ascii_iequals(cmd, "SISMEMBER") || ascii_iequals(cmd, "ZLEXCOUNT") ||
                       ascii_iequals(cmd, "ZREVRANGE") || ascii_iequals(cmd, "XREVRANGE") ||
                       ascii_iequals(cmd, "GEOSEARCH");
            case 10:
                return ascii_iequals(cmd, "EXPIRETIME") || ascii_iequals(cmd, "HRANDFIELD") ||
                       ascii_iequals(cmd, "SMISMEMBER");
            case 11:
                return ascii_iequals(cmd, "PEXPIRETIME") || ascii_iequals(cmd, "SRANDMEMBER") ||
                       ascii_iequals(cmd, "ZRANGEBYLEX") || ascii_iequals(cmd, "ZRANDMEMBER");
            case 13:
                return ascii_iequals(cmd, "ZRANGEBYSCORE");
            case 14:
                return ascii_iequals(cmd, "ZREVRANGEBYLEX");
            case 16:
                return ascii_iequals(cmd, "ZREVRANGEBYSCORE");
            default:
                return false;
            }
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

        RedisEncodedCommand encode_command_views(std::string_view cmd,
                                                 std::span<const std::string_view> args,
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

        Task<RedisCommandResult> make_topology_error_task(RedisError error)
        {
            co_return std::unexpected(std::move(error));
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

            if (singleflight->completed_epoch.load(std::memory_order_acquire) != observed_epoch) {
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

        template <typename Node>
        std::shared_ptr<Node> select_read_node(
            RedisReadPolicy policy,
            const std::shared_ptr<Node>& master,
            std::type_identity_t<std::span<const std::shared_ptr<Node>>> replicas,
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
                    if (handle && handle->client && handle->client->is_connected()) {
                        return handle;
                    }
                }
            }
            for (size_t i = 0; i < total; ++i) {
                const size_t idx = (base + i) % total;
                if (replicas[idx] && replicas[idx]->client) {
                    return replicas[idx];
                }
            }
            return policy == RedisReadPolicy::ReplicaOnly ? nullptr : master;
        }

        template <typename Node>
        Task<RedisCommandResult> batch_on_node(
            std::shared_ptr<Node> node,
            RedisEncodedCommand batch,
            std::optional<std::chrono::milliseconds> timeout,
            bool require_readonly = false)
        {
            if (!node || !node->client) {
                co_return std::unexpected(
                    RedisError(RedisErrorType::kConnection, "No target node available for Redis batch"));
            }

            std::optional<std::chrono::steady_clock::time_point> deadline;
            bool zero_budget = false;
            if (timeout.has_value()) {
                if (*timeout <= std::chrono::milliseconds::zero()) {
                    zero_budget = true;
                } else {
                    deadline = std::chrono::steady_clock::now() + *timeout;
                }
            }
            auto remaining_budget = [&]() noexcept -> std::optional<std::chrono::milliseconds> {
                if (!timeout.has_value()) {
                    return std::nullopt;
                }
                if (zero_budget || !deadline.has_value()) {
                    return std::chrono::milliseconds::zero();
                }
                const auto now = std::chrono::steady_clock::now();
                if (now >= *deadline) {
                    return std::chrono::milliseconds::zero();
                }
                return std::max<std::chrono::milliseconds>(
                    std::chrono::milliseconds(1),
                    std::chrono::duration_cast<std::chrono::milliseconds>(*deadline - now));
            };

            if (const auto rem = remaining_budget(); rem.has_value()) {
                if (*rem <= std::chrono::milliseconds::zero()) {
                    co_return std::unexpected(
                        RedisError(RedisErrorType::kTimeout, "Redis batch timed out"));
                }
                auto locked = co_await node->io_mutex.lock().timeout(*rem);
                if (!locked) {
                    const bool is_to = IOError::contains(locked.error().code(), galay::kernel::kTimeout);
                    co_return std::unexpected(RedisError(
                        is_to ? RedisErrorType::kTimeout : RedisErrorType::kInternal,
                        std::string(locked.error().message())));
                }
            } else {
                auto locked = co_await node->io_mutex.lock();
                if (!locked) {
                    co_return std::unexpected(
                        RedisError(RedisErrorType::kInternal, std::string(locked.error().message())));
                }
            }
            AsyncMutexUnlockGuard guard(&node->io_mutex);
            const auto client = node->client;

            if (!client->is_connected()) {
                node->readonly_enabled = false;
                auto connect_op = connect_to_address(client.get(), node->address);
                RedisVoidResult connect_res;
                if (const auto rem = remaining_budget(); rem.has_value()) {
                    if (*rem <= std::chrono::milliseconds::zero()) {
                        co_return std::unexpected(
                            RedisError(RedisErrorType::kTimeout, "Redis batch timed out before connect"));
                    }
                    connect_res = co_await std::move(connect_op).timeout(*rem);
                } else {
                    connect_res = co_await std::move(connect_op);
                }
                if (!connect_res) {
                    co_return std::unexpected(std::move(connect_res.error()));
                }
            }

            if (require_readonly && !node->readonly_enabled) {
                const auto& ro_borrowed = readonly_borrowed_command();
                auto ro_op = client->command(ro_borrowed);
                detail::RedisExchangeResult ro_res;
                if (const auto rem = remaining_budget(); rem.has_value()) {
                    if (*rem <= std::chrono::milliseconds::zero()) {
                        co_return std::unexpected(
                            RedisError(RedisErrorType::kTimeout, "Redis batch timed out before READONLY"));
                    }
                    ro_res = co_await std::move(ro_op).timeout(*rem);
                } else {
                    ro_res = co_await std::move(ro_op);
                }
                if (!ro_res) {
                    if (!client->is_connected() || is_retryable_topology_error(ro_res.error())) {
                        node->readonly_enabled = false;
                    }
                    co_return std::unexpected(std::move(ro_res.error()));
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

            auto exchange = client->command(std::move(batch));
            detail::RedisExchangeResult result;
            if (const auto rem = remaining_budget(); rem.has_value()) {
                if (*rem <= std::chrono::milliseconds::zero()) {
                    co_return std::unexpected(
                        RedisError(RedisErrorType::kTimeout, "Redis batch timed out"));
                }
                result = co_await std::move(exchange).timeout(*rem);
            } else {
                result = co_await std::move(exchange);
            }
            if (!result) {
                if (!client->is_connected() || is_retryable_topology_error(result.error())) {
                    node->readonly_enabled = false;
                }
                co_return std::unexpected(std::move(result.error()));
            }
            co_return std::move(*result).value_or(std::vector<RedisValue>{});
        }

        void advance_atomic_max(std::atomic<uint64_t>& target, uint64_t candidate) noexcept
        {
            uint64_t current = target.load(std::memory_order_relaxed);
            while (current < candidate) {
                if (target.compare_exchange_weak(
                        current,
                        candidate,
                        std::memory_order_release,
                        std::memory_order_relaxed)) {
                    return;
                }
            }
        }

        void store_slot_owner_for_epoch(std::atomic<uint64_t>& cell,
                                        uint64_t epoch,
                                        int16_t owner_index) noexcept
        {
            const uint64_t desired =
                (epoch << 16) | static_cast<uint64_t>(static_cast<uint16_t>(owner_index));
            uint64_t current = cell.load(std::memory_order_relaxed);
            while ((current >> 16) < epoch) {
                if (cell.compare_exchange_weak(
                        current,
                        desired,
                        std::memory_order_release,
                        std::memory_order_relaxed)) {
                    return;
                }
            }
        }

        void assign_atomic_slot_range(std::array<std::atomic<uint64_t>, 16384>& slot_owner,
                                      uint64_t epoch,
                                      int16_t owner_index,
                                      uint16_t slot_start,
                                      uint16_t slot_end) noexcept
        {
            if (owner_index < 0 || slot_start > slot_end || slot_end > 16383) {
                return;
            }
            for (uint16_t slot = slot_start; slot <= slot_end; ++slot) {
                store_slot_owner_for_epoch(slot_owner[slot], epoch, owner_index);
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
            const int16_t owner = detail::ClusterTopologyState<ClientT>::unpack_slot_owner(
                state.slot_owner[slot].load(std::memory_order_acquire));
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
                if (route.node &&
                    !route.node->is_replica.load(std::memory_order_acquire) &&
                    route.slot_start <= route.slot_end) {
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

            auto handle = std::make_shared<detail::MasterSlaveNodeHandle<ClientT>>();
            handle->client = make_client();
            for (;;) {
                const auto cur = state.load_snapshot();
                if (cur && cur->master_node && cur->master_node->client) {
                    return cur->master_node;
                }
                auto next = cur
                    ? std::make_unique<detail::MasterSlaveTopologySnapshot<ClientT>>(*cur)
                    : std::make_unique<detail::MasterSlaveTopologySnapshot<ClientT>>();
                handle->address = next->master_address;
                next->master_node = handle;
                if (state.snapshot.compare_and_publish(cur.get(), next.get())) {
                    (void)next.release();
                    return handle;
                }
            }
        }

        template <typename ClientT, typename MakeClientFn>
        ClientT* ms_connect_master(
            detail::MasterSlaveTopologyState<ClientT>& state,
            const RedisNodeAddress& master,
            MakeClientFn&& make_client)
        {
            auto handle = std::make_shared<detail::MasterSlaveNodeHandle<ClientT>>();
            handle->address = master;
            handle->client = make_client();
            ClientT* raw_client = handle->client.get();

            for (;;) {
                const auto cur = state.load_snapshot();
                auto next = cur
                    ? std::make_unique<detail::MasterSlaveTopologySnapshot<ClientT>>(*cur)
                    : std::make_unique<detail::MasterSlaveTopologySnapshot<ClientT>>();
                next->master_address = master;
                next->master_node = handle;
                if (state.snapshot.compare_and_publish(cur.get(), next.get())) {
                    (void)next.release();
                    return raw_client;
                }
            }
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
            ClientT* raw_client = handle->client.get();

            for (;;) {
                const auto cur = state.load_snapshot();
                auto next = cur
                    ? std::make_unique<detail::MasterSlaveTopologySnapshot<ClientT>>(*cur)
                    : std::make_unique<detail::MasterSlaveTopologySnapshot<ClientT>>();
                if (is_sentinel) {
                    next->sentinels.push_back(handle);
                } else {
                    next->replicas.push_back(handle);
                }
                if (state.snapshot.compare_and_publish(cur.get(), next.get())) {
                    (void)next.release();
                    return raw_client;
                }
            }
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

            auto node = std::make_shared<detail::ClusterTopologyNode<ClientT>>();
            node->client = make_client();

            for (;;) {
                const auto cur = state.load_snapshot();
                if (cur) {
                    if (auto found = find_cluster_node_in_snapshot(*cur, normalized_host, port)) {
                        return found;
                    }
                }
                auto next = cur
                    ? std::make_unique<detail::ClusterTopologySnapshot<ClientT>>(*cur)
                    : std::make_unique<detail::ClusterTopologySnapshot<ClientT>>();
                node->address = RedisClusterNodeAddress{};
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
                node->node_index = next->routes.size();
                next->routes.push_back(detail::ClusterNodeRoute<ClientT>{
                    .node = node,
                    .slot_start = 16383,
                    .slot_end = 0,
                    .replica_indices = {},
                });
                if (state.snapshot.compare_and_publish(cur.get(), next.get())) {
                    (void)next.release();
                    return node;
                }
            }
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
            const uint64_t epoch = state.slot_publish_epoch.fetch_add(1, std::memory_order_acq_rel) + 1;
            store_slot_owner_for_epoch(
                state.slot_owner[slot],
                epoch,
                static_cast<int16_t>(target_node->node_index));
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
            ClientT* raw_client = cluster_node->client.get();

            size_t idx = 0;
            uint64_t my_epoch = 0;
            for (;;) {
                const auto cur = state.load_snapshot();
                auto next = cur
                    ? std::make_unique<detail::ClusterTopologySnapshot<ClientT>>(*cur)
                    : std::make_unique<detail::ClusterTopologySnapshot<ClientT>>();
                idx = next->routes.size();
                cluster_node->node_index = idx;
                my_epoch = std::max(next->slot_publish_epoch,
                                    state.slot_publish_epoch.load(std::memory_order_acquire)) + 1;
                next->slot_publish_epoch = my_epoch;
                next->routes.push_back(detail::ClusterNodeRoute<ClientT>{
                    .node = cluster_node,
                    .slot_start = address.slot_start,
                    .slot_end = address.slot_end,
                    .replica_indices = {},
                });
                if (state.snapshot.compare_and_publish(cur.get(), next.get())) {
                    (void)next.release();
                    break;
                }
            }
            advance_atomic_max(state.slot_publish_epoch, my_epoch);
            if (idx <= 32767) {
                assign_atomic_slot_range(
                    state.slot_owner, my_epoch, static_cast<int16_t>(idx), address.slot_start, address.slot_end);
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
            typename detail::ClusterTopologyState<ClientT>::SnapshotLease published;
            uint16_t prev_start = 16383;
            uint16_t prev_end = 0;
            uint64_t my_epoch = 0;
            for (;;) {
                const auto cur = state.load_snapshot();
                if (!cur || node_index >= cur->routes.size() || !cur->routes[node_index].node) {
                    return;
                }
                prev_start = cur->routes[node_index].slot_start;
                prev_end = cur->routes[node_index].slot_end;
                auto next = std::make_unique<detail::ClusterTopologySnapshot<ClientT>>(*cur);
                next->routes[node_index].slot_start = slot_start;
                next->routes[node_index].slot_end = slot_end;
                my_epoch = std::max(next->slot_publish_epoch,
                                    state.slot_publish_epoch.load(std::memory_order_acquire)) + 1;
                next->slot_publish_epoch = my_epoch;
                next->refs.store(2, std::memory_order_relaxed);
                if (state.snapshot.compare_and_publish(cur.get(), next.get())) {
                    published = typename detail::ClusterTopologyState<ClientT>::SnapshotLease(next.release());
                    break;
                }
            }
            advance_atomic_max(state.slot_publish_epoch, my_epoch);
            if (node_index <= 32767) {
                const auto target_owner = static_cast<int16_t>(node_index);
                const bool has_valid_new_range = slot_start <= slot_end && slot_end <= 16383;
                if (prev_start <= prev_end && prev_end <= 16383) {
                    for (uint16_t s = prev_start; s <= prev_end; ++s) {
                        if (!has_valid_new_range || s < slot_start || s > slot_end) {
                            const int16_t cur_owner =
                                detail::ClusterTopologyState<ClientT>::unpack_slot_owner(
                                    state.slot_owner[s].load(std::memory_order_acquire));
                            if (cur_owner == target_owner) {
                                int16_t fallback_owner = -1;
                                for (size_t idx = 0; idx < published->routes.size() && idx <= 32767; ++idx) {
                                    const auto& route = published->routes[idx];
                                    if (!route.node || route.node->is_replica.load(std::memory_order_acquire)) {
                                        continue;
                                    }
                                    if (route.slot_start <= route.slot_end &&
                                        s >= route.slot_start && s <= route.slot_end) {
                                        fallback_owner = static_cast<int16_t>(idx);
                                        break;
                                    }
                                }
                                store_slot_owner_for_epoch(state.slot_owner[s], my_epoch, fallback_owner);
                            }
                        }
                        if (s == 16383) {
                            break;
                        }
                    }
                }
                assign_atomic_slot_range(
                    state.slot_owner, my_epoch, target_owner, slot_start, slot_end);
            }
            state.slot_cache_ready.store(true, std::memory_order_release);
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

            typename detail::ClusterTopologyState<ClientT>::SnapshotLease published;
            uint64_t my_epoch = 0;
            for (;;) {
                const auto cur = state.load_snapshot();
                auto next = cur
                    ? std::make_unique<detail::ClusterTopologySnapshot<ClientT>>(*cur)
                    : std::make_unique<detail::ClusterTopologySnapshot<ClientT>>();
                for (size_t idx = 0; idx < next->routes.size(); ++idx) {
                    auto& route = next->routes[idx];
                    if (!route.node) {
                        continue;
                    }
                    if (idx < seen_master.size() && seen_master[idx]) {
                        route.slot_start = min_slot[idx];
                        route.slot_end = max_slot[idx];
                        route.replica_indices = staged_replicas[idx];
                    } else {
                        route.slot_start = 16383;
                        route.slot_end = 0;
                        route.replica_indices.clear();
                    }
                }
                my_epoch = std::max(next->slot_publish_epoch,
                                    state.slot_publish_epoch.load(std::memory_order_acquire)) + 1;
                next->slot_publish_epoch = my_epoch;
                next->refs.store(2, std::memory_order_relaxed);
                if (state.snapshot.compare_and_publish(cur.get(), next.get())) {
                    published = typename detail::ClusterTopologyState<ClientT>::SnapshotLease(next.release());
                    break;
                }
            }
            advance_atomic_max(state.slot_publish_epoch, my_epoch);
            for (size_t idx = 0; idx < published->routes.size(); ++idx) {
                const auto& route = published->routes[idx];
                if (!route.node) {
                    continue;
                }
                if (idx < seen_master.size() && seen_master[idx]) {
                    route.node->is_replica.store(false, std::memory_order_release);
                } else if (idx < seen_replica.size() && seen_replica[idx]) {
                    route.node->is_replica.store(true, std::memory_order_release);
                }
            }
            for (size_t slot = 0; slot < 16384; ++slot) {
                store_slot_owner_for_epoch(state.slot_owner[slot], my_epoch, new_owner[slot]);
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

                if (!sentinel_client->is_connected()) {
                    auto connect_result = co_await connect_to_address(sentinel_client.get(), sentinel->address);
                    if (!connect_result) {
                        last_error = connect_result.error();
                        continue;
                    }
                }

                auto master_reply = co_await sentinel_client->command(master_query_borrowed);
                if (!master_reply) {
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
            std::shared_ptr<detail::MasterSlaveNodeHandle<ClientT>> old_master;
            for (;;) {
                const auto cur = state.load_snapshot();
                const bool master_changed =
                    !cur || !cur->master_node ||
                    strip_ipv6_brackets(cur->master_address.host) != latest_master.host ||
                    cur->master_address.port != latest_master.port;
                if (master_changed) {
                    if (!candidate_master) {
                        candidate_master = std::make_shared<detail::MasterSlaveNodeHandle<ClientT>>();
                        candidate_master->client = make_client();
                    }
                    candidate_master->address = latest_master;
                }
                auto next = cur
                    ? std::make_unique<detail::MasterSlaveTopologySnapshot<ClientT>>(*cur)
                    : std::make_unique<detail::MasterSlaveTopologySnapshot<ClientT>>();
                next->master_address = latest_master;
                if (master_changed) {
                    old_master = next->master_node;
                    next->master_node = candidate_master;
                } else {
                    old_master.reset();
                }
                if (state.snapshot.compare_and_publish(cur.get(), next.get())) {
                    (void)next.release();
                    break;
                }
            }

            if (old_master && old_master->client) {
                auto old_lock = co_await old_master->io_mutex.lock();
                if (!old_lock) {
                    co_return std::unexpected(RedisError(
                        RedisErrorType::kInternal, std::string(old_lock.error().message())));
                }
                AsyncMutexUnlockGuard old_guard(&old_master->io_mutex);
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
                    std::vector<std::shared_ptr<detail::MasterSlaveNodeHandle<ClientT>>> prev_replicas;
                    if (const auto snap = state.load_snapshot(); snap) {
                        prev_replicas = snap->replicas;
                    }
                    std::vector<bool> prev_reused(prev_replicas.size(), false);
                    std::vector<std::shared_ptr<detail::MasterSlaveNodeHandle<ClientT>>> next_replicas;
                    next_replicas.reserve(parsed_replicas.size());
                    for (auto addr : parsed_replicas) {
                        addr.host = strip_ipv6_brackets(addr.host);
                        std::shared_ptr<detail::MasterSlaveNodeHandle<ClientT>> reused;
                        for (size_t idx = 0; idx < prev_replicas.size(); ++idx) {
                            if (!prev_reused[idx] && prev_replicas[idx] &&
                                strip_ipv6_brackets(prev_replicas[idx]->address.host) == addr.host &&
                                prev_replicas[idx]->address.port == addr.port) {
                                prev_reused[idx] = true;
                                reused = prev_replicas[idx];
                                break;
                            }
                        }
                        if (reused) {
                            next_replicas.push_back(std::move(reused));
                            continue;
                        }
                        auto handle = std::make_shared<detail::MasterSlaveNodeHandle<ClientT>>();
                        handle->address = addr;
                        handle->client = make_client();
                        auto connect_res = co_await connect_to_address(handle->client.get(), addr);
                        if (!connect_res) {
                            REDIS_LOG_DEBUG("[sentinel]", "Replica connect failed: {}", connect_res.error().message());
                        }
                        next_replicas.push_back(std::move(handle));
                    }

                    std::vector<std::shared_ptr<detail::MasterSlaveNodeHandle<ClientT>>> retired_replicas;
                    for (;;) {
                        retired_replicas.clear();
                        const auto cur = state.load_snapshot();
                        if (cur) {
                            for (const auto& old_rep : cur->replicas) {
                                if (!old_rep) {
                                    continue;
                                }
                                bool still_present = false;
                                for (const auto& next_rep : next_replicas) {
                                    if (next_rep.get() == old_rep.get()) {
                                        still_present = true;
                                        break;
                                    }
                                }
                                if (!still_present) {
                                    retired_replicas.push_back(old_rep);
                                }
                            }
                        }
                        auto next = cur
                            ? std::make_unique<detail::MasterSlaveTopologySnapshot<ClientT>>(*cur)
                            : std::make_unique<detail::MasterSlaveTopologySnapshot<ClientT>>();
                        next->replicas = next_replicas;
                        if (state.snapshot.compare_and_publish(cur.get(), next.get())) {
                            (void)next.release();
                            break;
                        }
                    }

                    for (const auto& retired : retired_replicas) {
                        if (retired && retired->client) {
                            auto rep_lock = co_await retired->io_mutex.lock();
                            if (!rep_lock) {
                                co_return std::unexpected(RedisError(
                                    RedisErrorType::kInternal, std::string(rep_lock.error().message())));
                            }
                            AsyncMutexUnlockGuard rep_guard(&retired->io_mutex);
                            retired->readonly_enabled = false;
                            auto closed = co_await retired->client->close();
                            if (!closed) {
                                REDIS_LOG_DEBUG("[sentinel]", "Closing retired replica failed: {}",
                                                closed.error().message());
                            }
                        }
                    }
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

            if (!client->is_connected()) {
                node->readonly_enabled = false;
                auto connect_result = co_await connect_to_address(client.get(), node->address);
                if (!connect_result) {
                    co_return std::unexpected(connect_result.error());
                }
            }

            auto exec_result = co_await client->command(borrowed_cmd);
            if (!exec_result) {
                if (!client->is_connected() || is_retryable_topology_error(exec_result.error())) {
                    node->readonly_enabled = false;
                }
                co_return std::unexpected(exec_result.error());
            }
            if (!exec_result.value().has_value() || exec_result.value()->empty()) {
                co_return std::unexpected(
                    RedisError(RedisErrorType::kParse, "Empty response from redis command"));
            }

            auto values = std::move(exec_result.value().value());
            if (is_replica_read &&
                !node->readonly_enabled &&
                is_moved_error_reply(values.front())) {
                const auto& ro_borrowed = readonly_borrowed_command();
                auto ro_res = co_await client->command(ro_borrowed);
                if (ro_res && ro_res.value().has_value() && !ro_res.value()->empty() &&
                    !ro_res.value()->front().is_error()) {
                    node->readonly_enabled = true;
                    auto retry_res = co_await client->command(borrowed_cmd);
                    if (!retry_res) {
                        if (!client->is_connected() || is_retryable_topology_error(retry_res.error())) {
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

        template <typename ClientT, typename EnsureMasterNodeFn, typename RefreshSentinelFn>
        Task<RedisCommandResult> run_master_slave_command(
            detail::MasterSlaveTopologyState<ClientT>& state,
            bool prefer_read,
            RedisEncodedCommand encoded_cmd,
            size_t max_attempts,
            RedisReadPolicy read_policy,
            EnsureMasterNodeFn ensure_master_node,
            RefreshSentinelFn refresh_sentinel_fn)
        {
            using NodeHandleT = detail::MasterSlaveNodeHandle<ClientT>;
            static constexpr size_t kInlineReplicas = 8;

            RedisCommandResult final_result = std::unexpected(
                RedisError(RedisErrorType::kConnection, "Command execution not started"));

            max_attempts = std::max<size_t>(1, max_attempts);
            const RedisBorrowedCommand borrowed_cmd(encoded_cmd);

            for (size_t attempt = 0; attempt < max_attempts; ++attempt) {
                std::array<std::shared_ptr<NodeHandleT>, kInlineReplicas> inline_replicas{};
                std::vector<std::shared_ptr<NodeHandleT>> heap_replicas;
                std::span<std::shared_ptr<NodeHandleT>> candidates;
                std::shared_ptr<NodeHandleT> snap_master_node;
                bool has_sentinels = false;
                {
                    const auto snap = state.load_snapshot();
                    if (snap) {
                        has_sentinels = !snap->sentinels.empty();
                        snap_master_node = snap->master_node;
                        if (prefer_read && read_policy != RedisReadPolicy::MasterOnly &&
                            !snap->replicas.empty()) {
                            const auto& reps = snap->replicas;
                            const size_t total_reps = reps.size();
                            const size_t start_idx = total_reps > 1
                                ? (state.read_cursor.fetch_add(1, std::memory_order_relaxed) % total_reps)
                                : 0;
                            if (total_reps > kInlineReplicas) {
                                heap_replicas.resize(total_reps);
                                candidates = heap_replicas;
                            } else {
                                candidates = std::span(inline_replicas).first(total_reps);
                            }
                            size_t front = 0;
                            size_t back = total_reps;
                            for (size_t offset = 0; offset < total_reps; ++offset) {
                                const auto& replica = reps[(start_idx + offset) % total_reps];
                                if (read_policy == RedisReadPolicy::PreferReplica &&
                                    (!replica || !replica->client || !replica->client->is_connected())) {
                                    candidates[--back] = replica;
                                } else {
                                    candidates[front++] = replica;
                                }
                            }
                            std::ranges::reverse(candidates.subspan(back));
                        }
                    }
                }

                if (prefer_read && read_policy != RedisReadPolicy::MasterOnly) {
                    if (!candidates.empty()) {
                        for (const auto& rep_node : candidates) {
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

                if (!seed_client->is_connected()) {
                    seed->readonly_enabled = false;
                    auto connect_result = co_await connect_to_address(seed_client.get(), seed->address);
                    if (!connect_result) {
                        last_error = connect_result.error();
                        continue;
                    }
                }

                auto slots_result = co_await seed_client->command(slots_borrowed);
                if (!slots_result) {
                    if (!seed_client->is_connected() || is_retryable_topology_error(slots_result.error())) {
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

            if (!client->is_connected()) {
                node->readonly_enabled = false;
                auto connect_result = co_await connect_to_address(client.get(), node->address);
                if (!connect_result) {
                    co_return std::unexpected(connect_result.error());
                }
            }

            if (require_readonly && !node->readonly_enabled) {
                const auto& ro_borrowed = readonly_borrowed_command();
                auto ro_res = co_await client->command(ro_borrowed);
                if (!ro_res) {
                    if (!client->is_connected() || is_retryable_topology_error(ro_res.error())) {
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

            auto exec_result = co_await client->command(borrowed_cmd);
            if (!exec_result) {
                if (!client->is_connected() || is_retryable_topology_error(exec_result.error())) {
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
                  typename ClientT,
                  typename MakeClientFn,
                  typename ShouldRefreshFn,
                  typename RefreshSlotsFn>
        Task<RedisCommandResult> run_cluster_command(
            detail::ClusterTopologyState<ClientT>& state,
            RedisEncodedCommand encoded_cmd,
            bool readonly_cmd,
            uint16_t target_slot,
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
            const RedisBorrowedCommand borrowed_cmd(encoded_cmd);

            using ClusterNodeT = detail::ClusterTopologyNode<ClientT>;
            static constexpr size_t kInlineReplicas = 8;
            std::string asking_wire;
            std::array<const ClusterNodeT*, kInlineReplicas> inline_failed_replicas{};
            size_t inline_failed_count = 0;
            std::vector<const ClusterNodeT*> heap_failed_replicas;
            auto is_failed_replica = [&](const ClusterNodeT* ptr) noexcept {
                for (size_t i = 0; i < inline_failed_count; ++i) {
                    if (inline_failed_replicas[i] == ptr) {
                        return true;
                    }
                }
                return std::find(heap_failed_replicas.begin(), heap_failed_replicas.end(), ptr) !=
                       heap_failed_replicas.end();
            };
            auto record_failed_replica = [&](const ClusterNodeT* ptr) {
                if (inline_failed_count < kInlineReplicas) {
                    inline_failed_replicas[inline_failed_count++] = ptr;
                } else {
                    heap_failed_replicas.push_back(ptr);
                }
            };
            auto clear_failed_replicas = [&]() noexcept {
                inline_failed_count = 0;
                heap_failed_replicas.clear();
            };

            std::optional<RedirectInfoT> pending_ask_redirect;
            RedisError last_error(RedisErrorType::kCommand, "Exceeded redirect retry limit");

            for (size_t attempt = 0; attempt < max_attempts; ++attempt) {
                std::optional<RedirectInfoT> redirect;
                if (pending_ask_redirect.has_value()) {
                    redirect = std::move(pending_ask_redirect);
                    pending_ask_redirect.reset();
                } else {
                    std::shared_ptr<ClusterNodeT> master_target;
                    std::array<std::shared_ptr<ClusterNodeT>, kInlineReplicas> inline_candidates{};
                    std::vector<std::shared_ptr<ClusterNodeT>> heap_candidates;
                    size_t candidate_count = 0;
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
                                if (rep_count > kInlineReplicas) {
                                    heap_candidates.reserve(rep_count);
                                }
                                auto contains_candidate = [&](const std::shared_ptr<ClusterNodeT>& node) noexcept {
                                    if (!heap_candidates.empty()) {
                                        return std::find(heap_candidates.begin(), heap_candidates.end(), node) !=
                                               heap_candidates.end();
                                    }
                                    for (size_t k = 0; k < candidate_count; ++k) {
                                        if (inline_candidates[k] == node) {
                                            return true;
                                        }
                                    }
                                    return false;
                                };
                                auto push_candidate = [&](const std::shared_ptr<ClusterNodeT>& node) {
                                    if (rep_count <= kInlineReplicas) {
                                        inline_candidates[candidate_count++] = node;
                                    } else {
                                        heap_candidates.push_back(node);
                                        ++candidate_count;
                                    }
                                };

                                if (read_policy == RedisReadPolicy::PreferReplica) {
                                    for (size_t i = 0; i < rep_count; ++i) {
                                        const size_t node_idx = replica_indices[(start_pos + i) % rep_count];
                                        if (node_idx < snap->routes.size() && snap->routes[node_idx].node) {
                                            const auto& rep = snap->routes[node_idx].node;
                                            if (!is_failed_replica(rep.get()) &&
                                                rep->client && rep->client->is_connected() &&
                                                !contains_candidate(rep)) {
                                                push_candidate(rep);
                                            }
                                        }
                                    }
                                }
                                for (size_t i = 0; i < rep_count; ++i) {
                                    const size_t node_idx = replica_indices[(start_pos + i) % rep_count];
                                    if (node_idx < snap->routes.size() && snap->routes[node_idx].node) {
                                        const auto& rep = snap->routes[node_idx].node;
                                        if (!is_failed_replica(rep.get()) && !contains_candidate(rep)) {
                                            push_candidate(rep);
                                        }
                                    }
                                }
                            }
                        }
                    }

                    std::optional<RedisCommandResult> attempt_result;

                    if (readonly_cmd && read_policy != RedisReadPolicy::MasterOnly && master_target) {
                        auto* candidates_ptr = heap_candidates.empty()
                            ? inline_candidates.data()
                            : heap_candidates.data();
                        for (size_t i = 0; i < candidate_count; ++i) {
                            const auto& rep_node = candidates_ptr[i];
                            auto rep_res = unwrap_redis_command_task(
                                co_await execute_on_cluster_node(rep_node, borrowed_cmd, true));
                            if (rep_res.has_value()) {
                                attempt_result.emplace(std::move(rep_res));
                                break;
                            }
                            record_failed_replica(rep_node.get());
                            last_error = rep_res.error();
                        }

                        if (!attempt_result.has_value() && read_policy == RedisReadPolicy::ReplicaOnly) {
                            if (!had_configured_replicas) {
                                last_error = RedisError(
                                    RedisErrorType::kConnection, "No cluster replica available for ReplicaOnly policy");
                            }
                            if (allow_auto_refresh && (attempt + 1) < max_attempts &&
                                unwrap_redis_command_task(co_await refresh_slots_fn()).has_value()) {
                                clear_failed_replicas();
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
                    target_slot = redirect->slot;
                    clear_failed_replicas();
                    if ((attempt + 1) >= max_attempts) {
                        break;
                    }
                    {
                        const auto redirect_client = redirect_node->client;
                        auto lock_res = co_await redirect_node->io_mutex.lock();
                        if (!lock_res) {
                            co_return std::unexpected(
                                RedisError(RedisErrorType::kInternal, std::string(lock_res.error().message())));
                        }
                        AsyncMutexUnlockGuard redirect_guard(&redirect_node->io_mutex);
                        if (!redirect_client->is_connected()) {
                            redirect_node->readonly_enabled = false;
                            if (auto connect_result = co_await connect_to_address(
                                    redirect_client.get(), redirect_node->address);
                                !connect_result) {
                                co_return std::unexpected(connect_result.error());
                            }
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
                    static constexpr std::string_view kAskingWirePrefix("*1\r\n$6\r\nASKING\r\n");
                    if (asking_wire.empty()) {
                        asking_wire.reserve(kAskingWirePrefix.size() + encoded_cmd.encoded.size());
                        asking_wire.append(kAskingWirePrefix);
                        asking_wire.append(encoded_cmd.encoded);
                    }
                    const size_t min_ask_replies =
                        1 + std::max<size_t>(1, encoded_cmd.expected_replies);
                    const RedisBorrowedCommand asking_borrowed(
                        asking_wire,
                        1 + encoded_cmd.expected_replies,
                        encoded_cmd.state_flags);

                    std::vector<RedisValue> ask_values;
                    {
                        const auto redirect_client = redirect_node->client;
                        auto lock_res = co_await redirect_node->io_mutex.lock();
                        if (!lock_res) {
                            co_return std::unexpected(
                                RedisError(RedisErrorType::kInternal, std::string(lock_res.error().message())));
                        }
                        AsyncMutexUnlockGuard redirect_guard(&redirect_node->io_mutex);
                        if (!redirect_client->is_connected()) {
                            redirect_node->readonly_enabled = false;
                            if (auto connect_result = co_await connect_to_address(
                                    redirect_client.get(), redirect_node->address);
                                !connect_result) {
                                co_return std::unexpected(connect_result.error());
                            }
                        }

                        auto asking_result = co_await redirect_client->command(asking_borrowed);
                        if (!asking_result) {
                            if (!redirect_client->is_connected() ||
                                is_retryable_topology_error(asking_result.error())) {
                                redirect_node->readonly_enabled = false;
                            }
                            co_return std::unexpected(asking_result.error());
                        }
                        if (!asking_result.value().has_value() ||
                            asking_result.value()->size() < min_ask_replies) {
                            co_return std::unexpected(
                                RedisError(RedisErrorType::kParse, "ASK redirect response invalid"));
                        }
                        ask_values = std::move(asking_result.value().value());
                    }

                    if (ask_values[0].is_error()) {
                        co_return std::unexpected(
                            RedisError(RedisErrorType::kCommand, ask_values[0].to_error()));
                    }

                    ask_values.erase(ask_values.begin());
                    const auto chained = parse_redirect_reply<RedirectInfoT>(ask_values.front());
                    if (chained.has_value()) {
                        if (chained->type == RedirectInfoT::Type::Moved) {
                            if (auto chained_node = cluster_find_or_create_node(
                                    state, chained->host, chained->port, make_client);
                                chained_node != nullptr) {
                                cluster_record_moved_slot(state, chained_node, chained->slot);
                            }
                            target_slot = chained->slot;
                            clear_failed_replicas();
                            if ((attempt + 1) >= max_attempts) {
                                break;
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
                            if ((attempt + 1) >= max_attempts) {
                                break;
                            }
                            pending_ask_redirect = *chained;
                        }
                        continue;
                    }
                    co_return std::move(ask_values);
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
        if (!m_state) {
            m_state = std::make_unique<State>();
        }
        if (!m_sentinel_singleflight) {
            m_sentinel_singleflight = std::make_unique<detail::TopologySingleflight>();
        }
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
        try {
            if (!m_state) {
                return ConnectOperationType(
                    std::unexpected(RedisError(RedisErrorType::kInternal, "RedisMasterSlaveClient is moved-from")));
            }
            auto* raw_client = ms_connect_master(*m_state, master, [this] { return make_node_client(); });
            return connect_to_address(raw_client, master);
        } catch (...) {
            return ConnectOperationType(std::unexpected(RedisError(RedisErrorType::kInternal)));
        }
    }

    template <typename ClientT>
    auto BasicRedisMasterSlaveClient<ClientT>::add_replica(const RedisNodeAddress& replica)
        -> ConnectOperationType
    {
        try {
            if (!m_state) {
                return ConnectOperationType(
                    std::unexpected(RedisError(RedisErrorType::kInternal, "RedisMasterSlaveClient is moved-from")));
            }
            auto* raw_client = ms_append_node(*m_state, replica, false, [this] { return make_node_client(); });
            return connect_to_address(raw_client, replica);
        } catch (...) {
            return ConnectOperationType(std::unexpected(RedisError(RedisErrorType::kInternal)));
        }
    }

    template <typename ClientT>
    auto BasicRedisMasterSlaveClient<ClientT>::add_sentinel(const RedisNodeAddress& sentinel)
        -> ConnectOperationType
    {
        try {
            if (!m_state) {
                return ConnectOperationType(
                    std::unexpected(RedisError(RedisErrorType::kInternal, "RedisMasterSlaveClient is moved-from")));
            }
            auto* raw_client = ms_append_node(*m_state, sentinel, true, [this] { return make_node_client(); });
            return connect_to_address(raw_client, sentinel);
        } catch (...) {
            return ConnectOperationType(std::unexpected(RedisError(RedisErrorType::kInternal)));
        }
    }

    template <typename ClientT>
    void BasicRedisMasterSlaveClient<ClientT>::set_sentinel_master_name(std::string master_name)
    {
        try {
            if (!m_state || master_name.empty()) {
                return;
            }
            for (;;) {
                const auto cur = m_state->load_snapshot();
                auto next = cur
                    ? std::make_unique<typename State::Snapshot>(*cur)
                    : std::make_unique<typename State::Snapshot>();
                next->sentinel_master_name = master_name;
                if (m_state->snapshot.compare_and_publish(cur.get(), next.get())) {
                    (void)next.release();
                    break;
                }
            }
        } catch (...) {
        }
    }

    template <typename ClientT>
    void BasicRedisMasterSlaveClient<ClientT>::set_auto_retry_attempts(size_t attempts) noexcept
    {
        if (!m_state) {
            return;
        }
        m_state->auto_retry_attempts.store(std::max<size_t>(1, attempts), std::memory_order_relaxed);
    }

    template <typename ClientT>
    Task<RedisCommandResult> BasicRedisMasterSlaveClient<ClientT>::refresh_from_sentinel()
    {
        if (!m_state) {
            co_return std::unexpected(
                RedisError(RedisErrorType::kInternal, "RedisMasterSlaveClient is moved-from"));
        }
        co_return unwrap_redis_command_task(co_await refresh_sentinel_task());
    }

    template <typename ClientT>
    Task<RedisCommandResult> BasicRedisMasterSlaveClient<ClientT>::execute(
        std::string_view cmd,
        const std::vector<std::string>& args,
        bool prefer_read,
        bool auto_retry)
    {
        try {
            if (!m_state) {
                return make_topology_error_task(
                    RedisError(RedisErrorType::kInternal, "RedisMasterSlaveClient is moved-from"));
            }
            const size_t configured = m_state->auto_retry_attempts.load(std::memory_order_relaxed);
            const size_t max_attempts = auto_retry ? std::max<size_t>(1, configured) : size_t(1);
            return run_auto_task(prefer_read, encode_command(cmd, args), max_attempts);
        } catch (...) {
            return make_topology_error_task(RedisError(RedisErrorType::kInternal));
        }
    }

    template <typename ClientT>
    Task<RedisCommandResult> BasicRedisMasterSlaveClient<ClientT>::execute(
        std::string_view cmd,
        std::span<const std::string_view> args,
        bool prefer_read,
        bool auto_retry)
    {
        try {
            if (!m_state) {
                return make_topology_error_task(
                    RedisError(RedisErrorType::kInternal, "RedisMasterSlaveClient is moved-from"));
            }
            const size_t configured = m_state->auto_retry_attempts.load(std::memory_order_relaxed);
            const size_t max_attempts = auto_retry ? std::max<size_t>(1, configured) : size_t(1);
            return run_auto_task(prefer_read, encode_command_views(cmd, args), max_attempts);
        } catch (...) {
            return make_topology_error_task(RedisError(RedisErrorType::kInternal));
        }
    }

    template <typename ClientT>
    Task<RedisCommandResult> BasicRedisMasterSlaveClient<ClientT>::execute(
        std::string_view cmd,
        std::initializer_list<std::string_view> args,
        bool prefer_read,
        bool auto_retry)
    {
        return execute(cmd, std::span<const std::string_view>(args.begin(), args.size()), prefer_read, auto_retry);
    }

    template <typename ClientT>
    Task<RedisCommandResult> BasicRedisMasterSlaveClient<ClientT>::batch(
        std::span<const RedisCommandView> commands,
        bool prefer_read,
        std::optional<std::chrono::milliseconds> timeout)
    {
        try {
            if (!m_state) {
                return make_topology_error_task(
                    RedisError(RedisErrorType::kInternal, "RedisMasterSlaveClient is moved-from"));
            }
            auto node = prefer_read ? choose_read_node() : ensure_master_node();
            return batch_on_node(std::move(node), detail::encode_batch_command(commands), timeout);
        } catch (...) {
            return make_topology_error_task(RedisError(RedisErrorType::kInternal));
        }
    }

    template <typename ClientT>
    auto BasicRedisMasterSlaveClient<ClientT>::choose_read_node() -> std::shared_ptr<NodeHandle>
    {
        if (!m_state) {
            return nullptr;
        }
        const auto master_node = ensure_master_node();
        const auto snap = m_state->load_snapshot();
        static const std::vector<std::shared_ptr<NodeHandle>> kEmpty;
        return select_read_node(
            m_read_policy,
            master_node,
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
        if (!m_state) {
            return std::nullopt;
        }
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
        if (!m_state) {
            return 0;
        }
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
            stats.master_connected = snap->master_node && snap->master_node->client &&
                                     snap->master_node->client->is_connected();
            stats.connected_node_count = stats.master_connected ? 1 : 0;
            for (const auto& replica : snap->replicas) {
                if (replica && replica->client && replica->client->is_connected()) {
                    ++stats.connected_node_count;
                }
            }
            for (const auto& sentinel : snap->sentinels) {
                if (sentinel && sentinel->client && sentinel->client->is_connected()) {
                    ++stats.connected_node_count;
                }
            }
        }
        stats.retry_config.max_attempts = m_state->auto_retry_attempts.load(std::memory_order_relaxed);
        return stats;
    }

    template <typename ClientT>
    Task<RedisCommandResult> BasicRedisMasterSlaveClient<ClientT>::refresh_sentinel_task()
    {
        if (!m_state) {
            return make_topology_error_task(
                RedisError(RedisErrorType::kInternal, "RedisMasterSlaveClient is moved-from"));
        }
        return run_singleflight_refresh(m_sentinel_singleflight.get(), [this] {
            return refresh_sentinel_topology(*m_state, [this] { return make_node_client(); });
        });
    }

    template <typename ClientT>
    Task<RedisCommandResult> BasicRedisMasterSlaveClient<ClientT>::run_auto_task(
        bool prefer_read,
        RedisEncodedCommand encoded_cmd,
        size_t max_attempts)
    {
        if (!m_state) {
            return make_topology_error_task(
                RedisError(RedisErrorType::kInternal, "RedisMasterSlaveClient is moved-from"));
        }
        return run_master_slave_command(
            *m_state,
            prefer_read, std::move(encoded_cmd), max_attempts,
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
        try {
            if (!m_state) {
                return ConnectOperationType(
                    std::unexpected(RedisError(RedisErrorType::kInternal, "RedisClusterClient is moved-from")));
            }
            auto* raw_client = cluster_add_node(*m_state, node, [this] { return make_node_client(); });
            return connect_to_address(raw_client, node);
        } catch (...) {
            return ConnectOperationType(std::unexpected(RedisError(RedisErrorType::kInternal)));
        }
    }

    template <typename ClientT>
    void BasicRedisClusterClient<ClientT>::set_slot_range(
        size_t node_index, uint16_t slot_start, uint16_t slot_end)
    {
        try {
            if (!m_state) {
                return;
            }
            cluster_set_slot_range(*m_state, node_index, slot_start, slot_end);
        } catch (...) {
        }
    }

    template <typename ClientT>
    void BasicRedisClusterClient<ClientT>::set_auto_refresh_interval(std::chrono::milliseconds interval)
    {
        if (!m_state) {
            return;
        }
        if (interval.count() > 0) {
            m_state->auto_refresh_interval_ms.store(interval.count(), std::memory_order_relaxed);
        }
    }

    template <typename ClientT>
    void BasicRedisClusterClient<ClientT>::set_auto_retry_attempts(size_t attempts) noexcept
    {
        if (!m_state) {
            return;
        }
        m_state->max_retry_attempts.store(std::max<size_t>(1, attempts), std::memory_order_relaxed);
    }

    template <typename ClientT>
    Task<RedisCommandResult> BasicRedisClusterClient<ClientT>::refresh_slots()
    {
        if (!m_state) {
            co_return std::unexpected(
                RedisError(RedisErrorType::kInternal, "RedisClusterClient is moved-from"));
        }
        co_return unwrap_redis_command_task(co_await refresh_slots_task());
    }

    template <typename ClientT>
    Task<RedisCommandResult> BasicRedisClusterClient<ClientT>::execute(
        std::string_view cmd,
        const std::vector<std::string>& args,
        std::string_view routing_key,
        bool auto_retry)
    {
        try {
            if (!m_state) {
                return make_topology_error_task(
                    RedisError(RedisErrorType::kInternal, "RedisClusterClient is moved-from"));
            }
            const std::string_view effective_key = !routing_key.empty()
                ? routing_key
                : (!args.empty() ? std::string_view(args.front()) : std::string_view{});
            const uint16_t target_slot = effective_key.empty() ? uint16_t{0} : compute_key_slot(effective_key);
            const bool readonly_cmd = is_readonly_redis_command(cmd);
            const size_t configured_attempts = m_state->max_retry_attempts.load(std::memory_order_relaxed);
            const size_t max_attempts = auto_retry ? std::max<size_t>(1, configured_attempts) : size_t(1);
            return run_auto_task(
                encode_command(cmd, args), readonly_cmd, target_slot, auto_retry, max_attempts);
        } catch (...) {
            return make_topology_error_task(RedisError(RedisErrorType::kInternal));
        }
    }

    template <typename ClientT>
    Task<RedisCommandResult> BasicRedisClusterClient<ClientT>::execute(
        std::string_view cmd,
        std::span<const std::string_view> args,
        std::string_view routing_key,
        bool auto_retry)
    {
        try {
            if (!m_state) {
                return make_topology_error_task(
                    RedisError(RedisErrorType::kInternal, "RedisClusterClient is moved-from"));
            }
            const std::string_view effective_key = !routing_key.empty()
                ? routing_key
                : (!args.empty() ? args.front() : std::string_view{});
            const uint16_t target_slot = effective_key.empty() ? uint16_t{0} : compute_key_slot(effective_key);
            const bool readonly_cmd = is_readonly_redis_command(cmd);
            const size_t configured_attempts = m_state->max_retry_attempts.load(std::memory_order_relaxed);
            const size_t max_attempts = auto_retry ? std::max<size_t>(1, configured_attempts) : size_t(1);
            return run_auto_task(
                encode_command_views(cmd, args), readonly_cmd, target_slot, auto_retry, max_attempts);
        } catch (...) {
            return make_topology_error_task(RedisError(RedisErrorType::kInternal));
        }
    }

    template <typename ClientT>
    Task<RedisCommandResult> BasicRedisClusterClient<ClientT>::execute(
        std::string_view cmd,
        std::initializer_list<std::string_view> args,
        std::string_view routing_key,
        bool auto_retry)
    {
        return execute(cmd, std::span<const std::string_view>(args.begin(), args.size()), routing_key, auto_retry);
    }

    template <typename ClientT>
    Task<RedisCommandResult> BasicRedisClusterClient<ClientT>::batch(
        std::span<const RedisCommandView> commands,
        std::string routing_key,
        std::optional<std::chrono::milliseconds> timeout)
    {
        try {
            if (!m_state) {
                return make_topology_error_task(
                    RedisError(RedisErrorType::kInternal, "RedisClusterClient is moved-from"));
            }
            const std::string_view key = !routing_key.empty() ? std::string_view(routing_key) :
                (!commands.empty() && !commands.front().args.empty() ? commands.front().args.front() :
                    std::string_view{});
            const uint16_t slot = key.empty() ? uint16_t{0} : compute_key_slot(key);
            const bool readonly_batch = !commands.empty() &&
                std::ranges::all_of(commands, [](const RedisCommandView& cmd) noexcept {
                    return is_readonly_redis_command(cmd.command);
                });

            std::shared_ptr<ClusterNode> node;
            bool require_readonly = false;
            if (readonly_batch && m_read_policy != RedisReadPolicy::MasterOnly) {
                if (const auto snap = m_state->load_snapshot(); snap) {
                    if (const auto* route = select_cluster_route_by_slot(*m_state, *snap, slot);
                        route != nullptr) {
                        static constexpr size_t kInlineReplicas = 8;
                        std::array<std::shared_ptr<ClusterNode>, kInlineReplicas> inline_replicas{};
                        std::vector<std::shared_ptr<ClusterNode>> heap_replicas;
                        size_t rep_count = 0;
                        if (route->replica_indices.size() > kInlineReplicas) {
                            heap_replicas.reserve(route->replica_indices.size());
                        }
                        for (const size_t rep_idx : route->replica_indices) {
                            if (rep_idx < snap->routes.size() &&
                                snap->routes[rep_idx].node &&
                                snap->routes[rep_idx].node->client) {
                                if (route->replica_indices.size() <= kInlineReplicas) {
                                    inline_replicas[rep_count++] = snap->routes[rep_idx].node;
                                } else {
                                    heap_replicas.push_back(snap->routes[rep_idx].node);
                                    ++rep_count;
                                }
                            }
                        }
                        const std::span<const std::shared_ptr<ClusterNode>> rep_span =
                            heap_replicas.empty()
                                ? std::span<const std::shared_ptr<ClusterNode>>(inline_replicas.data(), rep_count)
                                : std::span<const std::shared_ptr<ClusterNode>>(heap_replicas);
                        node = select_read_node(m_read_policy, route->node, rep_span, m_state->read_cursor);
                        require_readonly = (node != nullptr && node != route->node);
                    }
                }
            } else {
                node = choose_node_handle_by_slot(slot);
            }
            return batch_on_node(std::move(node), detail::encode_batch_command(commands), timeout, require_readonly);
        } catch (...) {
            return make_topology_error_task(RedisError(RedisErrorType::kInternal));
        }
    }

    template <typename ClientT>
    uint16_t BasicRedisClusterClient<ClientT>::key_slot(const std::string& key) const
    {
        return compute_key_slot(key);
    }

    template <typename ClientT>
    size_t BasicRedisClusterClient<ClientT>::node_count() const noexcept
    {
        if (!m_state) {
            return 0;
        }
        const auto snap = m_state->load_snapshot();
        return snap ? snap->routes.size() : 0;
    }

    template <typename ClientT>
    std::optional<std::reference_wrapper<ClientT>> BasicRedisClusterClient<ClientT>::node(size_t index)
    {
        if (!m_state) {
            return std::nullopt;
        }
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
                if (node_ptr->client && node_ptr->client->is_connected()) {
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
    auto BasicRedisClusterClient<ClientT>::choose_node_handle_by_slot(uint16_t slot) noexcept
        -> std::shared_ptr<ClusterNode>
    {
        if (!m_state) {
            return nullptr;
        }
        const auto snap = m_state->load_snapshot();
        if (!snap) {
            return nullptr;
        }
        const auto* route = select_cluster_route_by_slot(*m_state, *snap, slot);
        return route != nullptr ? route->node : nullptr;
    }

    template <typename ClientT>
    bool BasicRedisClusterClient<ClientT>::apply_cluster_slots(
        const std::vector<RedisValue>& values, std::string* error_message)
    {
        if (!m_state) {
            return false;
        }
        return cluster_apply_slots_reply(*m_state, values, error_message, [this] {
            return make_node_client();
        });
    }

    template <typename ClientT>
    bool BasicRedisClusterClient<ClientT>::should_auto_refresh() const noexcept
    {
        if (!m_state) {
            return false;
        }
        if (!m_state->slot_cache_ready.load(std::memory_order_acquire)) {
            return true;
        }
        const int64_t interval_ms =
            m_state->auto_refresh_interval_ms.load(std::memory_order_relaxed);
        if (interval_ms >= std::numeric_limits<int64_t>::max() / 1'000'000LL) {
            return false;
        }
        const int64_t last_ns = m_state->last_refresh_ns.load(std::memory_order_relaxed);
        const int64_t interval_ns = interval_ms * 1'000'000LL;
        return (steady_now_ns() - last_ns) >= interval_ns;
    }

    template <typename ClientT>
    Task<RedisCommandResult> BasicRedisClusterClient<ClientT>::refresh_slots_task()
    {
        if (!m_state) {
            return make_topology_error_task(
                RedisError(RedisErrorType::kInternal, "RedisClusterClient is moved-from"));
        }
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
        RedisEncodedCommand encoded_cmd,
        bool readonly_cmd,
        uint16_t target_slot,
        bool allow_auto_refresh,
        size_t max_attempts)
    {
        if (!m_state) {
            return make_topology_error_task(
                RedisError(RedisErrorType::kInternal, "RedisClusterClient is moved-from"));
        }
        return run_cluster_command<RedirectInfo>(
            *m_state,
            std::move(encoded_cmd), readonly_cmd, target_slot,
            allow_auto_refresh, max_attempts,
            m_read_policy,
            [this] { return make_node_client(); },
            [this] { return should_auto_refresh(); },
            [this] { return refresh_slots_task(); });
    }

    template class BasicRedisMasterSlaveClient<RedisClient>;
    template class BasicRedisClusterClient<RedisClient>;
#ifdef GALAY_SSL_FEATURE_ENABLED
    template class BasicRedisMasterSlaveClient<RedissClient>;
    template class BasicRedisClusterClient<RedissClient>;
#endif

} // namespace galay::redis
