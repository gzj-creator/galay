/**
 * @file rpc_server_core.h
 * @brief RPC 服务端共享生命周期、服务注册表与按所属调度器追踪的套接字通道
 */

#ifndef GALAY_RPC_DETAILS_RPC_SERVER_CORE_H
#define GALAY_RPC_DETAILS_RPC_SERVER_CORE_H

#include "../common/rpc_log.h"
#include "../kernel/rpc_service.h"
#include "../kernel/rpc_stream.h"
#include "../protoc/rpc_error.h"
#include "../protoc/rpc_message.h"
#include "../utils/runtime_compat.h"
#include "kqueue_listener.h"
#include "../../galay-kernel/async/async_dns.h"
#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-kernel/common/sleep.hpp"
#include "../../galay-kernel/core/runtime.h"

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>
#include <sys/socket.h>

namespace galay::rpc::detail
{

class RpcServiceRegistry {
public:
    static constexpr size_t kMaxRegisteredServices = 64;
    static constexpr uint64_t kFnvOffset = 1469598103934665603ull;
    static constexpr uint64_t kFnvPrime = 1099511628211ull;

    static constexpr uint64_t hash_append(uint64_t hash, std::string_view str) noexcept {
        for (unsigned char ch : str) {
            hash ^= static_cast<uint64_t>(ch);
            hash *= kFnvPrime;
        }
        return hash;
    }

    static constexpr size_t bucket_index(std::string_view service_name) noexcept {
        return static_cast<size_t>(hash_append(kFnvOffset, service_name) % kMaxRegisteredServices);
    }

    std::expected<void, RpcError> register_service(RpcService& service, bool running) {
        if (running) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                            "Cannot register RPC service after server start"));
        }
        if (service.name().empty()) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                            "RPC service name is empty"));
        }
        const size_t initial_index = bucket_index(service.name());
        for (size_t probe = 0; probe < m_services.size(); ++probe) {
            RpcService*& slot = m_services[(initial_index + probe) % m_services.size()];
            if (slot == nullptr) {
                slot = &service;
                return {};
            }
            if (slot->name() == service.name()) {
                return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                                "Duplicate RPC service name"));
            }
        }
        return std::unexpected(RpcError(RpcErrorCode::kResourceExhausted,
                                        "RPC service registry capacity exceeded"));
    }

    [[nodiscard]] RpcService* find_service(std::string_view service_name) const noexcept {
        const size_t initial_index = bucket_index(service_name);
        for (size_t probe = 0; probe < m_services.size(); ++probe) {
            RpcService* service = m_services[(initial_index + probe) % m_services.size()];
            if (service == nullptr) {
                break;
            }
            if (service->name() == service_name) {
                return service;
            }
        }
        return nullptr;
    }

    [[nodiscard]] std::expected<RpcMethodHandler*, RpcErrorCode>
    resolve_method_handler(const RpcRequest& request) const noexcept {
        auto* service = find_service(request.service_name());
        if (service == nullptr) {
            return std::unexpected(RpcErrorCode::kServiceNotFound);
        }
        auto* handler = service->find_method(request.method_name(), request.call_mode());
        return handler != nullptr
            ? std::expected<RpcMethodHandler*, RpcErrorCode>(handler)
            : std::unexpected(RpcErrorCode::kMethodNotFound);
    }

    [[nodiscard]] std::expected<RpcStreamHandler*, RpcErrorCode>
    resolve_stream_handler(const StreamInitRequest& init_req) const noexcept {
        auto* service = find_service(init_req.service_name());
        if (service == nullptr) {
            return std::unexpected(RpcErrorCode::kServiceNotFound);
        }
        auto* handler = service->find_stream_method(init_req.method_name());
        return handler != nullptr
            ? std::expected<RpcStreamHandler*, RpcErrorCode>(handler)
            : std::unexpected(RpcErrorCode::kMethodNotFound);
    }

private:
    std::array<RpcService*, kMaxRegisteredServices> m_services{};
};

class RpcServerCore {
public:
    static constexpr uint32_t kNoErrorSentinel = std::numeric_limits<uint32_t>::max();

    struct ActiveTaskGuard {
        std::atomic<size_t>& counter;
        ActiveTaskGuard(std::atomic<size_t>& c, bool pre_counted) noexcept
            : counter(c) {
            if (!pre_counted) {
                counter.fetch_add(1, std::memory_order_acq_rel);
            }
        }
        ~ActiveTaskGuard() {
            if (counter.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                counter.notify_all();
            }
        }
        ActiveTaskGuard(const ActiveTaskGuard&) = delete;
        ActiveTaskGuard& operator=(const ActiveTaskGuard&) = delete;
    };

