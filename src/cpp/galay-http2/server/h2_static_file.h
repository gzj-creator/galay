/**
 * @file h2_static_file.h
 * @brief HTTP/2 static file metadata and small-file cache
 */

#ifndef GALAY_HTTP2_SERVER_H2_STATIC_FILE_H
#define GALAY_HTTP2_SERVER_H2_STATIC_FILE_H

#include "../protoc/http2_hpack.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <deque>
#include <filesystem>
#include <functional>
#include <list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <sys/stat.h>

namespace galay::http2
{

struct H2StaticFileConfig {
    std::filesystem::path root;
    size_t small_file_threshold = 64 * 1024;
    size_t max_cached_entries = 4096;
    size_t max_negative_entries = 1024;
    bool enable_etag = true;
    std::chrono::milliseconds revalidate_interval{1000};
    std::chrono::milliseconds negative_ttl{1000};
};

struct H2StaticFileRequest {
    std::string path{};
    std::string if_none_match{};
    std::string range{};
    std::string if_range{};
};

/**
 * @brief HTTP/2 静态文件小文件 body 的异步发布槽。
 *
 * @details cache 元数据只由连接 IO owner 同步访问；body 由 blocking worker 读完后
 *          通过标量原子状态一次性发布，后续连接可安全复用同一份小文件内容。
 * @note load() 返回拥有该快照的 shared_ptr，便于异步发送队列跨线程持有 body 生命周期。
 */
class H2StaticFileBodyCacheSlot {
public:
    H2StaticFileBodyCacheSlot() = default;
    H2StaticFileBodyCacheSlot(const H2StaticFileBodyCacheSlot&) = delete;
    H2StaticFileBodyCacheSlot& operator=(const H2StaticFileBodyCacheSlot&) = delete;
    H2StaticFileBodyCacheSlot(H2StaticFileBodyCacheSlot&&) = delete;
    H2StaticFileBodyCacheSlot& operator=(H2StaticFileBodyCacheSlot&&) = delete;

    std::shared_ptr<const std::string> load() const noexcept {
        if (m_state.load(std::memory_order_acquire) != State::kReady) {
            return {};
        }
        return m_body;
    }

    bool store_if_empty(std::shared_ptr<const std::string> body) noexcept {
        if (!body) {
            return false;
        }
        auto expected = State::kEmpty;
        if (!m_state.compare_exchange_strong(expected, State::kPublishing,
                                             std::memory_order_relaxed,
                                             std::memory_order_relaxed)) {
            return false;
        }
        m_body = std::move(body);
        m_state.store(State::kReady, std::memory_order_release);
        return true;
    }

private:
    enum class State : uint8_t { kEmpty, kPublishing, kReady };

    // The winning writer publishes once. Readers never wait for publication,
    // and m_body is immutable after the release/acquire handoff.
    std::atomic<State> m_state{State::kEmpty};
    std::shared_ptr<const std::string> m_body;
};

struct H2StaticFileLookup {
    std::filesystem::path file_path;
    std::string etag;
    std::string content_type = "application/octet-stream";
    std::shared_ptr<const std::string> body;
    std::shared_ptr<const std::string> encoded_headers;
    std::shared_ptr<H2StaticFileBodyCacheSlot> body_cache_slot;
    std::vector<Http2HeaderField> headers;
    uintmax_t file_size = 0;
    std::time_t last_modified = 0;
    uintmax_t range_start = 0;
    uintmax_t range_end = 0;
    int status = 404;
    bool body_cached = false;
    bool body_cacheable = false;
};

struct H2StaticFileFastLookup {
    std::filesystem::path file_path;
    std::shared_ptr<const std::string> body;
    std::shared_ptr<const std::string> encoded_headers;
    std::shared_ptr<H2StaticFileBodyCacheSlot> body_cache_slot;
    uintmax_t content_length = 0;
    bool body_cached = false;
    bool body_cacheable = false;
};

class H2StaticFileCache;

struct H2StaticFileMount {
    std::string prefix;
    H2StaticFileConfig config;
    std::shared_ptr<H2StaticFileCache> cache;
};

H2StaticFileMount make_h2_static_file_mount(std::string prefix, H2StaticFileConfig config);

/**
 * @brief encode an HTTP/2 static file response header block.
 * @param status HTTP response status code.
 * @param headers Already materialized response headers, without `:status`.
 * @return Shared HPACK header block suitable for reuse by static file send paths.
 * @note The encoder is stateless/no-index, so the returned block is connection-independent.
 */
std::shared_ptr<const std::string> encode_h2_static_file_headers(
    int status,
    const std::vector<Http2HeaderField>& headers);

/**
 * @brief HTTP/2 static-file metadata and body cache.
 * @details Uses a shared lock-free copy-on-write snapshot for canonical entries and
 *          body cache slots across IO threads, fronted by a lightweight thread-local
 *          L1 path index with generation invalidation and stat-based TTL revalidation.
 */
class H2StaticFileCache {
public:
    explicit H2StaticFileCache(H2StaticFileConfig config);
    ~H2StaticFileCache();

    H2StaticFileCache(const H2StaticFileCache&) = delete;
    H2StaticFileCache& operator=(const H2StaticFileCache&) = delete;

    H2StaticFileLookup lookup(const H2StaticFileRequest& request);
    std::optional<H2StaticFileFastLookup> lookup_fast200(std::string_view request_path);

