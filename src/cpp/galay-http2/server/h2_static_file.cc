#include "h2_static_file.h"

#include "../../galay-http/protoc/http_base.h"
#include "../../galay-http/server/http_etag.h"
#include "../../galay-http/server/http_range.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <limits>
#include <sstream>
#include <string_view>
#include <sys/stat.h>

namespace galay::http2
{

namespace {

std::atomic<uint64_t> g_next_h2_static_cache_id{1};

inline int64_t steady_now_ns() noexcept
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

inline int64_t ms_to_ns_saturated(std::chrono::milliseconds ms) noexcept
{
    if (ms.count() <= 0) {
        return 0;
    }
    constexpr int64_t kMaxMs = std::numeric_limits<int64_t>::max() / 1'000'000;
    if (ms.count() >= kMaxMs) {
        return std::numeric_limits<int64_t>::max();
    }
    return ms.count() * 1'000'000;
}

inline int64_t add_ns_saturated(int64_t base, int64_t delta) noexcept
{
    if (delta <= 0) {
        return base;
    }
    if (base > std::numeric_limits<int64_t>::max() - delta) {
        return std::numeric_limits<int64_t>::max();
    }
    return base + delta;
}

struct TransparentStringHash {
    using is_transparent = void;
    size_t operator()(std::string_view sv) const noexcept {
        return std::hash<std::string_view>{}(sv);
    }
};

struct WorkerStaticCacheBucket {
    std::weak_ptr<std::atomic<bool>> alive_token;
    std::unordered_map<std::string, std::shared_ptr<const H2StaticFileCache::Entry>, TransparentStringHash, std::equal_to<>> request_path_cache;
    std::deque<std::string> request_path_order;
    std::unordered_map<std::string, int64_t, TransparentStringHash, std::equal_to<>> negative_paths;
    std::deque<std::string> negative_order;
    std::shared_ptr<const H2StaticFileCache::Entry> transient_entry;

    bool is_alive() const noexcept {
        const auto token = alive_token.lock();
        return token != nullptr && token->load(std::memory_order_acquire);
    }
};

inline thread_local bool t_static_cache_registry_destroyed = false;

struct WorkerStaticCacheRegistry {
    static constexpr size_t kMaxCachedInstancesPerThread = 64;
    std::unordered_map<uint64_t, WorkerStaticCacheBucket> buckets;
    std::deque<uint64_t> bucket_order;
    uint64_t last_cache_id = 0;
    WorkerStaticCacheBucket* last_bucket = nullptr;
    uint32_t ops_since_sweep = 0;

    ~WorkerStaticCacheRegistry() {
        t_static_cache_registry_destroyed = true;
    }

    void sweep_expired() {
        ops_since_sweep = 0;
        for (auto it = bucket_order.begin(); it != bucket_order.end();) {
            const uint64_t id = *it;
            auto bit = buckets.find(id);
            if (bit == buckets.end() || !bit->second.is_alive()) {
                if (last_cache_id == id) {
                    last_cache_id = 0;
                    last_bucket = nullptr;
                }
                if (bit != buckets.end()) {
                    buckets.erase(bit);
                }
                it = bucket_order.erase(it);
            } else {
                ++it;
            }
        }
    }

    WorkerStaticCacheBucket& get_or_create(uint64_t cache_id,
                                           const std::shared_ptr<std::atomic<bool>>& alive_token) {
        if (last_cache_id == cache_id && last_bucket != nullptr) [[likely]] {
            if (buckets.size() > 1 && ((++ops_since_sweep & 63u) == 0)) [[unlikely]] {
                sweep_expired();
            }
            if (last_bucket != nullptr) [[likely]] {
                return *last_bucket;
            }
        }
        sweep_expired();
        if (auto it = buckets.find(cache_id); it != buckets.end()) {
            last_cache_id = cache_id;
            last_bucket = &it->second;
            return it->second;
        }
        while (buckets.size() >= kMaxCachedInstancesPerThread && !bucket_order.empty()) {
            const uint64_t evicted_id = bucket_order.front();
            bucket_order.pop_front();
            if (last_cache_id == evicted_id) {
                last_cache_id = 0;
                last_bucket = nullptr;
            }
            buckets.erase(evicted_id);
        }
        WorkerStaticCacheBucket fresh;
        fresh.alive_token = alive_token;
        auto [inserted_it, inserted] = buckets.emplace(cache_id, std::move(fresh));
        if (inserted) {
            bucket_order.push_back(cache_id);
        }
        last_cache_id = cache_id;
        last_bucket = &inserted_it->second;
        return inserted_it->second;
    }

