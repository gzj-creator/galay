/**
 * @file lru_cache.hpp
 * @brief 通用 LRU 缓存
 * @author galay-utils
 * @version 1.0.0
 *
 * @details 提供非线程安全的泛型 LRU 缓存，支持容量惰性淘汰、TTL 惰性淘汰、
 *          自定义哈希/比较器、测试时钟和淘汰回调。
 */

#ifndef GALAY_UTILS_CACHE_LRU_CACHE_HPP
#define GALAY_UTILS_CACHE_LRU_CACHE_HPP

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <queue>
#include <type_traits>
#include <utility>
#include <vector>

namespace galay::utils {

/**
 * @brief 非线程安全的泛型 LRU 缓存
 * @details
 * - 使用最近访问顺序淘汰数据，最新访问的元素位于缓存头部。
 * - 容量淘汰和时间淘汰都是惰性的，只在调用缓存 API 时执行。
 * - 不创建后台线程，不使用定时器，不在内部使用 mutex。
 *
 * @warning 本类不提供线程安全保证。多线程或跨协程并发访问同一个实例时，
 *          调用方必须在外部同步；本类不会隐藏任何可能阻塞协程的锁。
 *
 * @tparam Key 键类型
 * @tparam Value 值类型
 * @tparam Hash 键哈希函数
 * @tparam KeyEqual 键相等比较函数
 * @tparam Clock TTL 使用的时钟类型，默认使用 std::chrono::steady_clock
 * @tparam EnableStats 是否启用运行统计；默认关闭以避免热路径计数开销
 */
template<typename Key,
         typename Value,
         typename Hash = std::hash<Key>,
         typename KeyEqual = std::equal_to<Key>,
         typename Clock = std::chrono::steady_clock,
         bool EnableStats = false>
class LruCache {
public:
    using key_type = Key; ///< 键类型
    using mapped_type = Value; ///< 值类型
    using size_type = std::size_t; ///< 容量和数量类型
    using clock_type = Clock; ///< 时钟类型
    using duration = typename Clock::duration; ///< TTL 时长类型
    using time_point = typename Clock::time_point; ///< 过期时间点类型

    /**
     * @brief 淘汰原因
     */
    enum class EvictReason {
        Capacity, ///< 因容量限制被淘汰
        Expired, ///< 因 TTL 到期被淘汰
        Removed, ///< 因 remove() 被移除
        Cleared ///< 因 clear() 被清空
    };

    /**
     * @brief TTL 过期刷新策略
     */
    enum class ExpirationPolicy {
        ExpireAfterWrite, ///< 写入后按固定过期时间淘汰
        ExpireAfterAccess ///< 每次 get() 命中后刷新过期时间
    };

    /**
     * @brief 缓存运行统计
     * @details 统计项按条目事件计数；clear() 会按被清除条目数累计 clears。
     *          只有 EnableStats=true 时才会收集；默认关闭时 stats() 始终返回零值快照。
     */
    struct Stats {
        std::uint64_t hits = 0; ///< 成功命中的读取次数
        std::uint64_t misses = 0; ///< 未命中的读取次数
        std::uint64_t inserts = 0; ///< 新插入条目次数
        std::uint64_t updates = 0; ///< 更新已有条目次数
        std::uint64_t capacityEvictions = 0; ///< 容量淘汰条目数
        std::uint64_t expiredEvictions = 0; ///< TTL 过期淘汰条目数
        std::uint64_t removes = 0; ///< remove() 移除条目数
        std::uint64_t clears = 0; ///< clear() 清除条目数
    };

    /**
     * @brief 淘汰回调类型
     * @details 参数依次为被淘汰的 key、value 和淘汰原因。回调中不要重入操作同一个缓存实例。
     */
    using EvictCallback = std::function<void(const Key&, const Value&, EvictReason)>;

    /**
     * @brief 判断当前缓存类型是否启用统计收集
     * @return EnableStats 模板参数值
     */
    static constexpr bool stats_enabled() noexcept {
        return EnableStats;
    }

