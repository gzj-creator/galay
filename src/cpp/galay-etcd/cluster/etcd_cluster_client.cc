#include "etcd_cluster_client.h"
#include "../base/etcd_slot_pool.h"

#include <algorithm>
#include <exception>
#include <thread>
#include <utility>

namespace galay::etcd
{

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

        auto throttle_anchor = std::chrono::system_clock::time_point{};
        if (snapshot.last_probe_time.has_value() && snapshot.last_failure_time.has_value()) {
            throttle_anchor = std::max(*snapshot.last_probe_time, *snapshot.last_failure_time);
        } else if (snapshot.last_probe_time.has_value()) {
            throttle_anchor = *snapshot.last_probe_time;
        } else if (snapshot.last_failure_time.has_value()) {
            throttle_anchor = *snapshot.last_failure_time;
        }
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

struct EtcdClientPoolState : EtcdSlotPoolCore<EtcdClient>
{
    explicit EtcdClientPoolState(EtcdConfig config)
        : EtcdSlotPoolCore<EtcdClient>(
              config,
              "sync",
              [](EtcdConfig client_config) {
                  return std::make_unique<EtcdClient>(std::move(client_config));
              })
    {
    }
};

} // namespace details

EtcdClientLease::EtcdClientLease(
    std::shared_ptr<details::EtcdClientPoolState> state,
    details::EtcdEndpointClientSlot<EtcdClient>* slot) noexcept
    : m_state(std::move(state))
    , m_slot(slot)
    , m_client(slot != nullptr ? slot->client.get() : nullptr)
{
}

EtcdClientLease::EtcdClientLease(EtcdClientLease&& other) noexcept
    : m_state(std::move(other.m_state))
    , m_slot(std::exchange(other.m_slot, nullptr))
    , m_client(std::exchange(other.m_client, nullptr))
{
}

