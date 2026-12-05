#include "h2_static_file.h"

#include "../../galay-http/protoc/http_base.h"
#include "../../galay-http/server/http_etag.h"
#include "../../galay-http/server/http_range.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <sstream>
#include <string_view>
#include <sys/stat.h>

namespace galay::http2
{

namespace {

std::atomic<uint64_t> g_next_h2_static_cache_id{1};

struct TransparentStringHash {
    using is_transparent = void;
    size_t operator()(std::string_view sv) const noexcept {
        return std::hash<std::string_view>{}(sv);
    }
};

struct WorkerStaticCacheBucket {
    std::unordered_map<std::string, std::shared_ptr<const H2StaticFileCache::Entry>, TransparentStringHash, std::equal_to<>> request_path_cache;
    std::deque<std::string> request_path_order;
    std::unordered_map<std::string, std::shared_ptr<const H2StaticFileCache::Entry>, TransparentStringHash, std::equal_to<>> entries;
    std::deque<std::string> entry_order;
    std::unordered_set<std::string, TransparentStringHash, std::equal_to<>> negative_paths;
    std::deque<std::string> negative_order;
    std::shared_ptr<const H2StaticFileCache::Entry> transient_entry;
};

struct WorkerStaticCacheRegistry {
    static constexpr size_t kMaxCachedInstancesPerThread = 64;
    std::unordered_map<uint64_t, WorkerStaticCacheBucket> buckets;
    std::deque<uint64_t> bucket_order;
    uint64_t last_cache_id = 0;
    WorkerStaticCacheBucket* last_bucket = nullptr;

    WorkerStaticCacheBucket& get_or_create(uint64_t cache_id) {
        if (last_cache_id == cache_id && last_bucket != nullptr) [[likely]] {
            return *last_bucket;
        }
        auto it = buckets.find(cache_id);
        if (it != buckets.end()) {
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
        auto [inserted_it, inserted] = buckets.emplace(cache_id, WorkerStaticCacheBucket{});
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

void record_negative_cache_path(WorkerStaticCacheBucket& bucket,
                                std::string_view cache_path,
                                size_t max_negative_entries) {
    if (max_negative_entries == 0 || cache_path.empty() || cache_path.size() > 512 ||
        bucket.negative_paths.contains(cache_path)) {
        return;
    }
    while (bucket.negative_paths.size() >= max_negative_entries && !bucket.negative_order.empty()) {
        bucket.negative_paths.erase(bucket.negative_order.front());
        bucket.negative_order.pop_front();
    }
    auto [it, inserted] = bucket.negative_paths.emplace(cache_path);
    if (inserted) {
        bucket.negative_order.emplace_back(*it);
    }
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
{
    std::error_code ec;
    m_root = std::filesystem::weakly_canonical(m_config.root, ec);
    if (ec) {
        m_root = std::filesystem::absolute(m_config.root, ec);
    }
}

H2StaticFileCache::~H2StaticFileCache()
{
    thread_local_static_cache_registry().erase(m_cache_id);
}

H2StaticFileLookup H2StaticFileCache::lookup(const H2StaticFileRequest& request)
{
    auto entry = find_or_load_entry(request.path);
    if (!entry) {
        return make_not_found();
    }

    if (m_config.enable_etag &&
        !request.if_none_match.empty() &&
        galay::http::ETagGenerator::match_if_none_match(entry->etag, request.if_none_match)) {
        return make_lookup(*entry, 304);
    }

    if (!request.range.empty()) {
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
        if (cached_body) {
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

const H2StaticFileCache::Entry* H2StaticFileCache::find_or_load_entry(
    std::string_view request_path)
{
    const std::string_view cache_path = strip_query_view(request_path);
    auto& bucket = thread_local_static_cache_registry().get_or_create(m_cache_id);

    if (auto path_it = bucket.request_path_cache.find(cache_path);
        path_it != bucket.request_path_cache.end()) [[likely]] {
        return path_it->second.get();
    }
    if (bucket.negative_paths.contains(cache_path)) {
        return nullptr;
    }

    auto file_path = normalize_request_path(cache_path);
    if (file_path.empty()) {
        record_negative_cache_path(bucket, cache_path, m_config.max_negative_entries);
        return nullptr;
    }

    const std::string key = file_path.string();
    std::shared_ptr<const Entry> loaded_entry;
    if (auto existing = bucket.entries.find(key); existing != bucket.entries.end()) {
        loaded_entry = existing->second;
    } else {
        auto maybe_entry = load_entry(file_path);
        if (!maybe_entry.has_value()) {
            record_negative_cache_path(bucket, cache_path, m_config.max_negative_entries);
            return nullptr;
        }
        loaded_entry = std::make_shared<const Entry>(std::move(*maybe_entry));
    }

    if (m_config.max_cached_entries == 0) {
        bucket.transient_entry = std::move(loaded_entry);
        return bucket.transient_entry.get();
    }

    bounded_fifo_put(bucket.entries, bucket.entry_order, m_config.max_cached_entries, key, loaded_entry);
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
        // Common non-symlink path: candidate is already lexically normalized inside canonical m_root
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

std::optional<H2StaticFileCache::Entry> H2StaticFileCache::load_entry(
    const std::filesystem::path& file_path) const
{
    struct stat st{};
    if (::stat(file_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || st.st_mtime < 0) {
        return std::nullopt;
    }

    Entry entry;
    entry.file_path = file_path;
    entry.file_size = static_cast<uintmax_t>(st.st_size);
    entry.last_modified = st.st_mtime;
    entry.content_type = extension_to_mime(file_path);
    if (m_config.enable_etag) {
        entry.etag = galay::http::ETagGenerator::format_strong(
            static_cast<uint64_t>(st.st_ino),
            static_cast<size_t>(entry.file_size),
            entry.last_modified);
    }
    entry.headers.push_back({"content-length", std::to_string(entry.file_size)});
    entry.headers.push_back({"content-type", entry.content_type});
    entry.headers.push_back({"accept-ranges", "bytes"});
    if (m_config.enable_etag && !entry.etag.empty()) {
        entry.headers.push_back({"etag", entry.etag});
    }
    entry.encoded_headers = encode_h2_static_file_headers(200, entry.headers);
    if (entry.file_size <= m_config.small_file_threshold) {
        entry.body_cache_slot = std::make_shared<H2StaticFileBodyCacheSlot>();
        entry.body_cacheable = true;
    }
    return entry;
}

} // namespace galay::http2
