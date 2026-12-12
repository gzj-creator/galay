/**
 * @file rpc_policy.h
 * @brief RPC重试和治理策略
 * @author galay-rpc
 * @version 1.0.0
 *
 * @details 定义Phase 6托管客户端使用的重试、限流和熔断策略。控制器均为
 *          header-only值类型/轻量状态对象；判断接口不阻塞，协程重试通过sleep挂起。
 */

#ifndef GALAY_RPC_POLICY_H
#define GALAY_RPC_POLICY_H

#include "rpc_call.h"
#include "../protoc/rpc_error.h"
#include "../../galay-kernel/common/sleep.hpp"
#include "../../galay-utils/resilience/circuit_breaker.hpp"
#include "../../galay-utils/resilience/rate_limiter.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <random>
#include <type_traits>
#include <utility>
#include <vector>

namespace galay::rpc
{

/**
 * @brief RPC重试策略
 *
 * @details max_attempts是总尝试次数而不是额外重试次数；默认只对幂等调用生效。
 *          retryable_errors为空时不重试任何错误。
 */
struct RpcRetryPolicy {
    uint32_t max_attempts = 1;  ///< 总尝试次数，0会按1处理
    bool require_idempotent = true;  ///< 是否要求RpcCallOptions::idempotent()
    std::vector<RpcErrorCode> retryable_errors;  ///< 可重试错误码白名单
    std::chrono::milliseconds initial_backoff{1};  ///< 首次重试前退避
    std::chrono::milliseconds max_backoff{50};  ///< 最大退避
    double jitter_ratio = 0.2;  ///< 抖动比例，0表示关闭
};

/**
 * @brief 限流策略
 */
struct RpcRateLimitPolicy {
    bool enabled = false;  ///< 是否启用限流
    size_t capacity = 1024;  ///< 最大令牌/许可数量
    double refill_per_second = 1024.0;  ///< 令牌填充速率；<=0时使用计数信号量
};

/**
 * @brief 熔断策略
 */
struct RpcCircuitBreakerPolicy {
    bool enabled = false;  ///< 是否启用熔断
    size_t failure_threshold = 5;  ///< 连续失败阈值
    size_t success_threshold = 1;  ///< 半开恢复成功阈值
    size_t half_open_max_requests = 1;  ///< 半开探测并发上限
    std::chrono::seconds reset_timeout{30};  ///< open到half-open等待时间
};

/**
 * @brief RPC治理策略
 */
struct RpcGovernancePolicy {
    RpcRateLimitPolicy rate_limit;  ///< 限流配置
    RpcCircuitBreakerPolicy circuit_breaker;  ///< 熔断配置
};

/**
 * @brief RPC重试控制器
 *
 * @details run_async()不会阻塞OS线程；每次退避通过galay sleep awaitable挂起。
 *          Operation需返回Task<std::expected<T, RpcError>>或兼容的Task结果。
 */
class RpcRetryController {
public:
    /// @brief 判断错误码是否在策略白名单内
    /// @param policy 策略
    /// @param code 错误码
    /// @return 满足所检查条件时返回 true，否则返回 false
    static bool is_retryable(const RpcRetryPolicy& policy, RpcErrorCode code) {
        return std::ranges::find(policy.retryable_errors, code) != policy.retryable_errors.end();
    }

    /// @brief 计算最终总尝试次数
    /// @param policy 策略
    /// @param options 操作选项
    /// @return 最终总尝试次数，至少为 1
    static uint32_t max_attempts(const RpcRetryPolicy& policy, const RpcCallOptions& options) {
        if (options.max_attempts().has_value()) {
            return std::max<uint32_t>(1, *options.max_attempts());
        }
        return std::max<uint32_t>(1, policy.max_attempts);
    }