    /**
     * @brief 构造 LRU 缓存
     * @param capacity 最大容量，0 表示不保存任何元素
     * @param defaultTtl 默认 TTL；为 std::nullopt 时元素默认不过期
     * @param on_evict 可选淘汰回调
     * @param expirationPolicy 过期策略
     */
    explicit LruCache(size_type capacity = 0,
                      std::optional<duration> defaultTtl = std::nullopt,
                      EvictCallback on_evict = nullptr,
                      ExpirationPolicy expirationPolicy = ExpirationPolicy::ExpireAfterWrite)
        : m_capacity(capacity)
        , m_defaultTtl(defaultTtl)
        , m_on_evict(std::move(on_evict))
        , m_expirationPolicy(expirationPolicy) {}

    /**
     * @brief 构造带默认 TTL 的 LRU 缓存
     * @param capacity 最大容量，0 表示不保存任何元素
     * @param defaultTtl 默认 TTL，支持任意可转换到 Clock::duration 的 chrono duration
     * @param on_evict 可选淘汰回调
     * @param expirationPolicy 过期策略
     */
    template<typename Rep, typename Period>
    LruCache(size_type capacity,
             std::chrono::duration<Rep, Period> defaultTtl,
             EvictCallback on_evict = nullptr,
             ExpirationPolicy expirationPolicy = ExpirationPolicy::ExpireAfterWrite)
        : LruCache(capacity,
                   std::optional<duration>(std::chrono::duration_cast<duration>(defaultTtl)),
                   std::move(on_evict),
                   expirationPolicy) {}

    LruCache(const LruCache&) = delete;
    LruCache& operator=(const LruCache&) = delete;
    LruCache(LruCache&&) = delete;
    LruCache& operator=(LruCache&&) = delete;

    /**
     * @brief 写入或更新缓存值，使用默认 TTL
     * @param key 缓存键
     * @param value 缓存值
     * @return 写入后元素仍保存在缓存中返回 true，否则返回 false
     */
    template<typename K, typename V>
    bool put(K&& key, V&& value) {
        return put_with_expiration(std::forward<K>(key), std::forward<V>(value), expiration_from_ttl(m_defaultTtl));
    }

    /**
     * @brief 写入或更新缓存值，并指定本次写入的 TTL
     * @param key 缓存键
     * @param value 缓存值
     * @param ttl 本条记录的 TTL
     * @return 写入后元素仍保存在缓存中返回 true，否则返回 false
     */
    template<typename K, typename V>
    bool put_for(K&& key, V&& value, duration ttl) {
        return put_with_expiration(std::forward<K>(key), std::forward<V>(value), expiration_from_ttl(ttl));
    }

    /**
     * @brief 写入或更新缓存值，并指定绝对过期时间
     * @param key 缓存键
     * @param value 缓存值
     * @param expiresAt 过期时间点
     * @return 写入后元素仍保存在缓存中返回 true，否则返回 false
     */
    template<typename K, typename V>
    bool put_until(K&& key, V&& value, time_point expiresAt) {
        return put_with_expiration(std::forward<K>(key), std::forward<V>(value), Expiration{expiresAt, std::nullopt});
    }

    /**
     * @brief 原地构造或替换缓存值，使用默认 TTL
     * @param key 缓存键
     * @param args 构造 Value 的参数
     * @return 写入后元素仍保存在缓存中返回 true，否则返回 false
     */
    template<typename K, typename... Args>
    bool emplace(K&& key, Args&&... args) {
        return emplace_with_expiration(std::forward<K>(key), expiration_from_ttl(m_defaultTtl),
                                     std::forward<Args>(args)...);
    }

    /**
     * @brief 原地构造或替换缓存值，并指定本次写入的 TTL
     * @param key 缓存键
     * @param ttl 本条记录的 TTL
     * @param args 构造 Value 的参数
     * @return 写入后元素仍保存在缓存中返回 true，否则返回 false
     */
    template<typename K, typename... Args>
    bool emplace_for(K&& key, duration ttl, Args&&... args) {
        return emplace_with_expiration(std::forward<K>(key), expiration_from_ttl(ttl),
                                     std::forward<Args>(args)...);
    }

