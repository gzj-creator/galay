/**
 * @file rate_limiter.hpp
 * @brief 限流器集合
 * @author galay-utils
 * @version 1.0.0
 *
 * @details 提供四种限流器实现：计数信号量、令牌桶、滑动窗口和漏桶。
 *          所有限流器均为无锁非阻塞 API，失败时 try_acquire() 返回 false。
 */

#ifndef GALAY_UTILS_RATE_LIMITER_HPP
#define GALAY_UTILS_RATE_LIMITER_HPP

#include "../common/cache_line.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <thread>

#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(__x86_64__) || defined(__i386__)
#include <emmintrin.h>
#endif

namespace galay::utils {

namespace detail {

inline constexpr int64_t kRateLimiterPrecision = 1000000;
inline constexpr int64_t kNsPerSecond = 1000000000LL;
inline constexpr int64_t kMaxRateDurationNs = std::numeric_limits<int64_t>::max() / 4;

static_assert(std::atomic<size_t>::is_always_lock_free,
    "Rate limiter requires lock-free size_t atomics.");
static_assert(std::atomic<int64_t>::is_always_lock_free,
    "Rate limiter requires lock-free int64_t atomics.");
static_assert(std::atomic<uint64_t>::is_always_lock_free,
    "Rate limiter requires lock-free uint64_t atomics.");

inline void rate_limiter_cpu_pause() noexcept {
#if defined(_MSC_VER)
    YieldProcessor();
#elif defined(__x86_64__) || defined(__i386__)
    _mm_pause();
#elif defined(__APPLE__) && defined(__aarch64__)
    __asm__ __volatile__("isb" ::: "memory");
#elif defined(__aarch64__) || defined(__arm__)
    __asm__ __volatile__("yield" ::: "memory");
#endif
}

inline int64_t saturating_add_ns(int64_t a, int64_t b) noexcept {
    if (b > 0 && a > std::numeric_limits<int64_t>::max() - b) {
        return std::numeric_limits<int64_t>::max();
    }
    if (b < 0 && a < std::numeric_limits<int64_t>::min() - b) {
        return std::numeric_limits<int64_t>::min();
    }
    return a + b;
}

inline int64_t saturating_mul_cost(size_t count, int64_t unit_cost_ns) noexcept {
    if (count == 0 || unit_cost_ns <= 0) {
        return 0;
    }
    const __int128 prod = static_cast<__int128>(count) * static_cast<__int128>(unit_cost_ns);
    if (prod >= static_cast<__int128>(kMaxRateDurationNs)) {
        return kMaxRateDurationNs;
    }
    return static_cast<int64_t>(prod);
}

inline int64_t to_rate_limiter_units(size_t value) noexcept {
    constexpr size_t max_whole_units =
        static_cast<size_t>(std::numeric_limits<int64_t>::max() / kRateLimiterPrecision);
    if (value > max_whole_units) {
        return std::numeric_limits<int64_t>::max();
    }
    return static_cast<int64_t>(value) * kRateLimiterPrecision;
}

inline int64_t to_rate_limiter_units(double value) noexcept {
    if (!(value > 0.0)) {
        return 0;
    }

    const double scaled = value * static_cast<double>(kRateLimiterPrecision);
    if (scaled >= static_cast<double>(std::numeric_limits<int64_t>::max())) {
        return std::numeric_limits<int64_t>::max();
    }
    return static_cast<int64_t>(scaled);
}

inline size_t from_rate_limiter_units(int64_t units) noexcept {
    if (units <= 0) {
        return 0;
    }
    return static_cast<size_t>(units / kRateLimiterPrecision);
}

inline int64_t steady_now_ns() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

inline int64_t non_negative_duration_ns(std::chrono::milliseconds duration) noexcept {
    if (duration <= std::chrono::milliseconds::zero()) {
        return 0;
    }
    constexpr auto max_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::nanoseconds(kMaxRateDurationNs));
    if (duration >= max_ms) {
        return kMaxRateDurationNs;
    }
    return std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
}

inline int64_t units_to_ns_ceil(int64_t units, int64_t rate_units) noexcept {
    if (units <= 0 || rate_units <= 0) {
        return 0;
    }
    const __int128 num = static_cast<__int128>(units) * static_cast<__int128>(kNsPerSecond);
    const __int128 res = (num + static_cast<__int128>(rate_units) - 1) / static_cast<__int128>(rate_units);
    if (res >= static_cast<__int128>(kMaxRateDurationNs)) {
        return kMaxRateDurationNs;
    }
    return static_cast<int64_t>(res);
}

inline int64_t ns_to_units_floor_by_cost(int64_t duration_ns, int64_t unit_cost_ns) noexcept {
    if (duration_ns <= 0 || unit_cost_ns <= 0) {
        return 0;
    }
    const __int128 num = static_cast<__int128>(duration_ns) * static_cast<__int128>(kRateLimiterPrecision);
    const __int128 res = num / static_cast<__int128>(unit_cost_ns);
    if (res >= static_cast<__int128>(std::numeric_limits<int64_t>::max())) {
        return std::numeric_limits<int64_t>::max();
    }
    return static_cast<int64_t>(res);
}

} // namespace detail

