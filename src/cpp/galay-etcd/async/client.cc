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

constexpr size_t kMaxWatchHeaderBytes = 64 * 1024;
constexpr size_t kMaxChunkedBodyBytes = 64 * 1024 * 1024;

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

    if (scheduler != nullptr && galay::kernel::detail::current_scheduler() != scheduler) {
        std::shared_ptr<galay::async::AsyncTcpSocket> holder(socket.release());
        auto task = close_etcd_socket_detached_task(holder);
        if (task.is_valid() && galay::kernel::schedule_task(scheduler, std::move(task))) {
            return;
        }
        // 调度器已停止且无运行中的事件循环线程，安全本地兜底关闭。
        auto local_close = holder->close();
        return;
    }

    if (scheduler != nullptr && galay::kernel::detail::current_scheduler() == scheduler) {
        std::shared_ptr<galay::async::AsyncTcpSocket> holder(socket.release());
        auto task = close_etcd_socket_detached_task(holder);
        if (task.is_valid() && galay::kernel::schedule_task(scheduler, std::move(task))) {
            return;
        }
        auto local_close = holder->close();
        return;
    }

    auto local_close = socket->close();
    socket.reset();
}

struct ParsedHttpHeaders
{
    std::optional<size_t> content_length = std::nullopt;
    int status_code = 0;
    bool chunked = false;
    bool connection_close = false;
};

std::expected<ParsedHttpHeaders, EtcdError> parse_http_headers(std::string_view header_block)
{
    ParsedHttpHeaders headers;

    const size_t status_line_end = header_block.find("\r\n");
    const std::string_view status_line = status_line_end == std::string_view::npos
        ? header_block
        : header_block.substr(0, status_line_end);
    if (status_line.empty()) {
        return std::unexpected(EtcdError(EtcdErrorType::kParse, "invalid http response status line"));
    }
    const size_t first_space = status_line.find(' ');
    if (first_space == std::string_view::npos) {
        return std::unexpected(EtcdError(EtcdErrorType::kParse, "invalid http status line format"));
    }
    size_t second_space = status_line.find(' ', first_space + 1);
    if (second_space == std::string_view::npos) {
        second_space = status_line.size();
    }

    int status_code = 0;
    const std::string_view status_code_view =
        trim_ascii(status_line.substr(first_space + 1, second_space - first_space - 1));
    auto [status_ptr, status_ec] = std::from_chars(
        status_code_view.data(),
        status_code_view.data() + status_code_view.size(),
        status_code);
    if (status_ec != std::errc() || status_ptr != status_code_view.data() + status_code_view.size()) {
        return std::unexpected(EtcdError(EtcdErrorType::kParse, "invalid http status code"));
    }
    headers.status_code = status_code;

    size_t line_pos = status_line_end == std::string_view::npos
        ? header_block.size()
        : status_line_end + 2;
    while (line_pos < header_block.size()) {
        size_t line_end = header_block.find("\r\n", line_pos);
        if (line_end == std::string_view::npos) {
            line_end = header_block.size();
        }
        if (line_end == line_pos) {
            line_pos = line_end + 2;
            continue;
        }

        const std::string_view line = header_block.substr(line_pos, line_end - line_pos);
        const size_t colon = line.find(':');
        if (colon != std::string_view::npos) {
            const std::string_view key = trim_ascii(line.substr(0, colon));
            const std::string_view value = trim_ascii(line.substr(colon + 1));

            if (equals_ascii_ignore_case(key, "content-length")) {
                uint64_t parsed = 0;
                auto [len_ptr, len_ec] = std::from_chars(
                    value.data(),
                    value.data() + value.size(),
                    parsed);
                if (len_ec != std::errc() || len_ptr != value.data() + value.size()) {
                    return std::unexpected(EtcdError(EtcdErrorType::kParse, "invalid content-length value"));
                }
                if (parsed > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
                    return std::unexpected(EtcdError(EtcdErrorType::kParse, "content-length value too large"));
                }
                headers.content_length = static_cast<size_t>(parsed);
            } else if (equals_ascii_ignore_case(key, "transfer-encoding")) {
                if (contains_ascii_token_ignore_case(value, "chunked")) {
                    headers.chunked = true;
                }
            } else if (equals_ascii_ignore_case(key, "connection")) {
                headers.connection_close = contains_ascii_token_ignore_case(value, "close");
            }
        }

        line_pos = line_end + 2;
    }

    return headers;
}