    void erase(uint64_t cache_id) {
        if (last_cache_id == cache_id) {
            last_cache_id = 0;
            last_bucket = nullptr;
        }
        if (buckets.erase(cache_id) > 0) {
            auto it = std::find(bucket_order.begin(), bucket_order.end(), cache_id);
            if (it != bucket_order.end()) {
                bucket_order.erase(it);
            }
        }
    }
};

WorkerStaticCacheRegistry& thread_local_static_cache_registry() noexcept {
    thread_local WorkerStaticCacheRegistry registry;
    return registry;
}

template <typename Map>
void bounded_fifo_put(Map& map,
                      std::deque<std::string>& order,
                      size_t max_entries,
                      std::string_view key,
                      typename Map::mapped_type value)
{
    if (max_entries == 0) {
        return;
    }
    if (auto it = map.find(key); it != map.end()) {
        it->second = std::move(value);
        return;
    }
    while (map.size() >= max_entries && !order.empty()) {
        map.erase(order.front());
        order.pop_front();
    }
    auto [inserted_it, inserted] = map.emplace(std::string(key), std::move(value));
    if (inserted) {
        order.push_back(inserted_it->first);
    }
}

template <typename Map>
void erase_with_order(Map& map, std::deque<std::string>& order, std::string_view key)
{
    auto it = map.find(key);
    if (it == map.end()) {
        return;
    }
    map.erase(it);
    auto oit = std::find(order.begin(), order.end(), key);
    if (oit != order.end()) {
        order.erase(oit);
    }
}

bool stat_matches_entry(const struct stat& st, const H2StaticFileCache::Entry& entry) noexcept
{
    return S_ISREG(st.st_mode) &&
           st.st_size >= 0 &&
           st.st_mtime >= 0 &&
           static_cast<uint64_t>(st.st_ino) == entry.inode &&
           static_cast<uintmax_t>(st.st_size) == entry.file_size &&
           st.st_mtime == entry.last_modified &&
           galay::http::ETagGenerator::stat_mtime_nsec(st) == entry.mtime_nsec;
}

bool entries_match_stat(const H2StaticFileCache::Entry& a,
                        const H2StaticFileCache::Entry& b) noexcept
{
    return a.inode == b.inode &&
           a.file_size == b.file_size &&
           a.last_modified == b.last_modified &&
           a.mtime_nsec == b.mtime_nsec;
}

std::string extension_to_mime(const std::filesystem::path& path)
{
    auto ext = path.extension().string();
    if (!ext.empty() && ext.front() == '.') {
        return galay::http::MimeType::convert_to_mime_type(ext.substr(1));
    }
    return galay::http::MimeType::convert_to_mime_type(ext);
}

std::string_view strip_query_view(std::string_view path) noexcept
{
    const auto query_pos = path.find('?');
    return query_pos == std::string_view::npos ? path : path.substr(0, query_pos);
}

} // namespace

H2StaticFileMount make_h2_static_file_mount(std::string prefix, H2StaticFileConfig config)
{
    if (prefix.empty()) {
        prefix = "/";
    }
    if (prefix.front() != '/') {
        prefix = "/" + prefix;
    }
    while (prefix.size() > 1 && prefix.back() == '/') {
        prefix.pop_back();
    }
    H2StaticFileMount mount;
    mount.prefix = std::move(prefix);
    mount.config = std::move(config);
    mount.cache = std::make_shared<H2StaticFileCache>(mount.config);
    return mount;
}

std::shared_ptr<const std::string> encode_h2_static_file_headers(
    int status,
    const std::vector<Http2HeaderField>& headers)
{
    std::vector<Http2HeaderField> fields;
    fields.reserve(headers.size() + 1);
    fields.push_back({":status", std::to_string(status)});
    fields.insert(fields.end(), headers.begin(), headers.end());
    HpackEncoder encoder;
    auto block = encoder.encode_stateless(fields);
    return std::make_shared<const std::string>(std::move(block));
}

H2StaticFileCache::H2StaticFileCache(H2StaticFileConfig config)
    : m_config(std::move(config))
    , m_cache_id(g_next_h2_static_cache_id.fetch_add(1, std::memory_order_relaxed))
    , m_alive(std::make_shared<std::atomic<bool>>(true))
{
    std::error_code ec;
    m_root = std::filesystem::weakly_canonical(m_config.root, ec);
    if (ec) {
        m_root = std::filesystem::absolute(m_config.root, ec);
    }
}

H2StaticFileCache::~H2StaticFileCache()
{
    if (m_alive) {
        m_alive->store(false, std::memory_order_release);
        m_alive.reset();
    }
    if (!t_static_cache_registry_destroyed) {
        thread_local_static_cache_registry().erase(m_cache_id);
    }
}

H2StaticFileLookup H2StaticFileCache::lookup(const H2StaticFileRequest& request)
{
    const auto* entry = find_or_load_entry(request.path);
    if (entry == nullptr) {
        return make_not_found();
    }

    if (m_config.enable_etag &&
        !request.if_none_match.empty() &&
        galay::http::ETagGenerator::match_if_none_match(entry->etag, request.if_none_match)) {
        return make_lookup(*entry, 304);
    }

    if (!request.range.empty()) {
        const bool range_allowed = request.if_range.empty() ||
            galay::http::ETagGenerator::match_if_range(
                entry->etag, request.if_range, entry->last_modified);
        if (range_allowed) {
            auto range_result = galay::http::HttpRangeParser::parse(request.range, entry->file_size);
            if (!range_result.is_valid() ||
                range_result.type != galay::http::RangeType::SINGLE_RANGE) {
                auto lookup = make_lookup(*entry, 416);
                lookup.headers.clear();
                lookup.headers.push_back({"content-length", "0"});
                lookup.headers.push_back({"content-range", "bytes */" + std::to_string(entry->file_size)});
                if (m_config.enable_etag && !entry->etag.empty()) {
                    lookup.headers.push_back({"etag", entry->etag});
                }
                lookup.body = nullptr;
                lookup.body_cached = false;
                return lookup;
            }

            const auto& range = range_result.ranges.front();
            auto lookup = make_lookup(*entry, 206);
            lookup.range_start = range.start;
            lookup.range_end = range.end;
            const auto length = range.end - range.start + 1;
            lookup.headers.clear();
            lookup.headers.push_back({"content-length", std::to_string(length)});
            lookup.headers.push_back({"content-type", entry->content_type});
            lookup.headers.push_back({
                "content-range",
                galay::http::HttpRangeParser::make_content_range(range, entry->file_size)});
            lookup.headers.push_back({"accept-ranges", "bytes"});
            if (m_config.enable_etag && !entry->etag.empty()) {
                lookup.headers.push_back({"etag", entry->etag});
            }
            auto cached_body = entry->body_cache_slot ? entry->body_cache_slot->load() : nullptr;
            if (cached_body && range.end < cached_body->size()) {
                lookup.body = std::make_shared<const std::string>(
                    cached_body->substr(static_cast<size_t>(range.start), static_cast<size_t>(length)));
                lookup.body_cached = true;
            } else {
                lookup.body = nullptr;
                lookup.body_cached = false;
            }
            lookup.body_cache_slot = entry->body_cache_slot;
            lookup.body_cacheable = entry->body_cacheable;
            return lookup;
        }
    }
    return make_lookup(*entry, 200);
}

std::optional<H2StaticFileFastLookup> H2StaticFileCache::lookup_fast200(
    std::string_view request_path)
{
    const auto* entry = find_or_load_entry(request_path);
    if (entry == nullptr) {
        return std::nullopt;
    }

    H2StaticFileFastLookup lookup;
    auto cached_body = entry->body_cache_slot ? entry->body_cache_slot->load() : nullptr;
    lookup.content_length = entry->file_size;
    lookup.body_cached = static_cast<bool>(cached_body);
    lookup.encoded_headers = entry->encoded_headers;
    lookup.body_cacheable = entry->body_cacheable;
    if (cached_body) [[likely]] {
        lookup.body = std::move(cached_body);
    } else {
        lookup.file_path = entry->file_path;
        lookup.body_cache_slot = entry->body_cache_slot;
    }
    return lookup;
}

std::shared_ptr<const H2StaticFileCache::Entry> H2StaticFileCache::publish_entry(
    std::string_view cache_path,
    const std::string& canonical_key,
    std::shared_ptr<const Entry> candidate,
    bool force_replace)
{
    if (m_config.max_cached_entries == 0) {
        return candidate;
    }
    SpinLockGuard guard(m_store_lock);
    if (!force_replace) {
        if (auto it = m_store.entries.find(canonical_key);
            it != m_store.entries.end() && it->second &&
            entries_match_stat(*it->second, *candidate)) {
            candidate = it->second;
        } else {
            bounded_fifo_put(m_store.entries,
                             m_store.entry_order,
                             m_config.max_cached_entries,
                             canonical_key,
                             candidate);
        }
    } else {
        bounded_fifo_put(m_store.entries,
                         m_store.entry_order,
                         m_config.max_cached_entries,
                         canonical_key,
                         candidate);
    }
    erase_with_order(m_store.negative_paths, m_store.negative_order, cache_path);
    bounded_fifo_put(m_store.request_path_cache,
                     m_store.request_path_order,
                     m_config.max_cached_entries,
                     cache_path,
                     candidate);
    return candidate;
}

void H2StaticFileCache::publish_negative(std::string_view cache_path,
                                         const std::string* remove_canonical_key,
                                         int64_t expire_at_ns)
{
    const bool store_negative = m_config.max_negative_entries > 0 &&
        m_config.negative_ttl.count() > 0 &&
        !cache_path.empty() && cache_path.size() <= 512;
    if (!store_negative && remove_canonical_key == nullptr) {
        return;
    }
    SpinLockGuard guard(m_store_lock);
    if (remove_canonical_key != nullptr) {
        erase_with_order(m_store.entries, m_store.entry_order, *remove_canonical_key);
        erase_with_order(m_store.request_path_cache, m_store.request_path_order, cache_path);
    }
    if (store_negative) {
        bounded_fifo_put(m_store.negative_paths,
                         m_store.negative_order,
                         m_config.max_negative_entries,
                         cache_path,
                         expire_at_ns);
    }
}

std::shared_ptr<const H2StaticFileCache::Entry> H2StaticFileCache::revalidate_entry(
    std::string_view cache_path,
    const std::shared_ptr<const Entry>& entry,
    int64_t now_ns)
{
    const int64_t revalidate_ns = ms_to_ns_saturated(m_config.revalidate_interval);
    if (revalidate_ns == std::numeric_limits<int64_t>::max()) {
        return entry;
    }
    const int64_t last_checked = entry->validated_at_ns.load(std::memory_order_relaxed);
    if (revalidate_ns > 0 && now_ns - last_checked < revalidate_ns) {
        return entry;
    }

    struct stat st{};
    if (::stat(entry->file_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size < 0 || st.st_mtime < 0) {
        const std::string key = entry->file_path.string();
        const int64_t expire_at = add_ns_saturated(now_ns, ms_to_ns_saturated(m_config.negative_ttl));
        publish_negative(cache_path, &key, expire_at);
        return nullptr;
    }

    if (stat_matches_entry(st, *entry)) {
        entry->validated_at_ns.store(now_ns, std::memory_order_relaxed);
        return entry;
    }

    const std::string key = entry->file_path.string();
    {
        SpinLockGuard guard(m_store_lock);
        if (auto it = m_store.entries.find(key);
            it != m_store.entries.end() && it->second &&
            stat_matches_entry(st, *it->second)) {
            it->second->validated_at_ns.store(now_ns, std::memory_order_relaxed);
            bounded_fifo_put(m_store.request_path_cache,
                             m_store.request_path_order,
                             m_config.max_cached_entries,
                             cache_path,
                             it->second);
            return it->second;
        }
    }

    auto refreshed = build_entry_from_stat(entry->file_path, st, now_ns);
    if (!refreshed) {
        return nullptr;
    }
    return publish_entry(cache_path, key, std::move(refreshed), true);
}

const H2StaticFileCache::Entry* H2StaticFileCache::find_or_load_entry(
    std::string_view request_path)
{
    const std::string_view cache_path = strip_query_view(request_path);
    auto& bucket = thread_local_static_cache_registry().get_or_create(m_cache_id, m_alive);

    const int64_t now_ns = steady_now_ns();
    const int64_t revalidate_ns = ms_to_ns_saturated(m_config.revalidate_interval);
    const int64_t neg_ttl_ns = ms_to_ns_saturated(m_config.negative_ttl);

    // 1. Thread-local L1 positive hit (lock-free, zero shared refcount traffic when fresh)
    if (auto path_it = bucket.request_path_cache.find(cache_path);
        path_it != bucket.request_path_cache.end()) [[likely]] {
        const auto& entry = path_it->second;
        if (revalidate_ns == std::numeric_limits<int64_t>::max() ||
            (revalidate_ns > 0 &&
             now_ns - entry->validated_at_ns.load(std::memory_order_relaxed) < revalidate_ns)) {
            return entry.get();
        }
        auto validated = revalidate_entry(cache_path, entry, now_ns);
        if (!validated) {
            erase_with_order(bucket.request_path_cache, bucket.request_path_order, cache_path);
            if (m_config.max_negative_entries > 0 && neg_ttl_ns > 0 &&
                !cache_path.empty() && cache_path.size() <= 512) {
                bounded_fifo_put(bucket.negative_paths,
                                 bucket.negative_order,
                                 m_config.max_negative_entries,
                                 cache_path,
                                 add_ns_saturated(now_ns, neg_ttl_ns));
            }
            return nullptr;
        }
        if (validated.get() != entry.get()) {
            path_it->second = validated;
        }
        return path_it->second.get();
    }

    // 2. Thread-local L1 negative hit (bounded by negative_ttl)
    if (auto neg_it = bucket.negative_paths.find(cache_path);
        neg_it != bucket.negative_paths.end()) {
        if (now_ns < neg_it->second) {
            return nullptr;
        }
        erase_with_order(bucket.negative_paths, bucket.negative_order, cache_path);
    }

    // 3. Shared L2 lookup (all IO threads share canonical Entry & body_cache_slot; lock only covers map lookup)
    std::shared_ptr<const Entry> shared_hit;
    int64_t shared_neg_expire = 0;
    bool has_shared_neg = false;
    {
        SpinLockGuard guard(m_store_lock);
        if (auto sp_it = m_store.request_path_cache.find(cache_path);
            sp_it != m_store.request_path_cache.end() && sp_it->second) {
            shared_hit = sp_it->second;
        } else if (auto sneg_it = m_store.negative_paths.find(cache_path);
                   sneg_it != m_store.negative_paths.end()) {
            if (now_ns < sneg_it->second) {
                shared_neg_expire = sneg_it->second;
                has_shared_neg = true;
            } else {
                erase_with_order(m_store.negative_paths, m_store.negative_order, cache_path);
            }
        }
    }

    if (shared_hit) {
        auto validated = revalidate_entry(cache_path, shared_hit, now_ns);
        if (!validated) {
            return nullptr;
        }
        if (m_config.max_cached_entries == 0) {
            bucket.transient_entry = std::move(validated);
            return bucket.transient_entry.get();
        }
        bounded_fifo_put(bucket.request_path_cache,
                         bucket.request_path_order,
                         m_config.max_cached_entries,
                         cache_path,
                         validated);
        return validated.get();
    }

    if (has_shared_neg) {
        if (m_config.max_negative_entries > 0) {
            bounded_fifo_put(bucket.negative_paths,
                             bucket.negative_order,
                             m_config.max_negative_entries,
                             cache_path,
                             shared_neg_expire);
        }
        return nullptr;
    }

    // 4. Cold filesystem load (all syscalls and HPACK header encoding run outside m_store_lock)
    auto file_path = normalize_request_path(cache_path);
    if (file_path.empty()) {
        const int64_t expire_at = add_ns_saturated(now_ns, neg_ttl_ns);
        publish_negative(cache_path, nullptr, expire_at);
        if (m_config.max_negative_entries > 0 && neg_ttl_ns > 0 &&
            !cache_path.empty() && cache_path.size() <= 512) {
            bounded_fifo_put(bucket.negative_paths,
                             bucket.negative_order,
                             m_config.max_negative_entries,
                             cache_path,
                             expire_at);
        }
        return nullptr;
    }

    const std::string key = file_path.string();
    std::shared_ptr<const Entry> existing_canonical;
    {
        SpinLockGuard guard(m_store_lock);
        if (auto existing = m_store.entries.find(key);
            existing != m_store.entries.end() && existing->second) {
            existing_canonical = existing->second;
        }
    }

    std::shared_ptr<const Entry> loaded_entry;
    if (existing_canonical) {
        loaded_entry = revalidate_entry(cache_path, existing_canonical, now_ns);
        if (loaded_entry) {
            loaded_entry = publish_entry(cache_path, key, std::move(loaded_entry), false);
        }
    } else {
        auto candidate = load_entry(file_path, now_ns);
        if (!candidate) {
            const int64_t expire_at = add_ns_saturated(now_ns, neg_ttl_ns);
            publish_negative(cache_path, nullptr, expire_at);
            if (m_config.max_negative_entries > 0 && neg_ttl_ns > 0 &&
                !cache_path.empty() && cache_path.size() <= 512) {
                bounded_fifo_put(bucket.negative_paths,
                                 bucket.negative_order,
                                 m_config.max_negative_entries,
                                 cache_path,
                                 expire_at);
            }
            return nullptr;
        }
        loaded_entry = publish_entry(cache_path, key, std::move(candidate), false);
    }

    if (!loaded_entry) {
        return nullptr;
    }
    if (m_config.max_cached_entries == 0) {
        bucket.transient_entry = std::move(loaded_entry);
        return bucket.transient_entry.get();
    }

    bounded_fifo_put(bucket.request_path_cache,
                     bucket.request_path_order,
                     m_config.max_cached_entries,
                     cache_path,
                     loaded_entry);
    return loaded_entry.get();
}

std::filesystem::path H2StaticFileCache::normalize_request_path(
    std::string_view request_path) const
{
    if (request_path.empty() || request_path.find('\0') != std::string_view::npos) {
        return {};
    }

    while (!request_path.empty() && request_path.front() == '/') {
        request_path.remove_prefix(1);
    }
    const std::string_view relative = request_path.empty() ? std::string_view("index.html") : request_path;

    std::error_code ec;
    auto candidate = (m_root / relative).lexically_normal();
    if (!is_inside_root(candidate)) {
        return {};
    }
    struct stat lstat_buf{};
    if (::lstat(candidate.c_str(), &lstat_buf) != 0) {
        return {};
    }
    if (!S_ISLNK(lstat_buf.st_mode)) {
        return S_ISREG(lstat_buf.st_mode) ? candidate : std::filesystem::path{};
    }
    auto canonical = std::filesystem::weakly_canonical(candidate, ec);
    if (ec || !is_inside_root(canonical)) {
        return {};
    }
    return canonical;
}

bool H2StaticFileCache::is_inside_root(const std::filesystem::path& path) const
{
    std::error_code ec;
    auto relative = std::filesystem::relative(path, m_root, ec);
    if (ec || relative.empty()) {
        return false;
    }
    for (const auto& part : relative) {
        if (part == "..") {
            return false;
        }
    }
    return true;
}

H2StaticFileLookup H2StaticFileCache::make_not_found() const
{
    H2StaticFileLookup lookup;
    lookup.status = 404;
    lookup.headers.push_back({"content-length", "0"});
    return lookup;
}

H2StaticFileLookup H2StaticFileCache::make_lookup(const Entry& entry, int status) const
{
    H2StaticFileLookup lookup;
    lookup.status = status;
    lookup.file_path = entry.file_path;
    lookup.file_size = entry.file_size;
    lookup.last_modified = entry.last_modified;
    lookup.etag = entry.etag;
    lookup.content_type = entry.content_type;
    lookup.body_cache_slot = entry.body_cache_slot;
    lookup.body_cacheable = entry.body_cacheable;
    auto cached_body = entry.body_cache_slot ? entry.body_cache_slot->load() : nullptr;
    lookup.body_cached = status == 200 && static_cast<bool>(cached_body);
    lookup.body = lookup.body_cached ? std::move(cached_body) : nullptr;
    if (status == 200) {
        lookup.headers = entry.headers;
        lookup.encoded_headers = entry.encoded_headers;
    } else if (status == 304) {
        lookup.headers = entry.headers;
        lookup.encoded_headers = entry.encoded_headers_304;
    } else {
        lookup.headers.push_back({"content-length", std::to_string(entry.file_size)});
        lookup.headers.push_back({"content-type", entry.content_type});
        lookup.headers.push_back({"accept-ranges", "bytes"});
        if (m_config.enable_etag && !entry.etag.empty()) {
            lookup.headers.push_back({"etag", entry.etag});
        }
    }
    return lookup;
}

std::shared_ptr<const H2StaticFileCache::Entry> H2StaticFileCache::build_entry_from_stat(
    const std::filesystem::path& file_path,
    const struct stat& st,
    int64_t now_ns) const
{
    auto entry = std::make_shared<Entry>();
    entry->file_path = file_path;
    entry->inode = static_cast<uint64_t>(st.st_ino);
    entry->file_size = static_cast<uintmax_t>(st.st_size);
    entry->last_modified = st.st_mtime;
    entry->mtime_nsec = galay::http::ETagGenerator::stat_mtime_nsec(st);
    entry->validated_at_ns.store(now_ns, std::memory_order_relaxed);
    entry->content_type = extension_to_mime(file_path);
    if (m_config.enable_etag) {
        entry->etag = galay::http::ETagGenerator::format_strong(
            entry->inode,
            static_cast<size_t>(entry->file_size),
            entry->last_modified,
            entry->mtime_nsec);
    }
    entry->headers.push_back({"content-length", std::to_string(entry->file_size)});
    entry->headers.push_back({"content-type", entry->content_type});
    entry->headers.push_back({"accept-ranges", "bytes"});
    if (m_config.enable_etag && !entry->etag.empty()) {
        entry->headers.push_back({"etag", entry->etag});
    }
    entry->encoded_headers = encode_h2_static_file_headers(200, entry->headers);
    entry->encoded_headers_304 = encode_h2_static_file_headers(304, entry->headers);
    if (entry->file_size <= m_config.small_file_threshold) {
        entry->body_cache_slot = std::make_shared<H2StaticFileBodyCacheSlot>();
        entry->body_cacheable = true;
    }
    return entry;
}

std::shared_ptr<const H2StaticFileCache::Entry> H2StaticFileCache::load_entry(
    const std::filesystem::path& file_path,
    int64_t now_ns) const
{
    struct stat st{};
    if (::stat(file_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || st.st_mtime < 0) {
        return nullptr;
    }
    return build_entry_from_stat(file_path, st, now_ns);
}

} // namespace galay::http2
