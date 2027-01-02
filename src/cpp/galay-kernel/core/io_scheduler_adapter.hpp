/**
 * @file io_scheduler_adapter.hpp
 * @brief 三个 IO 后端共用的调度器适配模板。
 * @details IOSchedulerBase 负责调度与任务排空并组合统一 IoEngine；本层参数化
 * 超时策略与容量配置入口，对外保持各后端 Scheduler 类型名稳定。
 */
#ifndef GALAY_KERNEL_IO_SCHEDULER_ADAPTER_HPP
#define GALAY_KERNEL_IO_SCHEDULER_ADAPTER_HPP

#include "io_scheduler_base.hpp"
#include "../common/scheduler_config.h"

#include <cstddef>
#include <cstdint>

namespace galay::kernel::detail {

enum class IOSchedulerBackendKind {
    kEpoll,
    kKqueue,
    kIOUring,
};

template <
    typename Derived,
    IOSchedulerBackendKind Kind
>
class IOSchedulerAdapter : public IOSchedulerBase<Derived>
{
    using Base = IOSchedulerBase<Derived>;

protected:
    explicit IOSchedulerAdapter(int engine_capacity, int batch_size)
        : Base(engine_capacity, batch_size)
    {
    }

    ~IOSchedulerAdapter()
    {
        this->stop();
    }

    using Base::m_io_engine;
    using Base::m_wake_coordinator;
    using Base::scheduler_poll_timeout_io_uring_nanoseconds;
    using Base::scheduler_poll_timeout_nanoseconds;

private:
    friend class IOSchedulerBase<Derived>;

    void poll_backend(bool non_blocking = false)
    {
        uint64_t timeout_ns = 0ULL;
        if (!non_blocking) {
            if constexpr (Kind == IOSchedulerBackendKind::kIOUring) {
                timeout_ns = this->m_timer_manager.empty()
                    ? poller::kPollWaitInfinite
                    : scheduler_poll_timeout_io_uring_nanoseconds();
            } else {
                timeout_ns = scheduler_poll_timeout_nanoseconds();
            }
        }
        m_io_engine.poll(timeout_ns, m_wake_coordinator);
    }

    void flush_backend()
    {
        if constexpr (Kind != IOSchedulerBackendKind::kIOUring) {
            (void)m_io_engine.flush_pending_changes();
        }
    }
};

template <typename Backend, typename Config>
class IOSchedulerMaxEventsAdapter : public Backend
{
public:
    using ConfigType = Config;

    explicit IOSchedulerMaxEventsAdapter()
        : Backend(static_cast<int>(Config::kMaxEvents),
                  static_cast<int>(Config::kBatchSize))
    {
    }

    IOSchedulerMaxEventsAdapter(const IOSchedulerMaxEventsAdapter&) = delete;
    IOSchedulerMaxEventsAdapter& operator=(const IOSchedulerMaxEventsAdapter&) = delete;

    static constexpr size_t max_events() noexcept { return Config::kMaxEvents; }
    static constexpr size_t batch_size() noexcept { return Config::kBatchSize; }
};

template <typename Backend, typename Config>
class IOSchedulerQueueDepthAdapter : public Backend
{
public:
    using ConfigType = Config;

    explicit IOSchedulerQueueDepthAdapter()
        : Backend(static_cast<int>(Config::kQueueDepth),
                  static_cast<int>(Config::kBatchSize))
    {
    }

    IOSchedulerQueueDepthAdapter(const IOSchedulerQueueDepthAdapter&) = delete;
    IOSchedulerQueueDepthAdapter& operator=(const IOSchedulerQueueDepthAdapter&) = delete;

    static constexpr size_t queue_depth() noexcept { return Config::kQueueDepth; }
    static constexpr size_t batch_size() noexcept { return Config::kBatchSize; }
};

}  // namespace galay::kernel::detail

#endif