class ChunkStreamDecoder
{
public:
    bool append(std::string_view encoded, std::string& decoded, std::string& error)
    {
        if (m_complete) {
            return true;
        }
        if (m_read_pos == m_buffer.size()) {
            m_buffer.clear();
            m_read_pos = 0;
        }

        const size_t unread = m_buffer.size() - m_read_pos;
        if (encoded.size() > kMaxChunkBufferBytes ||
            unread > kMaxChunkBufferBytes - encoded.size()) {
            error = "chunk buffer exceeds maximum limit";
            return false;
        }
        if (m_read_pos > 0 && m_buffer.size() > kMaxChunkBufferBytes - encoded.size()) {
            m_buffer.erase(0, m_read_pos);
            m_read_pos = 0;
        }
        m_buffer.append(encoded.data(), encoded.size());

        while (!m_complete) {
            const size_t avail = m_buffer.size() - m_read_pos;
            if (m_state == State::ReadSize) {
                const size_t line_end = m_buffer.find("\r\n", m_read_pos);
                if (line_end == std::string::npos) {
                    if (avail > kMaxWatchHeaderBytes) {
                        error = "chunk size line too large";
                        return false;
                    }
                    break;
                }
                if (line_end - m_read_pos > kMaxWatchHeaderBytes) {
                    error = "chunk size line too large";
                    return false;
                }

                std::string_view size_line = trim_ascii(
                    std::string_view(m_buffer.data() + m_read_pos, line_end - m_read_pos));
                const size_t ext_sep = size_line.find(';');
                if (ext_sep != std::string_view::npos) {
                    size_line = trim_ascii(size_line.substr(0, ext_sep));
                }
                if (size_line.empty()) {
                    error = "invalid chunk size line";
                    return false;
                }

                uint64_t chunk_size = 0;
                auto [size_ptr, size_ec] = std::from_chars(
                    size_line.data(),
                    size_line.data() + size_line.size(),
                    chunk_size,
                    16);
                if (size_ec != std::errc() || size_ptr != size_line.data() + size_line.size()) {
                    error = "invalid chunk size value";
                    return false;
                }
                if (chunk_size > static_cast<uint64_t>(std::numeric_limits<size_t>::max() - 2)) {
                    error = "chunk size overflows buffer bounds";
                    return false;
                }
                if (chunk_size > kMaxChunkedBodyBytes) {
                    error = "chunk size exceeds maximum limit";
                    return false;
                }

                m_read_pos = line_end + 2;
                m_expected_size = static_cast<size_t>(chunk_size);
                m_state = m_expected_size == 0 ? State::ReadTrailer : State::ReadData;
                continue;
            }

            if (m_state == State::ReadData) {
                if (avail < m_expected_size + 2) {
                    break;
                }
                if (decoded.size() > kMaxChunkedBodyBytes - m_expected_size) {
                    error = "decoded chunk exceeds maximum limit";
                    return false;
                }
                if (m_buffer.compare(m_read_pos + m_expected_size, 2, "\r\n") != 0) {
                    error = "missing CRLF after chunk data";
                    return false;
                }
                decoded.append(m_buffer.data() + m_read_pos, m_expected_size);
                m_read_pos += m_expected_size + 2;
                m_expected_size = 0;
                m_state = State::ReadSize;
                continue;
            }

            if (avail < 2) {
                break;
            }
            if (m_buffer.compare(m_read_pos, 2, "\r\n") == 0) {
                m_complete = true;
                m_read_pos += 2;
                break;
            }
            const size_t trailer_end = m_buffer.find("\r\n\r\n", m_read_pos);
            if (trailer_end == std::string::npos) {
                if (avail > kMaxWatchHeaderBytes) {
                    error = "chunk trailer too large";
                    return false;
                }
                break;
            }
            if (trailer_end - m_read_pos > kMaxWatchHeaderBytes) {
                error = "chunk trailer too large";
                return false;
            }
            m_complete = true;
            m_read_pos = trailer_end + 4;
            break;
        }

        if (m_read_pos == m_buffer.size()) {
            m_buffer.clear();
            m_read_pos = 0;
        } else if (m_read_pos >= 4096 && m_read_pos * 2 >= m_buffer.size()) {
            m_buffer.erase(0, m_read_pos);
            m_read_pos = 0;
        }
        return true;
    }

