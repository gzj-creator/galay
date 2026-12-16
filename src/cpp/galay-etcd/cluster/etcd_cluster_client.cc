#include "etcd_cluster_client.h"
#include "../../galay-utils/common/defn.hpp"

#include <algorithm>
#include <atomic>
#include <limits>
#include <thread>
#include <utility>
#include <galay/thirdparty/concurrentqueue/moodycamel/concurrentqueue.h>

namespace galay::etcd
{

namespace
{

inline void spin_pause() noexcept
{
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
    asm volatile("yield" ::: "memory");
#endif
}

struct SpinFlagGuard
{
    std::atomic_flag& flag;

    explicit SpinFlagGuard(std::atomic_flag& f) noexcept
        : flag(f)
    {
        while (flag.test_and_set(std::memory_order_acquire)) {
            spin_pause();
        }
    }

    ~SpinFlagGuard() noexcept
    {
        flag.clear(std::memory_order_release);
    }

    SpinFlagGuard(const SpinFlagGuard&) = delete;
    SpinFlagGuard& operator=(const SpinFlagGuard&) = delete;
};

EtcdProductionConfig normalize_production_for_pool(const EtcdConfig& config)
{
    EtcdProductionConfig prod = config.production;
    if (prod.endpoints.empty() && !config.endpoint.empty()) {
        prod.endpoints.push_back(config.endpoint);
    }
    return prod;
}

} // namespace

EtcdClusterState::EtcdClusterState(EtcdProductionConfig production)
    : m_production(std::move(production))
{
    for (const auto& endpoint : m_production.endpoints) {
        m_snapshots.push_back(EtcdEndpointHealthSnapshot{.endpoint = endpoint});
    }
}

std::optional<size_t> EtcdClusterState::select_endpoint()
{
    if (m_snapshots.empty()) {
        return std::nullopt;
    }

    if (m_production.endpoint_policy == EtcdEndpointPolicy::StickyLeader) {
        if (const auto leader = select_sticky_leader_endpoint(); leader.has_value()) {
            return leader;
        }
    }

    if (m_production.endpoint_policy == EtcdEndpointPolicy::RoundRobin) {
        const size_t start = m_round_robin_cursor % m_snapshots.size();
        for (size_t offset = 0; offset < m_snapshots.size(); ++offset) {
            const size_t index = (start + offset) % m_snapshots.size();
            if (m_snapshots[index].state != EtcdEndpointHealthState::Unhealthy) {
                m_round_robin_cursor = (index + 1) % m_snapshots.size();
                return index;
            }
        }
        m_round_robin_cursor = (start + 1) % m_snapshots.size();
        return start;
    }

    for (size_t index = 0; index < m_snapshots.size(); ++index) {
        if (m_snapshots[index].state != EtcdEndpointHealthState::Unhealthy) {
            return index;
        }
    }
    return size_t{0};
}

void EtcdClusterState::record_request()
{
    ++m_stats.requests;
}

void EtcdClusterState::record_retry()
{
    ++m_stats.retries;
}

void EtcdClusterState::mark_success(size_t index, std::chrono::system_clock::time_point when)
{
    if (index >= m_snapshots.size()) {
        return;
    }

    auto& snapshot = m_snapshots[index];
    snapshot.state = EtcdEndpointHealthState::Healthy;
    snapshot.last_error.reset();
    snapshot.last_success_time = when;
    snapshot.consecutive_failures = 0;

    if (m_production.endpoint_policy == EtcdEndpointPolicy::StickyLeader) {
        m_leader_hint = index;
    }
}

void EtcdClusterState::mark_failure(
    size_t index,
    EtcdError error,
    bool endpoint_unhealthy,
    std::chrono::system_clock::time_point when)
{
    if (index >= m_snapshots.size()) {
        return;
    }

    ++m_stats.request_failures;
    auto& snapshot = m_snapshots[index];
    snapshot.last_error = std::move(error);
    snapshot.last_failure_time = when;
    ++snapshot.consecutive_failures;

    if (!endpoint_unhealthy) {
        return;
    }

    if (snapshot.state != EtcdEndpointHealthState::Unhealthy && has_alternative_endpoint(index)) {
        ++m_stats.endpoint_switches;
    }
    snapshot.state = EtcdEndpointHealthState::Unhealthy;
    if (m_leader_hint == index) {
        m_leader_hint.reset();
    }
}

std::vector<size_t> EtcdClusterState::collect_due_probes(std::chrono::system_clock::time_point now)
{
    std::vector<size_t> due;
    due.reserve(m_snapshots.size());

    for (size_t index = 0; index < m_snapshots.size(); ++index) {
        auto& snapshot = m_snapshots[index];
        if (snapshot.state != EtcdEndpointHealthState::Unhealthy) {
            continue;
        }

        const auto throttle_anchor = snapshot.last_probe_time.value_or(
            snapshot.last_failure_time.value_or(std::chrono::system_clock::time_point{}));
        if (throttle_anchor + m_production.health_interval > now) {
            continue;
        }

        snapshot.last_probe_time = now;
        due.push_back(index);
    }

    return due;
}

void EtcdClusterState::mark_probe_success(size_t index, std::chrono::system_clock::time_point when)
{
    if (index >= m_snapshots.size()) {
        return;
    }

    m_snapshots[index].last_probe_time = when;
    mark_success(index, when);
}

void EtcdClusterState::mark_probe_failure(
    size_t index,
    EtcdError error,
    std::chrono::system_clock::time_point when)
{
    if (index >= m_snapshots.size()) {
        return;
    }

    auto& snapshot = m_snapshots[index];
    snapshot.last_probe_time = when;
    snapshot.last_error = std::move(error);
    snapshot.last_failure_time = when;
    ++snapshot.consecutive_failures;
    snapshot.state = EtcdEndpointHealthState::Unhealthy;
    if (m_leader_hint == index) {
        m_leader_hint.reset();
    }
}

EtcdRetryDecision EtcdClusterState::classify_retry(const EtcdError& error, size_t attempt) const
{
    if (attempt + 1 >= max_attempts()) {
        return EtcdRetryDecision::FailFast;
    }

    switch (error.type()) {
    case EtcdErrorType::kConnection:
    case EtcdErrorType::kTimeout:
    case EtcdErrorType::kSend:
    case EtcdErrorType::kRecv:
    case EtcdErrorType::kNotConnected:
        return EtcdRetryDecision::RetryNextEndpoint;
    case EtcdErrorType::kHttp:
    case EtcdErrorType::kServer:
        return EtcdRetryDecision::RetrySameEndpoint;
    case EtcdErrorType::kSuccess:
    case EtcdErrorType::kInvalidEndpoint:
    case EtcdErrorType::kInvalidParam:
    case EtcdErrorType::kParse:
    case EtcdErrorType::kPoolExhausted:
    case EtcdErrorType::kInternal:
        return EtcdRetryDecision::FailFast;
    }
    return EtcdRetryDecision::FailFast;
}

std::chrono::milliseconds EtcdClusterState::backoff_for_attempt(size_t attempt) const
{
    auto backoff = m_production.retry.initial_backoff;
    const auto limit = m_production.retry.max_backoff;
    if (backoff <= std::chrono::milliseconds::zero() || limit <= std::chrono::milliseconds::zero()) {
        return std::chrono::milliseconds::zero();
    }
    for (size_t i = 0; i < attempt; ++i) {
        if (backoff > limit / 2) {
            return limit;
        }
        backoff *= 2;
    }
    return std::min(backoff, limit);
}

const std::vector<EtcdEndpointHealthSnapshot>& EtcdClusterState::get_endpoint_snapshots() const
{
    return m_snapshots;
}

EtcdClientStats EtcdClusterState::get_stats() const
{
    return m_stats;
}

size_t EtcdClusterState::max_attempts() const
{
    return std::max<size_t>(1, m_production.retry.attempts);
}

std::optional<size_t> EtcdClusterState::select_sticky_leader_endpoint() const
{
    if (m_leader_hint.has_value() && *m_leader_hint < m_snapshots.size() &&
        m_snapshots[*m_leader_hint].state != EtcdEndpointHealthState::Unhealthy) {
        return m_leader_hint;
    }

    for (size_t index = 0; index < m_snapshots.size(); ++index) {
        if (m_snapshots[index].state != EtcdEndpointHealthState::Unhealthy) {
            return index;
        }
    }

    if (m_leader_hint.has_value() && *m_leader_hint < m_snapshots.size()) {
        return m_leader_hint;
    }

    return size_t{0};
}

bool EtcdClusterState::has_alternative_endpoint(size_t excluded_index) const
{
    for (size_t index = 0; index < m_snapshots.size(); ++index) {
        if (index == excluded_index) {
            continue;
        }
        if (m_snapshots[index].state != EtcdEndpointHealthState::Unhealthy) {
            return true;
        }
    }
    return false;
}

namespace details
{

struct EndpointSyncClientSlot
{
    std::unique_ptr<EtcdClient> client;
    size_t endpoint_index = 0;
};

struct EndpointSyncQueue
{
    explicit EndpointSyncQueue(size_t capacity)
        : queue(std::max<size_t>(1, capacity))
    {
    }

