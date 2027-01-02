#ifndef GALAY_POLLER_H
#define GALAY_POLLER_H

#include "poller_defs.h"

#if POLLER_HAS_URING
#include "uring_poller.h"
#endif
#if POLLER_HAS_EPOLL
#include "epoll_poller.h"
#endif
#if POLLER_HAS_KQUEUE
#include "kqueue_poller.h"
#endif

namespace galay::poller {

#if POLLER_HAS_URING && (!defined(POLLER_PREFER_EPOLL) || !POLLER_HAS_EPOLL)
using DefaultPoller = IoUringPoller;
#elif POLLER_HAS_EPOLL
using DefaultPoller = EpollPoller;
#elif POLLER_HAS_KQUEUE
using DefaultPoller = KqueuePoller;
#else
#error "No supported poller backend is enabled for this platform."
#endif

}  // namespace galay::poller

#endif  // GALAY_POLLER_H
