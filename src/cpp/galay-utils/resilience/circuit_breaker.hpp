/**
 * @file circuit_breaker.hpp
 * @brief 无锁熔断器实现
 * @author galay-utils
 * @version 1.0.0
 *
 * @details 使用单 64 位原子打包字 `{state, epoch, in_flight, count}` 实现无锁状态转换，
 *          适合高并发场景和协程环境。支持 Closed -> Open -> HalfOpen 状态转换和带降级的执行模式。
 */

#ifndef GALAY_UTILS_CIRCUIT_BREAKER_HPP
#define GALAY_UTILS_CIRCUIT_BREAKER_HPP

#include "../common/cache_line.hpp"
#include "../common/defn.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <expected>
#include <functional>
#include <limits>
#include <optional>
#include <type_traits>
#include <utility>

namespace galay::utils {

/// 熔断器状态枚举
enum class CircuitState : int { Closed = 0, Open = 1, HalfOpen = 2 };

/// 熔断器自身产生的错误类型
enum class CircuitBreakerError { kOpen };

/**
 * @brief 熔断器执行接口接受的 expected-like 结果类型
 * @details 结果类型需要提供 value_type、error_type 和 has_value()，可直接适配
 *          std::expected<T, E>。execute() 在熔断打开时会构造 CircuitBreakerError::kOpen，
 *          因此其 error_type 还需要能从 CircuitBreakerError 构造。
 */
template<typename T>
concept CircuitBreakerExpected =
    !std::is_reference_v<T> &&
    requires(const std::remove_cvref_t<T>& result) {
        typename std::remove_cvref_t<T>::value_type;
        typename std::remove_cvref_t<T>::error_type;
        { result.has_value() } -> std::convertible_to<bool>;
    };

namespace detail {

template<typename T>
concept CircuitBreakerOpenExpected = CircuitBreakerExpected<T> && requires {
    requires std::constructible_from<typename std::remove_cvref_t<T>::error_type,
                                     CircuitBreakerError>;
    requires std::constructible_from<std::remove_cvref_t<T>,
                                     std::unexpected<typename std::remove_cvref_t<T>::error_type>>;
};

template<typename F>
concept CircuitBreakerOperation =
    std::invocable<F> &&
    CircuitBreakerOpenExpected<std::invoke_result_t<F>>;

template<typename F>
concept CircuitBreakerFallbackOperation =
    std::invocable<F> &&
    CircuitBreakerExpected<std::invoke_result_t<F>>;

template<typename F, typename Fallback>
concept CircuitBreakerFallbackPair =
    CircuitBreakerFallbackOperation<F> &&
    CircuitBreakerFallbackOperation<Fallback> &&
    std::same_as<std::invoke_result_t<F>, std::invoke_result_t<Fallback>>;

} // namespace detail

/// 熔断器单次请求许可（绑定代次与半开探针标记，防止跨代迟到回调污染新周期）
struct CircuitBreakerPermit {
    uint16_t epoch{0};
    bool is_probe{false};
    bool tracked{false};
};

/**
 * @brief 熔断器配置结构体
 * @details 定义熔断器的失败阈值、成功阈值和重置超时时间。
 */
struct CircuitBreakerConfig {
    size_t failureThreshold = 5; ///< 触发熔断的连续失败次数阈值
    size_t successThreshold = 3; ///< 半开状态下恢复的连续成功次数阈值
    size_t halfOpenMaxRequests = 1; ///< 半开状态下允许并发探测的最大请求数
    std::chrono::seconds resetTimeout{30}; ///< 熔断后到半开状态的超时时间
};

/**
 * @brief 无锁熔断器实现
 * @tparam ClockType 时间源类型，需要提供 now() 和 time_point；默认使用 std::chrono::steady_clock
 */
template<typename ClockType = std::chrono::steady_clock>
class BasicCircuitBreaker {
public:
    using Clock = ClockType;
    using TimePoint = Clock::time_point;

    explicit BasicCircuitBreaker(CircuitBreakerConfig config = {})
        : m_config(normalize_config(config))
        , m_resetTimeoutNs(timeout_to_ns(m_config.resetTimeout))
        , m_packed(pack_word(CircuitState::Closed, 0, 0, 0))
        , m_lastFailureTimeNs(std::numeric_limits<int64_t>::min()) {}

