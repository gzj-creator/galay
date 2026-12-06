#include "client.h"

#include "../base/etcd_internal.h"
#include "../base/etcd_log.h"
#include "../../galay-kernel/common/sleep.hpp"
#include "../../galay-utils/common/defn.hpp"

#include "../../galay-http/protoc/http_error.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <fcntl.h>
#include <limits>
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

size_t configured_endpoint_count(const EtcdConfig& config)
{
    if (!config.production.endpoints.empty()) {
        return config.production.endpoints.size();
    }
    return config.endpoint.empty() ? 0 : 1;
}

size_t queue_capacity_for_config(const EtcdConfig& config)
{
    const size_t endpoint_count = configured_endpoint_count(config);
    const size_t per_endpoint = config.production.connections_per_endpoint;
    if (endpoint_count == 0 || per_endpoint == 0 ||
        endpoint_count > std::numeric_limits<size_t>::max() / per_endpoint) {
        return 1;
    }
    return endpoint_count * per_endpoint;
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

std::string_view trim_leading_slash(std::string_view path)
{
    while (!path.empty() && path.front() == '/') {
        path.remove_prefix(1);
    }
    return path;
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
    EtcdError* error)
{
    while (true) {
        const size_t line_end = line_buffer.find('\n');
        if (line_end == std::string::npos) {
            return true;
        }

        std::string line = line_buffer.substr(0, line_end);
        line_buffer.erase(0, line_end + 1);
        const std::string_view trimmed = trim_ascii(line);
        if (trimmed.empty()) {
            continue;
        }

        auto parsed = parse_watch_response(std::string(trimmed));
        if (!parsed.has_value()) {
            if (error != nullptr) {
                *error = parsed.error();
            }
            return false;
        }
        dispatch(std::move(parsed.value()));
    }
}

} // namespace

namespace details
{

struct AsyncEtcdClientPoolState
{
    AsyncEtcdClientPoolState(
        galay::kernel::IOScheduler* owner_scheduler,
        EtcdConfig config)
        : idle_clients(queue_capacity_for_config(config))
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
        clients.reserve(total);
        for (const auto& endpoint : endpoints) {
            for (size_t index = 0; index < per_endpoint; ++index) {
                EtcdConfig client_config = config;
                client_config.endpoint = endpoint;
                auto client = std::make_unique<AsyncEtcdClient>(
                    scheduler,
                    std::move(client_config));
                AsyncEtcdClient* const client_ptr = client.get();
                clients.push_back(std::move(client));
                const bool enqueued = idle_clients.enqueue(client_ptr);
                if (!enqueued) {
                    queue_failed.store(true, std::memory_order_release);
                    init_error.emplace(
                        EtcdErrorType::kInternal,
                        "failed to initialize async client pool queue");
                    return;
                }
            }
        }
    }

    void release(AsyncEtcdClient* client) noexcept
    {
        if (client == nullptr) {
            return;
        }
        const bool enqueued = idle_clients.enqueue(client);
        if (!enqueued) {
            queue_failed.store(true, std::memory_order_release);
            return;
        }
        borrowed_count.fetch_sub(1, std::memory_order_acq_rel);
    }

    alignas(::galay::utils::kCacheLineSize)
        moodycamel::ConcurrentQueue<AsyncEtcdClient*> idle_clients;
    alignas(::galay::utils::kCacheLineSize)
        std::atomic<size_t> borrowed_count{0};
    alignas(::galay::utils::kCacheLineSize)
        std::atomic<bool> queue_failed{false};
    std::optional<EtcdError> init_error;
    std::vector<std::unique_ptr<AsyncEtcdClient>> clients;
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

    AsyncEtcdClient* client = nullptr;
    const bool dequeued = m_state->idle_clients.try_dequeue(client);
    if (!dequeued || client == nullptr) {
        return std::unexpected(
            EtcdError(EtcdErrorType::kPoolExhausted, "no idle AsyncEtcdClient"));
    }
    m_state->borrowed_count.fetch_add(1, std::memory_order_acq_rel);
    return AsyncEtcdClientLease(m_state, client);
}