    struct Entry {
        std::filesystem::path file_path;
        std::string etag;
        std::string content_type;
        std::shared_ptr<const std::string> body;
        std::shared_ptr<const std::string> encoded_headers;
        std::shared_ptr<const std::string> encoded_headers_304;
        std::shared_ptr<H2StaticFileBodyCacheSlot> body_cache_slot;
        std::vector<Http2HeaderField> headers;
        uint64_t inode = 0;
        uintmax_t file_size = 0;
        std::time_t last_modified = 0;
        long mtime_nsec = 0;
        mutable std::atomic<int64_t> validated_at_ns{0};
        mutable std::atomic<bool> invalidated{false};
        bool body_cached = false;
        bool body_cacheable = false;
    };

    template <typename Value>
    class BoundedLruMap {
    public:
        struct StrViewHash {
            using is_transparent = void;
            size_t operator()(std::string_view sv) const noexcept {
                return std::hash<std::string_view>{}(sv);
            }
        };

        using ListType = std::list<std::pair<std::string, Value>>;
        using Iterator = typename ListType::iterator;

        Value* find(std::string_view key) noexcept {
            auto it = m_index.find(key);
            if (it == m_index.end()) {
                return nullptr;
            }
            m_order.splice(m_order.end(), m_order, it->second);
            return &it->second->second;
        }

        void put(std::string_view key, Value value, size_t max_entries) {
            if (max_entries == 0) {
                return;
            }
            if (auto it = m_index.find(key); it != m_index.end()) {
                it->second->second = std::move(value);
                m_order.splice(m_order.end(), m_order, it->second);
                return;
            }
            while (m_index.size() >= max_entries && !m_order.empty()) {
                m_index.erase(std::string_view(m_order.front().first));
                m_order.pop_front();
            }
            m_order.emplace_back(std::string(key), std::move(value));
            auto node_it = std::prev(m_order.end());
            m_index.emplace(std::string_view(node_it->first), node_it);
        }

        void erase(std::string_view key) noexcept {
            auto it = m_index.find(key);
            if (it == m_index.end()) {
                return;
            }
            auto list_it = it->second;
            m_index.erase(it);
            m_order.erase(list_it);
        }

        template <typename Pred>
        void erase_if(Pred&& pred) {
            for (auto it = m_order.begin(); it != m_order.end();) {
                if (pred(it->first, it->second)) {
                    m_index.erase(std::string_view(it->first));
                    it = m_order.erase(it);
                } else {
                    ++it;
                }
            }
        }

    private:
        ListType m_order;
        std::unordered_map<std::string_view, Iterator, StrViewHash, std::equal_to<>> m_index;
    };

private:
    struct TransparentStringHash {
        using is_transparent = void;
        size_t operator()(std::string_view sv) const noexcept {
            return std::hash<std::string_view>{}(sv);
        }
    };

    class AtomicSpinLock {
    public:
        void lock() noexcept {
            while (m_flag.test_and_set(std::memory_order_acquire)) {
                while (m_flag.test(std::memory_order_relaxed)) {
#if defined(__x86_64__) || defined(__i386__)
                    __builtin_ia32_pause();
#endif
                }
            }
        }

        void unlock() noexcept {
            m_flag.clear(std::memory_order_release);
        }

    private:
        std::atomic_flag m_flag = ATOMIC_FLAG_INIT;
    };

    class SpinLockGuard {
    public:
        explicit SpinLockGuard(AtomicSpinLock& lock) noexcept : m_lock(lock) { m_lock.lock(); }
        ~SpinLockGuard() { m_lock.unlock(); }
        SpinLockGuard(const SpinLockGuard&) = delete;
        SpinLockGuard& operator=(const SpinLockGuard&) = delete;

    private:
        AtomicSpinLock& m_lock;
    };

    struct SharedStore {
        BoundedLruMap<std::shared_ptr<const Entry>> request_path_cache;
        BoundedLruMap<std::shared_ptr<const Entry>> entries;
        BoundedLruMap<int64_t> negative_paths;
    };

    // 返回当前请求命中的共享缓存项指针（热路径仅命中线程本地 L1 索引，无锁且不复制 body）。
    const Entry* find_or_load_entry(std::string_view request_path);
    std::shared_ptr<const Entry> revalidate_entry(std::string_view cache_path,
                                                  const std::shared_ptr<const Entry>& entry,
                                                  int64_t now_ns);
    std::shared_ptr<const Entry> publish_entry(std::string_view cache_path,
                                               const std::string& canonical_key,
                                               std::shared_ptr<const Entry> candidate,
                                               bool force_replace);
    void publish_negative(std::string_view cache_path,
                          const std::string* remove_canonical_key,
                          int64_t expire_at_ns);
    std::filesystem::path normalize_request_path(std::string_view request_path) const;
    bool is_inside_root(const std::filesystem::path& path) const;
    H2StaticFileLookup make_not_found() const;
    H2StaticFileLookup make_lookup(const Entry& entry, int status) const;
    std::shared_ptr<const Entry> build_entry_from_stat(const std::filesystem::path& file_path,
                                                       const struct stat& st,
                                                       int64_t now_ns) const;
    std::shared_ptr<const Entry> load_entry(const std::filesystem::path& file_path,
                                            int64_t now_ns) const;

    H2StaticFileConfig m_config;
    std::filesystem::path m_root;
    uint64_t m_cache_id = 0;
    std::shared_ptr<std::atomic<bool>> m_alive;
    mutable AtomicSpinLock m_store_lock;
    SharedStore m_store;
};

} // namespace galay::http2

#endif // GALAY_HTTP2_SERVER_H2_STATIC_FILE_H
