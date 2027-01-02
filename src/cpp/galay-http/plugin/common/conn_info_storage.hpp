#ifndef GALAY_HTTP_PLUGIN_CONN_INFO_STORAGE_HPP
#define GALAY_HTTP_PLUGIN_CONN_INFO_STORAGE_HPP

#include "../../../galay-kernel/common/host.hpp"

#include <arpa/inet.h>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <list>
#include <netinet/in.h>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>

namespace galay::http::plugin {

/**
 * @brief HTTP 接入插件使用的单 host 连接元数据。
 * @details 存储器拥有这些值。blacklist 插件使用这些字段记录同一客户端 IP 的
 *          访问压力、临时封禁截止时间，以及计数窗口/衰减时间。
 */
struct ConnInfo {
    std::size_t ip_conn_times = 0; ///< 当前地址键已记录的连接尝试次数。
    std::chrono::steady_clock::time_point first_access_at{}; ///< 固定间隔策略的当前窗口起点。
    std::chrono::steady_clock::time_point blocked_until{};   ///< 临时封禁截止时间；默认值表示未封禁。
    std::chrono::steady_clock::time_point last_decay_at{};   ///< 衰减计数策略的上次衰减基准时间。
};

/**
 * @brief 按远端地址保存 ConnInfo 的轻量存储器。
 * @details 该类型本身非线程安全；多线程或多协程共享时必须由调用方加锁。
 *          默认 key 包含 IP 与端口，保持完整 host 语义。blacklist 等需要按 IP
 *          聚合的插件可传 include_port=false，忽略 TCP 临时源端口。
 */
class ConnInfoStorage {
public:
    struct HostKey {
        sa_family_t family = AF_UNSPEC;
        in_port_t port = 0;
        std::uint32_t scope_id = 0;
        std::array<std::uint8_t, 16> address{};

        static HostKey from_host(const kernel::Host& host, bool include_port = true) noexcept {
            HostKey key;
            if (host.is_ipv4()) {
                const auto* addr4 = reinterpret_cast<const sockaddr_in*>(host.sock_addr());
                key.family = AF_INET;
                key.port = include_port ? addr4->sin_port : 0;
                std::memcpy(key.address.data(), &addr4->sin_addr, sizeof(addr4->sin_addr));
            } else {
                const auto* addr6 = reinterpret_cast<const sockaddr_in6*>(host.sock_addr());
                key.family = AF_INET6;
                key.port = include_port ? addr6->sin6_port : 0;
                key.scope_id = addr6->sin6_scope_id;
                std::memcpy(key.address.data(), &addr6->sin6_addr, sizeof(addr6->sin6_addr));
            }
            return key;
        }

        static std::optional<HostKey> try_parse_ip(const std::string& ip_text) noexcept {
            in_addr addr4{};
            if (::inet_pton(AF_INET, ip_text.c_str(), &addr4) == 1) {
                HostKey key;
                key.family = AF_INET;
                std::memcpy(key.address.data(), &addr4, sizeof(addr4));
                return key;
            }
            in6_addr addr6{};
            if (::inet_pton(AF_INET6, ip_text.c_str(), &addr6) == 1) {
                HostKey key;
                key.family = AF_INET6;
                std::memcpy(key.address.data(), &addr6, sizeof(addr6));
                return key;
            }
            return std::nullopt;
        }

        bool operator==(const HostKey& other) const noexcept = default;
    };

    struct HostKeyHash {
        std::size_t operator()(const HostKey& key) const noexcept {
            std::size_t hash = 1469598103934665603ull;
            mix_value(hash, key.family);
            mix_value(hash, key.port);
            mix_value(hash, key.scope_id);
            for (std::uint8_t byte : key.address) {
                mix_byte(hash, byte);
            }
            return hash;
        }

    private:
        static void mix_byte(std::size_t& hash, std::uint8_t byte) noexcept {
            hash ^= byte;
            hash *= 1099511628211ull;
        }

        template <typename T>
        static void mix_value(std::size_t& hash, const T& value) noexcept {
            const auto* bytes = reinterpret_cast<const std::uint8_t*>(&value);
            for (std::size_t i = 0; i < sizeof(T); ++i) {
                mix_byte(hash, bytes[i]);
            }
        }
    };

public:
    static constexpr std::size_t kDefaultMaxEntries = 65536;