/**
 * @note 本模块不提供协程 awaitable。限流器仅暴露同步非阻塞的 try_acquire() API，
 *       可在协程调度线程上快速判定；需要挂起、唤醒、重试或超时时由上层运行时适配。
 */

/**
 * @brief 无锁计数信号量（非阻塞获取）
 * @details 使用原子计数器实现许可的获取和释放，不阻塞调用线程。
 */
class CountingSemaphore {
public:
    explicit CountingSemaphore(size_t initial = 0)
        : m_count(initial) {}

    /**
     * @brief 非阻塞尝试获取许可
     * @param count 请求的许可数量
     * @return 成功获取返回 true，否则返回 false
     */
    bool try_acquire(size_t count = 1) {
        size_t current = m_count.load(std::memory_order_acquire);
        while (current >= count) {
            if (m_count.compare_exchange_weak(current, current - count,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                return true;
            }
        }
        return false;
    }

    /**
     * @brief 释放许可
     * @param count 释放的许可数量
     * @return 无返回值
     */
    void release(size_t count = 1) {
        m_count.fetch_add(count, std::memory_order_release);
    }

    /**
     * @brief 获取当前可用许可数量
     * @return 当前许可数量
     */
    size_t available() const {
        return m_count.load(std::memory_order_acquire);
    }

private:
    alignas(kCacheLineSize) std::atomic<size_t> m_count;
};

/**
 * @brief 非阻塞令牌桶限流器
 * @details 采用单原子纯整数 GCRA（理论到达时间）算法实现单次 CAS 扣减，
 *          零浮点热路径运算；rate == 0 时退化为纯计数单次 CAS（零时钟系统调用）。
 *          配置字段通过无锁顺序快照读取，避免并发 set_rate/set_capacity 撕裂读。
 */
class TokenBucketLimiter {
public:
    TokenBucketLimiter(double rate, size_t capacity)
        : m_rate_units(detail::to_rate_limiter_units(rate))
        , m_capacity(capacity)
        , m_capacity_units(detail::to_rate_limiter_units(capacity))
        , m_unit_cost_ns(compute_unit_cost_ns(detail::to_rate_limiter_units(rate)))
        , m_burst_ns(compute_burst_ns(capacity, compute_unit_cost_ns(detail::to_rate_limiter_units(rate))))
        , m_tokens(detail::to_rate_limiter_units(capacity))
        , m_tat_ns(detail::steady_now_ns()) {}

