/**
 * @file etcd_slot_pool.h
 * @brief .cc 私有同步/异步多端点客户端无锁槽位池内核
 */

#ifndef GALAY_ETCD_BASE_SLOT_POOL_H
#define GALAY_ETCD_BASE_SLOT_POOL_H

#include "../cluster/etcd_cluster_client.h"
#include "../../galay-utils/common/defn.hpp"

#include <galay/thirdparty/concurrentqueue/moodycamel/concurrentqueue.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace galay::etcd::details
{

inline void etcd_spin_pause() noexcept
{
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
    asm volatile("yield" ::: "memory");
#endif
}

struct EtcdSpinFlagGuard
{
    std::atomic_flag& flag;

    explicit EtcdSpinFlagGuard(std::atomic_flag& f) noexcept
        : flag(f)
    {
        while (flag.test_and_set(std::memory_order_acquire)) {
            etcd_spin_pause();
        }
    }

    ~EtcdSpinFlagGuard() noexcept
    {
        flag.clear(std::memory_order_release);
    }

    EtcdSpinFlagGuard(const EtcdSpinFlagGuard&) = delete;
    EtcdSpinFlagGuard& operator=(const EtcdSpinFlagGuard&) = delete;
};

[[nodiscard]] inline EtcdProductionConfig normalize_etcd_pool_production(const EtcdConfig& config)
{
    EtcdProductionConfig prod = config.production;
    if (prod.endpoints.empty() && !config.endpoint.empty()) {
        prod.endpoints.push_back(config.endpoint);
    }
    return prod;
}

[[nodiscard]] inline bool is_etcd_endpoint_unhealthy_error(const EtcdError& error) noexcept
{
    switch (error.type()) {
    case EtcdErrorType::kConnection:
    case EtcdErrorType::kTimeout:
    case EtcdErrorType::kSend:
    case EtcdErrorType::kRecv:
    case EtcdErrorType::kNotConnected:
        return true;
    default:
        return false;
    }
}

template <typename ClientType>
struct EtcdEndpointClientSlot
{
    std::unique_ptr<ClientType> client;
    size_t endpoint_index = 0;
};

template <typename ClientType>
struct EtcdSlotPoolCore
{
    using Slot = EtcdEndpointClientSlot<ClientType>;

    struct EndpointQueue
    {
        explicit EndpointQueue(size_t capacity)
            : queue(std::max<size_t>(1, capacity))
        {
        }

        moodycamel::ConcurrentQueue<Slot*> queue;
    };

    template <typename MakeClientFn>
    EtcdSlotPoolCore(const EtcdConfig& config,
                     std::string_view pool_label,
                     MakeClientFn&& make_client)
        : cluster_state(normalize_etcd_pool_production(config))
    {
        std::vector<std::string> endpoints = config.production.endpoints;
        if (endpoints.empty() && !config.endpoint.empty()) {
            endpoints.push_back(config.endpoint);
        }
        if (endpoints.empty()) {
            init_error.emplace(
                EtcdErrorType::kInvalidEndpoint,
                "cluster endpoints are empty");
            return;
        }

        const size_t per_endpoint = config.production.connections_per_endpoint;
        if (per_endpoint == 0) {
            init_error.emplace(
                EtcdErrorType::kInvalidParam,
                "connections_per_endpoint must be greater than zero");
            return;
        }
        if (endpoints.size() > std::numeric_limits<size_t>::max() / per_endpoint) {
            init_error.emplace(
                EtcdErrorType::kInvalidParam,
                "configured client pool size overflows size_t");
            return;
        }

        const size_t total = endpoints.size() * per_endpoint;
        slots.reserve(total);
        endpoint_queues.reserve(endpoints.size());

        for (size_t ep_idx = 0; ep_idx < endpoints.size(); ++ep_idx) {
            auto eq = std::make_unique<EndpointQueue>(per_endpoint);
            for (size_t index = 0; index < per_endpoint; ++index) {
                EtcdConfig client_config = config;
                client_config.endpoint = endpoints[ep_idx];
                Slot slot;
                slot.client = make_client(std::move(client_config));
                slot.endpoint_index = ep_idx;
                slots.push_back(std::move(slot));
                Slot* slot_ptr = &slots.back();
                if (!eq->queue.enqueue(slot_ptr)) {
                    queue_failed.store(true, std::memory_order_release);
                    init_error.emplace(
                        EtcdErrorType::kInternal,
                        "failed to initialize " + std::string(pool_label) + " client pool queue");
                    return;
                }
            }
            endpoint_queues.push_back(std::move(eq));
        }

        cached_max_attempts = cluster_state.max_attempts();
        sync_unhealthy_count_locked();
    }

    void sync_unhealthy_count_locked() noexcept
    {
        size_t cnt = 0;
        for (const auto& snap : cluster_state.get_endpoint_snapshots()) {
            if (snap.state == EtcdEndpointHealthState::Unhealthy) {
                ++cnt;
            }
        }
        unhealthy_count.store(cnt, std::memory_order_release);
    }

    void release_slot(Slot* slot) noexcept
    {
        if (slot == nullptr || slot->endpoint_index >= endpoint_queues.size()) {
            queue_failed.store(true, std::memory_order_release);
            return;
        }
        const bool enqueued = endpoint_queues[slot->endpoint_index]->queue.enqueue(slot);
        if (!enqueued) {
            queue_failed.store(true, std::memory_order_release);
            return;
        }
        borrowed_count.fetch_sub(1, std::memory_order_acq_rel);
    }

    [[nodiscard]] Slot* try_dequeue_preferred(
        std::optional<size_t> excluded_endpoint,
        bool record_attempt = false,
        bool is_retry = false)
    {
        if (endpoint_queues.empty()) {
            return nullptr;
        }

        const size_t n = endpoint_queues.size();
        size_t preferred = 0;
        uint64_t unhealthy_mask = 0;
        std::vector<uint8_t> unhealthy_large;
        bool any_unhealthy = false;
        {
            EtcdSpinFlagGuard lock(policy_lock);
            preferred = cluster_state.select_endpoint().value_or(0) % n;
            if (unhealthy_count.load(std::memory_order_relaxed) != 0) {
                const auto& snaps = cluster_state.get_endpoint_snapshots();
                const size_t lim = std::min(n, snaps.size());
                if (n <= 64) {
                    for (size_t i = 0; i < lim; ++i) {
                        if (snaps[i].state == EtcdEndpointHealthState::Unhealthy) {
                            unhealthy_mask |= (uint64_t{1} << i);
                            any_unhealthy = true;
                        }
                    }
                } else {
                    unhealthy_large.assign(n, 0);
                    for (size_t i = 0; i < lim; ++i) {
                        if (snaps[i].state == EtcdEndpointHealthState::Unhealthy) {
                            unhealthy_large[i] = 1;
                            any_unhealthy = true;
                        }
                    }
                }
            }
            if (record_attempt) {
                if (is_retry) {
                    cluster_state.record_retry();
                } else {
                    cluster_state.record_request();
                }
            }
        }

        auto is_ep_unhealthy = [&](size_t idx) noexcept -> bool {
            if (!any_unhealthy) {
                return false;
            }
            return n <= 64 ? ((unhealthy_mask & (uint64_t{1} << idx)) != 0)
                           : (unhealthy_large[idx] != 0);
        };

        auto try_ep = [&](size_t ep_idx) -> Slot* {
            Slot* slot = nullptr;
            if (endpoint_queues[ep_idx]->queue.try_dequeue(slot) && slot != nullptr) {
                borrowed_count.fetch_add(1, std::memory_order_acq_rel);
                return slot;
            }
            return nullptr;
        };

        for (size_t offset = 0; offset < n; ++offset) {
            const size_t idx = (preferred + offset) % n;
            if (is_ep_unhealthy(idx)) {
                continue;
            }
            if (excluded_endpoint.has_value() && idx == *excluded_endpoint) {
                continue;
            }
            if (auto* s = try_ep(idx); s != nullptr) {
                return s;
            }
        }

        if (excluded_endpoint.has_value() &&
            *excluded_endpoint < n &&
            !is_ep_unhealthy(*excluded_endpoint)) {
            if (auto* s = try_ep(*excluded_endpoint); s != nullptr) {
                return s;
            }
        }

        if (any_unhealthy) {
            for (size_t offset = 0; offset < n; ++offset) {
                const size_t idx = (preferred + offset) % n;
                if (!is_ep_unhealthy(idx)) {
                    continue;
                }
                if (excluded_endpoint.has_value() && idx == *excluded_endpoint) {
                    continue;
                }
                if (auto* s = try_ep(idx); s != nullptr) {
                    return s;
                }
            }
            if (excluded_endpoint.has_value() &&
                *excluded_endpoint < n &&
                is_ep_unhealthy(*excluded_endpoint)) {
                if (auto* s = try_ep(*excluded_endpoint); s != nullptr) {
                    return s;
                }
            }
        }

        return nullptr;
    }

    [[nodiscard]] Slot* try_dequeue_exact_endpoint(size_t ep_idx)
    {
        if (ep_idx >= endpoint_queues.size()) {
            return nullptr;
        }
        Slot* slot = nullptr;
        if (endpoint_queues[ep_idx]->queue.try_dequeue(slot) && slot != nullptr) {
            borrowed_count.fetch_add(1, std::memory_order_acq_rel);
            return slot;
        }
        return nullptr;
    }

    [[nodiscard]] std::expected<Slot*, EtcdError> acquire_slot(
        bool record_attempt,
        std::optional<EtcdRetryDecision> retry,
        size_t previous_endpoint,
        std::string_view queue_failed_msg,
        std::string_view exhausted_msg)
    {
        if (init_error.has_value()) {
            return std::unexpected(*init_error);
        }
        if (queue_failed.load(std::memory_order_acquire)) {
            return std::unexpected(
                EtcdError(EtcdErrorType::kInternal, std::string(queue_failed_msg)));
        }
        Slot* slot = nullptr;
        if (retry == EtcdRetryDecision::RetrySameEndpoint) {
            // Bypass policy selection so the retry also leaves the round-robin cursor intact.
            slot = try_dequeue_exact_endpoint(previous_endpoint);
            EtcdSpinFlagGuard lock(policy_lock);
            cluster_state.record_retry();
        } else {
            const auto excluded = retry ? std::optional<size_t>(previous_endpoint) : std::nullopt;
            slot = try_dequeue_preferred(excluded, record_attempt, retry.has_value());
        }
        if (slot == nullptr) {
            return std::unexpected(
                EtcdError(EtcdErrorType::kPoolExhausted, std::string(exhausted_msg)));
        }
        return slot;
    }

    [[nodiscard]] bool has_unhealthy_endpoints() const noexcept
    {
        return unhealthy_count.load(std::memory_order_acquire) != 0;
    }

    [[nodiscard]] size_t max_retry_attempts() const noexcept
    {
        return std::max<size_t>(1, cached_max_attempts);
    }

    [[nodiscard]] std::chrono::milliseconds retry_backoff_for_attempt(size_t attempt) const noexcept
    {
        EtcdSpinFlagGuard lock(policy_lock);
        return cluster_state.backoff_for_attempt(attempt);
    }

    [[nodiscard]] std::vector<size_t> collect_due_probes()
    {
        if (init_error.has_value() || !has_unhealthy_endpoints()) {
            return {};
        }
        EtcdSpinFlagGuard lock(policy_lock);
        return cluster_state.collect_due_probes();
    }

    void record_probe_result(size_t ep_idx, const EtcdBoolResult& connected)
    {
        EtcdSpinFlagGuard lock(policy_lock);
        if (connected.has_value()) {
            cluster_state.mark_probe_success(ep_idx);
        } else {
            cluster_state.mark_probe_failure(ep_idx, connected.error());
        }
        sync_unhealthy_count_locked();
    }

    void record_attempt_success(size_t endpoint_index)
    {
        EtcdSpinFlagGuard lock(policy_lock);
        cluster_state.mark_success(endpoint_index);
        if (unhealthy_count.load(std::memory_order_relaxed) != 0) {
            sync_unhealthy_count_locked();
        }
    }

    [[nodiscard]] EtcdRetryDecision record_attempt_failure(
        size_t endpoint_index,
        const EtcdError& error,
        bool endpoint_unhealthy,
        size_t attempt)
    {
        EtcdSpinFlagGuard lock(policy_lock);
        cluster_state.mark_failure(endpoint_index, error, endpoint_unhealthy);
        if (endpoint_unhealthy) {
            sync_unhealthy_count_locked();
        }
        return cluster_state.classify_retry(error, attempt);
    }

    [[nodiscard]] EtcdClientStats get_stats() const
    {
        EtcdSpinFlagGuard lock(policy_lock);
        return cluster_state.get_stats();
    }

    [[nodiscard]] std::vector<EtcdEndpointHealthSnapshot> get_endpoint_snapshots() const
    {
        EtcdSpinFlagGuard lock(policy_lock);
        return cluster_state.get_endpoint_snapshots();
    }

    [[nodiscard]] size_t size() const noexcept
    {
        return slots.size();
    }

    [[nodiscard]] size_t idle_count() const noexcept
    {
        const size_t borrowed = borrowed_count.load(std::memory_order_acquire);
        return borrowed >= slots.size() ? 0 : slots.size() - borrowed;
    }

    alignas(::galay::utils::kCacheLineSize)
        std::atomic<size_t> borrowed_count{0};
    alignas(::galay::utils::kCacheLineSize)
        std::atomic<size_t> unhealthy_count{0};
    std::atomic<bool> queue_failed{false};
    size_t cached_max_attempts = 1;
    mutable std::atomic_flag policy_lock = ATOMIC_FLAG_INIT;
    EtcdClusterState cluster_state;
    std::optional<EtcdError> init_error;
    std::vector<Slot> slots;
    std::vector<std::unique_ptr<EndpointQueue>> endpoint_queues;
};

} // namespace galay::etcd::details

#endif // GALAY_ETCD_BASE_SLOT_POOL_H