    moodycamel::ConcurrentQueue<EndpointSyncClientSlot*> queue;
};

struct EtcdClientPoolState
{
    explicit EtcdClientPoolState(EtcdConfig config)
        : cluster_state(normalize_production_for_pool(config))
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
            auto eq = std::make_unique<EndpointSyncQueue>(per_endpoint);
            for (size_t index = 0; index < per_endpoint; ++index) {
                EtcdConfig client_config = config;
                client_config.endpoint = endpoints[ep_idx];
                EndpointSyncClientSlot slot;
                slot.client = std::make_unique<EtcdClient>(std::move(client_config));
                slot.endpoint_index = ep_idx;
                slots.push_back(std::move(slot));
                EndpointSyncClientSlot* slot_ptr = &slots.back();
                if (!eq->queue.enqueue(slot_ptr)) {
                    queue_failed.store(true, std::memory_order_release);
                    init_error.emplace(
                        EtcdErrorType::kInternal,
                        "failed to initialize sync client pool queue");
                    return;
                }
            }
            endpoint_queues.push_back(std::move(eq));
        }
    }

    [[nodiscard]] EndpointSyncClientSlot* find_slot(const EtcdClient* client) noexcept
    {
        for (auto& slot : slots) {
            if (slot.client.get() == client) {
                return &slot;
            }
        }
        return nullptr;
    }

