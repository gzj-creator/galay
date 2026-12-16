#include "client.h"

#include "../base/etcd_internal.h"
#include "../base/etcd_log.h"
#include "../cluster/etcd_cluster_client.h"
#include "../../galay-kernel/async/async_dns.h"
#include "../../galay-kernel/common/sleep.hpp"
#include "../../galay-utils/common/defn.hpp"

#include "../../galay-http/protoc/http_error.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <fcntl.h>
#include <limits>
#include <new>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>
#include <galay/thirdparty/concurrentqueue/moodycamel/concurrentqueue.h>

namespace galay::etcd
{

using namespace internal;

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

EtcdProductionConfig normalize_production_for_async_pool(const EtcdConfig& config)
{
    EtcdProductionConfig prod = config.production;
    if (prod.endpoints.empty() && !config.endpoint.empty()) {
        prod.endpoints.push_back(config.endpoint);
    }
    return prod;
}

EtcdError map_http_error(const galay::http::HttpError& error)
{
    using galay::http::kConnectionClose;
    using galay::http::kRecvTimeOut;
    using galay::http::kRecvError;
    using galay::http::kRequestTimeOut;
    using galay::http::kSendError;
    using galay::http::kSendTimeOut;
    using galay::http::kTcpConnectError;
    using galay::http::kTcpRecvError;
    using galay::http::kTcpSendError;

    switch (error.code()) {
    case kRequestTimeOut:
    case kSendTimeOut:
    case kRecvTimeOut:
        return EtcdError(EtcdErrorType::kTimeout, error.message());
    case kTcpConnectError:
        return EtcdError(EtcdErrorType::kConnection, error.message());
    case kTcpSendError:
    case kSendError:
        return EtcdError(EtcdErrorType::kSend, error.message());
    case kTcpRecvError:
    case kRecvError:
        return EtcdError(EtcdErrorType::kRecv, error.message());
    case kConnectionClose:
        return EtcdError(EtcdErrorType::kConnection, error.message());
    default:
        return EtcdError(EtcdErrorType::kHttp, error.message());
    }
}

EtcdError map_kernel_io_error(const galay::kernel::IOError& error,
                              EtcdErrorType fallback = EtcdErrorType::kConnection)
{
    using galay::kernel::IOError;
    using galay::kernel::kConnectFailed;
    using galay::kernel::kDisconnectError;
    using galay::kernel::kNotRunningOnIOScheduler;
    using galay::kernel::kRecvFailed;
    using galay::kernel::kSendFailed;
    using galay::kernel::kTimeout;

    if (IOError::contains(error.code(), kTimeout)) {
        return EtcdError(EtcdErrorType::kTimeout, error.message());
    }
    if (IOError::contains(error.code(), kSendFailed)) {
        return EtcdError(EtcdErrorType::kSend, error.message());
    }
    if (IOError::contains(error.code(), kRecvFailed)) {
        return EtcdError(EtcdErrorType::kRecv, error.message());
    }
    if (IOError::contains(error.code(), kConnectFailed) ||
        IOError::contains(error.code(), kDisconnectError) ||
        IOError::contains(error.code(), kNotRunningOnIOScheduler)) {
        return EtcdError(EtcdErrorType::kConnection, error.message());
    }
    return EtcdError(fallback, error.message());
}

galay::kernel::IOController& invalid_controller()
{
    static galay::kernel::IOController controller(GHandle::invalid());
    return controller;
}

galay::kernel::Task<void> close_etcd_socket_detached_task(
    std::shared_ptr<galay::async::AsyncTcpSocket> holder)
{
    if (holder != nullptr) {
        auto close_res = co_await holder->close();
        if (!close_res.has_value()) {
            // 后台退役路径允许底层句柄已关闭。
        }
    }
    co_return;
}

void retire_etcd_socket_safely(
    galay::kernel::IOScheduler* scheduler,
    std::unique_ptr<galay::async::AsyncTcpSocket> socket) noexcept
{
    if (!socket) {
        return;
    }
    if (socket->get_controller() == nullptr && socket->handle() == GHandle::invalid()) {
        socket.reset();
        return;
    }
    if (scheduler != nullptr) {
        std::shared_ptr<galay::async::AsyncTcpSocket> holder(socket.release());
        auto task = close_etcd_socket_detached_task(std::move(holder));
        if (task.is_valid()) {
            (void)galay::kernel::schedule_task(scheduler, std::move(task));
        }
    }
}

void clear_worker_shutdown_fd(details::EtcdWatchWorkerState& worker) noexcept
{
    const int prev_fd = worker.fd.exchange(-1, std::memory_order_seq_cst);
    if (prev_fd >= 0) {
        if (::close(prev_fd) != 0 && errno != EBADF) {
            ETCD_LOG_DEBUG("[async] [op]", "close duplicated op fd failed errno={}", errno);
        }
    }
}

void bind_worker_shutdown_fd(details::EtcdWatchWorkerState& worker, int raw_fd) noexcept
{
    if (raw_fd < 0) {
        clear_worker_shutdown_fd(worker);
        return;
    }
    const int dup_fd = ::fcntl(raw_fd, F_DUPFD_CLOEXEC, 0);
    if (dup_fd < 0) {
        if (worker.stop.load(std::memory_order_seq_cst)) {
            (void)::shutdown(raw_fd, SHUT_RDWR);
        }
        return;
    }
    const int prev_fd = worker.fd.exchange(dup_fd, std::memory_order_seq_cst);
    if (prev_fd >= 0) {
        (void)::close(prev_fd);
    }
    if (worker.stop.load(std::memory_order_seq_cst)) {
        clear_worker_shutdown_fd(worker);
        (void)::shutdown(raw_fd, SHUT_RDWR);
    }
}

bool dispatch_watch_lines(
    std::string& line_buffer,
    const std::function<void(EtcdWatchResponse)>& dispatch,
    EtcdError* error,
    std::string* failing_raw_line = nullptr,
    size_t* dispatched_count = nullptr)
{
    size_t cursor = 0;
    size_t local_dispatched = 0;
    while (cursor < line_buffer.size()) {
        const size_t line_end = line_buffer.find('\n', cursor);
        if (line_end == std::string::npos) {
            break;
        }

        const std::string_view raw_line(line_buffer.data() + cursor, line_end - cursor);
        cursor = line_end + 1;
        const std::string_view trimmed = trim_ascii(raw_line);
        if (trimmed.empty()) {
            continue;
        }

        auto parsed = parse_watch_response(trimmed);
        if (!parsed.has_value()) {
            if (error != nullptr) {
                *error = parsed.error();
            }
            if (failing_raw_line != nullptr) {
                failing_raw_line->assign(trimmed.data(), trimmed.size());
            }
            if (dispatched_count != nullptr) {
                *dispatched_count = local_dispatched;
            }
            line_buffer.erase(0, cursor);
            return false;
        }
        dispatch(std::move(parsed.value()));
        ++local_dispatched;
    }

    if (dispatched_count != nullptr) {
        *dispatched_count = local_dispatched;
    }
    if (cursor > 0) {
        line_buffer.erase(0, cursor);
    }
    return true;
}

template <typename WaiterT, typename ValueT>
struct AsyncWaiterNotifyFallback
{
    std::shared_ptr<WaiterT> state;
    ValueT fallback_value;

    AsyncWaiterNotifyFallback(std::shared_ptr<WaiterT> s, ValueT v) noexcept
        : state(std::move(s))
        , fallback_value(std::move(v))
    {
    }

    AsyncWaiterNotifyFallback(const AsyncWaiterNotifyFallback&) = delete;
    AsyncWaiterNotifyFallback& operator=(const AsyncWaiterNotifyFallback&) = delete;

    AsyncWaiterNotifyFallback(AsyncWaiterNotifyFallback&& other) noexcept
        : state(std::move(other.state))
        , fallback_value(std::move(other.fallback_value))
    {
    }

    void disarm() noexcept
    {
        state.reset();
    }

    ~AsyncWaiterNotifyFallback() noexcept
    {
        if (state != nullptr) {
            (void)state->waiter.notify(std::move(fallback_value));
        }
    }
};

} // namespace

namespace details
{

struct SharedEtcdAuthTokenState
{
    mutable std::atomic_flag lock = ATOMIC_FLAG_INIT;
    std::string token;

    explicit SharedEtcdAuthTokenState(std::string_view initial)
        : token(initial)
    {
    }

    [[nodiscard]] std::string load() const
    {
        SpinFlagGuard guard(lock);
        return token;
    }

    void store(std::string value)
    {
        SpinFlagGuard guard(lock);
        token = std::move(value);
    }
};

bool EtcdWatchWorkerState::is_exited() const noexcept
{
    SpinFlagGuard guard(drain_lock);
    return exited;
}

struct EtcdClientSharedConfig
{
    galay::kernel::IOScheduler* scheduler = nullptr;
    EtcdNetworkConfig network_config{};
    EtcdCredentialConfig credentials{};
    std::string api_prefix;
    std::string host_header;
    std::string endpoint_host;
    std::shared_ptr<SharedEtcdAuthTokenState> auth_state;
    uint16_t endpoint_port = 0;
    bool endpoint_ipv6 = false;
    bool password_auth_flow = false;
};

struct EtcdWatchRegistry
{
    mutable std::atomic_flag lock = ATOMIC_FLAG_INIT;
    std::vector<std::shared_ptr<EtcdWatchWorkerState>> workers;
    std::shared_ptr<std::atomic<bool>> watch_alive = std::make_shared<std::atomic<bool>>(true);
    std::atomic<bool> has_workers{false};
    std::atomic<bool> destroying{false};

    void prune_exited_locked()
    {
        std::erase_if(workers, [](const std::shared_ptr<EtcdWatchWorkerState>& w) {
            return w == nullptr || w->is_exited();
        });
        has_workers.store(!workers.empty(), std::memory_order_release);
    }

    [[nodiscard]] bool try_register_worker(
        std::shared_ptr<EtcdWatchWorkerState> worker,
        const std::atomic<bool>* expected_alive = nullptr)
    {
        if (worker == nullptr) {
            return false;
        }
        SpinFlagGuard guard(lock);
        if (destroying.load(std::memory_order_acquire)) {
            return false;
        }
        if (expected_alive != nullptr) {
            if (watch_alive == nullptr ||
                watch_alive.get() != expected_alive ||
                !watch_alive->load(std::memory_order_acquire)) {
                return false;
            }
        }
        prune_exited_locked();
        workers.push_back(std::move(worker));
        has_workers.store(true, std::memory_order_release);
        return true;
    }
};

EtcdDrainToken::EtcdDrainToken(std::shared_ptr<EtcdWatchWorkerState> worker) noexcept
    : m_worker(std::move(worker))
{
}

EtcdDrainToken::EtcdDrainToken(std::shared_ptr<EtcdWatchDrainState> direct_drain) noexcept
    : m_direct_drain(std::move(direct_drain))
{
}

EtcdDrainToken::EtcdDrainToken(EtcdDrainToken&& other) noexcept
    : m_worker(std::move(other.m_worker))
    , m_direct_drain(std::move(other.m_direct_drain))
{
}

EtcdDrainToken& EtcdDrainToken::operator=(EtcdDrainToken&& other) noexcept
{
    if (this != &other) {
        release();
        m_worker = std::move(other.m_worker);
        m_direct_drain = std::move(other.m_direct_drain);
    }
    return *this;
}

EtcdDrainToken::~EtcdDrainToken() noexcept
{
    release();
}

void EtcdDrainToken::release() noexcept
{
    if (auto worker = std::move(m_worker)) {
        std::shared_ptr<EtcdWatchDrainState> local_drain;
        {
            SpinFlagGuard guard(worker->drain_lock);
            worker->exited = true;
            local_drain = std::move(worker->drain);
        }
        if (local_drain != nullptr &&
            local_drain->remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            if (!local_drain->waiter.notify()) {
                ETCD_LOG_DEBUG("[async] [watch]", "watch drain notify had no waiter");
            }
        }
    }

    if (auto direct = std::move(m_direct_drain)) {
        if (direct->remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            if (!direct->waiter.notify()) {
                ETCD_LOG_DEBUG("[async] [close]", "direct drain notify had no waiter");
            }
        }
    }
}

struct EndpointAsyncClientSlot
{
    std::unique_ptr<AsyncEtcdClient> client;
    size_t endpoint_index = 0;
};

struct EndpointAsyncQueue
{
    explicit EndpointAsyncQueue(size_t capacity)
        : queue(std::max<size_t>(1, capacity))
    {
    }