    /**
     * @brief 预留内部哈希表容量
     * @param count 预期条目数量
     * @return 无返回值
     * @note 只影响哈希表分配策略，不改变缓存容量上限。
     */
    void reserve(size_type count) {
        ensure_bucket_capacity_for(count);
    }

    /**
     * @brief 设置内部哈希表最大负载因子
     * @param factor 最大负载因子
     * @return 无返回值
     */
    void max_load_factor(float factor) {
        if (factor > 0.1f && factor <= 0.95f) {
            m_max_load_factor = factor;
        }
    }

    /**
     * @brief 获取内部哈希表最大负载因子
     * @return 最大负载因子
     */
    float max_load_factor() const {
        return m_max_load_factor;
    }

    /**
     * @brief 获取缓存统计快照
     * @return 当前统计值副本；未启用统计时返回零值快照
     */
    Stats stats() const {
        if constexpr (EnableStats) {
            return m_stats;
        } else {
            return Stats{};
        }
    }

    /**
     * @brief 重置缓存统计；未启用统计时为空操作
     * @return 无返回值
     */
    void reset_stats() {
        if constexpr (EnableStats) {
            m_stats = Stats{};
        }
    }

    /**
     * @brief 惰性清理已过期条目
     * @return 本次实际清理的条目数
     */
    size_type purge_expired() const {
        return purge_expired_impl();
    }

    /**
     * @brief 获取缓存值并刷新其 LRU 顺序
     * @param key 缓存键
     * @return 命中返回值指针，未命中或已过期返回 nullptr
     * @note 返回指针在该元素被移除、被替换或缓存被清空前有效。
     */
    Value* get(const Key& key) {
        purge_expired();

        const size_type bucket = find_bucket(key);
        if (bucket == kNil) {
            record_miss();
            return nullptr;
        }

        const size_type slot_idx = m_buckets[bucket].slot_idx;
        record_hit();
        touch_slot(slot_idx);
        refresh_expiration_after_access(slot_idx);
        return std::addressof(slot_at(slot_idx).payload->value);
    }

    /**
     * @brief 获取缓存值并刷新其 LRU 顺序
     * @param key 缓存键
     * @return 命中返回只读值指针，未命中或已过期返回 nullptr
     * @note const 版本仍会更新缓存的内部访问顺序，这是缓存的逻辑 const 行为。
     */
    const Value* get(const Key& key) const {
        purge_expired();

        const size_type bucket = find_bucket(key);
        if (bucket == kNil) {
            record_miss();
            return nullptr;
        }

        const size_type slot_idx = m_buckets[bucket].slot_idx;
        record_hit();
        touch_slot(slot_idx);
        refresh_expiration_after_access(slot_idx);
        return std::addressof(slot_at(slot_idx).payload->value);
    }

    /**
     * @brief 查看缓存值但不刷新 LRU 顺序
     * @param key 缓存键
     * @return 命中返回值指针，未命中或已过期返回 nullptr
     */
    Value* peek(const Key& key) {
        purge_expired();

        const size_type bucket = find_bucket(key);
        if (bucket == kNil) {
            record_miss();
            return nullptr;
        }
        record_hit();
        return std::addressof(slot_at(m_buckets[bucket].slot_idx).payload->value);
    }

    /**
     * @brief 查看缓存值但不刷新 LRU 顺序
     * @param key 缓存键
     * @return 命中返回只读值指针，未命中或已过期返回 nullptr
     */
    const Value* peek(const Key& key) const {
        purge_expired();

        const size_type bucket = find_bucket(key);
        if (bucket == kNil) {
            record_miss();
            return nullptr;
        }
        record_hit();
        return std::addressof(slot_at(m_buckets[bucket].slot_idx).payload->value);
    }

    /**
     * @brief 判断键是否存在
     * @param key 缓存键
     * @return 存在且未过期返回 true，否则返回 false
     * @note 该操作会惰性清理过期元素，但不会刷新 LRU 顺序。
     */
    bool contains(const Key& key) const {
        purge_expired();
        const bool found = find_bucket(key) != kNil;
        if (found) {
            record_hit();
        } else {
            record_miss();
        }
        return found;
    }