    /**
     * @brief 非阻塞尝试消费令牌
     * @param tokens 请求的令牌数量
     * @return 令牌充足返回 true，否则返回 false
     */
    bool try_acquire(size_t tokens = 1) {
        if (tokens == 0) {
            return true;
        }

        const ConfigSnapshot cfg = load_config();
        if (tokens > cfg.capacity) {
            return false;
        }

        const int64_t needed_units = detail::to_rate_limiter_units(tokens);
        if (cfg.rate_units <= 0) {
            int64_t current = m_tokens.load(std::memory_order_acquire);
            while (current >= needed_units) {
                if (m_tokens.compare_exchange_weak(current, current - needed_units,
                        std::memory_order_acq_rel, std::memory_order_acquire)) {
                    return true;
                }
            }
            return false;
        }

        const int64_t cost_ns = (tokens == 1)
            ? cfg.unit_cost_ns
            : detail::saturating_mul_cost(tokens, cfg.unit_cost_ns);
        if (cost_ns > cfg.burst_ns) {
            return false;
        }

        const int64_t now = detail::steady_now_ns();
        const int64_t max_tat = detail::saturating_add_ns(now, cfg.burst_ns);
        int64_t tat = m_tat_ns.load(std::memory_order_relaxed);
        for (;;) {
            const int64_t base = tat > now ? tat : now;
            const int64_t next_tat = detail::saturating_add_ns(base, cost_ns);
            if (next_tat > max_tat) {
                return false;
            }
            if (m_tat_ns.compare_exchange_weak(tat, next_tat,
                    std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return true;
            }
        }
    }

    /**
     * @brief 获取当前可用令牌数
     * @return 令牌数量（浮点值）
     */
    double available_tokens() const {
        const ConfigSnapshot cfg = load_config();
        if (cfg.rate_units <= 0) {
            return static_cast<double>(m_tokens.load(std::memory_order_acquire)) /
                detail::kRateLimiterPrecision;
        }
        if (cfg.capacity == 0 || cfg.burst_ns <= 0) {
            return 0.0;
        }
        const int64_t now = detail::steady_now_ns();
        const int64_t tat = m_tat_ns.load(std::memory_order_acquire);
        const int64_t deficit_ns = tat > now ? (tat - now) : 0;
        if (deficit_ns >= cfg.burst_ns) {
            return 0.0;
        }
        const int64_t avail_units = detail::ns_to_units_floor_by_cost(
            cfg.burst_ns - deficit_ns, cfg.unit_cost_ns);
        return static_cast<double>(std::min(cfg.cap_units, avail_units)) /
            detail::kRateLimiterPrecision;
    }

    /**
     * @brief 设置令牌填充速率
     * @param rate 每秒填充的令牌数
     * @return 无返回值
     */
    void set_rate(double rate) {
        ConfigWriteGuard guard(m_config_write_lock);
        const ConfigSnapshot old_cfg = load_config_relaxed();
        const int64_t now = detail::steady_now_ns();

        int64_t avail_units = 0;
        if (old_cfg.rate_units <= 0) {
            avail_units = std::clamp<int64_t>(
                m_tokens.load(std::memory_order_acquire), 0, old_cfg.cap_units);
        } else if (old_cfg.burst_ns > 0) {
            const int64_t tat = m_tat_ns.load(std::memory_order_acquire);
            const int64_t deficit_ns = tat > now ? (tat - now) : 0;
            avail_units = deficit_ns >= old_cfg.burst_ns
                ? 0
                : std::min(old_cfg.cap_units,
                           detail::ns_to_units_floor_by_cost(
                               old_cfg.burst_ns - deficit_ns, old_cfg.unit_cost_ns));
        }

        const int64_t new_rate = detail::to_rate_limiter_units(rate);
        const int64_t new_unit_cost = compute_unit_cost_ns(new_rate);
        const int64_t new_burst_ns = compute_burst_ns(old_cfg.capacity, new_unit_cost);

        if (new_rate <= 0) {
            m_tokens.store(avail_units, std::memory_order_release);
        } else {
            const int64_t deficit_units = std::max<int64_t>(0, old_cfg.cap_units - avail_units);
            const int64_t deficit_ns = compute_deficit_ns(deficit_units, new_unit_cost);
            m_tat_ns.store(detail::saturating_add_ns(now, deficit_ns), std::memory_order_release);
        }

        publish_config(ConfigSnapshot{
            new_rate,
            old_cfg.capacity,
            old_cfg.cap_units,
            new_unit_cost,
            new_burst_ns,
        });
    }

    /**
     * @brief 设置桶容量并裁剪当前令牌数
     * @param capacity 最大令牌数量
     * @return 无返回值
     */
    void set_capacity(size_t capacity) {
        ConfigWriteGuard guard(m_config_write_lock);
        const ConfigSnapshot old_cfg = load_config_relaxed();
        const int64_t new_cap = detail::to_rate_limiter_units(capacity);

        if (old_cfg.rate_units <= 0) {
            publish_config(ConfigSnapshot{
                old_cfg.rate_units,
                capacity,
                new_cap,
                0,
                0,
            });
            int64_t current = m_tokens.load(std::memory_order_acquire);
            while (current > new_cap) {
                if (m_tokens.compare_exchange_weak(current, new_cap,
                        std::memory_order_acq_rel, std::memory_order_acquire)) {
                    break;
                }
            }
            return;
        }

        const int64_t now = detail::steady_now_ns();
        const int64_t tat = m_tat_ns.load(std::memory_order_acquire);
        const int64_t deficit_ns = tat > now ? (tat - now) : 0;
        const int64_t old_avail = (old_cfg.burst_ns <= 0 || deficit_ns >= old_cfg.burst_ns)
            ? 0
            : std::min(old_cfg.cap_units,
                       detail::ns_to_units_floor_by_cost(
                           old_cfg.burst_ns - deficit_ns, old_cfg.unit_cost_ns));
        const int64_t clamped_avail = std::min(old_avail, new_cap);
        const int64_t new_deficit_ns = compute_deficit_ns(
            std::max<int64_t>(0, new_cap - clamped_avail), old_cfg.unit_cost_ns);
        const int64_t new_burst_ns = compute_burst_ns(capacity, old_cfg.unit_cost_ns);

        m_tat_ns.store(detail::saturating_add_ns(now, new_deficit_ns), std::memory_order_release);
        publish_config(ConfigSnapshot{
            old_cfg.rate_units,
            capacity,
            new_cap,
            old_cfg.unit_cost_ns,
            new_burst_ns,
        });
    }

    /**
     * @brief 获取配置的填充速率
     * @return 每秒令牌数
     */
    double rate() const {
        return static_cast<double>(load_config().rate_units) /
            detail::kRateLimiterPrecision;
    }

    /**
     * @brief 获取配置的桶容量
     * @return 最大令牌数量
     */
    size_t capacity() const {
        return load_config().capacity;
    }

private:
    struct ConfigSnapshot {
        int64_t rate_units = 0;
        size_t capacity = 0;
        int64_t cap_units = 0;
        int64_t unit_cost_ns = 0;
        int64_t burst_ns = 0;
    };

    class ConfigWriteGuard {
    public:
        explicit ConfigWriteGuard(std::atomic_flag& flag) noexcept : m_flag(flag) {
            uint32_t spins = 0;
            while (m_flag.test_and_set(std::memory_order_acquire)) {
                detail::rate_limiter_cpu_pause();
                if ((++spins & 0x3fU) == 0U) {
                    std::this_thread::yield();
                }
            }
        }
        ~ConfigWriteGuard() {
            m_flag.clear(std::memory_order_release);
        }
        ConfigWriteGuard(const ConfigWriteGuard&) = delete;
        ConfigWriteGuard& operator=(const ConfigWriteGuard&) = delete;

    private:
        std::atomic_flag& m_flag;
    };

    static int64_t compute_unit_cost_ns(int64_t rate_units) noexcept {
        return rate_units > 0
            ? detail::units_to_ns_ceil(detail::to_rate_limiter_units(static_cast<size_t>(1)), rate_units)
            : 0;
    }

    static int64_t compute_burst_ns(size_t capacity, int64_t unit_cost_ns) noexcept {
        return detail::saturating_mul_cost(capacity, unit_cost_ns);
    }

    static int64_t compute_deficit_ns(int64_t deficit_units, int64_t unit_cost_ns) noexcept {
        if (deficit_units <= 0 || unit_cost_ns <= 0) {
            return 0;
        }
        const __int128 num = static_cast<__int128>(deficit_units) * static_cast<__int128>(unit_cost_ns);
        const __int128 res = (num + detail::kRateLimiterPrecision - 1) / detail::kRateLimiterPrecision;
        if (res >= static_cast<__int128>(detail::kMaxRateDurationNs)) {
            return detail::kMaxRateDurationNs;
        }
        return static_cast<int64_t>(res);
    }

    ConfigSnapshot load_config_relaxed() const noexcept {
        return ConfigSnapshot{
            m_rate_units.load(std::memory_order_relaxed),
            m_capacity.load(std::memory_order_relaxed),
            m_capacity_units.load(std::memory_order_relaxed),
            m_unit_cost_ns.load(std::memory_order_relaxed),
            m_burst_ns.load(std::memory_order_relaxed),
        };
    }

    ConfigSnapshot load_config() const noexcept {
        for (;;) {
            const uint64_t seq1 = m_config_seq.load(std::memory_order_acquire);
            if ((seq1 & 1ULL) != 0ULL) {
                detail::rate_limiter_cpu_pause();
                continue;
            }
            const ConfigSnapshot snap = load_config_relaxed();
            std::atomic_thread_fence(std::memory_order_acquire);
            const uint64_t seq2 = m_config_seq.load(std::memory_order_relaxed);
            if (seq1 == seq2) {
                return snap;
            }
        }
    }

    void publish_config(const ConfigSnapshot& next) noexcept {
        const uint64_t seq = m_config_seq.load(std::memory_order_relaxed);
        m_config_seq.store(seq + 1, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_release);
        m_rate_units.store(next.rate_units, std::memory_order_relaxed);
        m_capacity.store(next.capacity, std::memory_order_relaxed);
        m_capacity_units.store(next.cap_units, std::memory_order_relaxed);
        m_unit_cost_ns.store(next.unit_cost_ns, std::memory_order_relaxed);
        m_burst_ns.store(next.burst_ns, std::memory_order_relaxed);
        m_config_seq.store(seq + 2, std::memory_order_release);
    }

    alignas(kCacheLineSize) std::atomic<uint64_t> m_config_seq{0};
    std::atomic_flag m_config_write_lock = ATOMIC_FLAG_INIT;
    std::atomic<int64_t> m_rate_units;
    std::atomic<size_t> m_capacity;
    std::atomic<int64_t> m_capacity_units;
    std::atomic<int64_t> m_unit_cost_ns;
    std::atomic<int64_t> m_burst_ns;
    alignas(kCacheLineSize) std::atomic<int64_t> m_tokens;
    alignas(kCacheLineSize) std::atomic<int64_t> m_tat_ns;
};

/**
 * @brief O(1) 无锁双窗口加权滑动窗口限流器
 * @details 使用 4 槽位乒乓原子计数（单原子打包窗口标签与计数），
 *          零堆内存分配、O(1) 判定时间，并在单窗口内提供精确并发上限控制。
 */
class SlidingWindowLimiter {
public:
    SlidingWindowLimiter(size_t maxRequests, std::chrono::milliseconds windowSize)
        : m_max_requests(maxRequests)
        , m_window_size(windowSize)
        , m_window_ns(detail::non_negative_duration_ns(windowSize))
        , m_epoch_ns(detail::steady_now_ns()) {}