    bool complete() const noexcept
    {
        return m_complete;
    }

private:
    static constexpr size_t kMaxChunkBufferBytes =
        kMaxChunkedBodyBytes + (kMaxWatchHeaderBytes * 2) + 16;

    enum class State
    {
        ReadSize,
        ReadData,
        ReadTrailer,
    };

    std::string m_buffer;
    size_t m_read_pos = 0;
    size_t m_expected_size = 0;
    State m_state = State::ReadSize;
    bool m_complete = false;
};

bool dispatch_watch_lines(
    std::string& line_buffer,
    const std::function<void(EtcdWatchResponse)>& dispatch,
    EtcdError* error,
    std::string* failing_raw_line = nullptr)
{
    size_t cursor = 0;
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
            line_buffer.erase(0, cursor);
            return false;
        }
        dispatch(std::move(parsed.value()));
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

struct EtcdWatchWorkerState
{
    std::atomic<int> fd{-1};
    std::atomic<bool> stop{false};
    mutable std::atomic_flag drain_lock = ATOMIC_FLAG_INIT;
    bool exited = false;
    std::shared_ptr<EtcdWatchDrainState> drain;

    [[nodiscard]] bool is_exited() const noexcept
    {
        SpinFlagGuard guard(drain_lock);
        return exited;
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
    }

    [[nodiscard]] EndpointAsyncClientSlot* find_slot(const AsyncEtcdClient* client) noexcept
    {
        for (auto& slot : slots) {
            if (slot.client.get() == client) {
                return &slot;
            }
        }
        return nullptr;
    }

