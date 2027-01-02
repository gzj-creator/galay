#ifndef GALAY_KERNEL_EPOLL_SCHEDULER_H
#define GALAY_KERNEL_EPOLL_SCHEDULER_H

#include "io_scheduler_adapter.hpp"

#ifdef USE_EPOLL
namespace galay::kernel {

class EpollSchedulerBackend
    : public detail::IOSchedulerAdapter<
          EpollSchedulerBackend,
          detail::IOSchedulerBackendKind::kEpoll>
{
public:
    bool submit_accept(AcceptAwaitable& awaitable, Waker&& waker) {
        return m_io_engine.submit_accept(awaitable, std::move(waker));
    }
    void timeout_accept(AcceptAwaitable& awaitable) { m_io_engine.timeout_accept(awaitable); }
    int add_aio(IOController* controller, async::AioBatchState* batch) {
        return m_io_engine.add_aio(controller, batch);
    }
    Waker detach_aio(IOController* controller) { return m_io_engine.detach_aio(controller); }

protected:
    using Adapter = detail::IOSchedulerAdapter<
        EpollSchedulerBackend,
        detail::IOSchedulerBackendKind::kEpoll>;
    using Adapter::Adapter;
    ~EpollSchedulerBackend() = default;
};

template <typename Config = DefaultIOSchedulerConfig>
class EpollSchedulerT
    : public detail::IOSchedulerMaxEventsAdapter<EpollSchedulerBackend, Config>
{
};

using EpollScheduler = EpollSchedulerT<DefaultIOSchedulerConfig>;

}  // namespace galay::kernel
#endif
#endif