    /**
     * @brief 同步执行重试策略，供无I/O边界测试和轻量适配使用
     * @tparam Result std::expected<T, RpcError>兼容结果类型
     * @param policy 重试策略
     * @param options 调用选项
     * @param operation 每次尝试执行的操作
     * @return 成功结果、最终失败错误或deadline错误
     */
    template<typename Result, typename Operation>
    static Result run_sync(const RpcRetryPolicy& policy,
                          const RpcCallOptions& options,
                          Operation&& operation) {
        auto deadline = options.effective_deadline(RpcClock::now());
        if (deadline.has_value() && *deadline <= RpcClock::now()) {
            return std::unexpected(RpcError(RpcErrorCode::kDeadlineExceeded,
                                            "RPC retry deadline exceeded"));
        }

        const uint32_t attempts = max_attempts(policy, options);
        const bool retry_allowed = !policy.require_idempotent || options.idempotent();
        Result last = std::unexpected(RpcError(RpcErrorCode::kUnavailable, "RPC retry not attempted"));

        for (uint32_t attempt = 1; attempt <= attempts; ++attempt) {
            last = std::invoke(operation);
            if (last.has_value()) {
                return last;
            }
            if (attempt == attempts || !retry_allowed || !is_retryable(policy, last.error().code())) {
                return last;
            }
            if (deadline.has_value() && *deadline <= RpcClock::now()) {
                return std::unexpected(RpcError(RpcErrorCode::kDeadlineExceeded,
                                                "RPC retry deadline exceeded"));
            }
        }
        return last;
    }

    /**
     * @brief 异步执行重试策略
     * @param policy 策略
     * @param options 操作选项
     * @param operation 操作对象
     * @return 协程任务，完成后返回 Result 结果
     * @note 退避通过sleep挂起协程，不使用阻塞锁、条件变量或线程sleep。
     */
    template<typename Result, typename Operation>
    static kernel::Task<Result> run_async(const RpcRetryPolicy& policy,
                                         const RpcCallOptions& options,
                                         Operation&& operation) {
        auto deadline = options.effective_deadline(RpcClock::now());
        if (deadline.has_value() && *deadline <= RpcClock::now()) {
            co_return Result(std::unexpected(RpcError(RpcErrorCode::kDeadlineExceeded,
                                                      "RPC retry deadline exceeded")));
        }

        const uint32_t attempts = max_attempts(policy, options);
        const bool retry_allowed = !policy.require_idempotent || options.idempotent();
        Result last = std::unexpected(RpcError(RpcErrorCode::kUnavailable, "RPC retry not attempted"));

        for (uint32_t attempt = 1; attempt <= attempts; ++attempt) {
            auto task_result = co_await std::invoke(operation);
            last = unwrap_task_result<Result>(std::move(task_result));
            if (last.has_value()) {
                co_return last;
            }
            if (attempt == attempts || !retry_allowed || !is_retryable(policy, last.error().code())) {
                co_return last;
            }

            const auto delay = compute_backoff(policy, attempt);
            if (deadline.has_value()) {
                const auto now = RpcClock::now();
                if (*deadline <= now) {
                    co_return Result(std::unexpected(RpcError(RpcErrorCode::kDeadlineExceeded,
                                                              "RPC retry deadline exceeded")));
                }
                if (delay > std::chrono::milliseconds::zero() &&
                    detail::saturating_add_time_point(now, delay) >= *deadline) {
                    co_return Result(std::unexpected(RpcError(RpcErrorCode::kDeadlineExceeded,
                                                              "RPC retry deadline exceeded")));
                }
            }
            if (delay > std::chrono::milliseconds::zero()) {
                co_await kernel::sleep(delay);
            }
        }
        co_return last;
    }