    ConnInfoStorage() = default;

    ConnInfoStorage(const ConnInfoStorage&) = delete;
    ConnInfoStorage& operator=(const ConnInfoStorage&) = delete;

    /**
     * @brief 设置最大缓存条目数；0 表示不限制。
     * @details 超出新上限时将按 LRU（优先淘汰未处于封禁期的条目）回收旧记录。
     */
    void set_max_entries(std::size_t max_entries) {
        m_max_entries = max_entries;
        if (m_max_entries > 0) {
            while (m_conn_info.size() > m_max_entries) {
                evict_one();
            }
        }
    }

    std::size_t max_entries() const noexcept {
        return m_max_entries;
    }
    
    /**
     * @brief 查询连接信息引用；不存在时不创建记录。
     * @param host 连接对端地址。
     * @param include_port true 时地址 key 包含端口；false 时只按 IP/协议族聚合。
     * @return 找到时返回连接信息引用；不存在时返回 std::nullopt。
     * @note 返回的引用在对应元素删除或 clear 后失效。
     */
    std::optional<std::reference_wrapper<ConnInfo>> get_conn_info_ref(const kernel::Host& host,
                                                                   bool include_port = true) {
        auto iter = m_conn_info.find(HostKey::from_host(host, include_port));
        if (iter == m_conn_info.end()) {
            return std::nullopt;
        }
        touch_entry(iter->second);
        return std::ref(iter->second.info);
    }

    /**
     * @brief 查询连接信息引用；不存在时创建一条默认记录。
     * @param host 连接对端地址。
     * @param include_port true 时地址 key 包含端口；false 时只按 IP/协议族聚合。
     * @return 该 host 对应的连接信息引用。
     * @note 返回的引用在对应元素删除或 clear 后失效。
     */
    ConnInfo& get_or_create_conn_info(const kernel::Host& host, bool include_port = true) {
        return get_or_create_conn_info(HostKey::from_host(host, include_port));
    }

    ConnInfo& get_or_create_conn_info(const HostKey& key) {
        auto iter = m_conn_info.find(key);
        if (iter != m_conn_info.end()) {
            touch_entry(iter->second);
            return iter->second.info;
        }
        ensure_capacity_for_insert();
        m_lru.push_front(key);
        try {
            auto [inserted_it, inserted] = m_conn_info.emplace(key, Entry{ConnInfo{}, m_lru.begin()});
            if (!inserted) {
                m_lru.pop_front();
                touch_entry(inserted_it->second);
            }
            return inserted_it->second.info;
        } catch (...) {
            m_lru.pop_front();
            throw;
        }
    }

    /**
     * @brief 查询连接信息。
     * @param host 连接对端地址。
     * @param include_port true 时地址 key 包含端口；false 时只按 IP/协议族聚合。
     * @return 找到时返回连接信息副本；不存在时返回 std::nullopt。
     */
    std::optional<ConnInfo> get_conn_info(const kernel::Host& host,
                                        bool include_port = true) const {
        auto iter = m_conn_info.find(HostKey::from_host(host, include_port));
        if (iter == m_conn_info.end()) {
            return std::nullopt;
        }
        return iter->second.info;
    }

    /**
     * @brief 新增连接信息。
     * @param host 连接对端地址。
     * @param conn_info 要保存的连接信息。
     * @param include_port true 时地址 key 包含端口；false 时只按 IP/协议族聚合。
     * @return 新增成功返回 true；host 已存在时不覆盖并返回 false。
     */
    bool add_conn_info(const kernel::Host& host,
                     ConnInfo conn_info = ConnInfo{},
                     bool include_port = true) {
        const HostKey key = HostKey::from_host(host, include_port);
        if (m_conn_info.contains(key)) {
            return false;
        }
        ensure_capacity_for_insert();
        m_lru.push_front(key);
        try {
            auto [iter, inserted] = m_conn_info.emplace(
                key, Entry{std::move(conn_info), m_lru.begin()});
            (void)iter;
            if (!inserted) {
                m_lru.pop_front();
            }
            return inserted;
        } catch (...) {
            m_lru.pop_front();
            throw;
        }
    }

