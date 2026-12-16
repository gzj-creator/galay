#include "server_listener.h"

namespace galay::http::server_detail {

kernel::Task<void> ServerConnections::drain(Lane* lane)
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

kernel::Task<void> close_listener(async::AsyncTcpSocket* listener)
{
    if (!listener || listener->handle() == ::GHandle::invalid()) co_return;
    const auto closed = co_await listener->close();
    if (!closed && closed.error().code() != kernel::kClosed) {
        HTTP_LOG_WARN("[socket] [close-fail]", "context=server-listener error={}", closed.error().message());
    }
}

} // namespace galay::http::server_detail