    /**
     * @brief 移除指定键
     * @param key 缓存键
     * @return 成功移除返回 true，键不存在或已过期返回 false
     */
    bool remove(const Key& key) {
        purge_expired();

        const size_type bucket = find_bucket(key);
        if (bucket == kNil) {
            return false;
        }

        erase_at_bucket(bucket, EvictReason::Removed);
        return true;
    }

    /**
     * @brief 清空缓存
     * @return 无返回值
     * @details 会对当前仍存在的元素触发 Cleared 淘汰回调。
     */
    void clear() {
        if (!m_on_evict) {
            if constexpr (EnableStats) {
                m_stats.clears += m_size;
            }
            size_type cur = m_head;
            while (cur != kNil) {
                Slot& slot = slot_at(cur);
                const size_type next = slot.next;
                slot.payload.reset();
                slot.prev = kNil;
                slot.next = m_free_head;
                m_free_head = cur;
                cur = next;
            }
            m_head = kNil;
            m_tail = kNil;
            m_size = 0;
            std::fill(m_buckets.begin(), m_buckets.end(), IndexBucket{});
            m_expirations = {};
            return;
        }

        while (m_tail != kNil) {
            erase_slot(m_tail, EvictReason::Cleared);
        }

        m_expirations = {};
    }

    /**
     * @brief 获取当前缓存元素数量
     * @return 当前未过期元素数量
     * @note 该操作会惰性清理过期元素。
     */
    size_type size() const {
        purge_expired();
        return m_size;
    }

    /**
     * @brief 判断缓存是否为空
     * @return 为空返回 true
     * @note 该操作会惰性清理过期元素。
     */
    bool empty() const {
        return size() == 0;
    }

    /**
     * @brief 获取最大容量
     * @return 最大容量
     */
    size_type capacity() const {
        return m_capacity;
    }

    /**
     * @brief 设置最大容量
     * @param capacity 新容量，0 表示不保存任何元素
     * @return 无返回值
     * @details 设置后会在本次 API 调用中惰性清理过期元素并执行容量淘汰。
     */
    void set_capacity(size_type capacity) {
        m_capacity = capacity;
        purge_expired();
        enforce_capacity();
    }

    /**
     * @brief 获取默认 TTL
     * @return 默认 TTL；std::nullopt 表示默认不过期
     */
    std::optional<duration> default_ttl() const {
        return m_defaultTtl;
    }

    /**
     * @brief 设置默认 TTL
     * @param ttl 默认 TTL；std::nullopt 表示默认不过期
     * @return 无返回值
     * @note 只影响后续写入，不改变已有元素的过期时间。
     */
    void set_default_ttl(std::optional<duration> ttl) {
        m_defaultTtl = ttl;
    }

private:
    static constexpr size_type kNil = static_cast<size_type>(-1);
    static constexpr size_type kChunkShift = 6;
    static constexpr size_type kChunkSize = size_type{1} << kChunkShift;
    static constexpr size_type kChunkMask = kChunkSize - 1;

    struct Payload {
        Key key;
        Value value;
        std::optional<time_point> expiresAt;
        std::optional<duration> ttl;
    };

    struct Slot {
        std::optional<Payload> payload;
        size_type prev = kNil;
        size_type next = kNil;
        std::uint64_t version = 0;
    };

    struct IndexBucket {
        size_type slot_idx = kNil;
        size_type hash = 0;
    };

    struct Expiration {
        std::optional<time_point> expiresAt;
        std::optional<duration> ttl;
    };

    struct ExpireNode {
        time_point expiresAt;
        size_type slot_idx;
        std::uint64_t version;
    };

    struct ExpireCompare {
        bool operator()(const ExpireNode& lhs, const ExpireNode& rhs) const {
            return lhs.expiresAt > rhs.expiresAt;
        }
    };

    Slot& slot_at(size_type idx) const noexcept {
        return m_chunks[idx >> kChunkShift][idx & kChunkMask];
    }

    size_type hash_key(const Key& key) const {
        size_type h = m_hasher(key);
        if constexpr (sizeof(size_type) >= 8) {
            std::uint64_t z = static_cast<std::uint64_t>(h);
            z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
            z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
            z ^= (z >> 31);
            return static_cast<size_type>(z);
        } else {
            std::uint32_t z = static_cast<std::uint32_t>(h);
            z ^= z >> 16;
            z *= 0x85ebca6bU;
            z ^= z >> 13;
            z *= 0xc2b2ae35U;
            z ^= z >> 16;
            return static_cast<size_type>(z);
        }
    }