EtcdClientLease& EtcdClientLease::operator=(EtcdClientLease&& other) noexcept
{
    if (this != &other) {
        release();
        m_state = std::move(other.m_state);
        m_slot = std::exchange(other.m_slot, nullptr);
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
    m_client = nullptr;
    details::EtcdEndpointClientSlot<EtcdClient>* const slot = std::exchange(m_slot, nullptr);
    auto state = std::move(m_state);
    if (state != nullptr && slot != nullptr) {
        state->release_slot(slot);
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
    return details::is_etcd_endpoint_unhealthy_error(error);
}

bool EtcdClusterClient::has_unhealthy_endpoints() const noexcept
{
    return m_state != nullptr && m_state->has_unhealthy_endpoints();
}

size_t EtcdClusterClient::max_retry_attempts() const noexcept
{
    return m_state == nullptr ? 1 : m_state->max_retry_attempts();
}

std::chrono::milliseconds EtcdClusterClient::retry_backoff_for_attempt(size_t attempt) const noexcept
{
    return m_state == nullptr
        ? std::chrono::milliseconds(0)
        : m_state->retry_backoff_for_attempt(attempt);
}

void EtcdClusterClient::probe_due_endpoints()
{
    if (m_state == nullptr) {
        return;
    }

    try {
        const std::vector<size_t> due = m_state->collect_due_probes();
        for (size_t ep_idx : due) {
            auto* slot = m_state->try_dequeue_exact_endpoint(ep_idx);
            if (slot == nullptr) {
                continue;
            }
            EtcdClientLease probe_lease(m_state, slot);
            if (probe_lease->connected()) {
                // 强制关闭池内可能残留的陈旧连接，确保探测执行真实 TCP 建连验证。
                [[maybe_unused]] auto close_res = probe_lease->close();
            }
            auto connected = probe_lease->connect();
            m_state->record_probe_result(ep_idx, connected);
        }
    } catch (...) {
        // 探测路径异常不向调用方逃逸。
    }
}

EtcdClientAcquireResult EtcdClusterClient::acquire_for_attempt(
    std::optional<EtcdRetryDecision> retry,
    size_t& endpoint_index)
{
    try {
        if (m_state == nullptr) {
            return std::unexpected(
                EtcdError(EtcdErrorType::kInternal, "sync client pool is moved from"));
        }
        auto slot_res = m_state->acquire_slot(
            true,
            retry,
            endpoint_index,
            "sync client pool queue failed",
            "no idle sync EtcdClient");
        if (!slot_res.has_value()) {
            return std::unexpected(slot_res.error());
        }
        endpoint_index = (*slot_res)->endpoint_index;
        return EtcdClientLease(m_state, *slot_res);
    } catch (const std::exception& ex) {
        try {
            return std::unexpected(EtcdError(EtcdErrorType::kInternal, ex.what()));
        } catch (...) {
            return std::unexpected(EtcdError(EtcdErrorType::kInternal));
        }
    } catch (...) {
        return std::unexpected(EtcdError(EtcdErrorType::kInternal));
    }
}

void EtcdClusterClient::record_attempt_success(size_t endpoint_index)
{
    if (m_state != nullptr) {
        m_state->record_attempt_success(endpoint_index);
    }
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
    return m_state->record_attempt_failure(endpoint_index, error, endpoint_unhealthy, attempt);
}

EtcdClientAcquireResult EtcdClusterClient::try_acquire()
{
    try {
        if (m_state == nullptr) {
            return std::unexpected(
                EtcdError(EtcdErrorType::kInternal, "sync client pool is moved from"));
        }
        auto slot_res = m_state->acquire_slot(
            false,
            std::nullopt,
            0,
            "sync client pool queue failed",
            "no idle sync EtcdClient");
        if (!slot_res.has_value()) {
            return std::unexpected(slot_res.error());
        }
        return EtcdClientLease(m_state, *slot_res);
    } catch (const std::exception& ex) {
        try {
            return std::unexpected(EtcdError(EtcdErrorType::kInternal, ex.what()));
        } catch (...) {
            return std::unexpected(EtcdError(EtcdErrorType::kInternal));
        }
    } catch (...) {
        return std::unexpected(EtcdError(EtcdErrorType::kInternal));
    }
}

EtcdClientAcquireResult EtcdClusterClient::acquire_connected()
{
    try {
        if (has_unhealthy_endpoints()) {
            probe_due_endpoints();
        }
        const size_t attempts = max_retry_attempts();
        std::optional<EtcdRetryDecision> retry;
        size_t endpoint_index = 0;
        EtcdError last_error(EtcdErrorType::kConnection, "connect failed");

        for (size_t attempt = 0; attempt < attempts; ++attempt) {
            auto lease_res = acquire_for_attempt(retry, endpoint_index);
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
            retry = record_attempt_failure(
                endpoint_index, last_error, unhealthy, attempt);
            lease.release();
            if (retry == EtcdRetryDecision::FailFast) {
                return std::unexpected(last_error);
            }
            const auto backoff = retry_backoff_for_attempt(attempt);
            if (backoff.count() > 0) {
                std::this_thread::sleep_for(backoff);
            }
        }

        return std::unexpected(last_error);
    } catch (const std::exception& ex) {
        try {
            return std::unexpected(EtcdError(EtcdErrorType::kInternal, ex.what()));
        } catch (...) {
            return std::unexpected(EtcdError(EtcdErrorType::kInternal));
        }
    } catch (...) {
        return std::unexpected(EtcdError(EtcdErrorType::kInternal));
    }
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
    return m_state == nullptr ? EtcdClientStats{} : m_state->get_stats();
}

std::vector<EtcdEndpointHealthSnapshot> EtcdClusterClient::get_endpoint_snapshots() const
{
    return m_state == nullptr ? std::vector<EtcdEndpointHealthSnapshot>{} : m_state->get_endpoint_snapshots();
}

size_t EtcdClusterClient::size() const noexcept
{
    return m_state == nullptr ? 0 : m_state->size();
}

size_t EtcdClusterClient::idle_count() const noexcept
{
    return m_state == nullptr ? 0 : m_state->idle_count();
}

} // namespace galay::etcd
