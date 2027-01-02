#include "h2_static_file.h"

#include "../../galay-http/protoc/http_base.h"
#include "../../galay-http/server/http_etag.h"
#include "../../galay-http/server/http_range.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <limits>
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

struct WorkerStaticCacheBucket {
    std::weak_ptr<std::atomic<bool>> alive_token;
    H2StaticFileCache::BoundedLruMap<std::shared_ptr<const H2StaticFileCache::Entry>> request_path_cache;
    H2StaticFileCache::BoundedLruMap<int64_t> negative_paths;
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

int hex_nibble_value(unsigned char ch) noexcept
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

std::optional<std::string> decode_static_request_path(std::string_view raw)
{
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c < 0x20 || c == 0x7f || c == '\\') {
            return std::nullopt;
        }
        if (c == '%') {
            if (i + 2 >= raw.size()) {
                return std::nullopt;
            }
            const int hi = hex_nibble_value(static_cast<unsigned char>(raw[i + 1]));
            const int lo = hex_nibble_value(static_cast<unsigned char>(raw[i + 2]));
            if (hi < 0 || lo < 0) {
                return std::nullopt;
            }
            const unsigned char decoded = static_cast<unsigned char>((hi << 4) | lo);
            // Reject %00, %2f/%2F, %5c/%5C, and control characters.
            if (decoded < 0x20 || decoded == 0x7f || decoded == '/' || decoded == '\\') {
                return std::nullopt;
            }
            out.push_back(static_cast<char>(decoded));
            i += 2;
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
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
    try {
        std::vector<Http2HeaderField> fields;
        fields.reserve(headers.size() + 1);
        fields.push_back({":status", std::to_string(status)});
        fields.insert(fields.end(), headers.begin(), headers.end());
        HpackEncoder encoder;
        auto block = encoder.encode_stateless(fields);
        return std::make_shared<const std::string>(std::move(block));
    } catch (...) {
        return nullptr;
    }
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
    m_root = m_root.lexically_normal();
    while (m_root.has_relative_path() && m_root.filename().empty()) {
        m_root = m_root.parent_path();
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
    try {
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
                if (!range_result.is_valid()) {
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
                if (range_result.type != galay::http::RangeType::SINGLE_RANGE) {
                    return make_lookup(*entry, 200);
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
                lookup.body_cache_slot = nullptr;
                lookup.body_cacheable = false;
                return lookup;
            }
        }
        return make_lookup(*entry, 200);
    } catch (...) {
        H2StaticFileLookup fallback;
        fallback.status = 404;
        return fallback;
    }
}

std::optional<H2StaticFileFastLookup> H2StaticFileCache::lookup_fast200(
    std::string_view request_path)
{
    try {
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
    } catch (...) {
        return std::nullopt;
    }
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
        if (auto* existing = m_store.entries.find(canonical_key);
            existing != nullptr && *existing &&
            !(*existing)->invalidated.load(std::memory_order_acquire) &&
            entries_match_stat(**existing, *candidate)) {
            candidate = *existing;
        } else {
            if (auto* prev = m_store.entries.find(canonical_key); prev != nullptr && *prev) {
                (*prev)->invalidated.store(true, std::memory_order_release);
            }
            m_store.entries.put(canonical_key, candidate, m_config.max_cached_entries);
        }
    } else {
        if (auto* prev = m_store.entries.find(canonical_key); prev != nullptr && *prev) {
            (*prev)->invalidated.store(true, std::memory_order_release);
        }
        m_store.entries.put(canonical_key, candidate, m_config.max_cached_entries);
    }
    m_store.negative_paths.erase(cache_path);
    m_store.request_path_cache.put(cache_path, candidate, m_config.max_cached_entries);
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
        if (auto* canonical = m_store.entries.find(*remove_canonical_key);
            canonical != nullptr && *canonical) {
            (*canonical)->invalidated.store(true, std::memory_order_release);
        }
        m_store.entries.erase(*remove_canonical_key);
        m_store.request_path_cache.erase(cache_path);
        m_store.request_path_cache.erase_if(
            [&](const std::string&, const std::shared_ptr<const Entry>& cached) {
                if (!cached || cached->invalidated.load(std::memory_order_acquire) ||
                    cached->file_path.string() == *remove_canonical_key) {
                    if (cached) {
                        cached->invalidated.store(true, std::memory_order_release);
                    }
                    return true;
                }
                return false;
            });
    }
    if (store_negative) {
        m_store.negative_paths.put(cache_path, expire_at_ns, m_config.max_negative_entries);
    }
}

