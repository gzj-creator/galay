#ifndef GALAY_HTTP_SERVER_LISTENER_H
#define GALAY_HTTP_SERVER_LISTENER_H

#include "../common/http_log.h"
#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-kernel/async/async_waiter.h"
#include "../../galay-kernel/core/runtime.h"

#include <cerrno>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <sys/socket.h>
#include <utility>
#include <vector>

namespace galay::http::server_detail {

/**
 * @brief 零堆分配、O(1) 侵入式连接追踪器（支持按 IO 调度器无锁优雅排空）
 */
class ServerConnections {
public:
    class Scope;

private:
    struct Lane {
        kernel::IOScheduler* scheduler = nullptr;
        Scope* head = nullptr;
        std::size_t active_count = 0;
        std::optional<kernel::AsyncWaiter<void>> drained;
        bool stopping = false;

        explicit Lane(kernel::IOScheduler* s) noexcept : scheduler(s) {}
    };

public:
    class Scope {
    public:
        Scope(Scope&& other) noexcept
            : lane_(std::exchange(other.lane_, nullptr))
            , prev_(std::exchange(other.prev_, nullptr))
            , next_(std::exchange(other.next_, nullptr))
            , descriptor_(std::exchange(other.descriptor_, -1))
        {
            if (lane_ != nullptr) {
                if (prev_ != nullptr) {
                    prev_->next_ = this;
                } else {
                    lane_->head = this;
                }
                if (next_ != nullptr) {
                    next_->prev_ = this;
                }
            }
        }

        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;
        Scope& operator=(Scope&&) = delete;
        ~Scope() { finish(); }

        void finish() noexcept
        {
            if (lane_ == nullptr) {
                return;
            }
            Lane* lane = lane_;
            lane_ = nullptr;
            descriptor_ = -1;

            if (prev_ != nullptr) {
                prev_->next_ = next_;
            } else {
                lane->head = next_;
            }
            if (next_ != nullptr) {
                next_->prev_ = prev_;
            }
            prev_ = nullptr;
            next_ = nullptr;

            if (lane->active_count > 0) {
                --lane->active_count;
            }
            if (lane->stopping && lane->active_count == 0 && lane->drained.has_value()) {
                if (!lane->drained->notify()) {
                    HTTP_LOG_WARN("[server] [drain-fail]", "lane drained notified twice");
                }
            }
        }

        void release_handle() noexcept
        {
            descriptor_ = -1;
        }

    private:
        friend class ServerConnections;
        Scope(Lane* lane, int descriptor) noexcept
            : lane_(lane)
            , prev_(nullptr)
            , next_(lane->head)
            , descriptor_(descriptor)
        {
            if (lane_->head != nullptr) {
                lane_->head->prev_ = this;
            }
            lane_->head = this;
            ++lane_->active_count;
        }

        Lane* lane_ = nullptr;
        Scope* prev_ = nullptr;
        Scope* next_ = nullptr;
        int descriptor_ = -1;
    };

    class AttachAwaitable {
    public:
        AttachAwaitable(ServerConnections& connections, int descriptor) noexcept
            : connections_(connections), descriptor_(descriptor) {}
        bool await_ready() const noexcept { return false; }
        template<class Promise>
        bool await_suspend(std::coroutine_handle<Promise> handle) noexcept
        {
            const auto& task = handle.promise().task_ref_view();
            scheduler_ = task.belong_scheduler();
            return false;
        }
        std::expected<Scope, kernel::IOError> await_resume() noexcept
        {
            return connections_.attach_on_scheduler(scheduler_, descriptor_);
        }
    private:
        ServerConnections& connections_;
        int descriptor_;
        kernel::Scheduler* scheduler_ = nullptr;
    };

    void start(kernel::Runtime& runtime)
    {
        lanes_.clear();
        const std::size_t count = runtime.get_io_scheduler_count();
        lanes_.reserve(count);
        for (std::size_t index = 0; index < count; ++index) {
            lanes_.push_back(std::make_unique<Lane>(runtime.get_io_scheduler(index)));
        }
        started_ = true;
    }

    AttachAwaitable attach(int descriptor) noexcept { return AttachAwaitable(*this, descriptor); }

    std::expected<Scope, kernel::IOError> attach_sync(std::size_t lane_index, int descriptor) noexcept
    {
        if (descriptor < 0) {
            return std::unexpected(kernel::IOError(kernel::kParamInvalid, 0));
        }
        if (lane_index >= lanes_.size()) {
            return std::unexpected(kernel::IOError(kernel::kNotRunningOnIOScheduler, 0));
        }
        Lane* lane = lanes_[lane_index].get();
        if (lane->stopping) {
            return std::unexpected(kernel::IOError(kernel::kClosed, 0));
        }
        return Scope(lane, descriptor);
    }