    /**
     * @brief 判断是否允许请求通过
     * @return 允许请求返回 true，熔断中返回 false
     */
    bool allow_request() {
        uint16_t epoch = 0;
        bool is_probe = false;
        return try_acquire_request(epoch, is_probe);
    }

    /**
     * @brief 申请带代次标记的请求许可（适用于异步/协程跨挂起调用）
     * @return 允许请求时返回 CircuitBreakerPermit，熔断中返回 std::nullopt
     */
    std::optional<CircuitBreakerPermit> try_acquire_permit() {
        uint16_t epoch = 0;
        bool is_probe = false;
        if (!try_acquire_request(epoch, is_probe)) {
            return std::nullopt;
        }
        return CircuitBreakerPermit{.epoch = epoch, .is_probe = is_probe, .tracked = true};
    }

    /**
     * @brief 记录一次成功调用
     * @return 无返回值
     */
    void on_success() {
        record_success(false, false, 0);
    }

    void on_success(CircuitBreakerPermit permit) noexcept {
        if (!permit.tracked) {
            record_success(false, false, 0);
            return;
        }
        record_success(true, permit.is_probe, permit.epoch);
    }

    /**
     * @brief 记录一次失败调用
     * @return 无返回值
     */
    void on_failure() {
        record_failure(false, false, 0);
    }

    void on_failure(CircuitBreakerPermit permit) noexcept {
        if (!permit.tracked) {
            record_failure(false, false, 0);
            return;
        }
        record_failure(true, permit.is_probe, permit.epoch);
    }

    /**
     * @brief 在熔断保护下执行返回 expected-like 结果的函数
     */
    template<typename F>
    requires detail::CircuitBreakerOperation<F&&>
    auto execute(F&& f) -> std::invoke_result_t<F&&> {
        using Result = std::remove_cvref_t<std::invoke_result_t<F&&>>;

        uint16_t epoch = 0;
        bool is_probe = false;
        if (!try_acquire_request(epoch, is_probe)) {
            return make_open_result<Result>();
        }

        struct ProbeGuard {
            BasicCircuitBreaker* self;
            uint16_t epoch;
            bool is_probe;
            bool committed = false;
            ~ProbeGuard() noexcept {
                if (!committed) {
                    self->record_failure(true, is_probe, epoch);
                }
            }
        } guard{this, epoch, is_probe, false};

        auto result = std::invoke(std::forward<F>(f));
        guard.committed = true;
        if (result.has_value()) {
            record_success(true, is_probe, epoch);
        } else {
            record_failure(true, is_probe, epoch);
        }
        return result;
    }

    /**
     * @brief 在熔断保护下执行返回 expected-like 结果的函数，失败时调用降级函数
     */
    template<typename F, typename Fallback>
    requires detail::CircuitBreakerFallbackPair<F&&, Fallback&&>
    auto execute_with_fallback(F&& f, Fallback&& fallback) -> std::invoke_result_t<F&&> {
        uint16_t epoch = 0;
        bool is_probe = false;
        if (!try_acquire_request(epoch, is_probe)) {
            return std::invoke(std::forward<Fallback>(fallback));
        }

        struct ProbeGuard {
            BasicCircuitBreaker* self;
            uint16_t epoch;
            bool is_probe;
            bool committed = false;
            ~ProbeGuard() noexcept {
                if (!committed) {
                    self->record_failure(true, is_probe, epoch);
                }
            }
        } guard{this, epoch, is_probe, false};

        auto result = std::invoke(std::forward<F>(f));
        guard.committed = true;
        if (result.has_value()) {
            record_success(true, is_probe, epoch);
            return result;
        }

        record_failure(true, is_probe, epoch);
        return std::invoke(std::forward<Fallback>(fallback));
    }

    /**
     * @brief 获取当前熔断器状态
     * @return 当前状态枚举值
     */
    CircuitState state() const noexcept {
        return unpack_state(m_packed.load(std::memory_order_acquire));
    }