    moodycamel::ConcurrentQueue<EndpointAsyncClientSlot*> queue;
};

struct AsyncEtcdClientPoolState
{
    AsyncEtcdClientPoolState(
        galay::kernel::IOScheduler* owner_scheduler,
        EtcdConfig config)
        : cluster_state(normalize_production_for_async_pool(config))
        , scheduler(owner_scheduler)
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
                "configured async client pool size overflows size_t");
            return;
        }

        const size_t total = endpoints.size() * per_endpoint;
        slots.reserve(total);
        endpoint_queues.reserve(endpoints.size());

        for (size_t ep_idx = 0; ep_idx < endpoints.size(); ++ep_idx) {
            auto eq = std::make_unique<EndpointAsyncQueue>(per_endpoint);
            for (size_t index = 0; index < per_endpoint; ++index) {
                EtcdConfig client_config = config;
                client_config.endpoint = endpoints[ep_idx];
                EndpointAsyncClientSlot slot;
                slot.client = std::make_unique<AsyncEtcdClient>(
                    scheduler,
                    std::move(client_config));
                slot.endpoint_index = ep_idx;
                slots.push_back(std::move(slot));
                EndpointAsyncClientSlot* slot_ptr = &slots.back();
                if (!eq->queue.enqueue(slot_ptr)) {
                    queue_failed.store(true, std::memory_order_release);
                    init_error.emplace(
                        EtcdErrorType::kInternal,
                        "failed to initialize async client pool queue");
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

    void release_slot(EndpointAsyncClientSlot* slot) noexcept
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

    [[nodiscard]] EndpointAsyncClientSlot* try_dequeue_preferred(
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
            SpinFlagGuard lock(policy_lock);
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

        auto try_ep = [&](size_t ep_idx) -> EndpointAsyncClientSlot* {
            EndpointAsyncClientSlot* slot = nullptr;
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

    [[nodiscard]] EndpointAsyncClientSlot* try_dequeue_exact_endpoint(size_t ep_idx)
    {
        if (ep_idx >= endpoint_queues.size()) {
            return nullptr;
        }
        EndpointAsyncClientSlot* slot = nullptr;
        if (endpoint_queues[ep_idx]->queue.try_dequeue(slot) && slot != nullptr) {
            borrowed_count.fetch_add(1, std::memory_order_acq_rel);
            return slot;
        }
        return nullptr;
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
    std::vector<EndpointAsyncClientSlot> slots;
    std::vector<std::unique_ptr<EndpointAsyncQueue>> endpoint_queues;
    galay::kernel::IOScheduler* scheduler = nullptr;
};

} // namespace details

AsyncEtcdClientLease::AsyncEtcdClientLease(
    std::shared_ptr<details::AsyncEtcdClientPoolState> state,
    details::EndpointAsyncClientSlot* slot) noexcept
    : m_state(std::move(state))
    , m_slot(slot)
    , m_client(slot != nullptr ? slot->client.get() : nullptr)
{
}

AsyncEtcdClientLease::AsyncEtcdClientLease(AsyncEtcdClientLease&& other) noexcept
    : m_state(std::move(other.m_state))
    , m_slot(std::exchange(other.m_slot, nullptr))
    , m_client(std::exchange(other.m_client, nullptr))
{
}

AsyncEtcdClientLease& AsyncEtcdClientLease::operator=(AsyncEtcdClientLease&& other) noexcept
{
    if (this != &other) {
        release();
        m_state = std::move(other.m_state);
        m_slot = std::exchange(other.m_slot, nullptr);
        m_client = std::exchange(other.m_client, nullptr);
    }
    return *this;
}

AsyncEtcdClientLease::~AsyncEtcdClientLease()
{
    release();
}

AsyncEtcdClient* AsyncEtcdClientLease::get() const noexcept
{
    return m_client;
}

AsyncEtcdClient& AsyncEtcdClientLease::operator*() const noexcept
{
    return *m_client;
}

AsyncEtcdClient* AsyncEtcdClientLease::operator->() const noexcept
{
    return m_client;
}

AsyncEtcdClientLease::operator bool() const noexcept
{
    return m_client != nullptr;
}

void AsyncEtcdClientLease::release() noexcept
{
    m_client = nullptr;
    details::EndpointAsyncClientSlot* const slot = std::exchange(m_slot, nullptr);
    auto state = std::move(m_state);
    if (state != nullptr && slot != nullptr) {
        state->release_slot(slot);
    }
}

AsyncEtcdClusterClient::AsyncEtcdClusterClient(
    galay::kernel::IOScheduler* scheduler,
    EtcdConfig config)
    : m_state(std::make_shared<details::AsyncEtcdClientPoolState>(
          scheduler,
          std::move(config)))
{
}

bool AsyncEtcdClusterClient::is_endpoint_unhealthy_error(const EtcdError& error) noexcept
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

bool AsyncEtcdClusterClient::has_unhealthy_endpoints() const noexcept
{
    return m_state != nullptr && m_state->unhealthy_count.load(std::memory_order_acquire) != 0;
}

size_t AsyncEtcdClusterClient::max_retry_attempts() const noexcept
{
    if (m_state == nullptr) {
        return 1;
    }
    return std::max<size_t>(1, m_state->cached_max_attempts);
}

std::chrono::milliseconds AsyncEtcdClusterClient::retry_backoff_for_attempt(
    size_t attempt) const noexcept
{
    if (m_state == nullptr) {
        return std::chrono::milliseconds(0);
    }
    SpinFlagGuard lock(m_state->policy_lock);
    return m_state->cluster_state.backoff_for_attempt(attempt);
}

galay::kernel::Task<void> AsyncEtcdClusterClient::probe_due_endpoints()
{
    if (m_state == nullptr || m_state->init_error.has_value() ||
        m_state->unhealthy_count.load(std::memory_order_acquire) == 0) {
        co_return;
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
        AsyncEtcdClientLease probe_lease(m_state, slot);
        if (probe_lease->connected()) {
            // 强制关闭池内可能残留的陈旧连接，确保探测执行真实 TCP 建连验证。
            [[maybe_unused]] auto close_res = co_await probe_lease->close();
        }
        auto connected = co_await probe_lease->connect();
        SpinFlagGuard lock(m_state->policy_lock);
        if (connected.has_value()) {
            m_state->cluster_state.mark_probe_success(ep_idx);
        } else {
            m_state->cluster_state.mark_probe_failure(ep_idx, connected.error());
        }
        m_state->sync_unhealthy_count_locked();
    }
    co_return;
}

AsyncEtcdClientAcquireResult AsyncEtcdClusterClient::acquire_for_attempt(
    bool is_retry,
    std::optional<size_t> excluded_endpoint,
    size_t& out_endpoint_index)
{
    if (m_state == nullptr) {
        return std::unexpected(
            EtcdError(EtcdErrorType::kInternal, "async client pool is moved from"));
    }
    if (m_state->init_error.has_value()) {
        return std::unexpected(*m_state->init_error);
    }
    if (m_state->queue_failed.load(std::memory_order_acquire)) {
        return std::unexpected(
            EtcdError(EtcdErrorType::kInternal, "async client pool queue failed"));
    }

    auto* slot = m_state->try_dequeue_preferred(excluded_endpoint, true, is_retry);
    if (slot == nullptr) {
        return std::unexpected(
            EtcdError(EtcdErrorType::kPoolExhausted, "no idle AsyncEtcdClient"));
    }

    out_endpoint_index = slot->endpoint_index;
    return AsyncEtcdClientLease(m_state, slot);
}

void AsyncEtcdClusterClient::record_attempt_success(size_t endpoint_index)
{
    if (m_state == nullptr) {
        return;
    }
    SpinFlagGuard lock(m_state->policy_lock);
    m_state->cluster_state.mark_success(endpoint_index);
    if (m_state->unhealthy_count.load(std::memory_order_relaxed) != 0) {
        m_state->sync_unhealthy_count_locked();
    }
}

EtcdRetryDecision AsyncEtcdClusterClient::record_attempt_failure(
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
    if (endpoint_unhealthy) {
        m_state->sync_unhealthy_count_locked();
    }
    return m_state->cluster_state.classify_retry(error, attempt);
}

AsyncEtcdClientAcquireResult AsyncEtcdClusterClient::try_acquire()
{
    if (m_state == nullptr) {
        return std::unexpected(
            EtcdError(EtcdErrorType::kInternal, "async client pool is moved from"));
    }
    if (m_state->init_error.has_value()) {
        return std::unexpected(*m_state->init_error);
    }
    if (m_state->queue_failed.load(std::memory_order_acquire)) {
        return std::unexpected(
            EtcdError(EtcdErrorType::kInternal, "async client pool queue failed"));
    }

    auto* slot = m_state->try_dequeue_preferred(std::nullopt);
    if (slot == nullptr) {
        return std::unexpected(
            EtcdError(EtcdErrorType::kPoolExhausted, "no idle AsyncEtcdClient"));
    }
    return AsyncEtcdClientLease(m_state, slot);
}

galay::kernel::Task<AsyncEtcdClientAcquireResult>
AsyncEtcdClusterClient::acquire_connected()
{
    if (has_unhealthy_endpoints()) {
        (void)co_await probe_due_endpoints();
    }
    const size_t attempts = max_retry_attempts();
    std::optional<size_t> excluded_endpoint = std::nullopt;
    EtcdError last_error(EtcdErrorType::kConnection, "async connect failed");

    for (size_t attempt = 0; attempt < attempts; ++attempt) {
        size_t endpoint_index = 0;
        auto lease_result = acquire_for_attempt(attempt > 0, excluded_endpoint, endpoint_index);
        if (!lease_result.has_value()) {
            co_return std::unexpected(lease_result.error());
        }

        auto lease = std::move(*lease_result);
        if (lease->connected()) {
            record_attempt_success(endpoint_index);
            co_return AsyncEtcdClientAcquireResult(std::move(lease));
        }

        auto connected = co_await lease->connect();
        if (connected.has_value()) {
            record_attempt_success(endpoint_index);
            co_return AsyncEtcdClientAcquireResult(std::move(lease));
        }

        last_error = connected.error();
        const bool unhealthy = is_endpoint_unhealthy_error(last_error);
        const auto decision = record_attempt_failure(
            endpoint_index, last_error, unhealthy, attempt);
        lease.release();
        if (decision == EtcdRetryDecision::FailFast) {
            co_return std::unexpected(last_error);
        }
        excluded_endpoint = (decision == EtcdRetryDecision::RetryNextEndpoint)
            ? std::optional<size_t>(endpoint_index)
            : std::nullopt;
        const auto backoff = retry_backoff_for_attempt(attempt);
        if (backoff.count() > 0) {
            co_await galay::kernel::sleep(backoff);
        }
    }

    co_return std::unexpected(last_error);
}

galay::kernel::Task<EtcdBoolResult> AsyncEtcdClusterClient::put(
    std::string key,
    std::string value,
    std::optional<int64_t> lease_id)
{
    return with_client([k = std::move(key), v = std::move(value), lease_id](
                           AsyncEtcdClient& client) {
        return client.put(k, v, lease_id);
    });
}

galay::kernel::Task<EtcdGetResult> AsyncEtcdClusterClient::get(
    std::string key,
    bool prefix,
    std::optional<int64_t> limit)
{
    return with_client([k = std::move(key), prefix, limit](
                           AsyncEtcdClient& client) {
        return client.get(k, prefix, limit);
    });
}

galay::kernel::Task<EtcdGetResult> AsyncEtcdClusterClient::get_prefix(
    std::string prefix_key,
    std::optional<int64_t> limit)
{
    return get(std::move(prefix_key), true, limit);
}

galay::kernel::Task<EtcdDeleteResult> AsyncEtcdClusterClient::del(
    std::string key,
    bool prefix)
{
    return with_client([k = std::move(key), prefix](
                           AsyncEtcdClient& client) {
        return client.del(k, prefix);
    });
}

galay::kernel::Task<EtcdLeaseGrantResult> AsyncEtcdClusterClient::grant_lease(int64_t ttl_seconds)
{
    return with_client([ttl_seconds](AsyncEtcdClient& client) {
        return client.grant_lease(ttl_seconds);
    });
}

galay::kernel::Task<EtcdLeaseGrantResult> AsyncEtcdClusterClient::keep_alive_once(int64_t lease_id)
{
    return with_client([lease_id](AsyncEtcdClient& client) {
        return client.keep_alive_once(lease_id);
    });
}

galay::kernel::Task<EtcdBoolResult> AsyncEtcdClusterClient::revoke_lease(int64_t lease_id)
{
    return with_client([lease_id](AsyncEtcdClient& client) {
        return client.revoke_lease(lease_id);
    });
}

galay::kernel::Task<EtcdPipelineResult> AsyncEtcdClusterClient::pipeline(
    std::vector<PipelineOp> operations)
{
    return with_client([ops = std::move(operations)](AsyncEtcdClient& client) {
        return client.pipeline(std::span<const PipelineOp>(ops.data(), ops.size()));
    });
}

EtcdClientStats AsyncEtcdClusterClient::get_stats() const
{
    if (m_state == nullptr) {
        return {};
    }
    SpinFlagGuard lock(m_state->policy_lock);
    return m_state->cluster_state.get_stats();
}

std::vector<EtcdEndpointHealthSnapshot> AsyncEtcdClusterClient::get_endpoint_snapshots() const
{
    if (m_state == nullptr) {
        return {};
    }
    SpinFlagGuard lock(m_state->policy_lock);
    return m_state->cluster_state.get_endpoint_snapshots();
}

size_t AsyncEtcdClusterClient::size() const noexcept
{
    return m_state == nullptr ? 0 : m_state->slots.size();
}

size_t AsyncEtcdClusterClient::idle_count() const noexcept
{
    if (m_state == nullptr) {
        return 0;
    }
    const size_t borrowed = m_state->borrowed_count.load(std::memory_order_acquire);
    return borrowed >= m_state->slots.size()
        ? 0
        : m_state->slots.size() - borrowed;
}

galay::kernel::IOScheduler* AsyncEtcdClusterClient::scheduler() const noexcept
{
    return m_state == nullptr ? nullptr : m_state->scheduler;
}

AsyncEtcdClient::AsyncEtcdClient(galay::kernel::IOScheduler* scheduler,
                                 EtcdConfig config)
    : m_scheduler(scheduler)
    , m_config(std::move(config))
    , m_network_config(m_config)
    , m_api_prefix(normalize_api_prefix(m_config.api_prefix))
    , m_auth_state(std::make_shared<details::SharedEtcdAuthTokenState>(
          m_config.credentials.effective_static_token()))
    , m_watch_registry(std::make_shared<details::EtcdWatchRegistry>())
{
    auto endpoint_result = parse_endpoint(m_config.endpoint);
    if (!endpoint_result.has_value()) {
        m_endpoint_error = endpoint_result.error();
        ETCD_LOG_WARN("[async] [init]", "invalid endpoint endpoint={} error={}",
                      m_config.endpoint,
                      m_endpoint_error);
        return;
    }

    if (endpoint_result->secure) {
        m_endpoint_error = "https endpoint is not supported in AsyncEtcdClient: " + m_config.endpoint;
        ETCD_LOG_WARN("[async] [init]", "unsupported https endpoint={}", m_config.endpoint);
        return;
    }

    m_endpoint_host = endpoint_result->host;
    m_endpoint_port = endpoint_result->port;
    m_endpoint_ipv6 = endpoint_result->ipv6;
    m_ip_type = endpoint_result->ipv6
        ? galay::kernel::IPType::IPV6
        : galay::kernel::IPType::IPV4;

    std::expected<galay::kernel::Host, galay::kernel::IOError> fast_host =
        std::unexpected(galay::kernel::IOError(galay::kernel::kParamInvalid, 0));
    const auto resolve_hint = endpoint_result->ipv6
        ? galay::kernel::IPType::IPV6
        : galay::kernel::IPType::AUTO;
    if (galay::kernel::detail::try_resolve_host_fast(
            m_endpoint_host, m_endpoint_port, resolve_hint, fast_host) &&
        fast_host.has_value()) {
        m_server_host = *fast_host;
        m_ip_type = fast_host->is_ipv6()
            ? galay::kernel::IPType::IPV6
            : galay::kernel::IPType::IPV4;
    }

    m_host_header = build_host_header(endpoint_result->host, endpoint_result->port, endpoint_result->ipv6);
    m_serialized_request_prefix = "POST " + m_api_prefix + "/";
    m_serialized_request_headers =
        " HTTP/1.1\r\n"
        "Host: " + m_host_header + "\r\n"
        "Accept: application/json\r\n"
        "Connection: " + std::string(m_network_config.keepalive ? "keep-alive" : "close") + "\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: ";
    auto shared_cfg = std::make_shared<details::EtcdClientSharedConfig>();
    shared_cfg->scheduler = m_scheduler;
    shared_cfg->network_config = m_network_config;
    shared_cfg->credentials = m_config.credentials;
    shared_cfg->api_prefix = m_api_prefix;
    shared_cfg->host_header = m_host_header;
    shared_cfg->endpoint_host = m_endpoint_host;
    shared_cfg->auth_state = m_auth_state;
    shared_cfg->endpoint_port = m_endpoint_port;
    shared_cfg->endpoint_ipv6 = m_endpoint_ipv6;
    shared_cfg->password_auth_flow = needs_password_auth_flow();
    m_shared_config = std::move(shared_cfg);
    m_endpoint_valid = true;
}

AsyncEtcdClient::~AsyncEtcdClient()
{
    if (m_watch_registry != nullptr) {
        m_watch_registry->destroying.store(true, std::memory_order_seq_cst);
    }
    disable_watch_callbacks();
    stop_watch_workers();
    retire_client_socket();
}

void AsyncEtcdClient::retire_client_socket() noexcept
{
    m_http_session.reset();
    m_connected = false;
    if (m_socket != nullptr) {
        retire_etcd_socket_safely(m_scheduler, std::move(m_socket));
    }
}

std::string AsyncEtcdClient::current_auth_token() const
{
    if (m_auth_state != nullptr) {
        return m_auth_state->load();
    }
    return std::string(m_config.credentials.effective_static_token());
}

void AsyncEtcdClient::store_auth_token(std::string token)
{
    if (m_auth_state != nullptr) {
        m_auth_state->store(std::move(token));
    }
}

bool AsyncEtcdClient::needs_password_auth_flow() const noexcept
{
    return m_config.credentials.has_password_credentials() &&
           m_config.credentials.effective_static_token().empty();
}

void AsyncEtcdClient::disable_watch_callbacks() noexcept
{
    if (m_watch_registry == nullptr) {
        return;
    }
    SpinFlagGuard lock(m_watch_registry->lock);
    if (m_watch_registry->watch_alive != nullptr) {
        m_watch_registry->watch_alive->store(false, std::memory_order_seq_cst);
    }
}

std::shared_ptr<std::atomic<bool>> AsyncEtcdClient::ensure_watch_alive_gate()
{
    if (m_watch_registry == nullptr) {
        return std::make_shared<std::atomic<bool>>(false);
    }
    SpinFlagGuard lock(m_watch_registry->lock);
    if (m_watch_registry->destroying.load(std::memory_order_acquire)) {
        if (m_watch_registry->watch_alive == nullptr) {
            m_watch_registry->watch_alive = std::make_shared<std::atomic<bool>>(false);
        }
        m_watch_registry->watch_alive->store(false, std::memory_order_seq_cst);
        return m_watch_registry->watch_alive;
    }
    if (m_watch_registry->watch_alive == nullptr ||
        !m_watch_registry->watch_alive->load(std::memory_order_acquire)) {
        m_watch_registry->watch_alive = std::make_shared<std::atomic<bool>>(true);
    }
    return m_watch_registry->watch_alive;
}

bool AsyncEtcdClient::has_active_watch_workers() noexcept
{
    if (m_watch_registry == nullptr ||
        !m_watch_registry->has_workers.load(std::memory_order_acquire)) {
        return false;
    }
    SpinFlagGuard lock(m_watch_registry->lock);
    m_watch_registry->prune_exited_locked();
    return !m_watch_registry->workers.empty();
}

bool AsyncEtcdClient::register_watch_worker(std::shared_ptr<WatchWorkerState> worker)
{
    if (m_watch_registry == nullptr) {
        return false;
    }
    return m_watch_registry->try_register_worker(std::move(worker));
}

#include "../details/awaitable.inl"

bool AsyncEtcdClient::start_async_connect_task(
    std::shared_ptr<details::AsyncConnectWaitState>& out_state)
{
    reset_last_operation();
    if (m_scheduler == nullptr || m_shared_config == nullptr) {
        set_error(EtcdErrorType::kInternal, "IOScheduler is null");
        return false;
    }

    auto wait_state = std::make_shared<details::AsyncConnectWaitState>();
    wait_state->scheduler = m_scheduler;
    wait_state->resolved_host = m_server_host;
    wait_state->ip_type = m_ip_type;
    std::shared_ptr<WatchWorkerState> op_worker(wait_state, &wait_state->worker);
    if (!register_watch_worker(op_worker)) {
        set_error(EtcdErrorType::kConnection, "etcd client is closing or destroying");
        return false;
    }

    const auto connect_timeout = m_network_config.is_request_timeout_enabled()
        ? m_network_config.request_timeout
        : std::chrono::milliseconds(5000);

    auto connect_coro = [](std::shared_ptr<const details::EtcdClientSharedConfig> cfg,
                           std::chrono::milliseconds timeout_ms,
                           std::shared_ptr<details::AsyncConnectWaitState> state,
                           AsyncWaiterNotifyFallback<details::AsyncConnectWaitState, EtcdBoolResult> fallback,
                           DrainToken drain_token)
        -> galay::kernel::Task<void> {
        (void)drain_token;
        std::unique_ptr<galay::async::AsyncTcpSocket> local_socket;
        std::unique_ptr<galay::http::HttpSession> local_session;
        std::optional<galay::kernel::Host> local_host;
        galay::kernel::IPType local_ip_type = galay::kernel::IPType::IPV4;
        {
            SpinFlagGuard guard(state->state_lock);
            local_host = state->resolved_host;
            local_ip_type = state->ip_type;
        }

        auto is_aborted = [&]() noexcept {
            return state->worker.stop.load(std::memory_order_acquire) ||
                   state->cancelled.load(std::memory_order_acquire);
        };

        auto cleanup_local = [&]() noexcept {
            clear_worker_shutdown_fd(state->worker);
            local_session.reset();
            if (local_socket != nullptr) {
                retire_etcd_socket_safely(cfg->scheduler, std::move(local_socket));
            }
        };

        auto finish = [&](EtcdBoolResult res) {
            clear_worker_shutdown_fd(state->worker);
            {
                SpinFlagGuard guard(state->state_lock);
                if (local_host.has_value()) {
                    state->resolved_host = local_host;
                    state->ip_type = local_ip_type;
                }
                if (res.has_value() && *res && !is_aborted()) {
                    state->socket = std::move(local_socket);
                    state->http_session = std::move(local_session);
                } else if (!res.has_value()) {
                    state->error = res.error();
                }
            }
            cleanup_local();
            (void)state->waiter.notify(std::move(res));
            fallback.disarm();
        };

        if (is_aborted()) {
            finish(std::unexpected(EtcdError(EtcdErrorType::kConnection, "async connect aborted")));
            co_return;
        }

        if (!local_host.has_value()) {
            const auto hint = cfg->endpoint_ipv6
                ? galay::kernel::IPType::IPV6
                : galay::kernel::IPType::AUTO;
            auto resolved = co_await galay::kernel::async_resolve_host(
                cfg->endpoint_host, cfg->endpoint_port, hint)
                .timeout(timeout_ms);
            if (is_aborted()) {
                finish(std::unexpected(EtcdError(EtcdErrorType::kConnection, "async connect aborted")));
                co_return;
            }
            if (!resolved.has_value()) {
                finish(std::unexpected(map_kernel_io_error(resolved.error())));
                co_return;
            }
            local_host = *resolved;
            local_ip_type = resolved->is_ipv6()
                ? galay::kernel::IPType::IPV6
                : galay::kernel::IPType::IPV4;
        }

        auto open_session = [&]() -> galay::kernel::Task<EtcdBoolResult> {
            cleanup_local();
            if (is_aborted()) {
                co_return std::unexpected(
                    EtcdError(EtcdErrorType::kConnection, "async connect aborted"));
            }
            local_socket.reset(new (std::nothrow) galay::async::AsyncTcpSocket(local_ip_type));
            if (!local_socket || local_socket->handle().fd < 0) {
                cleanup_local();
                co_return std::unexpected(EtcdError(EtcdErrorType::kConnection, "Failed to create TCP socket"));
            }
            if (auto nb = local_socket->option().handle_non_block(); !nb.has_value()) {
                cleanup_local();
                co_return std::unexpected(map_kernel_io_error(nb.error()));
            }
            if (cfg->network_config.tcp_no_delay) {
                if (auto nd = local_socket->option().handle_tcp_no_delay(); !nd.has_value()) {
                    cleanup_local();
                    co_return std::unexpected(map_kernel_io_error(nd.error()));
                }
            }
            bind_worker_shutdown_fd(state->worker, local_socket->handle().fd);
            if (is_aborted()) {
                cleanup_local();
                co_return std::unexpected(
                    EtcdError(EtcdErrorType::kConnection, "async connect aborted"));
            }
            auto conn_res = co_await local_socket->connect(*local_host).timeout(timeout_ms);
            if (is_aborted()) {
                cleanup_local();
                co_return std::unexpected(
                    EtcdError(EtcdErrorType::kConnection, "async connect aborted"));
            }
            if (!conn_res.has_value()) {
                cleanup_local();
                co_return std::unexpected(map_kernel_io_error(conn_res.error()));
            }
            local_session.reset(
                new (std::nothrow) galay::http::HttpSession(
                    *local_socket,
                    cfg->network_config.buffer_size));
            if (!local_session) {
                cleanup_local();
                co_return std::unexpected(EtcdError(EtcdErrorType::kInternal, "create http session failed"));
            }
            co_return true;
        };

        auto opened = co_await open_session();
        if (!opened.has_value()) {
            finish(std::unexpected(EtcdError(EtcdErrorType::kInternal, std::string(opened.error().message()))));
            co_return;
        }
        if (!opened->has_value()) {
            finish(std::unexpected(opened->error()));
            co_return;
        }

        if (cfg->password_auth_flow) {
            auto auth_body = build_authenticate_request_body(
                cfg->credentials.username,
                cfg->credentials.password);
            if (!auth_body.has_value()) {
                finish(std::unexpected(auth_body.error()));
                co_return;
            }
            std::string auth_req;
            serialize_post_raw_body(
                auth_req,
                cfg->api_prefix,
                "auth/authenticate",
                cfg->host_header,
                cfg->network_config.keepalive,
                std::string_view{},
                *auth_body);
            auto http_res = co_await local_session->send_serialized_request(std::move(auth_req))
                .timeout(timeout_ms);
            if (is_aborted()) {
                finish(std::unexpected(EtcdError(EtcdErrorType::kConnection, "async connect aborted")));
                co_return;
            }
            if (!http_res.has_value()) {
                finish(std::unexpected(map_http_error(http_res.error())));
                co_return;
            }
            if (!http_res->has_value()) {
                finish(std::unexpected(EtcdError(EtcdErrorType::kInternal, "empty auth response")));
                co_return;
            }
            auto resp = std::move(http_res->value());
            const int code = static_cast<int>(resp.header().code());
            const std::string body_str = resp.get_body_str();
            const bool keep_alive =
                cfg->network_config.keepalive &&
                resp.header().is_keep_alive() &&
                !resp.header().is_connection_close();
            if (!keep_alive) {
                cleanup_local();
            }
            if (code < 200 || code >= 300) {
                finish(std::unexpected(EtcdError(
                    EtcdErrorType::kServer,
                    "HTTP status=" + std::to_string(code) + ", body=" + body_str)));
                co_return;
            }
            auto token = parse_authenticate_response_token(body_str);
            if (!token.has_value()) {
                finish(std::unexpected(token.error()));
                co_return;
            }
            if (cfg->auth_state != nullptr) {
                cfg->auth_state->store(std::move(*token));
            }
            if (local_socket == nullptr || local_session == nullptr) {
                auto reopened = co_await open_session();
                if (!reopened.has_value()) {
                    finish(std::unexpected(EtcdError(
                        EtcdErrorType::kInternal, std::string(reopened.error().message()))));
                    co_return;
                }
                if (!reopened->has_value()) {
                    finish(std::unexpected(reopened->error()));
                    co_return;
                }
            }
        }

        finish(true);
        co_return;
    };

    AsyncWaiterNotifyFallback<details::AsyncConnectWaitState, EtcdBoolResult> fallback(
        wait_state,
        EtcdBoolResult(std::unexpected(EtcdError(EtcdErrorType::kInternal, "async connect cancelled"))));
    auto task = connect_coro(
        m_shared_config,
        connect_timeout,
        wait_state,
        std::move(fallback),
        DrainToken(std::move(op_worker)));
    if (!task.is_valid() || !galay::kernel::schedule_task(m_scheduler, std::move(task))) {
        if (m_watch_registry != nullptr) {
            SpinFlagGuard lock(m_watch_registry->lock);
            m_watch_registry->prune_exited_locked();
        }
        set_error(EtcdErrorType::kInternal, "failed to schedule async connect task");
        return false;
    }

    out_state = std::move(wait_state);
    return true;
}

bool AsyncEtcdClient::start_async_post_with_auth_task(
    std::string api_path,
    std::string body,
    std::optional<std::chrono::milliseconds> timeout,
    std::shared_ptr<details::AsyncPostAuthWaitState>& out_state)
{
    if (m_scheduler == nullptr || m_shared_config == nullptr) {
        set_error(EtcdErrorType::kInternal, "IOScheduler is null");
        return false;
    }

    auto wait_state = std::make_shared<details::AsyncPostAuthWaitState>();
    wait_state->scheduler = m_scheduler;
    wait_state->api_path = std::move(api_path);
    wait_state->req_body = std::move(body);
    wait_state->req_timeout = timeout;
    wait_state->resolved_host = m_server_host;
    wait_state->ip_type = m_ip_type;
    std::shared_ptr<WatchWorkerState> op_worker(wait_state, &wait_state->worker);
    if (!register_watch_worker(op_worker)) {
        set_error(EtcdErrorType::kConnection, "etcd client is closing or destroying");
        return false;
    }

    std::unique_ptr<galay::http::HttpSession> borrowed_session;
    std::unique_ptr<galay::async::AsyncTcpSocket> borrowed_socket;
    if (m_connected && m_socket != nullptr && m_http_session != nullptr) {
        m_connected = false;
        borrowed_session = std::move(m_http_session);
        borrowed_socket = std::move(m_socket);
    }

    auto post_coro = [](std::shared_ptr<const details::EtcdClientSharedConfig> cfg,
                        std::unique_ptr<galay::async::AsyncTcpSocket> local_socket,
                        std::unique_ptr<galay::http::HttpSession> local_session,
                        std::shared_ptr<details::AsyncPostAuthWaitState> state,
                        AsyncWaiterNotifyFallback<
                            details::AsyncPostAuthWaitState,
                            std::expected<std::string, EtcdError>> fallback,
                        DrainToken drain_token)
        -> galay::kernel::Task<void> {
        (void)drain_token;
        std::optional<galay::kernel::Host> local_host;
        galay::kernel::IPType local_ip_type = galay::kernel::IPType::IPV4;
        {
            SpinFlagGuard guard(state->state_lock);
            local_host = state->resolved_host;
            local_ip_type = state->ip_type;
        }
        uint64_t refreshes_delta = 0;
        const auto req_timeout = state->req_timeout;

        auto is_aborted = [&]() noexcept {
            return state->worker.stop.load(std::memory_order_acquire) ||
                   state->cancelled.load(std::memory_order_acquire);
        };

        auto cleanup_local = [&]() noexcept {
            clear_worker_shutdown_fd(state->worker);
            local_session.reset();
            if (local_socket != nullptr) {
                retire_etcd_socket_safely(cfg->scheduler, std::move(local_socket));
            }
        };

        if (local_socket != nullptr) {
            bind_worker_shutdown_fd(state->worker, local_socket->handle().fd);
        }

        auto load_token = [&]() -> std::string {
            if (cfg->auth_state != nullptr) {
                return cfg->auth_state->load();
            }
            return std::string(cfg->credentials.effective_static_token());
        };

        auto finish = [&](std::expected<std::string, EtcdError> res) {
            clear_worker_shutdown_fd(state->worker);
            {
                SpinFlagGuard guard(state->state_lock);
                state->auth_refreshes_delta = refreshes_delta;
                if (local_host.has_value()) {
                    state->resolved_host = local_host;
                    state->ip_type = local_ip_type;
                }
                if (!is_aborted() && local_socket != nullptr && local_session != nullptr) {
                    state->socket = std::move(local_socket);
                    state->http_session = std::move(local_session);
                }
            }
            cleanup_local();
            (void)state->waiter.notify(std::move(res));
            fallback.disarm();
        };

        if (is_aborted()) {
            finish(std::unexpected(EtcdError(EtcdErrorType::kConnection, "async request aborted")));
            co_return;
        }

        const auto effective_timeout = req_timeout.value_or(std::chrono::milliseconds(5000));

        auto ensure_tcp_connected = [&]() -> galay::kernel::Task<EtcdVoidResult> {
            if (is_aborted()) {
                cleanup_local();
                co_return std::unexpected(
                    EtcdError(EtcdErrorType::kConnection, "async request aborted"));
            }
            if (local_socket != nullptr && local_session != nullptr) {
                co_return EtcdVoidResult{};
            }
            if (!local_host.has_value()) {
                const auto hint = cfg->endpoint_ipv6
                    ? galay::kernel::IPType::IPV6
                    : galay::kernel::IPType::AUTO;
                auto resolved = co_await galay::kernel::async_resolve_host(
                    cfg->endpoint_host, cfg->endpoint_port, hint)
                    .timeout(effective_timeout);
                if (is_aborted()) {
                    co_return std::unexpected(
                        EtcdError(EtcdErrorType::kConnection, "async request aborted"));
                }
                if (!resolved.has_value()) {
                    co_return std::unexpected(map_kernel_io_error(resolved.error()));
                }
                local_host = *resolved;
                local_ip_type = resolved->is_ipv6()
                    ? galay::kernel::IPType::IPV6
                    : galay::kernel::IPType::IPV4;
            }

            cleanup_local();
            local_socket.reset(new (std::nothrow) galay::async::AsyncTcpSocket(local_ip_type));
            if (!local_socket || local_socket->handle().fd < 0) {
                cleanup_local();
                co_return std::unexpected(EtcdError(EtcdErrorType::kConnection, "Failed to create TCP socket"));
            }
            if (auto nb = local_socket->option().handle_non_block(); !nb.has_value()) {
                cleanup_local();
                co_return std::unexpected(map_kernel_io_error(nb.error()));
            }
            if (cfg->network_config.tcp_no_delay) {
                if (auto nd = local_socket->option().handle_tcp_no_delay(); !nd.has_value()) {
                    cleanup_local();
                    co_return std::unexpected(map_kernel_io_error(nd.error()));
                }
            }
            bind_worker_shutdown_fd(state->worker, local_socket->handle().fd);
            if (is_aborted()) {
                cleanup_local();
                co_return std::unexpected(
                    EtcdError(EtcdErrorType::kConnection, "async request aborted"));
            }
            auto conn_res = co_await local_socket->connect(*local_host).timeout(effective_timeout);
            if (is_aborted()) {
                cleanup_local();
                co_return std::unexpected(
                    EtcdError(EtcdErrorType::kConnection, "async request aborted"));
            }
            if (!conn_res.has_value()) {
                cleanup_local();
                co_return std::unexpected(map_kernel_io_error(conn_res.error()));
            }
            local_session.reset(
                new (std::nothrow) galay::http::HttpSession(
                    *local_socket,
                    cfg->network_config.buffer_size));
            if (!local_session) {
                cleanup_local();
                co_return std::unexpected(EtcdError(EtcdErrorType::kInternal, "create http session failed"));
            }
            co_return EtcdVoidResult{};
        };

        auto authenticate_once = [&](bool is_refresh) -> galay::kernel::Task<EtcdVoidResult> {
            auto tcp_ok = co_await ensure_tcp_connected();
            if (!tcp_ok.has_value()) {
                co_return std::unexpected(EtcdError(
                    EtcdErrorType::kInternal, std::string(tcp_ok.error().message())));
            }
            if (!tcp_ok->has_value()) {
                co_return std::unexpected(tcp_ok->error());
            }

            auto auth_body = build_authenticate_request_body(
                cfg->credentials.username,
                cfg->credentials.password);
            if (!auth_body.has_value()) {
                co_return std::unexpected(auth_body.error());
            }

            std::string auth_req;
            serialize_post_raw_body(
                auth_req,
                cfg->api_prefix,
                "auth/authenticate",
                cfg->host_header,
                cfg->network_config.keepalive,
                std::string_view{},
                *auth_body);
            auto http_res = req_timeout.has_value()
                ? co_await local_session->send_serialized_request(std::move(auth_req))
                      .timeout(*req_timeout)
                : co_await local_session->send_serialized_request(std::move(auth_req));
            if (is_aborted()) {
                cleanup_local();
                co_return std::unexpected(
                    EtcdError(EtcdErrorType::kConnection, "async request aborted"));
            }
            if (!http_res.has_value()) {
                cleanup_local();
                co_return std::unexpected(map_http_error(http_res.error()));
            }
            if (!http_res->has_value()) {
                cleanup_local();
                co_return std::unexpected(EtcdError(EtcdErrorType::kInternal, "http response incomplete"));
            }

            auto resp = std::move(http_res->value());
            const int status = static_cast<int>(resp.header().code());
            const std::string auth_resp_body = resp.get_body_str();
            const bool keep_alive =
                cfg->network_config.keepalive &&
                resp.header().is_keep_alive() &&
                !resp.header().is_connection_close();
            if (!keep_alive) {
                cleanup_local();
            }
            if (status < 200 || status >= 300) {
                co_return std::unexpected(EtcdError(
                    EtcdErrorType::kServer,
                    "HTTP status=" + std::to_string(status) + ", body=" + auth_resp_body));
            }
            auto token = parse_authenticate_response_token(auth_resp_body);
            if (!token.has_value()) {
                co_return std::unexpected(token.error());
            }
            if (cfg->auth_state != nullptr) {
                cfg->auth_state->store(std::move(*token));
            }
            if (is_refresh) {
                ++refreshes_delta;
            }
            co_return EtcdVoidResult{};
        };

        if (load_token().empty()) {
            auto lazy_auth = co_await authenticate_once(false);
            if (!lazy_auth.has_value()) {
                finish(std::unexpected(EtcdError(
                    EtcdErrorType::kInternal, std::string(lazy_auth.error().message()))));
                co_return;
            }
            if (!lazy_auth->has_value()) {
                finish(std::unexpected(lazy_auth->error()));
                co_return;
            }
        }

        bool retried_auth = false;
        while (true) {
            auto tcp_ok = co_await ensure_tcp_connected();
            if (!tcp_ok.has_value()) {
                finish(std::unexpected(EtcdError(
                    EtcdErrorType::kInternal, std::string(tcp_ok.error().message()))));
                co_return;
            }
            if (!tcp_ok->has_value()) {
                finish(std::unexpected(tcp_ok->error()));
                co_return;
            }

            std::string serialized;
            const std::string token = load_token();
            serialize_post_raw_body(
                serialized,
                cfg->api_prefix,
                state->api_path,
                cfg->host_header,
                cfg->network_config.keepalive,
                token,
                state->req_body);

            auto http_res = req_timeout.has_value()
                ? co_await local_session->send_serialized_request(std::move(serialized))
                      .timeout(*req_timeout)
                : co_await local_session->send_serialized_request(std::move(serialized));
            if (is_aborted()) {
                finish(std::unexpected(EtcdError(EtcdErrorType::kConnection, "async request aborted")));
                co_return;
            }
            if (!http_res.has_value()) {
                cleanup_local();
                finish(std::unexpected(map_http_error(http_res.error())));
                co_return;
            }
            if (!http_res->has_value()) {
                cleanup_local();
                finish(std::unexpected(EtcdError(EtcdErrorType::kInternal, "http response incomplete")));
                co_return;
            }

            auto resp = std::move(http_res->value());
            const int status_code = static_cast<int>(resp.header().code());
            std::string resp_body = resp.get_body_str();
            const bool keep_alive =
                cfg->network_config.keepalive &&
                resp.header().is_keep_alive() &&
                !resp.header().is_connection_close();
            if (!keep_alive) {
                cleanup_local();
            }

            if (!retried_auth && is_unauthenticated_response(status_code, resp_body)) {
                retried_auth = true;
                auto refreshed = co_await authenticate_once(true);
                if (!refreshed.has_value()) {
                    finish(std::unexpected(EtcdError(
                        EtcdErrorType::kInternal, std::string(refreshed.error().message()))));
                    co_return;
                }
                if (!refreshed->has_value()) {
                    finish(std::unexpected(refreshed->error()));
                    co_return;
                }
                continue;
            }

            if (status_code < 200 || status_code >= 300) {
                finish(std::unexpected(EtcdError(
                    EtcdErrorType::kServer,
                    "HTTP status=" + std::to_string(status_code) + ", body=" + resp_body)));
                co_return;
            }

            finish(std::move(resp_body));
            co_return;
        }
    };

    AsyncWaiterNotifyFallback<
        details::AsyncPostAuthWaitState,
        std::expected<std::string, EtcdError>>
        fallback(
            wait_state,
            std::expected<std::string, EtcdError>(
                std::unexpected(EtcdError(EtcdErrorType::kInternal, "async request cancelled"))));
    auto task = post_coro(
        m_shared_config,
        std::move(borrowed_socket),
        std::move(borrowed_session),
        wait_state,
        std::move(fallback),
        DrainToken(std::move(op_worker)));
    if (!task.is_valid() || !galay::kernel::schedule_task(m_scheduler, std::move(task))) {
        if (m_watch_registry != nullptr) {
            SpinFlagGuard lock(m_watch_registry->lock);
            m_watch_registry->prune_exited_locked();
        }
        set_error(EtcdErrorType::kInternal, "failed to schedule async auth request task");
        return false;
    }

    out_state = std::move(wait_state);
    return true;
}

AsyncEtcdClient::PostJsonAwaitable AsyncEtcdClient::post_json_internal(
    const std::string& api_path,
    const std::string& body,
    std::optional<std::chrono::milliseconds> force_timeout)
{
    return PostJsonAwaitable(*this, api_path, body, force_timeout);
}

std::string AsyncEtcdClient::build_serialized_post_request(std::string_view api_path,
                                                           std::string_view body) const
{
    std::string request;
    const std::string token = current_auth_token();
    serialize_post_raw_body(
        request,
        m_api_prefix,
        api_path,
        m_host_header,
        m_network_config.keepalive,
        token,
        body);
    return request;
}

AsyncEtcdClient::ConnectAwaitable AsyncEtcdClient::connect()
{
    return ConnectAwaitable(*this);
}

AsyncEtcdClient::CloseAwaitable AsyncEtcdClient::close()
{
    return CloseAwaitable(*this);
}

AsyncEtcdClient::PutAwaitable AsyncEtcdClient::put(const std::string& key,
                                                   const std::string& value,
                                                   std::optional<int64_t> lease_id)
{
    return PutAwaitable(*this, key, value, lease_id);
}

AsyncEtcdClient::GetAwaitable AsyncEtcdClient::get(const std::string& key,
                                                   bool prefix,
                                                   std::optional<int64_t> limit)
{
    return GetAwaitable(*this, key, prefix, limit);
}

AsyncEtcdClient::GetAwaitable AsyncEtcdClient::get_prefix(const std::string& prefix_key,
                                                          std::optional<int64_t> limit)
{
    return GetAwaitable(*this, prefix_key, true, limit);
}

AsyncEtcdClient::DeleteAwaitable AsyncEtcdClient::del(const std::string& key, bool prefix)
{
    return DeleteAwaitable(*this, key, prefix);
}

AsyncEtcdClient::GrantLeaseAwaitable AsyncEtcdClient::grant_lease(int64_t ttl_seconds)
{
    return GrantLeaseAwaitable(*this, ttl_seconds);
}

AsyncEtcdClient::KeepAliveAwaitable AsyncEtcdClient::keep_alive_once(int64_t lease_id)
{
    return KeepAliveAwaitable(*this, lease_id);
}

AsyncEtcdClient::RevokeLeaseAwaitable AsyncEtcdClient::revoke_lease(int64_t lease_id)
{
    return RevokeLeaseAwaitable(*this, lease_id);
}

AsyncEtcdClient::PipelineAwaitable AsyncEtcdClient::pipeline(std::span<const PipelineOp> operations)
{
    return PipelineAwaitable(*this, operations);
}

AsyncEtcdClient::PipelineAwaitable AsyncEtcdClient::pipeline(std::vector<PipelineOp> operations)
{
    return PipelineAwaitable(*this, std::span<const PipelineOp>(operations.data(), operations.size()));
}

EtcdBoolResult AsyncEtcdClient::watch(const std::string& key, WatchTaskHandler handler)
{
    return watch(key, EtcdWatchOptions{}, std::move(handler));
}

EtcdBoolResult AsyncEtcdClient::watch(const std::string& key,
                                      EtcdWatchOptions options,
                                      WatchTaskHandler handler)
{
    if (m_scheduler == nullptr) {
        EtcdError error(EtcdErrorType::kInternal, "IOScheduler is null");
        set_error(error);
        ETCD_LOG_ERROR("[async] [watch]", "scheduler is null key={}", key);
        return std::unexpected(error);
    }
    if (!handler) {
        EtcdError error(EtcdErrorType::kInvalidParam, "watch handler must not be empty");
        set_error(error);
        return std::unexpected(error);
    }

    auto alive_gate = ensure_watch_alive_gate();
    auto invoke_watch_task_handler = [](std::shared_ptr<std::atomic<bool>> alive,
                                        WatchTaskHandler cb,
                                        EtcdWatchResponse resp,
                                        DrainToken drain_token) -> galay::kernel::Task<void> {
        // drain_token 按值驻留于协程帧：即便在 initial_suspend() 被销毁也会安全递减 remaining。
        (void)drain_token;
        if (alive != nullptr && alive->load(std::memory_order_acquire) && cb) {
            auto user_task = cb(std::move(resp));
            if (user_task.is_valid()) {
                auto awaited = co_await std::move(user_task);
                if (!awaited.has_value()) {
                    ETCD_LOG_WARN("[async] [watch]", "watch task handler completed with error");
                }
            }
        }
        co_return;
    };

    return start_watch_worker(
        key,
        std::move(options),
        [registry = m_watch_registry,
         scheduler = m_scheduler,
         alive = std::move(alive_gate),
         handler = std::move(handler),
         invoke_watch_task_handler](EtcdWatchResponse response) mutable {
            if (scheduler == nullptr || !handler || registry == nullptr ||
                alive == nullptr || !alive->load(std::memory_order_acquire)) {
                return;
            }
            auto task_worker = std::make_shared<WatchWorkerState>();
            if (!registry->try_register_worker(task_worker, alive.get())) {
                return;
            }
            auto wrapped = invoke_watch_task_handler(
                alive, handler, std::move(response), DrainToken(task_worker));
            if (!wrapped.is_valid() ||
                !galay::kernel::schedule_task(scheduler, std::move(wrapped))) {
                ETCD_LOG_WARN("[async] [watch]", "schedule watch task handler failed");
            }
        });
}

EtcdBoolResult AsyncEtcdClient::watch(const std::string& key, WatchFunctionHandler handler)
{
    return watch(key, EtcdWatchOptions{}, std::move(handler));
}

EtcdBoolResult AsyncEtcdClient::watch(const std::string& key,
                                      EtcdWatchOptions options,
                                      WatchFunctionHandler handler)
{
    if (!handler) {
        EtcdError error(EtcdErrorType::kInvalidParam, "watch handler must not be empty");
        set_error(error);
        return std::unexpected(error);
    }

    auto alive_gate = ensure_watch_alive_gate();
    return start_watch_worker(
        key,
        std::move(options),
        [alive = std::move(alive_gate),
         handler = std::move(handler)](EtcdWatchResponse response) mutable {
            if (!handler || alive == nullptr || !alive->load(std::memory_order_acquire)) {
                return;
            }
            handler(std::move(response));
        });
}

bool AsyncEtcdClient::connected() const
{
    return m_connected;
}

EtcdBoolResult AsyncEtcdClient::start_watch_worker(
    const std::string& key,
    EtcdWatchOptions options,
    std::function<void(EtcdWatchResponse)> dispatch)
{
    reset_last_operation();

    if (!dispatch) {
        EtcdError error(EtcdErrorType::kInvalidParam, "watch handler must not be empty");
        set_error(error);
        ETCD_LOG_WARN("[async] [watch]", "watch handler is empty key={}", key);
        return std::unexpected(error);
    }

    auto endpoint_result = parse_endpoint(m_config.endpoint);
    if (!endpoint_result.has_value()) {
        EtcdError error(EtcdErrorType::kInvalidEndpoint, endpoint_result.error());
        set_error(error);
        ETCD_LOG_ERROR("[async] [watch]", "invalid endpoint endpoint={} key={} error={}",
                       m_config.endpoint,
                       key,
                       error.message());
        return std::unexpected(error);
    }
    if (endpoint_result->secure) {
        EtcdError error(
            EtcdErrorType::kInvalidEndpoint,
            "https endpoint is not supported in AsyncEtcdClient watch: " + m_config.endpoint);
        set_error(error);
        ETCD_LOG_WARN("[async] [watch]", "unsupported https endpoint={} key={}",
                      m_config.endpoint,
                      key);
        return std::unexpected(error);
    }

    auto initial_request_body = build_watch_request_body(key, options);
    if (!initial_request_body.has_value()) {
        set_error(initial_request_body.error());
        ETCD_LOG_WARN("[async] [watch]", "build watch request failed key={} error={}",
                      key,
                      initial_request_body.error().message());
        return std::unexpected(initial_request_body.error());
    }

    if (m_scheduler == nullptr) {
        EtcdError error(EtcdErrorType::kInvalidParam, "scheduler must not be null for coroutine watch");
        set_error(error);
        return std::unexpected(error);
    }
    if (!m_endpoint_valid || m_shared_config == nullptr) {
        EtcdError error(EtcdErrorType::kInvalidEndpoint,
                        m_endpoint_error.empty() ? "invalid etcd endpoint" : m_endpoint_error);
        set_error(error);
        return std::unexpected(error);
    }

    auto alive_gate = ensure_watch_alive_gate();
    auto worker = std::make_shared<WatchWorkerState>();
    if (!register_watch_worker(worker)) {
        EtcdError error(EtcdErrorType::kConnection, "etcd client is closing or destroying");
        set_error(error);
        return std::unexpected(error);
    }

    const std::optional<galay::kernel::Host> cached_host = m_server_host;
    const std::string watch_key = key;

    auto run_watch = [](std::shared_ptr<const details::EtcdClientSharedConfig> cfg,
                        std::shared_ptr<WatchWorkerState> worker_state,
                        std::shared_ptr<std::atomic<bool>> alive,
                        std::optional<galay::kernel::Host> initial_host,
                        std::string key_name,
                        EtcdWatchOptions watch_options,
                        std::function<void(EtcdWatchResponse)> on_event,
                        DrainToken drain_token) -> galay::kernel::Task<void> {
        // drain_token 按值持有：即使协程帧在 initial_suspend() 提前销毁，~EtcdDrainToken() 也会通知排空完成。
        (void)drain_token;
        const auto& ep_host = cfg->endpoint_host;
        const uint16_t ep_port = cfg->endpoint_port;
        const bool ep_ipv6 = cfg->endpoint_ipv6;
        const auto& uri_prefix = cfg->api_prefix;
        const auto& host_hdr = cfg->host_header;
        const auto& creds = cfg->credentials;
        const auto& shared_auth = cfg->auth_state;
        const auto& net_cfg = cfg->network_config;

        struct WatchShutdownFdGuard
        {
            std::shared_ptr<WatchWorkerState> state;

            ~WatchShutdownFdGuard() noexcept
            {
                release();
            }

            void release() noexcept
            {
                if (!state) {
                    return;
                }
                const int owned_fd = state->fd.exchange(-1, std::memory_order_seq_cst);
                if (owned_fd >= 0) {
                    if (::close(owned_fd) != 0 && errno != EBADF) {
                        ETCD_LOG_DEBUG("[async] [watch]", "close duplicated watch fd failed errno={}", errno);
                    }
                }
            }
        };

        auto emit_if_alive = [&](EtcdWatchResponse response) {
            if (worker_state->stop.load(std::memory_order_acquire)) {
                return;
            }
            if (alive != nullptr && !alive->load(std::memory_order_acquire)) {
                return;
            }
            on_event(std::move(response));
        };

        int64_t next_start_revision = watch_options.start_revision.value_or(0);
        int64_t last_compact_Floor = 0;
        bool unrecoverable_cancel = false;
        auto tracked_on_event = [&](EtcdWatchResponse response) {
            if (!response.events.empty()) {
                int64_t max_mod_rev = 0;
                for (const auto& ev : response.events) {
                    if (ev.kv.mod_revision > max_mod_rev) {
                        max_mod_rev = ev.kv.mod_revision;
                    }
                }
                if (max_mod_rev > 0) {
                    next_start_revision = std::max(next_start_revision, max_mod_rev + 1);
                }
            } else if (response.created) {
                if (next_start_revision == 0 && response.header_revision > 0) {
                    next_start_revision = response.header_revision + 1;
                }
            } else if (!response.canceled &&
                       response.compact_revision == 0 &&
                       response.header_revision > 0) {
                next_start_revision = std::max(next_start_revision, response.header_revision + 1);
            }

            if (response.compact_revision > 0) {
                if (response.canceled && response.compact_revision <= last_compact_Floor) {
                    // 连续在同一或更低 compact_revision 被取消，停止重连防死循环。
                    unrecoverable_cancel = true;
                } else {
                    last_compact_Floor = response.compact_revision;
                    next_start_revision = std::max(next_start_revision, response.compact_revision);
                }
            }
            if (response.canceled && response.compact_revision == 0) {
                unrecoverable_cancel = true;
            }
            emit_if_alive(std::move(response));
        };

        const auto connect_timeout = net_cfg.is_request_timeout_enabled()
            ? net_cfg.request_timeout
            : std::chrono::seconds(5);

        auto resolve_watch_target = [&]() -> galay::kernel::Task<std::optional<galay::kernel::Host>> {
            if (initial_host.has_value()) {
                co_return initial_host;
            }
            const auto hint = ep_ipv6
                ? galay::kernel::IPType::IPV6
                : galay::kernel::IPType::AUTO;
            auto resolved = co_await galay::kernel::async_resolve_host(ep_host, ep_port, hint)
                .timeout(connect_timeout);
            if (!resolved.has_value()) {
                ETCD_LOG_ERROR("[async] [watch]", "async_resolve_host failed host={} port={} error={}",
                               ep_host, ep_port, resolved.error().message());
                co_return std::nullopt;
            }
            initial_host = *resolved;
            co_return initial_host;
        };

        auto refresh_watch_auth_token = [&](const galay::kernel::Host& target_host)
            -> galay::kernel::Task<bool> {
            auto auth_body = build_authenticate_request_body(creds.username, creds.password);
            if (!auth_body.has_value()) {
                co_return false;
            }
            const auto sock_ip = target_host.is_ipv6()
                ? galay::kernel::IPType::IPV6
                : galay::kernel::IPType::IPV4;
            galay::async::AsyncTcpSocket auth_sock(sock_ip);
            if (auth_sock.handle().fd < 0) {
                co_return false;
            }
            if (!auth_sock.option().handle_non_block()) {
                auto cl = co_await auth_sock.close();
                (void)cl; // 关闭失败在鉴权辅助连接销毁路径忽略。
                co_return false;
            }
            if (net_cfg.tcp_no_delay) {
                (void)auth_sock.option().handle_tcp_no_delay(); // 辅助连接尽力设置 TCP_NODELAY。
            }
            auto conn_res = co_await auth_sock.connect(target_host).timeout(connect_timeout);
            if (!conn_res.has_value()) {
                auto cl = co_await auth_sock.close();
                (void)cl; // 建连失败后清理底层句柄。
                co_return false;
            }
            galay::http::HttpSession session(auth_sock, std::max<size_t>(net_cfg.buffer_size, 1024));
            std::string auth_req;
            serialize_post_raw_body(
                auth_req, uri_prefix, "auth/authenticate", host_hdr, false,
                std::string_view{}, *auth_body);
            auto http_res = co_await session.send_serialized_request(std::move(auth_req))
                .timeout(connect_timeout);
            auto cl = co_await auth_sock.close();
            (void)cl; // 请求完成后关闭短连接。
            if (!http_res.has_value() || !http_res->has_value()) {
                co_return false;
            }
            const int status = static_cast<int>(http_res->value().header().code());
            if (status < 200 || status >= 300) {
                co_return false;
            }
            auto tok = parse_authenticate_response_token(http_res->value().get_body_str());
            if (!tok.has_value()) {
                co_return false;
            }
            if (shared_auth != nullptr) {
                shared_auth->store(std::move(*tok));
            }
            co_return true;
        };

        auto build_watch_http_request = [&]() -> std::expected<std::string, EtcdError> {
            EtcdWatchOptions current_opts = watch_options;
            if (next_start_revision > 0) {
                current_opts.start_revision = next_start_revision;
            }
            const std::string token = shared_auth != nullptr
                ? shared_auth->load()
                : std::string(creds.effective_static_token());
            std::string req;
            auto built = serialize_watch_http_request(
                req,
                uri_prefix,
                host_hdr,
                net_cfg.keepalive,
                token,
                key_name,
                current_opts);
            if (!built.has_value()) {
                return std::unexpected(built.error());
            }
            return req;
        };

        auto sleep_backoff = [&]() -> galay::kernel::Task<void> {
            auto remaining = watch_options.reconnect_backoff.count() > 0
                ? watch_options.reconnect_backoff
                : std::chrono::milliseconds(50);
            while (remaining.count() > 0 && !worker_state->stop.load(std::memory_order_acquire)) {
                const auto slice = std::min(remaining, std::chrono::milliseconds(25));
                co_await galay::kernel::sleep(slice);
                remaining -= slice;
            }
            co_return;
        };

        bool refreshed_auth_for_cycle = false;
        while (!worker_state->stop.load(std::memory_order_acquire)) {
            auto target_opt = co_await resolve_watch_target();
            if (!target_opt.has_value() || !target_opt->has_value()) {
                if (!watch_options.auto_reconnect || worker_state->stop.load(std::memory_order_acquire)) {
                    break;
                }
                co_await sleep_backoff();
                continue;
            }
            const galay::kernel::Host target_host = **target_opt;
            const auto socket_ip_type = target_host.is_ipv6()
                ? galay::kernel::IPType::IPV6
                : galay::kernel::IPType::IPV4;

            if (creds.has_password_credentials() &&
                creds.effective_static_token().empty() &&
                shared_auth != nullptr &&
                shared_auth->load().empty()) {
                auto acquired = co_await refresh_watch_auth_token(target_host);
                if (!acquired.has_value() || !*acquired) {
                    EtcdWatchResponse err_resp;
                    err_resp.canceled = true;
                    err_resp.cancel_reason = "watch authentication failed";
                    err_resp.error = EtcdError(EtcdErrorType::kServer, "watch authentication failed");
                    emit_if_alive(std::move(err_resp));
                    break;
                }
            }

            auto watch_request_res = build_watch_http_request();
            if (!watch_request_res.has_value()) {
                ETCD_LOG_ERROR("[async] [watch]", "build watch request failed key={} error={}",
                               key_name, watch_request_res.error().message());
                break;
            }
            const std::string watch_request = std::move(watch_request_res.value());

            galay::async::AsyncTcpSocket socket(socket_ip_type);
            if (socket.handle().fd < 0) {
                ETCD_LOG_ERROR("[async] [watch]", "socket create failed key={}", key_name);
                if (!watch_options.auto_reconnect) {
                    break;
                }
                co_await sleep_backoff();
                continue;
            }
            if (auto nb = socket.option().handle_non_block(); !nb) {
                ETCD_LOG_ERROR("[async] [watch]", "set nonblock failed key={} error={}",
                               key_name, nb.error().message());
                auto close_res = co_await socket.close();
                if (!close_res) {
                    ETCD_LOG_DEBUG("[async] [watch]", "close failed key={}", key_name);
                }
                break;
            }
            if (net_cfg.tcp_no_delay) {
                if (auto nd = socket.option().handle_tcp_no_delay(); !nd) {
                    ETCD_LOG_WARN("[async] [watch]", "set TCP_NODELAY failed key={} error={}",
                                  key_name, nd.error().message());
                }
            }

            // 在 connect 之前 dup 独立取消句柄，确保取消方 shutdown 永远只作用于受控 fd，绝不命中回收后的 fd。
            const int watch_shutdown_fd = ::fcntl(socket.handle().fd, F_DUPFD_CLOEXEC, 0);
            if (watch_shutdown_fd < 0) {
                ETCD_LOG_ERROR("[async] [watch]", "dup watch fd failed key={} errno={}",
                               key_name, errno);
                auto close_res = co_await socket.close();
                if (!close_res) {
                    ETCD_LOG_DEBUG("[async] [watch]", "close failed key={}", key_name);
                }
                if (!watch_options.auto_reconnect || worker_state->stop.load(std::memory_order_acquire)) {
                    break;
                }
                co_await sleep_backoff();
                continue;
            }

            WatchShutdownFdGuard dup_fd_guard{worker_state};
            const int prev_fd = worker_state->fd.exchange(watch_shutdown_fd, std::memory_order_seq_cst);
            if (prev_fd >= 0) {
                (void)::close(prev_fd); // 防御性关闭遗留重复 fd。
            }
            if (worker_state->stop.load(std::memory_order_seq_cst)) {
                dup_fd_guard.release();
                auto close_res = co_await socket.close();
                if (!close_res) {
                    ETCD_LOG_DEBUG("[async] [watch]", "close failed key={}", key_name);
                }
                break;
            }

            auto conn_res = co_await socket.connect(target_host).timeout(connect_timeout);
            if (!conn_res) {
                ETCD_LOG_ERROR("[async] [watch]", "coroutine watch connect failed key={} error={}",
                               key_name, conn_res.error().message());
                dup_fd_guard.release();
                auto close_res = co_await socket.close();
                if (!close_res) {
                    ETCD_LOG_DEBUG("[async] [watch]", "close failed key={}", key_name);
                }
                if (!watch_options.auto_reconnect || worker_state->stop.load(std::memory_order_acquire)) {
                    break;
                }
                co_await sleep_backoff();
                continue;
            }

            bool send_ok = true;
            size_t sent = 0;
            while (sent < watch_request.size() && !worker_state->stop.load(std::memory_order_acquire)) {
                auto send_res = co_await socket
                                    .send(watch_request.data() + sent, watch_request.size() - sent)
                                    .timeout(connect_timeout);
                if (!send_res || send_res.value() == 0) {
                    ETCD_LOG_ERROR("[async] [watch]", "send watch request failed key={}", key_name);
                    send_ok = false;
                    break;
                }
                sent += send_res.value();
            }

            bool retry_after_auth_refresh = false;
            if (send_ok && !worker_state->stop.load(std::memory_order_acquire)) {
                std::string raw_header;
                raw_header.reserve(std::max<size_t>(net_cfg.buffer_size, 1024) * 2);
                std::vector<char> buffer(std::max<size_t>(net_cfg.buffer_size, 1024));
                std::optional<ParsedHttpHeaders> headers = std::nullopt;
                std::string line_buffer;
                ChunkStreamDecoder chunked_decoder;
                size_t remaining_content_length = 0;
                bool body_error = false;
                bool peer_eof = false;
                std::optional<EtcdError> stream_envelope_error;
                std::string failing_line;

                auto handle_dispatch_failure = [&](const EtcdError& err, std::string_view raw_line) {
                    if (!refreshed_auth_for_cycle &&
                        creds.has_password_credentials() &&
                        creds.effective_static_token().empty() &&
                        is_unauthenticated_response(200, raw_line)) {
                        retry_after_auth_refresh = true;
                        return;
                    }
                    stream_envelope_error = err;
                    if (err.type() == EtcdErrorType::kServer) {
                        EtcdWatchResponse err_resp;
                        err_resp.canceled = true;
                        err_resp.cancel_reason = err.message();
                        err_resp.error = err;
                        emit_if_alive(std::move(err_resp));
                        unrecoverable_cancel = true;
                    }
                };

                auto process_body = [&](std::string_view chunk) -> bool {
                    if (!headers.has_value()) {
                        body_error = true;
                        return false;
                    }

                    if (headers->chunked) {
                        std::string decoded;
                        std::string chunk_error;
                        if (!chunked_decoder.append(chunk, decoded, chunk_error)) {
                            body_error = true;
                            return false;
                        }
                        if (!decoded.empty()) {
                            if (decoded.size() > kMaxChunkedBodyBytes - line_buffer.size()) {
                                body_error = true;
                                return false;
                            }
                            line_buffer.append(decoded);
                            EtcdError dispatch_error(EtcdErrorType::kSuccess);
                            failing_line.clear();
                            size_t dispatched_lines = 0;
                            if (!dispatch_watch_lines(
                                    line_buffer, tracked_on_event, &dispatch_error, &failing_line,
                                    &dispatched_lines)) {
                                body_error = true;
                                handle_dispatch_failure(dispatch_error, failing_line);
                                return false;
                            }
                            if (dispatched_lines > 0) {
                                chunked_decoder.on_watch_record_dispatched();
                                refreshed_auth_for_cycle = false;
                            }
                        }
                        return !chunked_decoder.complete() && !unrecoverable_cancel;
                    }

                    std::string_view to_append = chunk;
                    if (headers->content_length.has_value()) {
                        const size_t take = std::min(remaining_content_length, chunk.size());
                        to_append = chunk.substr(0, take);
                        remaining_content_length -= take;
                    }
                    if (!to_append.empty()) {
                        if (to_append.size() > kMaxChunkedBodyBytes - line_buffer.size()) {
                            body_error = true;
                            return false;
                        }
                        line_buffer.append(to_append.data(), to_append.size());
                        EtcdError dispatch_error(EtcdErrorType::kSuccess);
                        failing_line.clear();
                        size_t dispatched_lines = 0;
                        if (!dispatch_watch_lines(
                                line_buffer, tracked_on_event, &dispatch_error, &failing_line,
                                &dispatched_lines)) {
                            body_error = true;
                            handle_dispatch_failure(dispatch_error, failing_line);
                            return false;
                        }
                        if (dispatched_lines > 0) {
                            refreshed_auth_for_cycle = false;
                        }
                    }
                    if (unrecoverable_cancel) {
                        return false;
                    }
                    return !headers->content_length.has_value() || remaining_content_length > 0;
                };

                while (!worker_state->stop.load(std::memory_order_acquire) && !unrecoverable_cancel) {
                    auto recv_res = co_await socket.recv(buffer.data(), buffer.size());
                    if (!recv_res) {
                        body_error = true;
                        if (!worker_state->stop.load(std::memory_order_acquire)) {
                            ETCD_LOG_ERROR("[async] [watch]", "recv failed key={} error={}",
                                           key_name, recv_res.error().message());
                        }
                        break;
                    }
                    const size_t recv_bytes = recv_res.value();
                    if (recv_bytes == 0) {
                        peer_eof = true;
                        ETCD_LOG_INFO("[async] [watch]", "worker peer closed key={}", key_name);
                        break;
                    }

                    std::string_view incoming(buffer.data(), recv_bytes);
                    if (!headers.has_value()) {
                        raw_header.append(incoming.data(), incoming.size());
                        const size_t header_end = raw_header.find("\r\n\r\n");
                        if (header_end == std::string::npos) {
                            if (raw_header.size() > kMaxWatchHeaderBytes) {
                                body_error = true;
                                ETCD_LOG_WARN("[async] [watch]",
                                              "watch response header too large key={} bytes={}",
                                              key_name, raw_header.size());
                                break;
                            }
                            continue;
                        }
                        if (header_end > kMaxWatchHeaderBytes) {
                            body_error = true;
                            ETCD_LOG_WARN("[async] [watch]",
                                          "watch response header too large key={} bytes={}",
                                          key_name, header_end);
                            break;
                        }

                        auto parsed_headers = parse_http_headers(
                            std::string_view(raw_header.data(), header_end));
                        if (!parsed_headers.has_value()) {
                            body_error = true;
                            ETCD_LOG_WARN("[async] [watch]",
                                          "parse response header failed key={} error={}",
                                          key_name, parsed_headers.error().message());
                            break;
                        }
                        headers = parsed_headers.value();
                        if (headers->status_code < 200 || headers->status_code >= 300) {
                            body_error = true;
                            if (!refreshed_auth_for_cycle &&
                                headers->status_code == 401 &&
                                creds.has_password_credentials() &&
                                creds.effective_static_token().empty()) {
                                retry_after_auth_refresh = true;
                                break;
                            }
                            if (headers->status_code >= 400 && headers->status_code < 500) {
                                EtcdError http_err(
                                    EtcdErrorType::kServer,
                                    "watch HTTP status=" + std::to_string(headers->status_code));
                                EtcdWatchResponse err_resp;
                                err_resp.canceled = true;
                                err_resp.cancel_reason = http_err.message();
                                err_resp.error = http_err;
                                emit_if_alive(std::move(err_resp));
                                unrecoverable_cancel = true;
                            }
                            ETCD_LOG_WARN("[async] [watch]", "unexpected http status key={} status={}",
                                          key_name, headers->status_code);
                            break;
                        }
                        if (headers->content_length.has_value()) {
                            if (headers->content_length.value() > kMaxChunkedBodyBytes) {
                                body_error = true;
                                ETCD_LOG_WARN("[async] [watch]",
                                              "watch content-length too large key={} bytes={}",
                                              key_name, headers->content_length.value());
                                break;
                            }
                            remaining_content_length = headers->content_length.value();
                        }

                        const size_t body_offset = header_end + 4;
                        if (raw_header.size() > body_offset) {
                            const std::string_view initial_body(
                                raw_header.data() + body_offset,
                                raw_header.size() - body_offset);
                            if (!process_body(initial_body)) {
                                break;
                            }
                        } else if (headers->content_length.has_value() &&
                                   remaining_content_length == 0) {
                            break;
                        }
                        raw_header.clear();
                        continue;
                    }

                    if (!process_body(incoming)) {
                        ETCD_LOG_WARN("[async] [watch]", "process watch body stopped key={}", key_name);
                        break;
                    }
                }

                const bool body_complete =
                    headers.has_value() &&
                    !body_error &&
                    !worker_state->stop.load(std::memory_order_acquire) &&
                    (headers->chunked
                         ? chunked_decoder.complete()
                         : (headers->content_length.has_value()
                                ? remaining_content_length == 0
                                : peer_eof));
                if (body_complete && !line_buffer.empty()) {
                    line_buffer.push_back('\n');
                    EtcdError dispatch_error(EtcdErrorType::kSuccess);
                    failing_line.clear();
                    if (!dispatch_watch_lines(
                            line_buffer, tracked_on_event, &dispatch_error, &failing_line)) {
                        handle_dispatch_failure(dispatch_error, failing_line);
                        ETCD_LOG_WARN("[async] [watch]",
                                      "trailing watch line parse failed key={} error={}",
                                      key_name,
                                      dispatch_error.message());
                    }
                }
            }

            dup_fd_guard.release();
            auto close_res = co_await socket.close();
            if (!close_res) {
                ETCD_LOG_DEBUG("[async] [watch]", "close failed key={}", key_name);
            }

            if (retry_after_auth_refresh && !worker_state->stop.load(std::memory_order_acquire)) {
                refreshed_auth_for_cycle = true;
                auto refreshed = co_await refresh_watch_auth_token(target_host);
                if (refreshed.has_value() && *refreshed) {
                    continue;
                }
                EtcdWatchResponse err_resp;
                err_resp.canceled = true;
                err_resp.cancel_reason = "watch re-authentication failed";
                err_resp.error = EtcdError(EtcdErrorType::kServer, "watch re-authentication failed");
                emit_if_alive(std::move(err_resp));
                break;
            }

            if (unrecoverable_cancel ||
                !watch_options.auto_reconnect ||
                worker_state->stop.load(std::memory_order_acquire)) {
                break;
            }
            co_await sleep_backoff();
        }

        ETCD_LOG_INFO("[async] [watch]", "coroutine watch stopped key={}", key_name);
        co_return;
    };

    auto watch_task = run_watch(
        m_shared_config,
        worker,
        std::move(alive_gate),
        cached_host,
        watch_key,
        std::move(options),
        std::move(dispatch),
        DrainToken(worker));
    if (!watch_task.is_valid() ||
        !galay::kernel::schedule_task(m_scheduler, std::move(watch_task))) {
        // watch_task 销毁时 ~DrainToken() 自动将 worker->exited 置为 true，再修剪列表即可。
        if (m_watch_registry != nullptr) {
            SpinFlagGuard lock(m_watch_registry->lock);
            m_watch_registry->prune_exited_locked();
        }
        EtcdError error(EtcdErrorType::kInternal, "failed to schedule coroutine watch task");
        set_error(error);
        return std::unexpected(error);
    }

    return true;
}

void AsyncEtcdClient::stop_watch_workers()
{
    std::vector<std::shared_ptr<WatchWorkerState>> workers;
    if (m_watch_registry != nullptr) {
        SpinFlagGuard lock(m_watch_registry->lock);
        workers.swap(m_watch_registry->workers);
        m_watch_registry->has_workers.store(false, std::memory_order_release);
    }

    for (const auto& worker : workers) {
        if (worker != nullptr) {
            worker->stop.store(true, std::memory_order_seq_cst);
            const int fd = worker->fd.exchange(-1, std::memory_order_seq_cst);
            if (fd >= 0) {
                int rc = 0;
                do {
                    rc = ::shutdown(fd, SHUT_RDWR);
                } while (rc < 0 && errno == EINTR);
                if (rc < 0 && errno != ENOTCONN) {
                    ETCD_LOG_DEBUG("[async] [watch]", "shutdown watch fd failed errno={}", errno);
                }
                if (::close(fd) != 0 && errno != EBADF) {
                    ETCD_LOG_DEBUG("[async] [watch]", "close watch shutdown fd failed errno={}", errno);
                }
            }
        }
    }
}

std::shared_ptr<AsyncEtcdClient::WatchDrainState> AsyncEtcdClient::begin_close_and_watch_drain()
{
    disable_watch_callbacks();

    std::vector<std::shared_ptr<WatchWorkerState>> workers;
    if (m_watch_registry != nullptr) {
        SpinFlagGuard lock(m_watch_registry->lock);
        m_watch_registry->prune_exited_locked();
        workers.swap(m_watch_registry->workers);
        m_watch_registry->has_workers.store(false, std::memory_order_release);
    }

    auto drain = std::make_shared<WatchDrainState>();
    drain->remaining.store(1, std::memory_order_relaxed);

    for (const auto& worker : workers) {
        if (worker == nullptr) {
            continue;
        }
        {
            SpinFlagGuard guard(worker->drain_lock);
            if (!worker->exited) {
                drain->remaining.fetch_add(1, std::memory_order_acq_rel);
                worker->drain = drain;
            }
        }

        worker->stop.store(true, std::memory_order_seq_cst);
        const int fd = worker->fd.exchange(-1, std::memory_order_seq_cst);
        if (fd >= 0) {
            int rc = 0;
            do {
                rc = ::shutdown(fd, SHUT_RDWR);
            } while (rc < 0 && errno == EINTR);
            if (rc < 0 && errno != ENOTCONN) {
                ETCD_LOG_DEBUG("[async] [watch]", "shutdown watch fd failed errno={}", errno);
            }
            if (::close(fd) != 0 && errno != EBADF) {
                ETCD_LOG_DEBUG("[async] [watch]", "close watch shutdown fd failed errno={}", errno);
            }
        }
    }

    m_http_session.reset();
    m_connected = false;
    if (m_socket != nullptr) {
        std::shared_ptr<galay::async::AsyncTcpSocket> sock_holder(m_socket.release());
        if (m_scheduler != nullptr) {
            drain->remaining.fetch_add(1, std::memory_order_acq_rel);
            auto close_sock_task = [](std::shared_ptr<galay::async::AsyncTcpSocket> s,
                                      std::shared_ptr<WatchDrainState> d,
                                      DrainToken drain_token) -> galay::kernel::Task<void> {
                // drain_token 按值持有，无论正常返回还是在 initial_suspend() 被销毁均安全递减 remaining。
                (void)drain_token;
                if (s != nullptr) {
                    auto cl = co_await s->close();
                    if (!cl.has_value()) {
                        SpinFlagGuard err_guard(d->error_lock);
                        d->close_error.emplace(map_kernel_io_error(cl.error()));
                    }
                }
                co_return;
            };
            auto task = close_sock_task(sock_holder, drain, DrainToken(drain));
            if (!task.is_valid() || !galay::kernel::schedule_task(m_scheduler, std::move(task))) {
                // 若调度器已停止，~DrainToken() 已递减 remaining，此处在无并发事件循环下安全关闭句柄。
                auto local_cl = sock_holder->close();
                (void)local_cl; // 调度器已停场景兜底释放句柄。
            }
        } else {
            auto local_cl = sock_holder->close();
            (void)local_cl; // 无调度器场景直接释放句柄。
        }
    }

    if (drain->remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        return nullptr;
    }
    return drain;
}

EtcdBoolResult AsyncEtcdClient::current_bool_result() const
{
    if (m_last_error.is_ok()) {
        return true;
    }
    return std::unexpected(m_last_error);
}

std::expected<std::string, EtcdError> AsyncEtcdClient::resume_post_or_current(
    PostJsonAwaitable* post_awaitable)
{
    if (post_awaitable == nullptr) {
        if (m_last_error.is_ok()) {
            return std::unexpected(EtcdError(EtcdErrorType::kInternal, "post awaitable not started"));
        }
        return std::unexpected(m_last_error);
    }

    auto post_result = post_awaitable->await_resume();
    if (!post_result.has_value()) {
        set_error(post_result.error());
        return std::unexpected(post_result.error());
    }

    return std::move(post_result.value());
}

void AsyncEtcdClient::reset_last_operation()
{
    m_last_error = EtcdError(EtcdErrorType::kSuccess);
}

void AsyncEtcdClient::set_error(EtcdErrorType type, const std::string& message)
{
    m_last_error = EtcdError(type, message);
}

void AsyncEtcdClient::set_error(EtcdError error)
{
    m_last_error = std::move(error);
}

} // namespace galay::etcd
