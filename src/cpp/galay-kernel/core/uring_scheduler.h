#ifndef GALAY_KERNEL_URING_SCHEDULER_H
#define GALAY_KERNEL_URING_SCHEDULER_H

#include "io_scheduler_adapter.hpp"

#ifdef USE_IOURING
namespace galay::kernel {

class IOUringSchedulerBackend
    : public detail::IOSchedulerAdapter<
          IOUringSchedulerBackend,
          detail::IOSchedulerBackendKind::kIOUring>
{
public:
    bool submit_accept(AcceptAwaitable& awaitable, Waker&& waker) {
        return m_io_engine.submit_accept(awaitable, std::move(waker));
    }
    void timeout_accept(AcceptAwaitable& awaitable) { m_io_engine.timeout_accept(awaitable); }

protected:
    using Adapter = detail::IOSchedulerAdapter<
        IOUringSchedulerBackend,
        detail::IOSchedulerBackendKind::kIOUring>;
    using Adapter::Adapter;
    ~IOUringSchedulerBackend() = default;
};

template <typename Config = DefaultIOSchedulerConfig>
class IOUringSchedulerT
    : public detail::IOSchedulerQueueDepthAdapter<IOUringSchedulerBackend, Config>
{
};

using IOUringScheduler = IOUringSchedulerT<DefaultIOSchedulerConfig>;

}  // namespace galay::kernel
#endif
#endif