    static time_point add_ttl_saturating(time_point now, duration ttl) noexcept {
        const duration now_rep = now.time_since_epoch();
        const duration max_rep = time_point::max().time_since_epoch();
        const duration min_rep = time_point::min().time_since_epoch();
        if (ttl >= duration::zero()) {
            if (now_rep >= duration::zero() && ttl > max_rep - now_rep) {
                return time_point::max();
            }
            return now + ttl;
        }
        if (now_rep < duration::zero() && ttl < min_rep - now_rep) {
            return time_point::min();
        }
        return now + ttl;
    }

    Expiration expiration_from_ttl(std::optional<duration> ttl) const {
        if (!ttl.has_value()) {
            return Expiration{std::nullopt, std::nullopt};
        }
        return Expiration{add_ttl_saturating(Clock::now(), *ttl), ttl};
    }

    Expiration expiration_from_ttl(duration ttl) const {
        return Expiration{add_ttl_saturating(Clock::now(), ttl), ttl};
    }

    bool is_expired(const std::optional<time_point>& expiresAt) const {
        return expiresAt.has_value() && *expiresAt <= Clock::now();
    }

    size_type allocate_slot() const {
        if (m_free_head != kNil) {
            const size_type idx = m_free_head;
            Slot& slot = slot_at(idx);
            m_free_head = slot.next;
            slot.prev = kNil;
            slot.next = kNil;
            return idx;
        }
        if ((m_allocated_slots & kChunkMask) == 0) {
            m_chunks.push_back(std::make_unique<Slot[]>(kChunkSize));
        }
        return m_allocated_slots++;
    }

    void release_slot(size_type idx) const noexcept {
        Slot& slot = slot_at(idx);
        slot.payload.reset();
        slot.prev = kNil;
        slot.next = m_free_head;
        m_free_head = idx;
    }

    void link_front(size_type idx) const noexcept {
        Slot& slot = slot_at(idx);
        slot.prev = kNil;
        slot.next = m_head;
        if (m_head != kNil) {
            slot_at(m_head).prev = idx;
        } else {
            m_tail = idx;
        }
        m_head = idx;
    }

    void unlink_slot(size_type idx) const noexcept {
        Slot& slot = slot_at(idx);
        if (slot.prev != kNil) {
            slot_at(slot.prev).next = slot.next;
        } else {
            m_head = slot.next;
        }
        if (slot.next != kNil) {
            slot_at(slot.next).prev = slot.prev;
        } else {
            m_tail = slot.prev;
        }
        slot.prev = kNil;
        slot.next = kNil;
    }

    void touch_slot(size_type idx) const noexcept {
        if (idx == m_head) {
            return;
        }
        unlink_slot(idx);
        link_front(idx);
    }

    void ensure_bucket_capacity_for(size_type desired_entries) const {
        if (desired_entries == 0) {
            return;
        }
        const auto min_buckets = static_cast<size_type>(
            std::ceil(static_cast<double>(desired_entries + 1) / static_cast<double>(m_max_load_factor)));
        const size_type target_cap = std::bit_ceil(std::max<size_type>(16, min_buckets));
        if (target_cap > m_buckets.size()) {
            rehash_buckets(target_cap);
        }
    }

    void maybe_rehash_before_insert() const {
        if (m_buckets.empty()) {
            rehash_buckets(std::bit_ceil(std::max<size_type>(16, std::min<size_type>(m_capacity, 64) * 2)));
            return;
        }
        const auto limit = static_cast<size_type>(
            static_cast<double>(m_buckets.size()) * static_cast<double>(m_max_load_factor));
        if (m_size + 1 > std::max<size_type>(1, limit)) {
            const auto needed = static_cast<size_type>(
                std::ceil(static_cast<double>(m_size + 1) / static_cast<double>(m_max_load_factor)));
            const size_type target_cap = std::bit_ceil(std::max<size_type>(16, needed * 2));
            rehash_buckets(std::max(m_buckets.size() * 2, target_cap));
        }
    }