    class TrackedFd;

    struct FdLane {
        kernel::IOScheduler* owner = nullptr;
        TrackedFd* head = nullptr;
        kernel::TaskRef stop_task;
    };

    // Registration, removal and shutdown all run on the descriptor's owner IOScheduler.
    class TrackedFd {
    public:
        TrackedFd(FdLane* lane, int fd) noexcept
            : m_lane(fd >= 0 ? lane : nullptr), m_fd(fd) {
            if (m_lane == nullptr) {
                return;
            }
            m_next = m_lane->head;
            if (m_next != nullptr) {
                m_next->m_prev = this;
            }
            m_lane->head = this;
        }

        TrackedFd(const TrackedFd&) = delete;
        TrackedFd& operator=(const TrackedFd&) = delete;
        ~TrackedFd() { release(); }

        [[nodiscard]] bool active() const noexcept { return m_lane != nullptr; }

        void release() noexcept {
            if (m_lane == nullptr) {
                return;
            }
            if (m_prev != nullptr) {
                m_prev->m_next = m_next;
            } else {
                m_lane->head = m_next;
            }
            if (m_next != nullptr) {
                m_next->m_prev = m_prev;
            }
            m_lane = nullptr;
        }

    private:
        friend class RpcServerCore;
        FdLane* m_lane;
        TrackedFd* m_prev = nullptr;
        TrackedFd* m_next = nullptr;
        int m_fd;
    };

    RpcServerCore(size_t io_scheduler_count,
                  size_t parallel_scheduler_count,
                  const kernel::RuntimeAffinityConfig& affinity)
        : m_runtime(kernel::RuntimeBuilder()
                        .io_scheduler_count(resolve_io_scheduler_count(io_scheduler_count))
                        .parallel_scheduler_count(parallel_scheduler_count)
                        .apply_affinity(affinity)
                        .build()) {}

    RpcServerCore(const RpcServerCore&) = delete;
    RpcServerCore& operator=(const RpcServerCore&) = delete;
    RpcServerCore(RpcServerCore&&) = delete;
    RpcServerCore& operator=(RpcServerCore&&) = delete;

    ~RpcServerCore() {
        stop("server", 0);
    }