    /**
     * @brief 非阻塞尝试记录一次请求
     * @return 允许请求返回 true，被限流返回 false
     */
    bool try_acquire() {
        return try_acquire_with_clock(detail::steady_now_ns);
    }

    /**
     * @brief 获取配置的请求限制
     * @return 窗口内最大请求数
     */
    size_t max_requests() const { return m_max_requests; }

    /**
     * @brief 获取配置的窗口大小
     * @return 滑动窗口时长
     */
    std::chrono::milliseconds window_size() const { return m_window_size; }

private:
    friend struct SlidingWindowLimiterTestAccess;

    template <typename Clock>
    bool try_acquire_with_clock(Clock now_ns) {
        if (m_max_requests == 0) {
            return false;
        }
        if (m_window_ns <= 0) {
            return true;
        }

        const auto elapsed_at = [this](int64_t now) {
            return now > m_epoch_ns ? now - m_epoch_ns : 0;
        };
        const int64_t elapsed = elapsed_at(now_ns());
        const uint64_t raw_win = static_cast<uint64_t>(elapsed / m_window_ns);
        const uint64_t cur_tag = window_tag(raw_win);
        const uint64_t prev_tag = raw_win > 0 ? window_tag(raw_win - 1) : 0;
        const uint64_t rem_ns = static_cast<uint64_t>(m_window_ns - (elapsed % m_window_ns));

        uint64_t prev_count = 0;
        if (prev_tag != 0) {
            const uint64_t prev_packed =
                m_slots[(raw_win - 1) & kSlotMask].packed.load(std::memory_order_acquire);
            if ((prev_packed >> kCountBits) == prev_tag) {
                prev_count = prev_packed & kCountMask;
            }
        }

        const uint64_t weighted_prev = prev_count == 0
            ? 0
            : static_cast<uint64_t>(
                (static_cast<unsigned __int128>(prev_count) * static_cast<unsigned __int128>(rem_ns)) /
                static_cast<unsigned __int128>(m_window_ns));

        auto& cur_slot = m_slots[raw_win & kSlotMask].packed;
        uint64_t observed = cur_slot.load(std::memory_order_acquire);
        for (;;) {
            const uint64_t observed_tag = observed >> kCountBits;
            // Recheck the clock after observing a different occupied generation.
            // A delayed caller must not replace a slot already reused by a later window.
            if (observed_tag != 0 && observed_tag != cur_tag &&
                static_cast<uint64_t>(elapsed_at(now_ns()) / m_window_ns) != raw_win) {
                return false;
            }
            const uint64_t cur_count = observed_tag == cur_tag ? (observed & kCountMask) : 0;
            if (weighted_prev + cur_count >= m_max_requests || cur_count >= kCountMask) {
                return false;
            }
            const uint64_t desired = (cur_tag << kCountBits) | (cur_count + 1);
            if (cur_slot.compare_exchange_weak(observed, desired,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                return true;
            }
        }
    }

    static constexpr unsigned kCountBits = 30;
    static constexpr uint64_t kCountMask = (uint64_t{1} << kCountBits) - 1;
    static constexpr uint64_t kMaxWindowTag = (uint64_t{1} << (64 - kCountBits)) - 1;
    static constexpr size_t kSlotCount = 4;
    static constexpr size_t kSlotMask = kSlotCount - 1;

    static constexpr uint64_t window_tag(uint64_t raw_win) noexcept {
        return (raw_win % kMaxWindowTag) + 1;
    }

    struct alignas(kCacheLineSize) WindowSlot {
        std::atomic<uint64_t> packed{0};
    };

    size_t m_max_requests;
    std::chrono::milliseconds m_window_size;
    int64_t m_window_ns;
    int64_t m_epoch_ns;
    std::array<WindowSlot, kSlotCount> m_slots{};
};

/**
 * @brief 非阻塞漏桶限流器
 * @details 采用单原子纯整数 GCRA 实现单次 CAS 判定；rate == 0 时退化为纯水量计数单次 CAS。
 */
class LeakyBucketLimiter {
public:
    LeakyBucketLimiter(double rate, size_t capacity)
        : m_rate_units(detail::to_rate_limiter_units(rate))
        , m_capacity(capacity)
        , m_capacity_units(detail::to_rate_limiter_units(capacity))
        , m_unit_cost_ns(m_rate_units > 0
            ? detail::units_to_ns_ceil(detail::to_rate_limiter_units(static_cast<size_t>(1)), m_rate_units)
            : 0)
        , m_burst_ns(detail::saturating_mul_cost(capacity, m_unit_cost_ns))
        , m_water(0)
        , m_tat_ns(detail::steady_now_ns()) {}