    void rehash_buckets(size_type new_cap) const {
        if (m_buckets.size() == new_cap) {
            std::fill(m_buckets.begin(), m_buckets.end(), IndexBucket{});
        } else {
            m_buckets.assign(new_cap, IndexBucket{});
        }
        const size_type mask = new_cap - 1;
        for (size_type cur = m_head; cur != kNil; cur = slot_at(cur).next) {
            const Slot& slot = slot_at(cur);
            const size_type h = hash_key(slot.payload->key);
            size_type b = h & mask;
            while (m_buckets[b].slot_idx != kNil) {
                b = (b + 1) & mask;
            }
            m_buckets[b] = IndexBucket{cur, h};
        }
    }

    size_type find_bucket_with_hash(const Key& key, size_type h) const {
        if (m_buckets.empty() || m_size == 0) {
            return kNil;
        }
        const size_type mask = m_buckets.size() - 1;
        for (size_type b = h & mask; ; b = (b + 1) & mask) {
            const auto& entry = m_buckets[b];
            if (entry.slot_idx == kNil) {
                return kNil;
            }
            if (entry.hash == h &&
                m_equal(slot_at(entry.slot_idx).payload->key, key)) {
                return b;
            }
        }
    }

    size_type find_bucket(const Key& key) const {
        return find_bucket_with_hash(key, hash_key(key));
    }

    void insert_bucket_for_slot(size_type slot_idx, size_type h) const {
        const size_type mask = m_buckets.size() - 1;
        for (size_type b = h & mask; ; b = (b + 1) & mask) {
            auto& entry = m_buckets[b];
            if (entry.slot_idx == kNil) {
                entry = IndexBucket{slot_idx, h};
                return;
            }
        }
    }

    template<typename K, typename V>
    bool put_with_expiration(K&& key, V&& value, Expiration expiration) {
        purge_expired();

        if constexpr (std::same_as<std::remove_cvref_t<K>, Key>) {
            if (is_expired(expiration.expiresAt)) {
                remove_expired_key(key);
                return false;
            }
            if (m_capacity == 0) {
                remove_capacity_key(key);
                return false;
            }
            const size_type h = hash_key(key);
            const size_type bucket = find_bucket_with_hash(key, h);
            if (bucket != kNil) {
                const size_type slot_idx = m_buckets[bucket].slot_idx;
                slot_at(slot_idx).payload->value = std::forward<V>(value);
                update_expiration(slot_idx, expiration);
                touch_slot(slot_idx);
                record_update();
                return true;
            }
            maybe_rehash_before_insert();
            const size_type slot_idx = allocate_slot();
            Slot& slot = slot_at(slot_idx);
            slot.payload.emplace(Payload{
                Key(std::forward<K>(key)),
                Value(std::forward<V>(value)),
                std::nullopt,
                std::nullopt
            });
            link_front(slot_idx);
            ++m_size;
            insert_bucket_for_slot(slot_idx, h);
            update_expiration(slot_idx, expiration);
            record_insert();
            enforce_capacity();
            return true;
        } else {
            Key normalized_key(std::forward<K>(key));
            return put_with_expiration(std::move(normalized_key), std::forward<V>(value), expiration);
        }
    }

    template<typename K, typename... Args>
    bool emplace_with_expiration(K&& key, Expiration expiration, Args&&... args) {
        purge_expired();

        if constexpr (std::same_as<std::remove_cvref_t<K>, Key>) {
            if (is_expired(expiration.expiresAt)) {
                remove_expired_key(key);
                return false;
            }
            if (m_capacity == 0) {
                remove_capacity_key(key);
                return false;
            }
            const size_type h = hash_key(key);
            const size_type bucket = find_bucket_with_hash(key, h);
            if (bucket != kNil) {
                const size_type slot_idx = m_buckets[bucket].slot_idx;
                slot_at(slot_idx).payload->value = Value(std::forward<Args>(args)...);
                update_expiration(slot_idx, expiration);
                touch_slot(slot_idx);
                record_update();
                return true;
            }
            maybe_rehash_before_insert();
            const size_type slot_idx = allocate_slot();
            Slot& slot = slot_at(slot_idx);
            slot.payload.emplace(Payload{
                Key(std::forward<K>(key)),
                Value(std::forward<Args>(args)...),
                std::nullopt,
                std::nullopt
            });
            link_front(slot_idx);
            ++m_size;
            insert_bucket_for_slot(slot_idx, h);
            update_expiration(slot_idx, expiration);
            record_insert();
            enforce_capacity();
            return true;
        } else {
            Key normalized_key(std::forward<K>(key));
            return emplace_with_expiration(std::move(normalized_key), expiration, std::forward<Args>(args)...);
        }
    }