    template <typename ConnectionSpawner>
    std::expected<void, RpcError> start(const std::string& host,
                                        uint16_t port,
                                        int backlog,
                                        std::string_view log_tag,
                                        ConnectionSpawner&& make_connection_task) {
        using Spawner = std::decay_t<ConnectionSpawner>;

        if (is_running()) {
            return {};
        }
        if (has_active_tasks()) {
            return std::unexpected(
                RpcError(RpcErrorCode::kUnavailable, "RPC server shutdown is in progress"));
        }

        RPC_LOG_INFO("[server] [start]",
                     "tag={} host={} port={} backlog={}",
                     log_tag,
                     host,
                     port,
                     backlog);
        clear_last_error();

        auto runtime_started = m_runtime.start();
        if (!runtime_started.has_value()) {
            RpcError error(RpcErrorCode::kInternalError, runtime_started.error().message());
            RPC_LOG_ERROR("[server] [runtime] [start-fail]",
                          "tag={} error={}", log_tag, error.message());
            return std::unexpected(std::move(error));
        }

        if (auto prepared = prepare_fd_lanes(); !prepared) {
            m_runtime.stop();
            return std::unexpected(std::move(prepared.error()));
        }

        auto resolved_host = kernel::resolve_host_sync(host, port, kernel::IPType::AUTO);
        if (!resolved_host.has_value()) {
            RpcError error = RpcError::from(resolved_host.error(), RpcErrorCode::kInvalidRequest);
            RPC_LOG_ERROR("[server] [resolve] [fail]",
                          "tag={} host={} port={} error={}",
                          log_tag,
                          host,
                          port,
                          error.message());
            m_runtime.stop();
            return std::unexpected(std::move(error));
        }
        const kernel::IPType bind_ip_type =
            resolved_host->is_ipv6() ? kernel::IPType::IPV6 : kernel::IPType::IPV4;

        auto create_listener = [&](bool reuse_port) -> std::expected<async::AsyncTcpSocket, RpcError> {
            auto listener_result = async::AsyncTcpSocket::create(bind_ip_type);
            if (!listener_result.has_value()) {
                return std::unexpected(RpcError::from(listener_result.error()));
            }
            async::AsyncTcpSocket sock = std::move(*listener_result);

            if (auto r = sock.option().handle_reuse_addr(); !r.has_value()) {
                return std::unexpected(RpcError::from(r.error()));
            }
            if (reuse_port) {
                if (auto r = sock.option().handle_reuse_port(); !r.has_value()) {
                    return std::unexpected(RpcError::from(r.error()));
                }
            }
            if (auto r = sock.option().handle_non_block(); !r.has_value()) {
                return std::unexpected(RpcError::from(r.error()));
            }
            if (auto r = sock.bind(*resolved_host); !r.has_value()) {
                return std::unexpected(RpcError::from(r.error()));
            }
            if (auto r = sock.listen(backlog); !r.has_value()) {
                return std::unexpected(RpcError::from(r.error()));
            }
            return sock;
        };

        Spawner spawner(std::forward<ConnectionSpawner>(make_connection_task));

#if defined(__linux__)
        const size_t io_count = m_runtime.get_io_scheduler_count();
        if (port != 0 && io_count > 1) {
            std::vector<async::AsyncTcpSocket> listeners;
            listeners.reserve(io_count);
            bool reuseport_ok = true;
            for (size_t i = 0; i < io_count; ++i) {
                auto sock = create_listener(true);
                if (!sock.has_value()) {
                    reuseport_ok = false;
                    break;
                }
                listeners.push_back(std::move(*sock));
            }
            if (reuseport_ok) {
                m_bound_port.store(port, std::memory_order_release);
                for (size_t i = 0; i < io_count; ++i) {
                    auto* scheduler = m_runtime.get_io_scheduler(i);
                    m_active_tasks.fetch_add(1, std::memory_order_acq_rel);
                    if (scheduler == nullptr ||
                        !kernel::schedule_task(
                            scheduler,
                            accept_loop(std::move(listeners[i]), scheduler, spawner, true))) {
                        release_active_task();
                        RpcError error(RpcErrorCode::kInternalError, "Failed to schedule accept loop");
                        RPC_LOG_ERROR("[server] [schedule] [fail]", "tag={} accept-loop", log_tag);
                        request_stop();
                        drain_active_tasks();
                        m_runtime.stop();
                        return std::unexpected(std::move(error));
                    }
                }
                return {};
            }
        }
#endif

        auto listener_result = create_listener(false);
        if (!listener_result.has_value()) {
            RpcError error = listener_result.error();
            RPC_LOG_ERROR("[server] [listen] [fail]",
                          "tag={} host={} port={} backlog={} error={}",
                          log_tag,
                          host,
                          port,
                          backlog,
                          error.message());
            m_runtime.stop();
            return std::unexpected(std::move(error));
        }

        auto address = listener_result->local_addr();
        if (!address) {
            m_runtime.stop();
            return std::unexpected(RpcError::from(address.error()));
        }
#ifdef USE_KQUEUE
        auto prepared = m_listener_stop.prepare_accept(m_runtime, *listener_result, m_active_tasks);
        if (!prepared) {
            m_runtime.stop();
            return std::unexpected(std::move(prepared.error()));
        }
        auto* scheduler = *prepared;
#endif
        m_bound_port.store(address->port(), std::memory_order_release);
#ifndef USE_KQUEUE
        auto* scheduler = m_runtime.get_next_io_scheduler();
        m_active_tasks.fetch_add(1, std::memory_order_acq_rel);
#endif
        if (scheduler == nullptr ||
            !kernel::schedule_task(
                scheduler,
                accept_loop(std::move(*listener_result), nullptr, std::move(spawner), true))) {
            release_active_task();
            RpcError error(RpcErrorCode::kInternalError, "Failed to schedule accept loop");
            RPC_LOG_ERROR("[server] [schedule] [fail]", "tag={} accept-loop", log_tag);
            request_stop();
            drain_active_tasks();
            m_runtime.stop();
            return std::unexpected(std::move(error));
        }
        return {};
    }

    bool request_stop() noexcept {
        // Keep runtime shutdown from overtaking this request while it submits
        // the preallocated owner tasks.
        ActiveTaskGuard submitting{m_active_tasks, false};
        if (m_bound_port.exchange(0, std::memory_order_acq_rel) == 0) {
            return false;
        }
#ifdef USE_KQUEUE
        m_listener_stop.request_close();
#endif
        for (auto& lane : m_fd_lanes) {
            m_active_tasks.fetch_add(1, std::memory_order_acq_rel);
            if (!lane->owner->schedule_resume(std::move(lane->stop_task))) {
                // A stopped owner drains its registered I/O as it exits.
                release_active_task();
                RPC_LOG_WARN("[server] [shutdown-fd]", "owner rejected stop task");
            }
        }
        return true;
    }