    static std::chrono::milliseconds compute_backoff(const RpcRetryPolicy& policy, uint32_t attempt) {
        auto base = policy.initial_backoff;
        if (base <= std::chrono::milliseconds::zero()) {
            return std::chrono::milliseconds::zero();
        }
        const auto cap = policy.max_backoff > std::chrono::milliseconds::zero()
            ? policy.max_backoff
            : std::chrono::milliseconds::max();
        if (base >= cap) {
            base = cap;
        } else {
            for (uint32_t i = 1; i < attempt; ++i) {
                if (base >= cap / 2) {
                    base = cap;
                    break;
                }
                base *= 2;
            }
        }
        if (policy.jitter_ratio <= 0.0 || base.count() <= 0) {
            return base;
        }

        thread_local std::minstd_rand rng{std::random_device{}()};
        const double raw_spread = static_cast<double>(base.count()) * policy.jitter_ratio;
        const int64_t max_spread = std::numeric_limits<int64_t>::max() - base.count();
        const auto spread = raw_spread >= static_cast<double>(max_spread)
            ? max_spread
            : static_cast<int64_t>(raw_spread);
        if (spread <= 0) {
            return base;
        }
        std::uniform_int_distribution<int64_t> dist(-spread, spread);
        return std::chrono::milliseconds(std::max<int64_t>(0, base.count() + dist(rng)));
    }

private:
    template<typename Result, typename AwaitResult>
    static Result unwrap_task_result(AwaitResult&& await_result) {
        if constexpr (requires { await_result.has_value(); await_result.error().message(); }) {
            if (!await_result.has_value()) {
                return std::unexpected(RpcError(RpcErrorCode::kInternalError,
                                                await_result.error().message()));
            }
            return std::move(await_result.value());
        } else {
            return std::forward<AwaitResult>(await_result);
        }
    }
};

/**
 * @brief 非阻塞治理控制器
 *
 * @details 组合同仓库galay-utils中的无锁限流器和熔断器。try_acquire()只做快速
 *          原子判定；调用完成后由onSuccess/on_failure/release记录结果和归还许可。
 */
class RpcGovernanceController {
public:
    struct Permit {
        utils::CircuitBreakerPermit breaker{};
        bool rate_permit_acquired{false};
    };

    explicit RpcGovernanceController(RpcGovernancePolicy policy = {})
        : m_policy(policy)
        , m_semaphore(policy.rate_limit.capacity)
        , m_bucket(policy.rate_limit.refill_per_second, policy.rate_limit.capacity)
        , m_breaker(make_breaker_config(policy.circuit_breaker))
    {
    }

    /**
     * @brief 尝试获取绑定熔断代次的治理许可（推荐用于并发异步调用）
     * @return 成功返回 Permit，失败返回 RATE_LIMITED / CIRCUIT_OPEN
     */
    std::expected<Permit, RpcError> try_acquire_permit() {
        if (m_policy.circuit_breaker.enabled) {
            const auto current_state = m_breaker.state();
            if (current_state == utils::CircuitState::Open) {
                const int32_t open_epoch = static_cast<int32_t>(m_breaker.current_epoch());
                if (m_last_observed_open_epoch.exchange(open_epoch, std::memory_order_acq_rel) != open_epoch) {
                    return std::unexpected(RpcError(RpcErrorCode::kCircuitOpen, "RPC circuit breaker is open"));
                }
            }
            const size_t max_probes = std::max<size_t>(1, m_policy.circuit_breaker.half_open_max_requests);
            if (current_state == utils::CircuitState::HalfOpen &&
                m_breaker.half_open_in_flight() >= max_probes) {
                return std::unexpected(RpcError(RpcErrorCode::kCircuitOpen, "RPC circuit breaker is open"));
            }
        }

        bool rate_permit_acquired = false;
        if (m_policy.rate_limit.enabled) {
            rate_permit_acquired = m_policy.rate_limit.refill_per_second > 0.0
                ? m_bucket.try_acquire()
                : m_semaphore.try_acquire();
            if (!rate_permit_acquired) {
                return std::unexpected(RpcError(RpcErrorCode::kRateLimited, "RPC rate limited"));
            }
        }

        utils::CircuitBreakerPermit breaker_permit{};
        if (m_policy.circuit_breaker.enabled) {
            auto acquired = m_breaker.try_acquire_permit();
            if (!acquired.has_value()) {
                if (rate_permit_acquired && m_policy.rate_limit.refill_per_second <= 0.0) {
                    m_semaphore.release();
                }
                return std::unexpected(RpcError(RpcErrorCode::kCircuitOpen, "RPC circuit breaker is open"));
            }
            breaker_permit = *acquired;
        }

        if (rate_permit_acquired) {
            m_acquired_rate_permits.fetch_add(1, std::memory_order_relaxed);
        }
        return Permit{.breaker = breaker_permit, .rate_permit_acquired = rate_permit_acquired};
    }