    void release(EtcdClient* client) noexcept
    {
        if (client == nullptr) {
            return;
        }
        EndpointSyncClientSlot* slot = find_slot(client);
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

    [[nodiscard]] EndpointSyncClientSlot* try_dequeue_preferred(
        std::optional<size_t> excluded_endpoint)
    {
        if (endpoint_queues.empty()) {
            return nullptr;
        }

        const size_t n = endpoint_queues.size();
        size_t preferred = 0;
        std::vector<uint8_t> unhealthy(n, 0);
        {
            SpinFlagGuard lock(policy_lock);
            preferred = cluster_state.select_endpoint().value_or(0) % n;
            const auto& snaps = cluster_state.get_endpoint_snapshots();
            for (size_t i = 0; i < std::min(n, snaps.size()); ++i) {
                if (snaps[i].state == EtcdEndpointHealthState::Unhealthy) {
                    unhealthy[i] = 1;
                }
            }
        }

        auto try_ep = [&](size_t ep_idx) -> EndpointSyncClientSlot* {
            EndpointSyncClientSlot* slot = nullptr;
            if (endpoint_queues[ep_idx]->queue.try_dequeue(slot) && slot != nullptr) {
                borrowed_count.fetch_add(1, std::memory_order_acq_rel);
                return slot;
            }
            return nullptr;
        };

        // Pass 1: healthy endpoints starting from preferred (skipping excluded_endpoint if possible)
        for (size_t offset = 0; offset < n; ++offset) {
            const size_t idx = (preferred + offset) % n;
            if (unhealthy[idx] != 0) {
                continue;
            }
            if (excluded_endpoint.has_value() && idx == *excluded_endpoint) {
                continue;
            }
            if (auto* s = try_ep(idx); s != nullptr) {
                return s;
            }
        }

        // Pass 2: excluded_endpoint if it is healthy
        if (excluded_endpoint.has_value() &&
            *excluded_endpoint < n &&
            unhealthy[*excluded_endpoint] == 0) {
            if (auto* s = try_ep(*excluded_endpoint); s != nullptr) {
                return s;
            }
        }

        // Pass 3: unhealthy endpoints (skipping excluded_endpoint first, then excluded_endpoint)
        for (size_t offset = 0; offset < n; ++offset) {
            const size_t idx = (preferred + offset) % n;
            if (unhealthy[idx] == 0) {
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
            unhealthy[*excluded_endpoint] != 0) {
            if (auto* s = try_ep(*excluded_endpoint); s != nullptr) {
                return s;
            }
        }

        return nullptr;
    }

    [[nodiscard]] EndpointSyncClientSlot* try_dequeue_exact_endpoint(size_t ep_idx)
    {
        if (ep_idx >= endpoint_queues.size()) {
            return nullptr;
        }
        EndpointSyncClientSlot* slot = nullptr;
        if (endpoint_queues[ep_idx]->queue.try_dequeue(slot) && slot != nullptr) {
            borrowed_count.fetch_add(1, std::memory_order_acq_rel);
            return slot;
        }
        return nullptr;
    }

    alignas(::galay::utils::kCacheLineSize)
        std::atomic<size_t> borrowed_count{0};
    alignas(::galay::utils::kCacheLineSize)
        std::atomic<bool> queue_failed{false};
    mutable std::atomic_flag policy_lock = ATOMIC_FLAG_INIT;
    EtcdClusterState cluster_state;
    std::optional<EtcdError> init_error;
    std::vector<EndpointSyncClientSlot> slots;
    std::vector<std::unique_ptr<EndpointSyncQueue>> endpoint_queues;
};

} // namespace details

EtcdClientLease::EtcdClientLease(
    std::shared_ptr<details::EtcdClientPoolState> state,
    EtcdClient* client) noexcept
    : m_state(std::move(state))
    , m_client(client)
{
}

EtcdClientLease::EtcdClientLease(EtcdClientLease&& other) noexcept
    : m_state(std::move(other.m_state))
    , m_client(std::exchange(other.m_client, nullptr))
{
}

EtcdClientLease& EtcdClientLease::operator=(EtcdClientLease&& other) noexcept
{
    if (this != &other) {
        release();
        m_state = std::move(other.m_state);
        m_client = std::exchange(other.m_client, nullptr);
    }
    return *this;
}

EtcdClientLease::~EtcdClientLease()
{
    release();
}

EtcdClient* EtcdClientLease::get() const noexcept
{
    return m_client;
}

EtcdClient& EtcdClientLease::operator*() const noexcept
{
    return *m_client;
}

EtcdClient* EtcdClientLease::operator->() const noexcept
{
    return m_client;
}

EtcdClientLease::operator bool() const noexcept
{
    return m_client != nullptr;
}

void EtcdClientLease::release() noexcept
{
    EtcdClient* const client = std::exchange(m_client, nullptr);
    auto state = std::move(m_state);
    if (state != nullptr && client != nullptr) {
        state->release(client);
    }
}

EtcdClusterClientBuilder& EtcdClusterClientBuilder::endpoint(std::string endpoint)
{
    m_config.endpoint = std::move(endpoint);
    return *this;
}

EtcdClusterClientBuilder& EtcdClusterClientBuilder::api_prefix(std::string prefix)
{
    m_config.api_prefix = std::move(prefix);
    return *this;
}

EtcdClusterClientBuilder& EtcdClusterClientBuilder::request_timeout(std::chrono::milliseconds timeout)
{
    m_config.request_timeout = timeout;
    return *this;
}

EtcdClusterClientBuilder& EtcdClusterClientBuilder::production_config(EtcdProductionConfig config)
{
    if (!config.endpoints.empty()) {
        m_config.endpoint = config.endpoints.front();
    }
    m_config.production = std::move(config);
    return *this;
}

EtcdClusterClientBuilder& EtcdClusterClientBuilder::connections_per_endpoint(size_t count)
{
    m_config.production.connections_per_endpoint = count;
    return *this;
}

EtcdClusterClientBuilder& EtcdClusterClientBuilder::credentials(EtcdCredentialConfig credentials)
{
    m_config.credentials = std::move(credentials);
    return *this;
}

EtcdClusterClientBuilder& EtcdClusterClientBuilder::config(EtcdConfig config)
{
    m_config = std::move(config);
    return *this;
}

EtcdClusterClient::EtcdClusterClient(EtcdConfig config)
    : m_state(std::make_shared<details::EtcdClientPoolState>(std::move(config)))
{
}

bool EtcdClusterClient::is_endpoint_unhealthy_error(const EtcdError& error) noexcept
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

size_t EtcdClusterClient::max_retry_attempts() const noexcept
{
    if (m_state == nullptr) {
        return 1;
    }
    SpinFlagGuard lock(m_state->policy_lock);
    return m_state->cluster_state.max_attempts();
}

std::chrono::milliseconds EtcdClusterClient::retry_backoff_for_attempt(size_t attempt) const noexcept
{
    if (m_state == nullptr) {
        return std::chrono::milliseconds(0);
    }
    SpinFlagGuard lock(m_state->policy_lock);
    return m_state->cluster_state.backoff_for_attempt(attempt);
}

void EtcdClusterClient::probe_due_endpoints()
{
    if (m_state == nullptr || m_state->init_error.has_value()) {
        return;
    }

    std::vector<size_t> due;
    {
        SpinFlagGuard lock(m_state->policy_lock);
        due = m_state->cluster_state.collect_due_probes();
    }

    for (size_t ep_idx : due) {
        auto* slot = m_state->try_dequeue_exact_endpoint(ep_idx);
        if (slot == nullptr) {
            continue;
        }
        EtcdClientLease probe_lease(m_state, slot->client.get());
        if (probe_lease->connected()) {
            // 强制关闭池内可能残留的陈旧连接，确保探测执行真实 TCP 建连验证。
            [[maybe_unused]] auto close_res = probe_lease->close();
        }
        auto connected = probe_lease->connect();
        SpinFlagGuard lock(m_state->policy_lock);
        if (connected.has_value()) {
            m_state->cluster_state.mark_probe_success(ep_idx);
        } else {
            m_state->cluster_state.mark_probe_failure(ep_idx, connected.error());
        }
    }
}

EtcdClientAcquireResult EtcdClusterClient::acquire_for_attempt(
    bool is_retry,
    std::optional<size_t> excluded_endpoint,
    size_t& out_endpoint_index)
{
    if (m_state == nullptr) {
        return std::unexpected(
            EtcdError(EtcdErrorType::kInternal, "sync client pool is moved from"));
    }
    if (m_state->init_error.has_value()) {
        return std::unexpected(*m_state->init_error);
    }
    if (m_state->queue_failed.load(std::memory_order_acquire)) {
        return std::unexpected(
            EtcdError(EtcdErrorType::kInternal, "sync client pool queue failed"));
    }

    auto* slot = m_state->try_dequeue_preferred(excluded_endpoint);
    if (slot == nullptr) {
        return std::unexpected(
            EtcdError(EtcdErrorType::kPoolExhausted, "no idle sync EtcdClient"));
    }

    out_endpoint_index = slot->endpoint_index;
    {
        SpinFlagGuard lock(m_state->policy_lock);
        if (is_retry) {
            m_state->cluster_state.record_retry();
        } else {
            m_state->cluster_state.record_request();
        }
    }
    return EtcdClientLease(m_state, slot->client.get());
}

void EtcdClusterClient::record_attempt_success(size_t endpoint_index)
{
    if (m_state == nullptr) {
        return;
    }
    SpinFlagGuard lock(m_state->policy_lock);
    m_state->cluster_state.mark_success(endpoint_index);
}

EtcdRetryDecision EtcdClusterClient::record_attempt_failure(
    size_t endpoint_index,
    const EtcdError& error,
    bool endpoint_unhealthy,
    size_t attempt)
{
    if (m_state == nullptr) {
        return EtcdRetryDecision::FailFast;
    }
    SpinFlagGuard lock(m_state->policy_lock);
    m_state->cluster_state.mark_failure(endpoint_index, error, endpoint_unhealthy);
    return m_state->cluster_state.classify_retry(error, attempt);
}

EtcdClientAcquireResult EtcdClusterClient::try_acquire()
{
    if (m_state == nullptr) {
        return std::unexpected(
            EtcdError(EtcdErrorType::kInternal, "sync client pool is moved from"));
    }
    if (m_state->init_error.has_value()) {
        return std::unexpected(*m_state->init_error);
    }
    if (m_state->queue_failed.load(std::memory_order_acquire)) {
        return std::unexpected(
            EtcdError(EtcdErrorType::kInternal, "sync client pool queue failed"));
    }

    auto* slot = m_state->try_dequeue_preferred(std::nullopt);
    if (slot == nullptr) {
        return std::unexpected(
            EtcdError(EtcdErrorType::kPoolExhausted, "no idle sync EtcdClient"));
    }
    return EtcdClientLease(m_state, slot->client.get());
}

EtcdClientAcquireResult EtcdClusterClient::acquire_connected()
{
    probe_due_endpoints();
    const size_t attempts = max_retry_attempts();
    std::optional<size_t> excluded_endpoint = std::nullopt;
    EtcdError last_error(EtcdErrorType::kConnection, "connect failed");

    for (size_t attempt = 0; attempt < attempts; ++attempt) {
        size_t endpoint_index = 0;
        auto lease_res = acquire_for_attempt(attempt > 0, excluded_endpoint, endpoint_index);
        if (!lease_res.has_value()) {
            return std::unexpected(lease_res.error());
        }
        auto lease = std::move(*lease_res);
        if (lease->connected()) {
            record_attempt_success(endpoint_index);
            return lease;
        }

        auto connected = lease->connect();
        if (connected.has_value()) {
            record_attempt_success(endpoint_index);
            return lease;
        }

        last_error = connected.error();
        const bool unhealthy = is_endpoint_unhealthy_error(last_error);
        const auto decision = record_attempt_failure(
            endpoint_index, last_error, unhealthy, attempt);
        lease.release();
        if (decision == EtcdRetryDecision::FailFast) {
            return std::unexpected(last_error);
        }
        excluded_endpoint = (decision == EtcdRetryDecision::RetryNextEndpoint)
            ? std::optional<size_t>(endpoint_index)
            : std::nullopt;
        const auto backoff = retry_backoff_for_attempt(attempt);
        if (backoff.count() > 0) {
            std::this_thread::sleep_for(backoff);
        }
    }

    return std::unexpected(last_error);
}

EtcdBoolResult EtcdClusterClient::put(const std::string& key,
                                      const std::string& value,
                                      std::optional<int64_t> lease_id)
{
    return with_client([&](EtcdClient& client) {
        return client.put(key, value, lease_id);
    });
}

EtcdGetResult EtcdClusterClient::get(const std::string& key,
                                     bool prefix,
                                     std::optional<int64_t> limit)
{
    return with_client([&](EtcdClient& client) {
        return client.get(key, prefix, limit);
    });
}

EtcdGetResult EtcdClusterClient::get_prefix(const std::string& prefix_key,
                                            std::optional<int64_t> limit)
{
    return get(prefix_key, true, limit);
}

EtcdDeleteResult EtcdClusterClient::del(const std::string& key, bool prefix)
{
    return with_client([&](EtcdClient& client) {
        return client.del(key, prefix);
    });
}

EtcdLeaseGrantResult EtcdClusterClient::grant_lease(int64_t ttl_seconds)
{
    return with_client([ttl_seconds](EtcdClient& client) {
        return client.grant_lease(ttl_seconds);
    });
}

EtcdLeaseGrantResult EtcdClusterClient::keep_alive_once(int64_t lease_id)
{
    return with_client([lease_id](EtcdClient& client) {
        return client.keep_alive_once(lease_id);
    });
}

EtcdBoolResult EtcdClusterClient::revoke_lease(int64_t lease_id)
{
    return with_client([lease_id](EtcdClient& client) {
        return client.revoke_lease(lease_id);
    });
}

EtcdPipelineResult EtcdClusterClient::pipeline(std::span<const PipelineOp> operations)
{
    return with_client([operations](EtcdClient& client) {
        return client.pipeline(operations);
    });
}

EtcdPipelineResult EtcdClusterClient::pipeline(std::vector<PipelineOp> operations)
{
    return pipeline(std::span<const PipelineOp>(operations.data(), operations.size()));
}

EtcdClientStats EtcdClusterClient::get_stats() const
{
    if (m_state == nullptr) {
        return {};
    }
    SpinFlagGuard lock(m_state->policy_lock);
    return m_state->cluster_state.get_stats();
}

std::vector<EtcdEndpointHealthSnapshot> EtcdClusterClient::get_endpoint_snapshots() const
{
    if (m_state == nullptr) {
        return {};
    }
    SpinFlagGuard lock(m_state->policy_lock);
    return m_state->cluster_state.get_endpoint_snapshots();
}

size_t EtcdClusterClient::size() const noexcept
{
    return m_state == nullptr ? 0 : m_state->slots.size();
}

size_t EtcdClusterClient::idle_count() const noexcept
{
    if (m_state == nullptr) {
        return 0;
    }
    const size_t borrowed = m_state->borrowed_count.load(std::memory_order_acquire);
    return borrowed >= m_state->slots.size()
        ? 0
        : m_state->slots.size() - borrowed;
}

} // namespace galay::etcd