std::shared_ptr<const H2StaticFileCache::Entry> H2StaticFileCache::revalidate_entry(
    std::string_view cache_path,
    const std::shared_ptr<const Entry>& entry,
    int64_t now_ns)
{
    const int64_t revalidate_ns = ms_to_ns_saturated(m_config.revalidate_interval);
    const bool was_invalidated = entry->invalidated.load(std::memory_order_acquire);
    if (!was_invalidated && revalidate_ns == std::numeric_limits<int64_t>::max()) {
        return entry;
    }
    int64_t last_checked = entry->validated_at_ns.load(std::memory_order_acquire);
    if (!was_invalidated && revalidate_ns > 0 && now_ns - last_checked < revalidate_ns) {
        return entry;
    }
    if (!was_invalidated && revalidate_ns > 0) {
        if (!entry->validated_at_ns.compare_exchange_strong(
                last_checked,
                now_ns,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            if (!entry->invalidated.load(std::memory_order_acquire) &&
                now_ns - last_checked < revalidate_ns) {
                return entry;
            }
        }
    }

    struct stat st{};
    if (::stat(entry->file_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size < 0 || st.st_mtime < 0) {
        entry->invalidated.store(true, std::memory_order_release);
        entry->validated_at_ns.store(0, std::memory_order_release);
        const std::string key = entry->file_path.string();
        const int64_t expire_at = add_ns_saturated(now_ns, ms_to_ns_saturated(m_config.negative_ttl));
        publish_negative(cache_path, &key, expire_at);
        return nullptr;
    }

    if (!was_invalidated && stat_matches_entry(st, *entry)) {
        entry->validated_at_ns.store(now_ns, std::memory_order_release);
        return entry;
    }

    const std::string key = entry->file_path.string();
    {
        SpinLockGuard guard(m_store_lock);
        if (auto* existing = m_store.entries.find(key);
            existing != nullptr && *existing &&
            !(*existing)->invalidated.load(std::memory_order_acquire) &&
            stat_matches_entry(st, **existing)) {
            (*existing)->validated_at_ns.store(now_ns, std::memory_order_release);
            m_store.request_path_cache.put(cache_path, *existing, m_config.max_cached_entries);
            return *existing;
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
    if (auto* l1_entry_ptr = bucket.request_path_cache.find(cache_path);
        l1_entry_ptr != nullptr && *l1_entry_ptr) [[likely]] {
        const auto& entry = *l1_entry_ptr;
        if (!entry->invalidated.load(std::memory_order_acquire) &&
            (revalidate_ns == std::numeric_limits<int64_t>::max() ||
             (revalidate_ns > 0 &&
              now_ns - entry->validated_at_ns.load(std::memory_order_relaxed) < revalidate_ns))) {
            return entry.get();
        }
        auto validated = revalidate_entry(cache_path, entry, now_ns);
        if (!validated) {
            bucket.request_path_cache.erase(cache_path);
            if (m_config.max_negative_entries > 0 && neg_ttl_ns > 0 &&
                !cache_path.empty() && cache_path.size() <= 512) {
                bucket.negative_paths.put(
                    cache_path,
                    add_ns_saturated(now_ns, neg_ttl_ns),
                    m_config.max_negative_entries);
            }
            return nullptr;
        }
        if (validated.get() != entry.get()) {
            *l1_entry_ptr = validated;
        }
        return validated.get();
    }

    // 2. Thread-local L1 negative hit (bounded by negative_ttl)
    if (auto* neg_exp = bucket.negative_paths.find(cache_path); neg_exp != nullptr) {
        if (now_ns < *neg_exp) {
            return nullptr;
        }
        bucket.negative_paths.erase(cache_path);
    }

    // 3. Shared L2 lookup (all IO threads share canonical Entry & body_cache_slot; lock only covers O(1) lookup)
    std::shared_ptr<const Entry> shared_hit;
    int64_t shared_neg_expire = 0;
    bool has_shared_neg = false;
    {
        SpinLockGuard guard(m_store_lock);
        if (auto* sp_ptr = m_store.request_path_cache.find(cache_path);
            sp_ptr != nullptr && *sp_ptr &&
            !(*sp_ptr)->invalidated.load(std::memory_order_acquire)) {
            shared_hit = *sp_ptr;
        } else if (auto* sneg_ptr = m_store.negative_paths.find(cache_path);
                   sneg_ptr != nullptr) {
            if (now_ns < *sneg_ptr) {
                shared_neg_expire = *sneg_ptr;
                has_shared_neg = true;
            } else {
                m_store.negative_paths.erase(cache_path);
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
        bucket.request_path_cache.put(cache_path, validated, m_config.max_cached_entries);
        return validated.get();
    }

    if (has_shared_neg) {
        if (m_config.max_negative_entries > 0) {
            bucket.negative_paths.put(cache_path, shared_neg_expire, m_config.max_negative_entries);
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
            bucket.negative_paths.put(cache_path, expire_at, m_config.max_negative_entries);
        }
        return nullptr;
    }

    const std::string key = file_path.string();
    std::shared_ptr<const Entry> existing_canonical;
    {
        SpinLockGuard guard(m_store_lock);
        if (auto* existing = m_store.entries.find(key);
            existing != nullptr && *existing &&
            !(*existing)->invalidated.load(std::memory_order_acquire)) {
            existing_canonical = *existing;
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
                bucket.negative_paths.put(cache_path, expire_at, m_config.max_negative_entries);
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

    bucket.request_path_cache.put(cache_path, loaded_entry, m_config.max_cached_entries);
    return loaded_entry.get();
}

std::filesystem::path H2StaticFileCache::normalize_request_path(
    std::string_view request_path) const
{
    if (request_path.empty()) {
        return {};
    }
    auto decoded = decode_static_request_path(request_path);
    if (!decoded.has_value()) {
        return {};
    }

    std::string_view cleaned(*decoded);
    while (!cleaned.empty() && cleaned.front() == '/') {
        cleaned.remove_prefix(1);
    }
    const std::string_view relative =
        cleaned.empty() ? std::string_view("index.html") : cleaned;

    std::error_code ec;
    auto candidate = (m_root / relative).lexically_normal();
    if (!is_inside_root(candidate)) {
        return {};
    }
    auto canonical = std::filesystem::canonical(candidate, ec);
    if (ec || !is_inside_root(canonical)) {
        return {};
    }
    if (!std::filesystem::is_regular_file(canonical, ec) || ec) {
        return {};
    }
    return canonical;
}

bool H2StaticFileCache::is_inside_root(const std::filesystem::path& path) const
{
    const auto root_norm = m_root.lexically_normal();
    const auto path_norm = path.lexically_normal();
    const auto [root_it, path_it] = std::mismatch(
        root_norm.begin(), root_norm.end(), path_norm.begin(), path_norm.end());
    if (root_it != root_norm.end() || path_it == path_norm.end()) {
        return false;
    }
    for (auto it = path_it; it != path_norm.end(); ++it) {
        if (*it == "..") {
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