galay::kernel::Task<AsyncEtcdClientAcquireResult>
AsyncEtcdClusterClient::acquire_connected()
{
    auto lease_result = try_acquire();
    if (!lease_result.has_value()) {
        co_return std::unexpected(lease_result.error());
    }

    auto lease = std::move(*lease_result);
    if (!lease->connected()) {
        auto connected = co_await lease->connect();
        if (!connected.has_value()) {
            co_return std::unexpected(connected.error());
        }
    }
    co_return AsyncEtcdClientAcquireResult(std::move(lease));
}

size_t AsyncEtcdClusterClient::size() const noexcept
{
    return m_state == nullptr ? 0 : m_state->clients.size();
}

size_t AsyncEtcdClusterClient::idle_count() const noexcept
{
    if (m_state == nullptr) {
        return 0;
    }
    const size_t borrowed = m_state->borrowed_count.load(std::memory_order_acquire);
    return borrowed >= m_state->clients.size()
        ? 0
        : m_state->clients.size() - borrowed;
}

galay::kernel::IOScheduler* AsyncEtcdClusterClient::scheduler() const noexcept
{
    return m_state == nullptr ? nullptr : m_state->scheduler;
}

struct AsyncEtcdClient::WatchWorkerState
{
    std::atomic<int> fd{-1};
    std::atomic<bool> stop{false};
    std::atomic_flag drain_lock = ATOMIC_FLAG_INIT;
    bool exited = false;
    std::shared_ptr<WatchDrainState> drain;
};

AsyncEtcdClient::AsyncEtcdClient(galay::kernel::IOScheduler* scheduler,
                                 EtcdConfig config)
    : m_scheduler(scheduler)
    , m_config(std::move(config))
    , m_network_config(m_config)
    , m_api_prefix(normalize_api_prefix(m_config.api_prefix))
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

    m_ip_type = endpoint_result->ipv6 ? galay::kernel::IPType::IPV6 : galay::kernel::IPType::IPV4;
    m_server_host.emplace(m_ip_type, endpoint_result->host, endpoint_result->port);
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
    stop_watch_workers();
}