    std::expected<Scope, kernel::IOError> attach_on_scheduler(kernel::Scheduler* scheduler, int descriptor) noexcept
    {
        if (descriptor < 0) {
            return std::unexpected(kernel::IOError(kernel::kParamInvalid, 0));
        }
        for (const auto& lane : lanes_) {
            if (lane->scheduler != scheduler) continue;
            if (lane->stopping) return std::unexpected(kernel::IOError(kernel::kClosed, 0));
            return Scope(lane.get(), descriptor);
        }
        return std::unexpected(kernel::IOError(kernel::kNotRunningOnIOScheduler, 0));
    }

    void stop(kernel::Runtime& runtime)
    {
        if (!started_) return;
        std::vector<kernel::JoinHandle<void>> pending;
        pending.reserve(lanes_.size());
        for (const auto& lane : lanes_) {
            auto task = drain(lane.get());
            const auto& reference = kernel::detail::TaskAccess::task_ref(task);
            kernel::detail::set_task_runtime(reference, &runtime);
            kernel::detail::set_task_scheduler(reference, lane->scheduler);
            if (lane->scheduler && lane->scheduler->schedule(reference)) {
                pending.emplace_back(kernel::detail::TaskAccess::detach_task(std::move(task)));
            } else {
                HTTP_LOG_ERROR("[server] [drain-fail]", "cannot schedule connection drain");
            }
        }
        for (auto& task : pending) {
            if (const auto completed = task.join(); !completed) {
                HTTP_LOG_ERROR("[server] [drain-fail]", "error={}", completed.error().message());
            }
        }
        started_ = false;
    }

private:
    static kernel::Task<void> drain(Lane* lane)
    {
        lane->stopping = true;
        if (lane->active_count == 0) {
            co_return;
        }
        lane->drained.emplace();
        std::vector<int> descriptors;
        descriptors.reserve(lane->active_count);
        for (Scope* node = lane->head; node != nullptr; node = node->next_) {
            if (node->descriptor_ >= 0) {
                descriptors.push_back(node->descriptor_);
            }
        }
        for (int fd : descriptors) {
            int result;
            do { result = ::shutdown(fd, SHUT_RDWR); } while (result < 0 && errno == EINTR);
            if (result < 0 && errno != ENOTCONN) {
                HTTP_LOG_WARN("[server] [shutdown-fail]", "fd={} errno={}", fd, errno);
            }
        }
        if (lane->active_count > 0) {
            if (const auto completed = co_await lane->drained->wait(); !completed) {
                HTTP_LOG_ERROR("[server] [drain-fail]", "error={}", completed.error().message());
            }
        }
        lane->drained.reset();
    }

    std::vector<std::unique_ptr<Lane>> lanes_;
    bool started_ = false;
};

inline std::expected<async::AsyncTcpSocket, kernel::IOError> create_listener(
    const std::string& host, std::uint16_t port, int backlog)
{
    auto listener = async::AsyncTcpSocket::create(kernel::IPType::IPV4);
    if (!listener) return std::unexpected(listener.error());
    if (const auto result = listener->option().handle_reuse_addr(); !result) return std::unexpected(result.error());
    if (const auto result = listener->option().handle_reuse_port(); !result) return std::unexpected(result.error());
    if (const auto result = listener->option().handle_non_block(); !result) return std::unexpected(result.error());
    const kernel::Host address(kernel::IPType::IPV4, host, port);
    if (const auto result = listener->bind(address); !result) return std::unexpected(result.error());
    if (const auto result = listener->listen(backlog); !result) return std::unexpected(result.error());
    return std::move(*listener);
}

inline kernel::Task<void> close_listener(async::AsyncTcpSocket* listener)
{
    if (!listener || listener->handle() == ::GHandle::invalid()) co_return;
    const auto closed = co_await listener->close();
    if (!closed && closed.error().code() != kernel::kClosed) {
        HTTP_LOG_WARN("[socket] [close-fail]", "context=server-listener error={}", closed.error().message());
    }
}

// Lifecycle operations run on the calling control thread, never in a handler.
inline void close_listeners(kernel::Runtime& runtime, std::vector<async::AsyncTcpSocket>& listeners)
{
    std::vector<kernel::JoinHandle<void>> pending;
    pending.reserve(listeners.size());
    for (std::size_t index = 0; index < listeners.size(); ++index) {
        auto* scheduler = runtime.get_io_scheduler(index);
        auto task = close_listener(&listeners[index]);
        if (!scheduler || !task.is_valid()) {
            HTTP_LOG_WARN("[runtime] [schedule-fail]", "context=server-listener-close index={}", index);
            continue;
        }
        const auto& reference = kernel::detail::TaskAccess::task_ref(task);
        kernel::detail::set_task_runtime(reference, &runtime);
        kernel::detail::set_task_scheduler(reference, scheduler);
        if (scheduler->schedule(reference)) {
            pending.emplace_back(kernel::detail::TaskAccess::detach_task(std::move(task)));
        } else {
            HTTP_LOG_WARN("[runtime] [schedule-fail]", "context=server-listener-close index={}", index);
        }
    }
    for (const auto& task : pending) {
        if (const auto waited = task.wait(); !waited) {
            HTTP_LOG_WARN("[runtime] [wait-fail]", "context=server-listener-close");
        }
    }
}

} // namespace galay::http::server_detail

#endif