    void stop(std::string_view log_tag, uint16_t configured_port) {
        const bool should_stop = request_stop();
        if (is_on_server_runtime_thread()) {
            if (should_stop) {
                RPC_LOG_INFO("[server] [stop-inline]", "tag={} port={}", log_tag, configured_port);
            }
            return;
        }
        if (should_stop) {
            RPC_LOG_INFO("[server] [stop]", "tag={} port={}", log_tag, configured_port);
        }
        if (!is_running()) {
            drain_active_tasks();
            m_runtime.stop();
        }
    }

    [[nodiscard]] bool is_running() const noexcept {
        return bound_port() != 0;
    }

    [[nodiscard]] uint16_t bound_port() const noexcept {
        return m_bound_port.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool has_active_tasks() const noexcept {
        return m_active_tasks.load(std::memory_order_acquire) != 0;
    }

    [[nodiscard]] std::atomic<size_t>& active_tasks() noexcept {
        return m_active_tasks;
    }

    [[nodiscard]] kernel::Runtime& runtime() noexcept {
        return m_runtime;
    }

    [[nodiscard]] std::optional<RpcError> last_error() const noexcept {
        const uint32_t raw = m_last_error_code.load(std::memory_order_acquire);
        if (raw == kNoErrorSentinel) {
            return std::nullopt;
        }
        const auto code = static_cast<RpcErrorCode>(raw);
        return RpcError(code, rpc_error_code_to_string(code));
    }

    void clear_last_error() noexcept {
        m_last_error_code.store(kNoErrorSentinel, std::memory_order_release);
    }

    void record_last_error(RpcErrorCode code) noexcept {
        m_last_error_code.store(static_cast<uint32_t>(code), std::memory_order_release);
    }

    void record_last_error(const RpcError& err) noexcept {
        record_last_error(err.code());
    }

    [[nodiscard]] FdLane* find_running_fd_lane() noexcept {
        if (!is_running()) {
            return nullptr;
        }
        auto* owner = kernel::detail::current_scheduler();
        for (const auto& lane : m_fd_lanes) {
            if (lane->owner == owner) {
                return lane.get();
            }
        }
        return nullptr;
    }

    static void shutdown_raw_fd(int fd) noexcept {
        if (fd < 0) {
            return;
        }
        int rc = 0;
        do {
            rc = ::shutdown(fd, SHUT_RDWR);
        } while (rc < 0 && errno == EINTR);
        if (rc < 0 && errno != ENOTCONN && errno != EBADF) {
            RPC_LOG_DEBUG("[server] [shutdown-fd] [fail]",
                          "fd={} errno={}",
                          fd,
                          errno);
        }
    }

private:
    std::expected<void, RpcError> prepare_fd_lanes() {
        m_fd_lanes.clear();
        const size_t count = m_runtime.get_io_scheduler_count();
        m_fd_lanes.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            auto lane = std::make_unique<FdLane>();
            lane->owner = m_runtime.get_io_scheduler(i);
            auto task = shutdown_fd_lane(*lane);
            if (!task.is_valid()) {
                m_fd_lanes.clear();
                return std::unexpected(
                    RpcError(RpcErrorCode::kResourceExhausted,
                             "Failed to allocate RPC socket shutdown task"));
            }
            lane->stop_task = kernel::detail::TaskAccess::detach_task(std::move(task));
            kernel::detail::set_task_scheduler(lane->stop_task, lane->owner);
            m_fd_lanes.push_back(std::move(lane));
        }
        return {};
    }

    bool is_on_server_runtime_thread() noexcept {
        if (kernel::detail::current_runtime() == &m_runtime) {
            return true;
        }
        auto* cur = kernel::detail::current_scheduler();
        if (cur == nullptr) {
            return false;
        }
        const size_t io_count = m_runtime.get_io_scheduler_count();
        for (size_t i = 0; i < io_count; ++i) {
            if (m_runtime.get_io_scheduler(i) == cur) {
                return true;
            }
        }
        const size_t parallel_count = m_runtime.get_parallel_scheduler_count();
        for (size_t i = 0; i < parallel_count; ++i) {
            if (m_runtime.get_parallel_scheduler(i) == cur) {
                return true;
            }
        }
        return false;
    }

