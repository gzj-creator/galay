/**
 * @file lru_cache.hpp
 * @brief 通用 LRU 缓存
 * @author galay-utils
 * @version 2.0.0
 *
 * @details 提供非线程安全的泛型 LRU 缓存，支持容量惰性淘汰、TTL 惰性淘汰、
 *          自定义哈希/比较器、测试时钟和淘汰回调。
 *          所有 const 方法均为纯只读操作（无 mutable 字段数据竞争），
 *          Slot 缓存哈希值消除重哈希开销，且在触发淘汰回调前先完成槽位摘除与释放。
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
    using key_type = Key;
    using mapped_type = Value;
    using size_type = std::size_t;
    using clock_type = Clock;
    using duration = typename Clock::duration;
    using time_point = typename Clock::time_point;

    enum class EvictReason {
        Capacity,
        Expired,
        Removed,
        Cleared
    };

    enum class ExpirationPolicy {
        ExpireAfterWrite,
        ExpireAfterAccess
    };

    struct Stats {
        std::uint64_t hits = 0;
        std::uint64_t misses = 0;
        std::uint64_t inserts = 0;
        std::uint64_t updates = 0;
        std::uint64_t capacityEvictions = 0;
        std::uint64_t expiredEvictions = 0;
        std::uint64_t removes = 0;
        std::uint64_t clears = 0;
    };

    using EvictCallback = std::function<void(const Key&, const Value&, EvictReason)>;

    static constexpr bool stats_enabled() noexcept {
        return EnableStats;
    }

    explicit LruCache(size_type capacity = 0,
                      std::optional<duration> defaultTtl = std::nullopt,
                      EvictCallback on_evict = nullptr,
                      ExpirationPolicy expirationPolicy = ExpirationPolicy::ExpireAfterWrite)
        : m_capacity(capacity)
        , m_defaultTtl(defaultTtl)
        , m_on_evict(std::move(on_evict))
        , m_expirationPolicy(expirationPolicy) {}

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

    template<typename K, typename V>
    bool put(K&& key, V&& value) {
        LazyNow now_ctx;
        const Expiration exp = expiration_from_ttl(m_defaultTtl, now_ctx);
        return put_with_expiration(std::forward<K>(key), std::forward<V>(value), exp, now_ctx);
    }

    template<typename K, typename V>
    bool put_for(K&& key, V&& value, duration ttl) {
        LazyNow now_ctx;
        const Expiration exp = expiration_from_ttl(ttl, now_ctx);
        return put_with_expiration(std::forward<K>(key), std::forward<V>(value), exp, now_ctx);
    }

    template<typename K, typename V>
    bool put_until(K&& key, V&& value, time_point expiresAt) {
        LazyNow now_ctx;
        return put_with_expiration(std::forward<K>(key), std::forward<V>(value),
                                   Expiration{expiresAt, std::nullopt}, now_ctx);
    }

    template<typename K, typename... Args>
    bool emplace(K&& key, Args&&... args) {
        LazyNow now_ctx;
        const Expiration exp = expiration_from_ttl(m_defaultTtl, now_ctx);
        return emplace_with_expiration(std::forward<K>(key), exp, now_ctx,
                                       std::forward<Args>(args)...);
    }

    template<typename K, typename... Args>
    bool emplace_for(K&& key, duration ttl, Args&&... args) {
        LazyNow now_ctx;
        const Expiration exp = expiration_from_ttl(ttl, now_ctx);
        return emplace_with_expiration(std::forward<K>(key), exp, now_ctx,
                                       std::forward<Args>(args)...);
    }

    void reserve(size_type count) {
        ensure_bucket_capacity_for(count);
    }

    void max_load_factor(float factor) {
        if (factor > 0.1f && factor <= 0.95f) {
            m_max_load_factor = factor;
        }
    }

    float max_load_factor() const noexcept {
        return m_max_load_factor;
    }

    Stats stats() const noexcept {
        if constexpr (EnableStats) {
            return m_stats;
        } else {
            return Stats{};
        }
    }

    void reset_stats() noexcept {
        if constexpr (EnableStats) {
            m_stats = Stats{};
        }
    }

    /**
     * @brief 惰性清理已过期条目（会修改内部状态并触发 Expired 回调）
     */
    size_type purge_expired() {
        LazyNow now_ctx;
        return purge_expired_impl(now_ctx);
    }

    /**
     * @brief 获取缓存值并刷新其 LRU 顺序
     */
    Value* get(const Key& key) {
        LazyNow now_ctx;
        purge_expired_impl(now_ctx);

        const size_type bucket = find_bucket(key);
        if (bucket == kNil) {
            record_miss();
            return nullptr;
        }

        const size_type slot_idx = m_buckets[bucket].slot_idx;
        Slot& slot = slot_at(slot_idx);
        if (slot.payload->expiresAt.has_value() && *slot.payload->expiresAt <= now_ctx.get()) {
            erase_at_bucket(bucket, EvictReason::Expired);
            record_miss();
            return nullptr;
        }

        record_hit();
        touch_slot(slot_idx);
        refresh_expiration_after_access(slot_idx, now_ctx);
        return std::addressof(slot_at(slot_idx).payload->value);
    }

    /**
     * @brief 查看缓存值但不刷新 LRU 顺序（可变重载：可执行惰性清理与统计）
     */
    Value* peek(const Key& key) {
        LazyNow now_ctx;
        purge_expired_impl(now_ctx);

        const size_type bucket = find_bucket(key);
        if (bucket == kNil) {
            record_miss();
            return nullptr;
        }
        const size_type slot_idx = m_buckets[bucket].slot_idx;
        Slot& slot = slot_at(slot_idx);
        if (slot.payload->expiresAt.has_value() && *slot.payload->expiresAt <= now_ctx.get()) {
            erase_at_bucket(bucket, EvictReason::Expired);
            record_miss();
            return nullptr;
        }
        record_hit();
        return std::addressof(slot.payload->value);
    }

    /**
     * @brief 查看缓存值但不刷新 LRU 顺序（纯只读 const 重载，不修改任何内部状态）
     */
    const Value* peek(const Key& key) const {
        const size_type bucket = find_bucket(key);
        if (bucket == kNil) {
            return nullptr;
        }
        const Slot& slot = slot_at(m_buckets[bucket].slot_idx);
        if (slot.payload->expiresAt.has_value() && *slot.payload->expiresAt <= Clock::now()) {
            return nullptr;
        }
        return std::addressof(slot.payload->value);
    }

    /**
     * @brief 判断键是否存在且未过期（纯只读 const 操作，不修改任何内部状态）
     */
    bool contains(const Key& key) const {
        const size_type bucket = find_bucket(key);
        if (bucket == kNil) {
            return false;
        }
        const Slot& slot = slot_at(m_buckets[bucket].slot_idx);
        if (slot.payload->expiresAt.has_value() && *slot.payload->expiresAt <= Clock::now()) {
            return false;
        }
        return true;
    }

    /**
     * @brief 移除指定键
     */
    bool remove(const Key& key) {
        LazyNow now_ctx;
        purge_expired_impl(now_ctx);

        const size_type bucket = find_bucket(key);
        if (bucket == kNil) {
            return false;
        }

        const Slot& slot = slot_at(m_buckets[bucket].slot_idx);
        if (slot.payload->expiresAt.has_value() && *slot.payload->expiresAt <= now_ctx.get()) {
            erase_at_bucket(bucket, EvictReason::Expired);
            return false;
        }

        erase_at_bucket(bucket, EvictReason::Removed);
        return true;
    }

    /**
     * @brief 清空缓存（先完整解除所有槽位与索引，再触发 Cleared 回调）
     */
    void clear() {
        std::vector<Payload> evicted;
        if (m_on_evict && m_size > 0) {
            evicted.reserve(m_size);
        }

        if constexpr (EnableStats) {
            m_stats.clears += m_size;
        }

        size_type cur = m_tail;
        while (cur != kNil) {
            Slot& slot = slot_at(cur);
            const size_type prev = slot.prev;
            if (m_on_evict && slot.payload.has_value()) {
                evicted.push_back(std::move(*slot.payload));
            }
            slot.payload.reset();
            slot.hash = 0;
            slot.prev = kNil;
            slot.next = m_free_head;
            m_free_head = cur;
            cur = prev;
        }

        m_head = kNil;
        m_tail = kNil;
        m_size = 0;
        std::fill(m_buckets.begin(), m_buckets.end(), IndexBucket{});
        m_expirations = {};

        if (m_on_evict) {
            for (const auto& item : evicted) {
                m_on_evict(item.key, item.value, EvictReason::Cleared);
            }
        }
    }

    /**
     * @brief 获取当前缓存元素数量（可变重载：会惰性清理过期元素）
     */
    size_type size() {
        purge_expired();
        return m_size;
    }

    /**
     * @brief 获取当前未过期元素数量（纯只读 const 重载）
     */
    size_type size() const {
        if (m_expirations.empty() || m_size == 0) {
            return m_size;
        }
        const time_point now = Clock::now();
        size_type alive = 0;
        for (size_type cur = m_head; cur != kNil; cur = slot_at(cur).next) {
            const Slot& slot = slot_at(cur);
            if (!slot.payload->expiresAt.has_value() || *slot.payload->expiresAt > now) {
                ++alive;
            }
        }
        return alive;
    }

    bool empty() {
        return size() == 0;
    }

    bool empty() const {
        return size() == 0;
    }

    size_type capacity() const noexcept {
        return m_capacity;
    }

    void set_capacity(size_type capacity) {
        m_capacity = capacity;
        LazyNow now_ctx;
        purge_expired_impl(now_ctx);
        enforce_capacity();
    }

    std::optional<duration> default_ttl() const noexcept {
        return m_defaultTtl;
    }

    void set_default_ttl(std::optional<duration> ttl) {
        m_defaultTtl = ttl;
    }