    std::uint64_t next_version() const {
        return ++m_nextVersion;
    }

    void compact_expirations_if_needed() const {
        const size_type threshold = std::max<size_type>(64, m_size * 4);
        if (m_expirations.size() <= threshold) {
            return;
        }
        std::vector<ExpireNode> active_nodes;
        active_nodes.reserve(m_size);
        for (size_type cur = m_head; cur != kNil; cur = slot_at(cur).next) {
            const Slot& slot = slot_at(cur);
            if (slot.payload.has_value() && slot.payload->expiresAt.has_value()) {
                active_nodes.push_back(ExpireNode{*slot.payload->expiresAt, cur, slot.version});
            }
        }
        m_expirations = std::priority_queue<ExpireNode, std::vector<ExpireNode>, ExpireCompare>(
            ExpireCompare{}, std::move(active_nodes));
    }

    void update_expiration(size_type slot_idx, const Expiration& expiration) const {
        Slot& slot = slot_at(slot_idx);
        slot.payload->expiresAt = expiration.expiresAt;
        slot.payload->ttl = expiration.ttl;
        slot.version = next_version();

        if (expiration.expiresAt.has_value()) {
            m_expirations.push(ExpireNode{*expiration.expiresAt, slot_idx, slot.version});
            compact_expirations_if_needed();
        }
    }

    void refresh_expiration_after_access(size_type slot_idx) const {
        Slot& slot = slot_at(slot_idx);
        if (m_expirationPolicy != ExpirationPolicy::ExpireAfterAccess || !slot.payload->ttl.has_value()) {
            return;
        }

        const auto now = Clock::now();
        if (slot.payload->expiresAt.has_value()) {
            if (*slot.payload->expiresAt == time_point::max()) {
                return;
            }
            const duration refreshInterval = *slot.payload->ttl / 4;
            if (*slot.payload->ttl > duration::zero() &&
                *slot.payload->expiresAt >= add_ttl_saturating(time_point::min(), *slot.payload->ttl)) {
                const time_point lastRefresh = *slot.payload->expiresAt - *slot.payload->ttl;
                if (refreshInterval > duration::zero() && now >= lastRefresh &&
                    now - lastRefresh < refreshInterval) {
                    return;
                }
            }
        }

        update_expiration(slot_idx, Expiration{add_ttl_saturating(now, *slot.payload->ttl), slot.payload->ttl});
    }

    size_type purge_expired_impl() const {
        if (m_expirations.empty()) {
            return 0;
        }

        size_type removed = 0;
        const auto now = Clock::now();

        while (!m_expirations.empty()) {
            const ExpireNode top = m_expirations.top();
            if (top.expiresAt > now) {
                break;
            }
            m_expirations.pop();

            if (top.slot_idx >= m_allocated_slots) {
                continue;
            }
            const Slot& slot = slot_at(top.slot_idx);
            if (!slot.payload.has_value() ||
                !slot.payload->expiresAt.has_value() ||
                slot.version != top.version ||
                *slot.payload->expiresAt != top.expiresAt) {
                continue;
            }

            erase_slot(top.slot_idx, EvictReason::Expired);
            ++removed;
        }

        return removed;
    }

    void enforce_capacity() const {
        while (m_size > m_capacity && m_tail != kNil) {
            erase_slot(m_tail, EvictReason::Capacity);
        }
    }

    void remove_expired_key(const Key& key) {
        const size_type bucket = find_bucket(key);
        if (bucket != kNil) {
            erase_at_bucket(bucket, EvictReason::Expired);
        }
    }