    void release(AsyncEtcdClient* client) noexcept
    {
        if (client == nullptr) {
            return;
        }
        EndpointAsyncClientSlot* slot = find_slot(client);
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

        if (excluded_endpoint.has_value() &&
            *excluded_endpoint < n &&
            unhealthy[*excluded_endpoint] == 0) {
            if (auto* s = try_ep(*excluded_endpoint); s != nullptr) {
                return s;
            }
        }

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
        std::atomic<bool> queue_failed{false};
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
    AsyncEtcdClient* client) noexcept
    : m_state(std::move(state))
    , m_client(client)
{
}

AsyncEtcdClientLease::AsyncEtcdClientLease(AsyncEtcdClientLease&& other) noexcept
    : m_state(std::move(other.m_state))
    , m_client(std::exchange(other.m_client, nullptr))
{
}

AsyncEtcdClientLease& AsyncEtcdClientLease::operator=(AsyncEtcdClientLease&& other) noexcept
{
    if (this != &other) {
        release();
        m_state = std::move(other.m_state);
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
    AsyncEtcdClient* const client = std::exchange(m_client, nullptr);
    auto state = std::move(m_state);
    if (state != nullptr && client != nullptr) {
        state->release(client);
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

size_t AsyncEtcdClusterClient::max_retry_attempts() const noexcept
{
    if (m_state == nullptr) {
        return 1;
    }
    SpinFlagGuard lock(m_state->policy_lock);
    return m_state->cluster_state.max_attempts();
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
    if (m_state == nullptr || m_state->init_error.has_value()) {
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
        AsyncEtcdClientLease probe_lease(m_state, slot->client.get());
        auto connected = co_await probe_lease->connect();
        SpinFlagGuard lock(m_state->policy_lock);
        if (connected.has_value()) {
            m_state->cluster_state.mark_probe_success(ep_idx);
        } else {
            m_state->cluster_state.mark_probe_failure(ep_idx, connected.error());
        }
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

    auto* slot = m_state->try_dequeue_preferred(excluded_endpoint);
    if (slot == nullptr) {
        return std::unexpected(
            EtcdError(EtcdErrorType::kPoolExhausted, "no idle AsyncEtcdClient"));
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
    return AsyncEtcdClientLease(m_state, slot->client.get());
}

void AsyncEtcdClusterClient::record_attempt_success(size_t endpoint_index)
{
    if (m_state == nullptr) {
        return;
    }
    SpinFlagGuard lock(m_state->policy_lock);
    m_state->cluster_state.mark_success(endpoint_index);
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
    return AsyncEtcdClientLease(m_state, slot->client.get());
}

galay::kernel::Task<AsyncEtcdClientAcquireResult>
AsyncEtcdClusterClient::acquire_connected()
{
    (void)co_await probe_due_endpoints();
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
                           AsyncEtcdClient& client) -> galay::kernel::Task<EtcdBoolResult> {
        co_return co_await client.put(k, v, lease_id);
    });
}

galay::kernel::Task<EtcdGetResult> AsyncEtcdClusterClient::get(
    std::string key,
    bool prefix,
    std::optional<int64_t> limit)
{
    return with_client([k = std::move(key), prefix, limit](
                           AsyncEtcdClient& client) -> galay::kernel::Task<EtcdGetResult> {
        co_return co_await client.get(k, prefix, limit);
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
                           AsyncEtcdClient& client) -> galay::kernel::Task<EtcdDeleteResult> {
        co_return co_await client.del(k, prefix);
    });
}

galay::kernel::Task<EtcdLeaseGrantResult> AsyncEtcdClusterClient::grant_lease(int64_t ttl_seconds)
{
    return with_client([ttl_seconds](
                           AsyncEtcdClient& client) -> galay::kernel::Task<EtcdLeaseGrantResult> {
        co_return co_await client.grant_lease(ttl_seconds);
    });
}

galay::kernel::Task<EtcdLeaseGrantResult> AsyncEtcdClusterClient::keep_alive_once(int64_t lease_id)
{
    return with_client([lease_id](
                           AsyncEtcdClient& client) -> galay::kernel::Task<EtcdLeaseGrantResult> {
        co_return co_await client.keep_alive_once(lease_id);
    });
}

galay::kernel::Task<EtcdBoolResult> AsyncEtcdClusterClient::revoke_lease(int64_t lease_id)
{
    return with_client([lease_id](
                           AsyncEtcdClient& client) -> galay::kernel::Task<EtcdBoolResult> {
        co_return co_await client.revoke_lease(lease_id);
    });
}

galay::kernel::Task<EtcdPipelineResult> AsyncEtcdClusterClient::pipeline(
    std::vector<PipelineOp> operations)
{
    return with_client([ops = std::move(operations)](
                           AsyncEtcdClient& client) -> galay::kernel::Task<EtcdPipelineResult> {
        co_return co_await client.pipeline(std::span<const PipelineOp>(ops.data(), ops.size()));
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
    , m_watch_alive(std::make_shared<std::atomic<bool>>(true))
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
    m_endpoint_valid = true;
}

AsyncEtcdClient::~AsyncEtcdClient()
{
    m_destroying.store(true, std::memory_order_seq_cst);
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
    SpinFlagGuard lock(m_watch_workers_lock);
    if (m_watch_alive != nullptr) {
        m_watch_alive->store(false, std::memory_order_seq_cst);
    }
}

std::shared_ptr<std::atomic<bool>> AsyncEtcdClient::ensure_watch_alive_gate()
{
    SpinFlagGuard lock(m_watch_workers_lock);
    if (m_destroying.load(std::memory_order_acquire)) {
        if (m_watch_alive == nullptr) {
            m_watch_alive = std::make_shared<std::atomic<bool>>(false);
        }
        m_watch_alive->store(false, std::memory_order_seq_cst);
        return m_watch_alive;
    }
    if (m_watch_alive == nullptr || !m_watch_alive->load(std::memory_order_acquire)) {
        m_watch_alive = std::make_shared<std::atomic<bool>>(true);
    }
    return m_watch_alive;
}

void AsyncEtcdClient::prune_exited_watch_workers_locked()
{
    std::erase_if(m_watch_workers, [](const std::shared_ptr<WatchWorkerState>& w) {
        return w == nullptr || w->is_exited();
    });
    m_has_watch_workers.store(!m_watch_workers.empty(), std::memory_order_release);
}

bool AsyncEtcdClient::has_active_watch_workers() noexcept
{
    if (!m_has_watch_workers.load(std::memory_order_acquire)) {
        return false;
    }
    SpinFlagGuard lock(m_watch_workers_lock);
    prune_exited_watch_workers_locked();
    return !m_watch_workers.empty();
}

void AsyncEtcdClient::register_watch_worker(std::shared_ptr<WatchWorkerState> worker)
{
    SpinFlagGuard lock(m_watch_workers_lock);
    prune_exited_watch_workers_locked();
    m_watch_workers.push_back(std::move(worker));
    m_has_watch_workers.store(true, std::memory_order_release);
}

#include "../details/awaitable.inl"

bool AsyncEtcdClient::start_async_connect_task(
    std::shared_ptr<details::AsyncConnectWaitState>& out_state)
{
    reset_last_operation();
    if (m_scheduler == nullptr) {
        set_error(EtcdErrorType::kInternal, "IOScheduler is null");
        return false;
    }

    auto wait_state = std::make_shared<details::AsyncConnectWaitState>();
    auto connect_coro = [](AsyncEtcdClient* self,
                           std::shared_ptr<details::AsyncConnectWaitState> state,
                           AsyncWaiterNotifyFallback<details::AsyncConnectWaitState, EtcdBoolResult> fallback)
        -> galay::kernel::Task<void> {
        auto finish = [&](EtcdBoolResult res) {
            if (!res.has_value()) {
                self->set_error(res.error());
            }
            (void)state->waiter.notify(std::move(res));
            fallback.disarm();
        };

        const auto connect_timeout = self->m_network_config.is_request_timeout_enabled()
            ? self->m_network_config.request_timeout
            : std::chrono::milliseconds(5000);

        if (!self->m_server_host.has_value()) {
            const auto hint = self->m_endpoint_ipv6
                ? galay::kernel::IPType::IPV6
                : galay::kernel::IPType::AUTO;
            auto resolved = co_await galay::kernel::async_resolve_host(
                self->m_endpoint_host, self->m_endpoint_port, hint)
                .timeout(connect_timeout);
            if (!resolved.has_value()) {
                finish(std::unexpected(map_kernel_io_error(resolved.error())));
                co_return;
            }
            self->m_server_host = *resolved;
            self->m_ip_type = resolved->is_ipv6()
                ? galay::kernel::IPType::IPV6
                : galay::kernel::IPType::IPV4;
        }

        auto open_session = [&]() -> galay::kernel::Task<EtcdBoolResult> {
            self->retire_client_socket();
            self->m_socket.reset(new (std::nothrow) galay::async::AsyncTcpSocket(self->m_ip_type));
            if (!self->m_socket || self->m_socket->handle().fd < 0) {
                co_return std::unexpected(EtcdError(EtcdErrorType::kConnection, "Failed to create TCP socket"));
            }
            if (auto nb = self->m_socket->option().handle_non_block(); !nb.has_value()) {
                self->retire_client_socket();
                co_return std::unexpected(map_kernel_io_error(nb.error()));
            }
            if (self->m_network_config.tcp_no_delay) {
                if (auto nd = self->m_socket->option().handle_tcp_no_delay(); !nd.has_value()) {
                    self->retire_client_socket();
                    co_return std::unexpected(map_kernel_io_error(nd.error()));
                }
            }
            auto conn_res = co_await self->m_socket->connect(*self->m_server_host).timeout(connect_timeout);
            if (!conn_res.has_value()) {
                self->retire_client_socket();
                co_return std::unexpected(map_kernel_io_error(conn_res.error()));
            }
            self->m_http_session.reset(
                new (std::nothrow) galay::http::HttpSession(
                    *self->m_socket,
                    self->m_network_config.buffer_size));
            if (!self->m_http_session) {
                self->retire_client_socket();
                co_return std::unexpected(EtcdError(EtcdErrorType::kInternal, "create http session failed"));
            }
            (void)self->ensure_watch_alive_gate();
            self->m_connected = true;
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

        if (self->needs_password_auth_flow()) {
            auto auth_body = build_authenticate_request_body(
                self->m_config.credentials.username,
                self->m_config.credentials.password);
            if (!auth_body.has_value()) {
                self->retire_client_socket();
                finish(std::unexpected(auth_body.error()));
                co_return;
            }
            std::string auth_req;
            serialize_post_raw_body(
                auth_req,
                self->m_api_prefix,
                "auth/authenticate",
                self->m_host_header,
                self->m_network_config.keepalive,
                std::string_view{},
                *auth_body);
            auto http_res = co_await self->m_http_session->send_serialized_request(std::move(auth_req))
                .timeout(connect_timeout);
            if (!http_res.has_value()) {
                self->retire_client_socket();
                finish(std::unexpected(map_http_error(http_res.error())));
                co_return;
            }
            if (!http_res->has_value()) {
                self->retire_client_socket();
                finish(std::unexpected(EtcdError(EtcdErrorType::kInternal, "empty auth response")));
                co_return;
            }
            auto resp = std::move(http_res->value());
            const int code = static_cast<int>(resp.header().code());
            const std::string body_str = resp.get_body_str();
            const bool keep_alive =
                self->m_network_config.keepalive &&
                resp.header().is_keep_alive() &&
                !resp.header().is_connection_close();
            if (!keep_alive) {
                self->retire_client_socket();
            }
            if (code < 200 || code >= 300) {
                self->retire_client_socket();
                finish(std::unexpected(EtcdError(
                    EtcdErrorType::kServer,
                    "HTTP status=" + std::to_string(code) + ", body=" + body_str)));
                co_return;
            }
            auto token = parse_authenticate_response_token(body_str);
            if (!token.has_value()) {
                self->retire_client_socket();
                finish(std::unexpected(token.error()));
                co_return;
            }
            self->store_auth_token(std::move(*token));
            if (!self->m_connected) {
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
    auto task = connect_coro(this, wait_state, std::move(fallback));
    if (!task.is_valid() || !galay::kernel::schedule_task(m_scheduler, std::move(task))) {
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
    if (m_scheduler == nullptr) {
        set_error(EtcdErrorType::kInternal, "IOScheduler is null");
        return false;
    }

    auto wait_state = std::make_shared<details::AsyncPostAuthWaitState>();
    auto post_coro = [](AsyncEtcdClient* self,
                        std::string path,
                        std::string req_body,
                        std::optional<std::chrono::milliseconds> req_timeout,
                        std::shared_ptr<details::AsyncPostAuthWaitState> state,
                        AsyncWaiterNotifyFallback<
                            details::AsyncPostAuthWaitState,
                            std::expected<std::string, EtcdError>> fallback)
        -> galay::kernel::Task<void> {
        auto finish = [&](std::expected<std::string, EtcdError> res) {
            (void)state->waiter.notify(std::move(res));
            fallback.disarm();
        };

        const auto effective_timeout = req_timeout.value_or(std::chrono::milliseconds(5000));

        auto ensure_tcp_connected = [&]() -> galay::kernel::Task<EtcdVoidResult> {
            if (self->m_connected && self->m_socket != nullptr && self->m_http_session != nullptr) {
                co_return EtcdVoidResult{};
            }
            if (!self->m_server_host.has_value()) {
                const auto hint = self->m_endpoint_ipv6
                    ? galay::kernel::IPType::IPV6
                    : galay::kernel::IPType::AUTO;
                auto resolved = co_await galay::kernel::async_resolve_host(
                    self->m_endpoint_host, self->m_endpoint_port, hint)
                    .timeout(effective_timeout);
                if (!resolved.has_value()) {
                    co_return std::unexpected(map_kernel_io_error(resolved.error()));
                }
                self->m_server_host = *resolved;
                self->m_ip_type = resolved->is_ipv6()
                    ? galay::kernel::IPType::IPV6
                    : galay::kernel::IPType::IPV4;
            }

            self->retire_client_socket();
            self->m_socket.reset(new (std::nothrow) galay::async::AsyncTcpSocket(self->m_ip_type));
            if (!self->m_socket || self->m_socket->handle().fd < 0) {
                co_return std::unexpected(EtcdError(EtcdErrorType::kConnection, "Failed to create TCP socket"));
            }
            if (auto nb = self->m_socket->option().handle_non_block(); !nb.has_value()) {
                self->retire_client_socket();
                co_return std::unexpected(map_kernel_io_error(nb.error()));
            }
            if (self->m_network_config.tcp_no_delay) {
                if (auto nd = self->m_socket->option().handle_tcp_no_delay(); !nd.has_value()) {
                    self->retire_client_socket();
                    co_return std::unexpected(map_kernel_io_error(nd.error()));
                }
            }
            auto conn_res = co_await self->m_socket->connect(*self->m_server_host).timeout(effective_timeout);
            if (!conn_res.has_value()) {
                self->retire_client_socket();
                co_return std::unexpected(map_kernel_io_error(conn_res.error()));
            }
            self->m_http_session.reset(
                new (std::nothrow) galay::http::HttpSession(
                    *self->m_socket,
                    self->m_network_config.buffer_size));
            if (!self->m_http_session) {
                self->retire_client_socket();
                co_return std::unexpected(EtcdError(EtcdErrorType::kInternal, "create http session failed"));
            }
            self->m_connected = true;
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
                self->m_config.credentials.username,
                self->m_config.credentials.password);
            if (!auth_body.has_value()) {
                co_return std::unexpected(auth_body.error());
            }

            std::string auth_req;
            serialize_post_raw_body(
                auth_req,
                self->m_api_prefix,
                "auth/authenticate",
                self->m_host_header,
                self->m_network_config.keepalive,
                std::string_view{},
                *auth_body);
            auto http_res = req_timeout.has_value()
                ? co_await self->m_http_session->send_serialized_request(std::move(auth_req))
                      .timeout(*req_timeout)
                : co_await self->m_http_session->send_serialized_request(std::move(auth_req));
            if (!http_res.has_value()) {
                self->retire_client_socket();
                co_return std::unexpected(map_http_error(http_res.error()));
            }
            if (!http_res->has_value()) {
                self->retire_client_socket();
                co_return std::unexpected(EtcdError(EtcdErrorType::kInternal, "http response incomplete"));
            }

            auto resp = std::move(http_res->value());
            const int status = static_cast<int>(resp.header().code());
            const std::string auth_resp_body = resp.get_body_str();
            const bool keep_alive =
                self->m_network_config.keepalive &&
                resp.header().is_keep_alive() &&
                !resp.header().is_connection_close();
            if (!keep_alive) {
                self->retire_client_socket();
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
            self->store_auth_token(std::move(*token));
            if (is_refresh) {
                ++self->m_stats.auth_refreshes;
            }
            co_return EtcdVoidResult{};
        };

        if (self->current_auth_token().empty()) {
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
            const std::string token = self->current_auth_token();
            serialize_post_raw_body(
                serialized,
                self->m_api_prefix,
                path,
                self->m_host_header,
                self->m_network_config.keepalive,
                token,
                req_body);

            auto http_res = req_timeout.has_value()
                ? co_await self->m_http_session->send_serialized_request(std::move(serialized))
                      .timeout(*req_timeout)
                : co_await self->m_http_session->send_serialized_request(std::move(serialized));
            if (!http_res.has_value()) {
                self->retire_client_socket();
                finish(std::unexpected(map_http_error(http_res.error())));
                co_return;
            }
            if (!http_res->has_value()) {
                self->retire_client_socket();
                finish(std::unexpected(EtcdError(EtcdErrorType::kInternal, "http response incomplete")));
                co_return;
            }

            auto resp = std::move(http_res->value());
            const int status_code = static_cast<int>(resp.header().code());
            std::string resp_body = resp.get_body_str();
            const bool keep_alive =
                self->m_network_config.keepalive &&
                resp.header().is_keep_alive() &&
                !resp.header().is_connection_close();
            if (!keep_alive) {
                self->retire_client_socket();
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
        this, std::move(api_path), std::move(body), timeout, wait_state, std::move(fallback));
    if (!task.is_valid() || !galay::kernel::schedule_task(m_scheduler, std::move(task))) {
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
        [this,
         scheduler = m_scheduler,
         alive = std::move(alive_gate),
         handler = std::move(handler),
         invoke_watch_task_handler](EtcdWatchResponse response) mutable {
            if (scheduler == nullptr || !handler ||
                alive == nullptr || !alive->load(std::memory_order_acquire)) {
                return;
            }
            auto task_worker = std::make_shared<WatchWorkerState>();
            register_watch_worker(task_worker);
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
    if (!m_endpoint_valid) {
        EtcdError error(EtcdErrorType::kInvalidEndpoint,
                        m_endpoint_error.empty() ? "invalid etcd endpoint" : m_endpoint_error);
        set_error(error);
        return std::unexpected(error);
    }

    auto alive_gate = ensure_watch_alive_gate();
    auto worker = std::make_shared<WatchWorkerState>();
    register_watch_worker(worker);

    const std::optional<galay::kernel::Host> cached_host = m_server_host;
    const std::string endpoint_host = m_endpoint_host;
    const uint16_t endpoint_port = m_endpoint_port;
    const bool endpoint_ipv6 = m_endpoint_ipv6;
    const std::string api_prefix = m_api_prefix;
    const std::string host_header = m_host_header;
    const EtcdCredentialConfig credentials = m_config.credentials;
    const auto auth_state = m_auth_state;
    const auto network_config = m_network_config;
    const std::string watch_key = key;

    auto run_watch = [](std::shared_ptr<WatchWorkerState> worker_state,
                        std::shared_ptr<std::atomic<bool>> alive,
                        std::optional<galay::kernel::Host> initial_host,
                        std::string ep_host,
                        uint16_t ep_port,
                        bool ep_ipv6,
                        std::string uri_prefix,
                        std::string host_hdr,
                        EtcdCredentialConfig creds,
                        std::shared_ptr<details::SharedEtcdAuthTokenState> shared_auth,
                        EtcdNetworkConfig net_cfg,
                        std::string key_name,
                        EtcdWatchOptions watch_options,
                        std::function<void(EtcdWatchResponse)> on_event,
                        DrainToken drain_token) -> galay::kernel::Task<void> {
        // drain_token 按值持有：即使协程帧在 initial_suspend() 提前销毁，~EtcdDrainToken() 也会通知排空完成。
        (void)drain_token;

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
                            if (!dispatch_watch_lines(
                                    line_buffer, tracked_on_event, &dispatch_error, &failing_line)) {
                                body_error = true;
                                handle_dispatch_failure(dispatch_error, failing_line);
                                return false;
                            }
                            refreshed_auth_for_cycle = false;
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
                        if (!dispatch_watch_lines(
                                line_buffer, tracked_on_event, &dispatch_error, &failing_line)) {
                            body_error = true;
                            handle_dispatch_failure(dispatch_error, failing_line);
                            return false;
                        }
                        refreshed_auth_for_cycle = false;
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
        worker,
        std::move(alive_gate),
        cached_host,
        endpoint_host,
        endpoint_port,
        endpoint_ipv6,
        api_prefix,
        host_header,
        credentials,
        auth_state,
        network_config,
        watch_key,
        std::move(options),
        std::move(dispatch),
        DrainToken(worker));
    if (!watch_task.is_valid() ||
        !galay::kernel::schedule_task(m_scheduler, std::move(watch_task))) {
        // watch_task 销毁时 ~DrainToken() 自动将 worker->exited 置为 true，再修剪列表即可。
        {
            SpinFlagGuard lock(m_watch_workers_lock);
            prune_exited_watch_workers_locked();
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
    {
        SpinFlagGuard lock(m_watch_workers_lock);
        workers.swap(m_watch_workers);
        m_has_watch_workers.store(false, std::memory_order_release);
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
    {
        SpinFlagGuard lock(m_watch_workers_lock);
        prune_exited_watch_workers_locked();
        workers.swap(m_watch_workers);
        m_has_watch_workers.store(false, std::memory_order_release);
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
