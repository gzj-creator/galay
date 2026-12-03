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

inline int64_t to_rate_limiter_units(size_t value) noexcept {
    constexpr size_t maxWholeUnits =
        static_cast<size_t>(std::numeric_limits<int64_t>::max() / kRateLimiterPrecision);
    if (value > maxWholeUnits) {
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

inline int64_t units_to_ns_floor(int64_t units, int64_t rate_units) noexcept {
    if (units <= 0 || rate_units <= 0) {
        return 0;
    }
    const __int128 num = static_cast<__int128>(units) * static_cast<__int128>(kNsPerSecond);
    const __int128 res = num / static_cast<__int128>(rate_units);
    if (res >= static_cast<__int128>(kMaxRateDurationNs)) {
        return kMaxRateDurationNs;
    }
    return static_cast<int64_t>(res);
}

inline int64_t ns_to_units_floor(int64_t duration_ns, int64_t rate_units) noexcept {
    if (duration_ns <= 0 || rate_units <= 0) {
        return 0;
    }
    const __int128 num = static_cast<__int128>(duration_ns) * static_cast<__int128>(rate_units);
    const __int128 res = num / static_cast<__int128>(kNsPerSecond);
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
 */
class TokenBucketLimiter {
public:
    TokenBucketLimiter(double rate, size_t capacity)
        : m_rate_units(detail::to_rate_limiter_units(rate))
        , m_capacity_units(detail::to_rate_limiter_units(capacity))
        , m_unit_cost_ns(compute_unit_cost_ns(m_rate_units.load(std::memory_order_relaxed)))
        , m_burst_ns(compute_burst_ns(m_capacity_units.load(std::memory_order_relaxed),
                                      m_rate_units.load(std::memory_order_relaxed)))
        , m_tokens(detail::to_rate_limiter_units(capacity))
        , m_tat_ns(detail::steady_now_ns()) {}

    /**
     * @brief 非阻塞尝试消费令牌
     * @param tokens 请求的令牌数量
     * @return 令牌充足返回 true，否则返回 false
     */
    bool try_acquire(size_t tokens = 1) {
        const int64_t needed_units = detail::to_rate_limiter_units(tokens);
        if (needed_units == 0) {
            return true;
        }

        const int64_t rate_units = m_rate_units.load(std::memory_order_acquire);
        if (rate_units <= 0) {
            int64_t current = m_tokens.load(std::memory_order_acquire);
            while (current >= needed_units) {
                if (m_tokens.compare_exchange_weak(current, current - needed_units,
                        std::memory_order_acq_rel, std::memory_order_acquire)) {
                    return true;
                }
            }
            return false;
        }

        const int64_t cap_units = m_capacity_units.load(std::memory_order_acquire);
        if (needed_units > cap_units) {
            return false;
        }

        const int64_t cost_ns = (tokens == 1)
            ? m_unit_cost_ns.load(std::memory_order_acquire)
            : detail::units_to_ns_ceil(needed_units, rate_units);
        const int64_t burst_ns = m_burst_ns.load(std::memory_order_acquire);
        if (cost_ns > burst_ns) {
            return false;
        }

        const int64_t now = detail::steady_now_ns();
        int64_t tat = m_tat_ns.load(std::memory_order_relaxed);
        for (;;) {
            const int64_t base = tat > now ? tat : now;
            const int64_t next_tat = base + cost_ns;
            if (next_tat - now > burst_ns) {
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
        const int64_t rate_units = m_rate_units.load(std::memory_order_acquire);
        if (rate_units <= 0) {
            return static_cast<double>(m_tokens.load(std::memory_order_acquire)) /
                detail::kRateLimiterPrecision;
        }
        const int64_t cap_units = m_capacity_units.load(std::memory_order_acquire);
        const int64_t burst_ns = detail::units_to_ns_floor(cap_units, rate_units);
        const int64_t now = detail::steady_now_ns();
        const int64_t tat = m_tat_ns.load(std::memory_order_acquire);
        const int64_t deficit_ns = tat > now ? (tat - now) : 0;
        if (deficit_ns >= burst_ns) {
            return 0.0;
        }
        const int64_t avail_units = detail::ns_to_units_floor(burst_ns - deficit_ns, rate_units);
        return static_cast<double>(std::min(cap_units, avail_units)) /
            detail::kRateLimiterPrecision;
    }

    /**
     * @brief 设置令牌填充速率
     * @param rate 每秒填充的令牌数
     * @return 无返回值
     */
    void set_rate(double rate) {
        const int64_t old_rate = m_rate_units.load(std::memory_order_acquire);
        const int64_t cap_units = m_capacity_units.load(std::memory_order_acquire);
        const int64_t now = detail::steady_now_ns();

        int64_t avail_units = 0;
        if (old_rate <= 0) {
            avail_units = std::clamp<int64_t>(m_tokens.load(std::memory_order_acquire), 0, cap_units);
        } else {
            const int64_t old_burst_ns = detail::units_to_ns_floor(cap_units, old_rate);
            const int64_t tat = m_tat_ns.load(std::memory_order_acquire);
            const int64_t deficit_ns = tat > now ? (tat - now) : 0;
            avail_units = deficit_ns >= old_burst_ns
                ? 0
                : std::min(cap_units, detail::ns_to_units_floor(old_burst_ns - deficit_ns, old_rate));
        }

        const int64_t new_rate = detail::to_rate_limiter_units(rate);
        if (new_rate <= 0) {
            m_tokens.store(avail_units, std::memory_order_release);
        } else {
            const int64_t deficit_units = std::max<int64_t>(0, cap_units - avail_units);
            m_tat_ns.store(now + detail::units_to_ns_ceil(deficit_units, new_rate),
                           std::memory_order_release);
        }
        m_unit_cost_ns.store(compute_unit_cost_ns(new_rate), std::memory_order_release);
        m_burst_ns.store(compute_burst_ns(cap_units, new_rate), std::memory_order_release);
        m_rate_units.store(new_rate, std::memory_order_release);
    }

    /**
     * @brief 设置桶容量并裁剪当前令牌数
     * @param capacity 最大令牌数量
     * @return 无返回值
     */
    void set_capacity(size_t capacity) {
        const int64_t old_cap = m_capacity_units.load(std::memory_order_acquire);
        const int64_t new_cap = detail::to_rate_limiter_units(capacity);
        const int64_t rate_units = m_rate_units.load(std::memory_order_acquire);

        if (rate_units <= 0) {
            m_capacity_units.store(new_cap, std::memory_order_release);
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
        const int64_t old_burst_ns = detail::units_to_ns_floor(old_cap, rate_units);
        const int64_t tat = m_tat_ns.load(std::memory_order_acquire);
        const int64_t deficit_ns = tat > now ? (tat - now) : 0;
        const int64_t old_avail = deficit_ns >= old_burst_ns
            ? 0
            : std::min(old_cap, detail::ns_to_units_floor(old_burst_ns - deficit_ns, rate_units));
        const int64_t clamped_avail = std::min(old_avail, new_cap);
        const int64_t new_deficit_ns = detail::units_to_ns_ceil(
            std::max<int64_t>(0, new_cap - clamped_avail), rate_units);

        m_burst_ns.store(compute_burst_ns(new_cap, rate_units), std::memory_order_release);
        m_capacity_units.store(new_cap, std::memory_order_release);
        m_tat_ns.store(now + new_deficit_ns, std::memory_order_release);
    }

    /**
     * @brief 获取配置的填充速率
     * @return 每秒令牌数
     */
    double rate() const {
        return static_cast<double>(m_rate_units.load(std::memory_order_acquire)) /
            detail::kRateLimiterPrecision;
    }

    /**
     * @brief 获取配置的桶容量
     * @return 最大令牌数量
     */
    size_t capacity() const {
        return detail::from_rate_limiter_units(m_capacity_units.load(std::memory_order_acquire));
    }

private:
    static int64_t compute_unit_cost_ns(int64_t rate_units) noexcept {
        return rate_units > 0
            ? detail::units_to_ns_ceil(detail::to_rate_limiter_units(static_cast<size_t>(1)), rate_units)
            : 0;
    }

    static int64_t compute_burst_ns(int64_t cap_units, int64_t rate_units) noexcept {
        return rate_units > 0 ? detail::units_to_ns_floor(cap_units, rate_units) : 0;
    }

    alignas(kCacheLineSize) std::atomic<int64_t> m_rate_units;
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
        if (m_max_requests == 0) {
            return false;
        }
        if (m_window_ns <= 0) {
            return true;
        }

        const int64_t now = detail::steady_now_ns();
        const int64_t elapsed = now > m_epoch_ns ? (now - m_epoch_ns) : 0;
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
            const uint64_t cur_count =
                ((observed >> kCountBits) == cur_tag) ? (observed & kCountMask) : 0;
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
        , m_capacity_units(detail::to_rate_limiter_units(capacity))
        , m_water(0)
        , m_tat_ns(detail::steady_now_ns()) {}

    /**
     * @brief 非阻塞尝试添加水量
     * @param amount 请求的水量
     * @return 容量允许返回 true，否则返回 false
     */
    bool try_acquire(size_t amount = 1) {
        const int64_t requested = detail::to_rate_limiter_units(amount);
        if (requested == 0) {
            return true;
        }

        const int64_t rate_units = m_rate_units.load(std::memory_order_acquire);
        const int64_t max_water = m_capacity_units.load(std::memory_order_acquire);
        if (rate_units <= 0) {
            int64_t current = m_water.load(std::memory_order_acquire);
            while (current <= max_water && requested <= max_water - current) {
                if (m_water.compare_exchange_weak(current, current + requested,
                        std::memory_order_acq_rel, std::memory_order_acquire)) {
                    return true;
                }
            }
            return false;
        }

        if (requested > max_water) {
            return false;
        }

        const int64_t cost_ns = detail::units_to_ns_ceil(requested, rate_units);
        const int64_t burst_ns = detail::units_to_ns_floor(max_water, rate_units);
        if (cost_ns > burst_ns) {
            return false;
        }

        const int64_t now = detail::steady_now_ns();
        int64_t tat = m_tat_ns.load(std::memory_order_relaxed);
        for (;;) {
            const int64_t base = tat > now ? tat : now;
            const int64_t next_tat = base + cost_ns;
            if (next_tat - now > burst_ns) {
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
        const int64_t rate_units = m_rate_units.load(std::memory_order_acquire);
        if (rate_units <= 0) {
            return static_cast<double>(m_water.load(std::memory_order_acquire)) /
                detail::kRateLimiterPrecision;
        }
        const int64_t max_water = m_capacity_units.load(std::memory_order_acquire);
        const int64_t now = detail::steady_now_ns();
        const int64_t tat = m_tat_ns.load(std::memory_order_acquire);
        if (tat <= now) {
            return 0.0;
        }
        const int64_t water_units = detail::ns_to_units_floor(tat - now, rate_units);
        return static_cast<double>(std::min(max_water, water_units)) /
            detail::kRateLimiterPrecision;
    }

    /**
     * @brief 获取配置的漏水速率
     * @return 每秒漏水单位数
     */
    double rate() const {
        return static_cast<double>(m_rate_units.load(std::memory_order_acquire)) /
            detail::kRateLimiterPrecision;
    }

    /**
     * @brief 获取配置的桶容量
     * @return 最大水量
     */
    size_t capacity() const {
        return detail::from_rate_limiter_units(m_capacity_units.load(std::memory_order_acquire));
    }

private:
    alignas(kCacheLineSize) std::atomic<int64_t> m_rate_units;
    std::atomic<int64_t> m_capacity_units;
    alignas(kCacheLineSize) std::atomic<int64_t> m_water;
    alignas(kCacheLineSize) std::atomic<int64_t> m_tat_ns;
};

} // namespace galay::utils

#endif // GALAY_UTILS_RATE_LIMITER_HPP