    /**
     * @brief 获取当前状态的可读字符串
     * @return 状态字符串（"CLOSED"、"OPEN"、"HALF_OPEN"）
     */
    const char* state_string() const noexcept {
        switch (state()) {
            case CircuitState::Closed: return "CLOSED";
            case CircuitState::Open: return "OPEN";
            case CircuitState::HalfOpen: return "HALF_OPEN";
        }
        return "UNKNOWN";
    }

    /**
     * @brief 获取失败计数
     * @return 当前失败次数
     */
    size_t failure_count() const noexcept {
        const uint64_t word = m_packed.load(std::memory_order_acquire);
        return unpack_state(word) == CircuitState::Closed ? unpack_count(word) : 0;
    }

    /**
     * @brief 获取当前状态代次（每次状态跃迁递增）
     */
    uint16_t current_epoch() const noexcept {
        return unpack_epoch(m_packed.load(std::memory_order_acquire));
    }

    /**
     * @brief 判断熔断器当前是否已过 Open 冷却期（非 Open 状态直接返回 true）
     */
    [[nodiscard]] bool is_reset_timeout_elapsed() const noexcept {
        if (state() != CircuitState::Open) {
            return true;
        }
        const int64_t last_failure = m_lastFailureTimeNs.load(std::memory_order_acquire);
        return timeout_elapsed(now_ns(), last_failure, m_resetTimeoutNs);
    }

    /**
     * @brief 获取半开状态下当前在途探测请求数
     */
    size_t half_open_in_flight() const noexcept {
        const uint64_t word = m_packed.load(std::memory_order_acquire);
        return unpack_state(word) == CircuitState::HalfOpen ? unpack_in_flight(word) : 0;
    }

    /**
     * @brief 获取成功计数
     * @return 当前成功次数
     */
    size_t success_count() const {
        const uint64_t word = m_packed.load(std::memory_order_acquire);
        return unpack_state(word) == CircuitState::HalfOpen ? unpack_count(word) : 0;
    }

    /**
     * @brief 重置熔断器为关闭状态
     * @return 无返回值
     */
    void reset() {
        m_lastFailureTimeNs.store(std::numeric_limits<int64_t>::min(), std::memory_order_release);
        uint64_t word = m_packed.load(std::memory_order_relaxed);
        for (;;) {
            const uint16_t next_epoch = static_cast<uint16_t>((unpack_epoch(word) + 1U) & kEpochMask);
            const uint64_t desired = pack_word(CircuitState::Closed, next_epoch, 0, 0);
            if (m_packed.compare_exchange_weak(word, desired,
                    std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return;
            }
        }
    }

    /**
     * @brief 强制将熔断器设置为开启状态
     * @return 无返回值
     */
    void force_open() {
        store_monotonic_failure_time(now_ns());
        uint64_t word = m_packed.load(std::memory_order_relaxed);
        for (;;) {
            const uint16_t next_epoch = static_cast<uint16_t>((unpack_epoch(word) + 1U) & kEpochMask);
            const uint64_t desired = pack_word(CircuitState::Open, next_epoch, 0, 0);
            if (m_packed.compare_exchange_weak(word, desired,
                    std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return;
            }
        }
    }

    /**
     * @brief 获取熔断器配置
     * @return 配置的常引用
     */
    const CircuitBreakerConfig& config() const { return m_config; }

private:
    static_assert(std::atomic<uint64_t>::is_always_lock_free,
                  "BasicCircuitBreaker requires lock-free uint64_t atomics");
    static_assert(std::atomic<int64_t>::is_always_lock_free,
                  "BasicCircuitBreaker requires lock-free int64_t atomics");

    static constexpr uint64_t kStateMask = 0x3ULL;
    static constexpr unsigned kEpochShift = 2;
    static constexpr uint64_t kEpochMask = 0x3fffULL;
    static constexpr unsigned kInFlightShift = 16;
    static constexpr unsigned kCountShift = 40;
    static constexpr uint64_t kPackedCountMask = 0xffffffULL;
    static constexpr size_t kMaxPackedCount = static_cast<size_t>(kPackedCountMask);

    static constexpr uint64_t pack_word(CircuitState st,
                                        uint16_t epoch,
                                        size_t in_flight,
                                        size_t count) noexcept {
        return (static_cast<uint64_t>(st) & kStateMask) |
               ((static_cast<uint64_t>(epoch) & kEpochMask) << kEpochShift) |
               ((static_cast<uint64_t>(in_flight) & kPackedCountMask) << kInFlightShift) |
               ((static_cast<uint64_t>(count) & kPackedCountMask) << kCountShift);
    }

    static constexpr CircuitState unpack_state(uint64_t word) noexcept {
        return static_cast<CircuitState>(word & kStateMask);
    }

    static constexpr uint16_t unpack_epoch(uint64_t word) noexcept {
        return static_cast<uint16_t>((word >> kEpochShift) & kEpochMask);
    }

    static constexpr size_t unpack_in_flight(uint64_t word) noexcept {
        return static_cast<size_t>((word >> kInFlightShift) & kPackedCountMask);
    }

    static constexpr size_t unpack_count(uint64_t word) noexcept {
        return static_cast<size_t>((word >> kCountShift) & kPackedCountMask);
    }

    template<detail::CircuitBreakerOpenExpected Result>
    static Result make_open_result() {
        using Error = typename std::remove_cvref_t<Result>::error_type;
        return std::unexpected<Error>{Error{CircuitBreakerError::kOpen}};
    }

    static CircuitBreakerConfig normalize_config(CircuitBreakerConfig config) {
        config.failureThreshold = std::clamp<size_t>(config.failureThreshold, 1, kMaxPackedCount);
        config.successThreshold = std::clamp<size_t>(config.successThreshold, 1, kMaxPackedCount);
        config.halfOpenMaxRequests = std::clamp<size_t>(config.halfOpenMaxRequests, 1, kMaxPackedCount);
        if (config.resetTimeout < std::chrono::seconds::zero()) {
            config.resetTimeout = std::chrono::seconds::zero();
        }
        return config;
    }

    static int64_t timeout_to_ns(std::chrono::seconds timeout) {
        if (timeout <= std::chrono::seconds::zero()) {
            return 0;
        }
        constexpr auto max_sec = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::nanoseconds::max());
        if (timeout >= max_sec) {
            return std::chrono::nanoseconds::max().count();
        }
        return std::chrono::duration_cast<std::chrono::nanoseconds>(timeout).count();
    }

    static int64_t now_ns() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            Clock::now().time_since_epoch()).count();
    }

