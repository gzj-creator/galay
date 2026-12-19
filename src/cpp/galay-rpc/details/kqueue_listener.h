#ifndef GALAY_RPC_DETAILS_KQUEUE_LISTENER_H
#define GALAY_RPC_DETAILS_KQUEUE_LISTENER_H

/**
 * @file kqueue_listener.h
 * @brief 在监听套接字所属的 IO 调度器上唤醒挂起的 accept。
 */

#include "../../galay-kernel/common/kernel_config.h"

#ifdef USE_KQUEUE
#include "../common/rpc_log.h"
#include "../protoc/rpc_error.h"
#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-kernel/core/runtime.h"
#include <atomic>
#include <expected>
#include <utility>

namespace galay::rpc::detail
{

/**
 * @brief macOS 对监听 fd 的 shutdown 返回 ENOTCONN，停机时由 owner 主动关闭。
 * @details 启动时分配关闭协程，request_stop() 只需向 owner 的恢复队列投递一次。
 */
class KqueueListenerStop
{
public:
    [[nodiscard]] std::expected<kernel::IOScheduler*, RpcError> prepare_accept(
        kernel::Runtime& runtime, const async::AsyncTcpSocket& listener, std::atomic<size_t>& active_tasks) {
        auto* owner = runtime.get_next_io_scheduler();
        if (!owner) {
            return std::unexpected(RpcError(RpcErrorCode::kInternalError, "Missing listener IO scheduler"));
        }
        auto task = close_on_owner(listener.clone());
        if (!task.is_valid()) {
            return std::unexpected(RpcError(RpcErrorCode::kResourceExhausted,
                                            "Failed to allocate listener close task"));
        }
        m_close_task = kernel::detail::TaskAccess::detach_task(std::move(task));
        kernel::detail::set_task_scheduler(m_close_task, owner);
        // 发布运行状态前先计入 accept_loop，避免 stop() 提前排空并关闭调度器。
        active_tasks.fetch_add(1, std::memory_order_acq_rel);
        return owner;
    }

    void request_close() noexcept {
        auto task = std::move(m_close_task);
        if (task.is_valid() && !kernel::detail::request_task_resume(task)) {
            RPC_LOG_ERROR("[server] [listener] [schedule-fail]", "owner rejected listener close");
        }
    }

private:
    static kernel::Task<void> close_on_owner(async::AsyncTcpSocket listener) {
        if (listener.handle() == GHandle::invalid()) {
            co_return;
        }
        // 两个协程各持有一份引用，借用控制器关闭 fd，让已就绪的 accept 也能安全取回结果。
        if (auto closed = co_await kernel::CloseAwaitable(listener.controller()); !closed) {
            RPC_LOG_WARN("[server] [listener] [close-fail]", "error={}", closed.error().message());
        }
    }

    kernel::TaskRef m_close_task;
};

} // namespace galay::rpc::detail
#endif // USE_KQUEUE

#endif // GALAY_RPC_DETAILS_KQUEUE_LISTENER_H
