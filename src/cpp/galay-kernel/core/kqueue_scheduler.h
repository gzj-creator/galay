#ifndef GALAY_KERNEL_KQUEUE_SCHEDULER_H
#define GALAY_KERNEL_KQUEUE_SCHEDULER_H

#include "io_scheduler_adapter.hpp"

#ifdef USE_KQUEUE
namespace galay::kernel {

class KqueueSchedulerBackend
    : public detail::IOSchedulerAdapter<
          KqueueSchedulerBackend,
          detail::IOSchedulerBackendKind::kKqueue>
{
protected:
    using Adapter = detail::IOSchedulerAdapter<
        KqueueSchedulerBackend,
        detail::IOSchedulerBackendKind::kKqueue>;
    using Adapter::Adapter;
    ~KqueueSchedulerBackend() = default;
};

template <typename Config = DefaultIOSchedulerConfig>
class KqueueSchedulerT
    : public detail::IOSchedulerMaxEventsAdapter<KqueueSchedulerBackend, Config>
{
};

using KqueueScheduler = KqueueSchedulerT<DefaultIOSchedulerConfig>;

}  // namespace galay::kernel
#endif
#endif