    static bool timeout_elapsed(int64_t now, int64_t last_failure, int64_t timeout_ns) noexcept {
        if (last_failure == std::numeric_limits<int64_t>::min()) {
            return true;
        }
        if (now < last_failure) {
            return false;
        }
        const uint64_t diff = static_cast<uint64_t>(now) - static_cast<uint64_t>(last_failure);
        return diff >= static_cast<uint64_t>(timeout_ns);
    }

    void store_monotonic_failure_time(int64_t now) noexcept {
        int64_t prev = m_lastFailureTimeNs.load(std::memory_order_relaxed);
        while (now > prev) {
            if (m_lastFailureTimeNs.compare_exchange_weak(prev, now,
                    std::memory_order_release, std::memory_order_relaxed)) {
                return;
            }
        }
    }

    bool try_acquire_request(uint16_t& out_epoch, bool& out_is_probe) {
        uint64_t word = m_packed.load(std::memory_order_acquire);
        for (;;) {
            const CircuitState st = unpack_state(word);
            if (st == CircuitState::Closed) {
                out_epoch = unpack_epoch(word);
                out_is_probe = false;
                return true;
            }

            if (st == CircuitState::Open) {
                const int64_t now = now_ns();
                const int64_t last_failure = m_lastFailureTimeNs.load(std::memory_order_acquire);
                if (!timeout_elapsed(now, last_failure, m_resetTimeoutNs)) {
                    return false;
                }
                const uint16_t next_epoch = static_cast<uint16_t>((unpack_epoch(word) + 1U) & kEpochMask);
                const uint64_t desired = pack_word(CircuitState::HalfOpen, next_epoch, 1, 0);
                if (m_packed.compare_exchange_weak(word, desired,
                        std::memory_order_acq_rel, std::memory_order_acquire)) {
                    out_epoch = next_epoch;
                    out_is_probe = true;
                    return true;
                }
                continue;
            }

            // HalfOpen
            const size_t in_flight = unpack_in_flight(word);
            if (in_flight >= m_config.halfOpenMaxRequests) {
                return false;
            }
            const uint16_t epoch = unpack_epoch(word);
            const uint64_t desired = pack_word(
                CircuitState::HalfOpen, epoch, in_flight + 1, unpack_count(word));
            if (m_packed.compare_exchange_weak(word, desired,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                out_epoch = epoch;
                out_is_probe = true;
                return true;
            }
        }
    }

    void record_success(bool check_epoch, bool is_probe, uint16_t expected_epoch) noexcept {
        uint64_t word = m_packed.load(std::memory_order_acquire);
        for (;;) {
            const CircuitState st = unpack_state(word);
            if (st == CircuitState::Open) {
                return;
            }
            const uint16_t epoch = unpack_epoch(word);
            if (check_epoch && epoch != expected_epoch) {
                return;
            }
            if (st == CircuitState::Closed) {
                if ((check_epoch && is_probe) || unpack_count(word) == 0) {
                    return;
                }
                const uint64_t desired = pack_word(
                    CircuitState::Closed, epoch, 0, 0);
                if (m_packed.compare_exchange_weak(word, desired,
                        std::memory_order_acq_rel, std::memory_order_acquire)) {
                    return;
                }
                continue;
            }

            // HalfOpen
            if (check_epoch && !is_probe) {
                return;
            }
            const size_t in_flight = unpack_in_flight(word);
            const size_t next_in_flight = in_flight > 0 ? (in_flight - 1) : 0;
            const size_t next_success = std::min(kMaxPackedCount, unpack_count(word) + 1);
            uint64_t desired = 0;
            if (next_success >= m_config.successThreshold) {
                const uint16_t next_epoch = static_cast<uint16_t>((epoch + 1U) & kEpochMask);
                desired = pack_word(CircuitState::Closed, next_epoch, 0, 0);
            } else {
                desired = pack_word(CircuitState::HalfOpen, epoch, next_in_flight, next_success);
            }
            if (m_packed.compare_exchange_weak(word, desired,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                return;
            }
        }
    }

    void record_failure(bool check_epoch, bool is_probe, uint16_t expected_epoch) noexcept {
        uint64_t word = m_packed.load(std::memory_order_acquire);
        for (;;) {
            const CircuitState st = unpack_state(word);
            if (st == CircuitState::Open) {
                return;
            }
            const uint16_t epoch = unpack_epoch(word);
            if (check_epoch && epoch != expected_epoch) {
                return;
            }

            if (st == CircuitState::Closed) {
                if (check_epoch && is_probe) {
                    return;
                }
                const size_t next_failures = std::min(kMaxPackedCount, unpack_count(word) + 1);
                uint64_t desired = 0;
                if (next_failures >= m_config.failureThreshold) {
                    store_monotonic_failure_time(now_ns());
                    const uint16_t next_epoch = static_cast<uint16_t>((epoch + 1U) & kEpochMask);
                    desired = pack_word(CircuitState::Open, next_epoch, 0, 0);
                } else {
                    desired = pack_word(CircuitState::Closed, epoch, 0, next_failures);
                }
                if (m_packed.compare_exchange_weak(word, desired,
                        std::memory_order_acq_rel, std::memory_order_acquire)) {
                    return;
                }
                continue;
            }

            // HalfOpen -> Open
            if (check_epoch && !is_probe) {
                return;
            }
            store_monotonic_failure_time(now_ns());
            const uint16_t next_epoch = static_cast<uint16_t>((epoch + 1U) & kEpochMask);
            const uint64_t desired = pack_word(CircuitState::Open, next_epoch, 0, 0);
            if (m_packed.compare_exchange_weak(word, desired,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                return;
            }
        }
    }

    CircuitBreakerConfig m_config;
    int64_t m_resetTimeoutNs;
    alignas(kCacheLineSize) std::atomic<uint64_t> m_packed;
    alignas(kCacheLineSize) std::atomic<int64_t> m_lastFailureTimeNs;
};

using CircuitBreaker = BasicCircuitBreaker<>;

} // namespace galay::utils

#endif // GALAY_UTILS_CIRCUIT_BREAKER_HPP