private:
    static constexpr size_type kNil = static_cast<size_type>(-1);
    static constexpr size_type kChunkShift = 6;
    static constexpr size_type kChunkSize = size_type{1} << kChunkShift;
    static constexpr size_type kChunkMask = kChunkSize - 1;

    struct LazyNow {
        std::optional<time_point> cached;

        time_point get() {
            if (!cached.has_value()) {
                cached = Clock::now();
            }
            return *cached;
        }
    };

    struct Payload {
        Key key;
        Value value;
        std::optional<time_point> expiresAt;
        std::optional<duration> ttl;
    };

    struct Slot {
        std::optional<Payload> payload;
        size_type hash = 0;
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

    Slot& slot_at(size_type idx) noexcept {
        return m_chunks[idx >> kChunkShift][idx & kChunkMask];
    }

    const Slot& slot_at(size_type idx) const noexcept {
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

    static Expiration expiration_from_ttl(std::optional<duration> ttl, LazyNow& now_ctx) {
        if (!ttl.has_value()) {
            return Expiration{std::nullopt, std::nullopt};
        }
        return Expiration{add_ttl_saturating(now_ctx.get(), *ttl), ttl};
    }

    static Expiration expiration_from_ttl(duration ttl, LazyNow& now_ctx) {
        return Expiration{add_ttl_saturating(now_ctx.get(), ttl), ttl};
    }

    static bool is_expired(const std::optional<time_point>& expiresAt, LazyNow& now_ctx) {
        return expiresAt.has_value() && *expiresAt <= now_ctx.get();
    }

    size_type allocate_slot() {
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

    void release_slot(size_type idx) noexcept {
        Slot& slot = slot_at(idx);
        slot.payload.reset();
        slot.hash = 0;
        slot.prev = kNil;
        slot.next = m_free_head;
        m_free_head = idx;
    }

    void link_front(size_type idx) noexcept {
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

    void unlink_slot(size_type idx) noexcept {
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

    void touch_slot(size_type idx) noexcept {
        if (idx == m_head) {
            return;
        }
        unlink_slot(idx);
        link_front(idx);
    }

    void ensure_bucket_capacity_for(size_type desired_entries) {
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

    void maybe_rehash_before_insert() {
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

    void rehash_buckets(size_type new_cap) {
        if (m_buckets.size() == new_cap) {
            std::fill(m_buckets.begin(), m_buckets.end(), IndexBucket{});
        } else {
            m_buckets.assign(new_cap, IndexBucket{});
        }
        const size_type mask = new_cap - 1;
        for (size_type cur = m_head; cur != kNil; cur = slot_at(cur).next) {
            const Slot& slot = slot_at(cur);
            const size_type h = slot.hash;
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

    void insert_bucket_for_slot(size_type slot_idx, size_type h) {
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
    bool put_with_expiration(K&& key, V&& value, const Expiration& expiration, LazyNow& now_ctx) {
        purge_expired_impl(now_ctx);

        if constexpr (std::same_as<std::remove_cvref_t<K>, Key>) {
            if (is_expired(expiration.expiresAt, now_ctx)) {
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
            try {
                Slot& slot = slot_at(slot_idx);
                slot.hash = h;
                slot.payload.emplace(Payload{
                    Key(std::forward<K>(key)),
                    Value(std::forward<V>(value)),
                    std::nullopt,
                    std::nullopt
                });
                update_expiration(slot_idx, expiration, /*compact=*/false);
            } catch (...) {
                release_slot(slot_idx);
                throw;
            }
            link_front(slot_idx);
            ++m_size;
            insert_bucket_for_slot(slot_idx, h);
            if (expiration.expiresAt.has_value()) {
                try {
                    compact_expirations_if_needed();
                } catch (...) {
                }
            }
            record_insert();
            enforce_capacity();
            return true;
        } else {
            Key normalized_key(std::forward<K>(key));
            return put_with_expiration(std::move(normalized_key), std::forward<V>(value), expiration, now_ctx);
        }
    }

    template<typename K, typename... Args>
    bool emplace_with_expiration(K&& key, const Expiration& expiration, LazyNow& now_ctx, Args&&... args) {
        purge_expired_impl(now_ctx);

        if constexpr (std::same_as<std::remove_cvref_t<K>, Key>) {
            if (is_expired(expiration.expiresAt, now_ctx)) {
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
            try {
                Slot& slot = slot_at(slot_idx);
                slot.hash = h;
                slot.payload.emplace(Payload{
                    Key(std::forward<K>(key)),
                    Value(std::forward<Args>(args)...),
                    std::nullopt,
                    std::nullopt
                });
                update_expiration(slot_idx, expiration, /*compact=*/false);
            } catch (...) {
                release_slot(slot_idx);
                throw;
            }
            link_front(slot_idx);
            ++m_size;
            insert_bucket_for_slot(slot_idx, h);
            if (expiration.expiresAt.has_value()) {
                try {
                    compact_expirations_if_needed();
                } catch (...) {
                }
            }
            record_insert();
            enforce_capacity();
            return true;
        } else {
            Key normalized_key(std::forward<K>(key));
            return emplace_with_expiration(std::move(normalized_key), expiration, now_ctx,
                                           std::forward<Args>(args)...);
        }
    }

    std::uint64_t next_version() noexcept {
        return ++m_nextVersion;
    }

    void compact_expirations_if_needed() {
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

    void update_expiration(size_type slot_idx, const Expiration& expiration, bool compact = true) {
        Slot& slot = slot_at(slot_idx);
        slot.payload->expiresAt = expiration.expiresAt;
        slot.payload->ttl = expiration.ttl;
        slot.version = next_version();

        if (expiration.expiresAt.has_value()) {
            m_expirations.push(ExpireNode{*expiration.expiresAt, slot_idx, slot.version});
            if (compact) {
                compact_expirations_if_needed();
            }
        }
    }

    void refresh_expiration_after_access(size_type slot_idx, LazyNow& now_ctx) {
        Slot& slot = slot_at(slot_idx);
        if (m_expirationPolicy != ExpirationPolicy::ExpireAfterAccess || !slot.payload->ttl.has_value()) {
            return;
        }

        const auto deadline = add_ttl_saturating(now_ctx.get(), *slot.payload->ttl);
        if (deadline < slot.payload->expiresAt) {
            // A clock rollback can move the new deadline ahead of the heap entry.
            update_expiration(slot_idx, Expiration{deadline, slot.payload->ttl});
            return;
        }
        // Reschedule an extended deadline only when the old entry reaches the top.
        slot.payload->expiresAt = deadline;
    }

    size_type purge_expired_impl(LazyNow& now_ctx) {
        if (m_expirations.empty()) {
            return 0;
        }

        size_type removed = 0;
        const time_point now = now_ctx.get();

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
                slot.version != top.version) {
                continue;
            }
            if (*slot.payload->expiresAt > now) {
                m_expirations.push(ExpireNode{*slot.payload->expiresAt, top.slot_idx, slot.version});
                continue;
            }

            erase_slot(top.slot_idx, EvictReason::Expired);
            ++removed;
        }

        return removed;
    }

    void enforce_capacity() {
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

    void erase_slot(size_type slot_idx, EvictReason reason) {
        const Slot& slot = slot_at(slot_idx);
        if (!m_buckets.empty()) {
            const size_type h = slot.hash;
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
        }
        detach_and_notify_evict(slot_idx, reason);
    }

    void erase_at_bucket(size_type bucket, EvictReason reason) {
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

        detach_and_notify_evict(slot_idx, reason);
    }

    void detach_and_notify_evict(size_type slot_idx, EvictReason reason) {
        std::optional<Payload> evicted;
        if (m_on_evict && slot_at(slot_idx).payload.has_value()) {
            evicted.emplace(std::move(*slot_at(slot_idx).payload));
        }
        unlink_slot(slot_idx);
        release_slot(slot_idx);
        --m_size;
        record_eviction(reason);
        compact_expirations_if_needed();

        if (evicted.has_value()) {
            m_on_evict(evicted->key, evicted->value, reason);
        }
    }

    void record_hit() noexcept {
        if constexpr (EnableStats) {
            ++m_stats.hits;
        }
    }

    void record_miss() noexcept {
        if constexpr (EnableStats) {
            ++m_stats.misses;
        }
    }

    void record_insert() noexcept {
        if constexpr (EnableStats) {
            ++m_stats.inserts;
        }
    }

    void record_update() noexcept {
        if constexpr (EnableStats) {
            ++m_stats.updates;
        }
    }

    void record_eviction([[maybe_unused]] EvictReason reason) noexcept {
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

    std::vector<std::unique_ptr<Slot[]>> m_chunks;
    std::vector<IndexBucket> m_buckets;
    std::priority_queue<ExpireNode, std::vector<ExpireNode>, ExpireCompare> m_expirations;
    size_type m_allocated_slots = 0;
    size_type m_free_head = kNil;
    size_type m_head = kNil;
    size_type m_tail = kNil;
    size_type m_size = 0;
    std::uint64_t m_nextVersion = 0;
    [[no_unique_address]] Hash m_hasher{};
    [[no_unique_address]] KeyEqual m_equal{};
    [[no_unique_address]] StatsStorage m_stats;
    float m_max_load_factor = 0.75f;
    size_type m_capacity;
    std::optional<duration> m_defaultTtl;
    EvictCallback m_on_evict;
    ExpirationPolicy m_expirationPolicy;
};

} // namespace galay::utils

#endif // GALAY_UTILS_CACHE_LRU_CACHE_HPP