#include "../details/awaitable.inl"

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
    const std::string_view normalized_path = trim_leading_slash(api_path);
    const std::string content_length = std::to_string(body.size());
    std::string request;
    request.reserve(
        m_serialized_request_prefix.size() +
        m_serialized_request_headers.size() +
        normalized_path.size() +
        content_length.size() +
        4 +
        body.size());
    request.append(m_serialized_request_prefix);
    request.append(normalized_path.data(), normalized_path.size());
    request.append(m_serialized_request_headers);
    request.append(content_length);
    request.append("\r\n\r\n");
    request.append(body.data(), body.size());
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

    return start_watch_worker(
        key,
        std::move(options),
        [scheduler = m_scheduler, handler = std::move(handler)](EtcdWatchResponse response) mutable {
            if (scheduler == nullptr || !handler) {
                return;
            }
            if (!galay::kernel::schedule_task(scheduler, handler(std::move(response)))) {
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
    return start_watch_worker(
        key,
        std::move(options),
        [handler = std::move(handler)](EtcdWatchResponse response) mutable {
            if (!handler) {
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
    if (!m_endpoint_valid || !m_server_host.has_value()) {
        EtcdError error(EtcdErrorType::kInvalidEndpoint,
                        m_endpoint_error.empty() ? "invalid etcd endpoint" : m_endpoint_error);
        set_error(error);
        return std::unexpected(error);
    }

    auto worker = std::make_shared<WatchWorkerState>();
    const galay::kernel::Host server_host = m_server_host.value();
    const galay::kernel::IPType ip_type = m_ip_type;
    const std::string request_prefix = m_serialized_request_prefix;
    const std::string request_headers = m_serialized_request_headers;
    const auto network_config = m_network_config;
    const std::string watch_key = key;

    auto run_watch = [](std::shared_ptr<WatchWorkerState> worker_state,
                        galay::kernel::IPType socket_ip_type,
                        galay::kernel::Host target_host,
                        std::string serialized_prefix,
                        std::string serialized_headers,
                        EtcdNetworkConfig net_cfg,
                        std::string key_name,
                        EtcdWatchOptions watch_options,
                        std::function<void(EtcdWatchResponse)> on_event) -> galay::kernel::Task<void> {
        struct WatchExitGuard {
            std::shared_ptr<WatchWorkerState> state;
            ~WatchExitGuard() {
                if (!state) {
                    return;
                }
                std::shared_ptr<WatchDrainState> local_drain;
                while (state->drain_lock.test_and_set(std::memory_order_acquire)) {
                }
                state->exited = true;
                local_drain = std::move(state->drain);
                state->drain_lock.clear(std::memory_order_release);
                if (local_drain &&
                    local_drain->remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    if (!local_drain->waiter.notify()) {
                        ETCD_LOG_DEBUG("[async] [watch]", "watch drain notify had no waiter");
                    }
                }
            }
        } exit_guard{worker_state};

        ETCD_LOG_INFO("[async] [watch]", "coroutine watch started key={} prefix={} host={} port={}",
                      key_name, watch_options.prefix, target_host.ip(), target_host.port());

        int64_t next_start_revision = watch_options.start_revision.value_or(0);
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
                next_start_revision = std::max(next_start_revision, response.compact_revision);
            }
            if (response.canceled && response.compact_revision == 0) {
                unrecoverable_cancel = true;
            }
            on_event(std::move(response));
        };

        auto release_worker_fd = [&]() noexcept {
            const int owned_fd = worker_state->fd.exchange(-1, std::memory_order_seq_cst);
            if (owned_fd >= 0) {
                if (::close(owned_fd) != 0 && errno != EBADF) {
                    ETCD_LOG_DEBUG("[async] [watch]", "close duplicated watch fd failed errno={}", errno);
                }
            }
        };

        auto build_watch_http_request = [&]() -> std::expected<std::string, EtcdError> {
            EtcdWatchOptions current_opts = watch_options;
            if (next_start_revision > 0) {
                current_opts.start_revision = next_start_revision;
            }
            auto body = build_watch_request_body(key_name, current_opts);
            if (!body.has_value()) {
                return std::unexpected(body.error());
            }
            const std::string content_length = std::to_string(body->size());
            std::string req;
            req.reserve(serialized_prefix.size() + serialized_headers.size() +
                        5 + content_length.size() + 4 + body->size());
            req.append(serialized_prefix);
            req.append("watch");
            req.append(serialized_headers);
            req.append(content_length);
            req.append("\r\n\r\n");
            req.append(*body);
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

        while (!worker_state->stop.load(std::memory_order_acquire)) {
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

            const auto connect_timeout = net_cfg.is_request_timeout_enabled()
                ? net_cfg.request_timeout
                : std::chrono::seconds(5);
            auto conn_res = co_await socket.connect(target_host).timeout(connect_timeout);
            if (!conn_res) {
                ETCD_LOG_ERROR("[async] [watch]", "coroutine watch connect failed key={} error={}",
                               key_name, conn_res.error().message());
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

            worker_state->fd.store(watch_shutdown_fd, std::memory_order_seq_cst);
            if (worker_state->stop.load(std::memory_order_seq_cst)) {
                release_worker_fd();
                auto close_res = co_await socket.close();
                if (!close_res) {
                    ETCD_LOG_DEBUG("[async] [watch]", "close failed key={}", key_name);
                }
                break;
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
                            if (!dispatch_watch_lines(line_buffer, tracked_on_event, &dispatch_error)) {
                                body_error = true;
                                return false;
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
                        if (!dispatch_watch_lines(line_buffer, tracked_on_event, &dispatch_error)) {
                            body_error = true;
                            return false;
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

                        auto parsed_headers = parse_http_headers(std::string_view(raw_header.data(), header_end));
                        if (!parsed_headers.has_value()) {
                            body_error = true;
                            ETCD_LOG_WARN("[async] [watch]", "parse response header failed key={} error={}",
                                          key_name, parsed_headers.error().message());
                            break;
                        }
                        headers = parsed_headers.value();
                        if (headers->status_code < 200 || headers->status_code >= 300) {
                            body_error = true;
                            ETCD_LOG_WARN("[async] [watch]", "unexpected http status key={} status={}",
                                          key_name, headers->status_code);
                            break;
                        }
                        if (headers->content_length.has_value()) {
                            if (headers->content_length.value() > kMaxChunkedBodyBytes) {
                                body_error = true;
                                ETCD_LOG_WARN("[async] [watch]", "watch content-length too large key={} bytes={}",
                                              key_name, headers->content_length.value());
                                break;
                            }
                            remaining_content_length = headers->content_length.value();
                        }

                        const size_t body_offset = header_end + 4;
                        if (raw_header.size() > body_offset) {
                            const std::string_view initial_body(raw_header.data() + body_offset,
                                                                raw_header.size() - body_offset);
                            if (!process_body(initial_body)) {
                                break;
                            }
                        } else if (headers->content_length.has_value() && remaining_content_length == 0) {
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
                    if (!dispatch_watch_lines(line_buffer, tracked_on_event, &dispatch_error)) {
                        ETCD_LOG_WARN("[async] [watch]",
                                      "trailing watch line parse failed key={} error={}",
                                      key_name,
                                      dispatch_error.message());
                    }
                }
            }

            release_worker_fd();
            auto close_res = co_await socket.close();
            if (!close_res) {
                ETCD_LOG_DEBUG("[async] [watch]", "close failed key={}", key_name);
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

    if (!galay::kernel::schedule_task(
            m_scheduler,
            run_watch(worker, ip_type, server_host, request_prefix, request_headers,
                      network_config, watch_key, std::move(options), std::move(dispatch)))) {
        EtcdError error(EtcdErrorType::kInternal, "failed to schedule coroutine watch task");
        set_error(error);
        return std::unexpected(error);
    }

    m_watch_workers.push_back(std::move(worker));
    m_has_watch_workers.store(true, std::memory_order_release);
    return true;
}

void AsyncEtcdClient::stop_watch_workers()
{
    if (!m_has_watch_workers.load(std::memory_order_acquire)) {
        return;
    }

    std::vector<std::shared_ptr<WatchWorkerState>> workers;
    workers.swap(m_watch_workers);
    m_has_watch_workers.store(false, std::memory_order_release);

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
    std::vector<std::shared_ptr<WatchWorkerState>> workers;
    workers.swap(m_watch_workers);
    m_has_watch_workers.store(false, std::memory_order_release);

    auto drain = std::make_shared<WatchDrainState>();
    drain->remaining.store(1, std::memory_order_relaxed);

    for (const auto& worker : workers) {
        if (worker == nullptr) {
            continue;
        }
        while (worker->drain_lock.test_and_set(std::memory_order_acquire)) {
        }
        if (!worker->exited) {
            drain->remaining.fetch_add(1, std::memory_order_acq_rel);
            worker->drain = drain;
        }
        worker->drain_lock.clear(std::memory_order_release);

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
        auto sock = std::move(m_socket);
        if (m_scheduler != nullptr) {
            drain->remaining.fetch_add(1, std::memory_order_acq_rel);
            auto close_sock_task = [](std::unique_ptr<galay::async::AsyncTcpSocket> s,
                                      std::shared_ptr<WatchDrainState> d) -> galay::kernel::Task<void> {
                auto cl = co_await s->close();
                if (!cl.has_value()) {
                    while (d->error_lock.test_and_set(std::memory_order_acquire)) {
                    }
                    d->close_error.emplace(map_kernel_io_error(cl.error()));
                    d->error_lock.clear(std::memory_order_release);
                }
                if (d->remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    if (!d->waiter.notify()) {
                        ETCD_LOG_DEBUG("[async] [close]", "socket close drain notify had no waiter");
                    }
                }
                co_return;
            };
            if (!galay::kernel::schedule_task(m_scheduler, close_sock_task(std::move(sock), drain))) {
                drain->remaining.fetch_sub(1, std::memory_order_acq_rel);
            }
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

    return post_result.value();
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