    void remove_capacity_key(const Key& key) {
        const size_type bucket = find_bucket(key);
        if (bucket != kNil) {
            erase_at_bucket(bucket, EvictReason::Capacity);
        }
    }

    void erase_slot(size_type slot_idx, EvictReason reason) const {
        const Slot& slot = slot_at(slot_idx);
        const size_type h = hash_key(slot.payload->key);
        const size_type mask = m_buckets.size() - 1;
        for (size_type b = h & mask; ; b = (b + 1) & mask) {
            if (m_buckets[b].slot_idx == slot_idx) {
                erase_at_bucket(b, reason);
                return;
            }
            if (m_buckets[b].slot_idx == kNil) {
                break;
            }
        }
        // Fallback safety if bucket was not present
        notify_evict(slot_idx, reason);
        record_eviction(reason);
        unlink_slot(slot_idx);
        release_slot(slot_idx);
        --m_size;
        compact_expirations_if_needed();
    }

    void erase_at_bucket(size_type bucket, EvictReason reason) const {
        const size_type slot_idx = m_buckets[bucket].slot_idx;
        const size_type mask = m_buckets.size() - 1;
        size_type empty = bucket;
        for (size_type scan = (bucket + 1) & mask;
             m_buckets[scan].slot_idx != kNil;
             scan = (scan + 1) & mask) {
            const size_type natural = m_buckets[scan].hash & mask;
            if (((scan - natural) & mask) >= ((scan - empty) & mask)) {
                m_buckets[empty] = m_buckets[scan];
                empty = scan;
            }
        }
        m_buckets[empty] = IndexBucket{};

        notify_evict(slot_idx, reason);
        record_eviction(reason);
        unlink_slot(slot_idx);
        release_slot(slot_idx);
        --m_size;
        compact_expirations_if_needed();
    }

    void notify_evict(size_type slot_idx, EvictReason reason) const {
        if (m_on_evict) {
            const auto& payload = *slot_at(slot_idx).payload;
            m_on_evict(payload.key, payload.value, reason);
        }
    }

    void record_hit() const {
        if constexpr (EnableStats) {
            ++m_stats.hits;
        }
    }

    void record_miss() const {
        if constexpr (EnableStats) {
            ++m_stats.misses;
        }
    }

    void record_insert() const {
        if constexpr (EnableStats) {
            ++m_stats.inserts;
        }
    }

    void record_update() const {
        if constexpr (EnableStats) {
            ++m_stats.updates;
        }
    }

    void record_eviction([[maybe_unused]] EvictReason reason) const {
        if constexpr (EnableStats) {
            switch (reason) {
            case EvictReason::Capacity:
                ++m_stats.capacityEvictions;
                break;
            case EvictReason::Expired:
                ++m_stats.expiredEvictions;
                break;
            case EvictReason::Removed:
                ++m_stats.removes;
                break;
            case EvictReason::Cleared:
                ++m_stats.clears;
                break;
            }
        }
    }

    struct DisabledStats {};
    using StatsStorage = std::conditional_t<EnableStats, Stats, DisabledStats>;

    mutable std::vector<std::unique_ptr<Slot[]>> m_chunks;
    mutable std::vector<IndexBucket> m_buckets;
    mutable std::priority_queue<ExpireNode, std::vector<ExpireNode>, ExpireCompare> m_expirations;
    mutable size_type m_allocated_slots = 0;
    mutable size_type m_free_head = kNil;
    mutable size_type m_head = kNil;
    mutable size_type m_tail = kNil;
    mutable size_type m_size = 0;
    mutable std::uint64_t m_nextVersion = 0;
    [[no_unique_address]] Hash m_hasher{};
    [[no_unique_address]] KeyEqual m_equal{};
    [[no_unique_address]] mutable StatsStorage m_stats;
    float m_max_load_factor = 0.75f;
    size_type m_capacity;
    std::optional<duration> m_defaultTtl;
    EvictCallback m_on_evict;
    ExpirationPolicy m_expirationPolicy;
};

} // namespace galay::utils

#endif // GALAY_UTILS_CACHE_LRU_CACHE_HPP