    /**
     * @brief 非阻塞尝试添加水量
     * @param amount 请求的水量
     * @return 容量允许返回 true，否则返回 false
     */
    bool try_acquire(size_t amount = 1) {
        if (amount == 0) {
            return true;
        }
        if (amount > m_capacity) {
            return false;
        }

        const int64_t requested = detail::to_rate_limiter_units(amount);
        if (m_rate_units <= 0) {
            int64_t current = m_water.load(std::memory_order_acquire);
            while (current <= m_capacity_units && requested <= m_capacity_units - current) {
                if (m_water.compare_exchange_weak(current, current + requested,
                        std::memory_order_acq_rel, std::memory_order_acquire)) {
                    return true;
                }
            }
            return false;
        }

        const int64_t cost_ns = (amount == 1)
            ? m_unit_cost_ns
            : detail::saturating_mul_cost(amount, m_unit_cost_ns);
        if (cost_ns > m_burst_ns) {
            return false;
        }

        const int64_t now = detail::steady_now_ns();
        const int64_t max_tat = detail::saturating_add_ns(now, m_burst_ns);
        int64_t tat = m_tat_ns.load(std::memory_order_relaxed);
        for (;;) {
            const int64_t base = tat > now ? tat : now;
            const int64_t next_tat = detail::saturating_add_ns(base, cost_ns);
            if (next_tat > max_tat) {
                return false;
            }
            if (m_tat_ns.compare_exchange_weak(tat, next_tat,
                    std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return true;
            }
        }
    }

    /**
     * @brief 获取当前桶内水量
     * @return 水量（浮点值）
     */
    double current_water() const {
        if (m_rate_units <= 0) {
            return static_cast<double>(m_water.load(std::memory_order_acquire)) /
                detail::kRateLimiterPrecision;
        }
        const int64_t now = detail::steady_now_ns();
        const int64_t tat = m_tat_ns.load(std::memory_order_acquire);
        if (tat <= now) {
            return 0.0;
        }
        const int64_t water_units = detail::ns_to_units_floor_by_cost(tat - now, m_unit_cost_ns);
        return static_cast<double>(std::min(m_capacity_units, water_units)) /
            detail::kRateLimiterPrecision;
    }

    /**
     * @brief 获取配置的漏水速率
     * @return 每秒漏水单位数
     */
    double rate() const {
        return static_cast<double>(m_rate_units) / detail::kRateLimiterPrecision;
    }

    /**
     * @brief 获取配置的桶容量
     * @return 最大水量
     */
    size_t capacity() const {
        return m_capacity;
    }

private:
    int64_t m_rate_units;
    size_t m_capacity;
    int64_t m_capacity_units;
    int64_t m_unit_cost_ns;
    int64_t m_burst_ns;
    alignas(kCacheLineSize) std::atomic<int64_t> m_water;
    alignas(kCacheLineSize) std::atomic<int64_t> m_tat_ns;
};

} // namespace galay::utils

#endif // GALAY_UTILS_RATE_LIMITER_HPP