    /**
     * @brief 尝试通过限流和熔断前置检查
     * @return 成功或RATE_LIMITED/CIRCUIT_OPEN
     */
    std::expected<void, RpcError> try_acquire() {
        auto permit = try_acquire_permit();
        if (!permit.has_value()) {
            return std::unexpected(std::move(permit.error()));
        }
        m_last_unscoped_permit.store(pack_breaker_permit(permit->breaker), std::memory_order_release);
        return {};
    }

    /// @brief 记录带代次许可的成功调用
    void on_success(Permit permit) noexcept {
        if (m_policy.circuit_breaker.enabled) {
            m_breaker.on_success(permit.breaker);
        }
    }

    /// @brief 记录成功调用
    /// @return 无返回值
    void on_success() {
        if (m_policy.circuit_breaker.enabled) {
            const uint32_t packed = m_last_unscoped_permit.exchange(0, std::memory_order_acq_rel);
            if (packed != 0) {
                m_breaker.on_success(unpack_breaker_permit(packed));
            } else {
                m_breaker.on_success();
            }
        }
    }

    /// @brief 记录带代次许可的失败调用
    void on_failure(Permit permit) noexcept {
        if (m_policy.circuit_breaker.enabled) {
            m_breaker.on_failure(permit.breaker);
        }
    }

    /// @brief 记录失败调用
    /// @return 无返回值
    void on_failure() {
        if (m_policy.circuit_breaker.enabled) {
            const uint32_t packed = m_last_unscoped_permit.exchange(0, std::memory_order_acq_rel);
            if (packed != 0) {
                m_breaker.on_failure(unpack_breaker_permit(packed));
            } else {
                m_breaker.on_failure();
            }
        }
    }

    /// @brief 归还带许可的限流配额
    void release(Permit& permit) noexcept {
        if (!permit.rate_permit_acquired) {
            return;
        }
        permit.rate_permit_acquired = false;
        release();
    }

    /// @brief 归还限流许可；令牌桶模式无需归还
    /// @return 无返回值
    void release() {
        auto current = m_acquired_rate_permits.load(std::memory_order_relaxed);
        while (current > 0) {
            if (m_acquired_rate_permits.compare_exchange_weak(current,
                    current - 1,
                    std::memory_order_relaxed,
                    std::memory_order_relaxed)) {
                if (m_policy.rate_limit.enabled && m_policy.rate_limit.refill_per_second <= 0.0) {
                    m_semaphore.release();
                }
                return;
            }
        }
    }

    /// @brief 当前熔断状态
    /// @return 当前熔断器状态
    utils::CircuitState circuit_state() const { return m_breaker.state(); }

private:
    static constexpr uint32_t pack_breaker_permit(utils::CircuitBreakerPermit p) noexcept {
        if (!p.tracked) {
            return 0;
        }
        return (1U << 17) | (static_cast<uint32_t>(p.is_probe ? 1U : 0U) << 16) |
               static_cast<uint32_t>(p.epoch);
    }

    static constexpr utils::CircuitBreakerPermit unpack_breaker_permit(uint32_t word) noexcept {
        return utils::CircuitBreakerPermit{
            .epoch = static_cast<uint16_t>(word & 0xffffU),
            .is_probe = ((word >> 16) & 1U) != 0,
            .tracked = ((word >> 17) & 1U) != 0,
        };
    }

    static utils::CircuitBreakerConfig make_breaker_config(const RpcCircuitBreakerPolicy& policy) {
        utils::CircuitBreakerConfig config;
        config.failureThreshold = policy.failure_threshold;
        config.successThreshold = policy.success_threshold;
        config.halfOpenMaxRequests = policy.half_open_max_requests;
        config.resetTimeout = policy.reset_timeout;
        return config;
    }

    RpcGovernancePolicy m_policy;
    utils::CountingSemaphore m_semaphore;
    utils::TokenBucketLimiter m_bucket;
    utils::CircuitBreaker m_breaker;
    std::atomic<size_t> m_acquired_rate_permits{0};
    std::atomic<int32_t> m_last_observed_open_epoch{-1};
    std::atomic<uint32_t> m_last_unscoped_permit{0};
};

} // namespace galay::rpc

#endif // GALAY_RPC_POLICY_H