    /**
     * @brief 修改已有连接信息。
     * @param host 连接对端地址。
     * @param conn_info 新的连接信息。
     * @param include_port true 时地址 key 包含端口；false 时只按 IP/协议族聚合。
     * @return 修改成功返回 true；host 不存在时不创建记录并返回 false。
     */
    bool update_conn_info(const kernel::Host& host,
                        ConnInfo conn_info,
                        bool include_port = true) {
        auto iter = m_conn_info.find(HostKey::from_host(host, include_port));
        if (iter == m_conn_info.end()) {
            return false;
        }

        iter->second.info = std::move(conn_info);
        touch_entry(iter->second);
        return true;
    }

    /**
     * @brief 删除连接信息。
     * @param host 连接对端地址。
     * @param include_port true 时地址 key 包含端口；false 时只按 IP/协议族聚合。
     * @return 删除成功返回 true；host 不存在时返回 false。
     */
    bool delete_conn_info(const kernel::Host& host, bool include_port = true) {
        auto iter = m_conn_info.find(HostKey::from_host(host, include_port));
        if (iter == m_conn_info.end()) {
            return false;
        }
        m_lru.erase(iter->second.lru_it);
        m_conn_info.erase(iter);
        return true;
    }

    /**
     * @brief delete_conn_info 的同义接口，便于按 remove 语义调用。
     * @param host 连接对端地址。
     * @param include_port true 时地址 key 包含端口；false 时只按 IP/协议族聚合。
     * @return 删除成功返回 true；host 不存在时返回 false。
     */
    bool remove_conn_info(const kernel::Host& host, bool include_port = true) {
        return delete_conn_info(host, include_port);
    }

    /**
     * @brief 判断 host 是否已有连接信息。
     * @param host 连接对端地址。
     * @param include_port true 时地址 key 包含端口；false 时只按 IP/协议族聚合。
     * @return 已存在返回 true；否则返回 false。
     */
    bool contains_conn_info(const kernel::Host& host, bool include_port = true) const {
        return m_conn_info.contains(HostKey::from_host(host, include_port));
    }

    /**
     * @brief 清空全部连接信息；此前返回的 ConnInfo 引用或指针全部失效。
     * @return 无返回值
     */
    void clear_conn_info() {
        m_conn_info.clear();
        m_lru.clear();
    }

    /**
     * @brief 返回当前保存的连接信息数量。
     * @return 对应的大小或数量
     */
    std::size_t size() const noexcept {
        return m_conn_info.size();
    }

    /**
     * @brief 判断当前是否没有任何连接信息。
     * @return 为空时返回 true，否则返回 false
     */
    bool empty() const noexcept {
        return m_conn_info.empty();
    }

private:
    struct Entry {
        ConnInfo info;
        std::list<HostKey>::iterator lru_it;
    };

    void touch_entry(Entry& entry) noexcept {
        m_lru.splice(m_lru.begin(), m_lru, entry.lru_it);
    }

    void ensure_capacity_for_insert() {
        if (m_max_entries == 0) {
            return;
        }
        while (m_conn_info.size() >= m_max_entries && !m_lru.empty()) {
            evict_one();
        }
    }

    void evict_one() {
        if (m_lru.empty()) {
            return;
        }
        static constexpr std::size_t kMaxBlockedProbeSteps = 16;
        const auto now = std::chrono::steady_clock::now();
        auto candidate_rit = m_lru.rbegin();
        std::size_t steps = 0;
        while (candidate_rit != m_lru.rend() && steps < kMaxBlockedProbeSteps) {
            auto map_it = m_conn_info.find(*candidate_rit);
            if (map_it != m_conn_info.end() &&
                (map_it->second.info.blocked_until == std::chrono::steady_clock::time_point{} ||
                 map_it->second.info.blocked_until <= now)) {
                auto erase_list_it = std::next(candidate_rit).base();
                m_conn_info.erase(map_it);
                m_lru.erase(erase_list_it);
                return;
            }
            ++candidate_rit;
            ++steps;
        }
        const HostKey oldest_key = m_lru.back();
        m_lru.pop_back();
        m_conn_info.erase(oldest_key);
    }

    std::size_t m_max_entries = kDefaultMaxEntries;
    std::list<HostKey> m_lru;
    std::unordered_map<HostKey, Entry, HostKeyHash> m_conn_info;
};


} // namespace galay::http::plugin

#endif // GALAY_HTTP_PLUGIN_CONN_INFO_STORAGE_HPP