    void release_active_task() noexcept {
        if (m_active_tasks.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            m_active_tasks.notify_all();
        }
    }

    void drain_active_tasks() noexcept {
        size_t active = m_active_tasks.load(std::memory_order_acquire);
        while (active > 0) {
            m_active_tasks.wait(active, std::memory_order_acquire);
            active = m_active_tasks.load(std::memory_order_acquire);
        }
    }

    kernel::Task<void> shutdown_fd_lane(FdLane& lane) {
        ActiveTaskGuard task_guard{m_active_tasks, true};
        for (auto* entry = lane.head; entry != nullptr; entry = entry->m_next) {
            shutdown_raw_fd(entry->m_fd);
        }
        co_return;
    }

    template <typename Spawner>
    kernel::Task<void> accept_loop(async::AsyncTcpSocket listener,
                                   kernel::Scheduler* pinned_scheduler,
                                   Spawner make_connection_task,
                                   bool pre_counted = false) {
        ActiveTaskGuard task_guard{m_active_tasks, pre_counted};
#ifndef USE_KQUEUE
        TrackedFd listener_fd(find_running_fd_lane(), listener.handle().fd);
        while (listener_fd.active() && is_running()) {
#else
        while (is_running()) {
#endif
            kernel::Host client_host;
            auto accept_result = co_await listener.accept(&client_host);
            if (!accept_result) {
                if (!is_running()) {
                    break;
                }
                const uint32_t sys_err = static_cast<uint32_t>(accept_result.error().code() >> 32);
                const RpcError accept_err = RpcError::from(accept_result.error());
                record_last_error(accept_err);
                RPC_LOG_WARN("[server] [accept] [fail]", "error={}", accept_err.message());
                if (sys_err == EBADF || sys_err == EINVAL || sys_err == ENOTSOCK) {
                    break;
                }
                if (sys_err == EMFILE || sys_err == ENFILE || sys_err == ENOMEM || sys_err == ENOBUFS) {
                    co_await kernel::sleep(std::chrono::milliseconds(10));
                }
                continue;
            }
            if (!is_running()) {
                async::AsyncTcpSocket rejected(accept_result.value());
                auto close_result = co_await rejected.close();
                if (!close_result) {
                    record_last_error(RpcError::from(close_result.error()));
                }
                break;
            }

            // SO_REUSEPORT 模式下原地绑定到当前 IO 调度器，避免跨线程迁移；否则轮询分发。
            kernel::Scheduler* scheduler = pinned_scheduler != nullptr
                ? pinned_scheduler
                : m_runtime.get_next_io_scheduler();
            m_active_tasks.fetch_add(1, std::memory_order_acq_rel);
            if (scheduler == nullptr ||
                !kernel::schedule_task(
                    scheduler,
                    make_connection_task(accept_result.value(), scheduler, true))) {
                release_active_task();
                record_last_error(RpcErrorCode::kInternalError);
                RPC_LOG_ERROR("[server] [schedule] [fail]", "connection-handler");
                async::AsyncTcpSocket fallback(accept_result.value());
                auto close_result = co_await fallback.close();
                if (!close_result) {
                    const RpcError close_err = RpcError::from(close_result.error());
                    record_last_error(close_err);
                    RPC_LOG_WARN("[server] [close] [fail]", "error={}", close_err.message());
                }
            }
        }

#ifdef USE_KQUEUE
        if (listener.handle() == GHandle::invalid()) {
            co_return;
        }
        auto close_result = co_await kernel::CloseAwaitable(listener.controller());
#else
        listener_fd.release();
        auto close_result = co_await listener.close();
#endif
        if (!close_result) {
            const RpcError close_err = RpcError::from(close_result.error());
            record_last_error(close_err);
            RPC_LOG_WARN("[server] [listener] [close-fail]", "error={}", close_err.message());
        }
        co_return;
    }

#ifdef USE_KQUEUE
    KqueueListenerStop m_listener_stop;
#endif
    std::vector<std::unique_ptr<FdLane>> m_fd_lanes;
    std::atomic<uint32_t> m_last_error_code{kNoErrorSentinel};
    std::atomic<uint16_t> m_bound_port{0};
    std::atomic<size_t> m_active_tasks{0};
    kernel::Runtime m_runtime; // 最后声明，确保先销毁所有挂起协程再销毁成员
};

} // namespace galay::rpc::detail

#endif // GALAY_RPC_DETAILS_RPC_SERVER_CORE_H
