#include <chrono>
#include <iostream>

#ifdef GALAY_SSL_FEATURE_ENABLED
#include <sstream>

#define private public
#include <galay/cpp/galay-http2/kernel/stream_manager.h>
#undef private

using namespace galay::http2;

namespace {

class MockSslSocket {
public:
    MockSslSocket() = default;

    GHandle handle() const noexcept { return GHandle::invalid(); }
};

} // namespace
#endif

int main() {
#ifndef GALAY_SSL_FEATURE_ENABLED
    std::cout << "T76-H2TlsActivePollInterval SKIP (SSL disabled)\n";
    return 0;
#else
    Http2ConnImpl<MockSslSocket> conn(MockSslSocket{});
    Http2StreamManagerImpl<MockSslSocket> manager(conn);

    auto wake_timer = galay::kernel::TimeoutTimer::create(std::chrono::hours(24));
    manager.m_ssl_wake_gate->arm(wake_timer);
    if (wake_timer->timeouted()) {
        std::cerr << "[T76] armed wake timer must not fire before enqueue\n";
        return 1;
    }

    manager.m_ssl_wake_gate->trigger();
    if (!wake_timer->timeouted()) {
        std::cerr << "[T76] event-driven SslLoopWakeGate must trigger immediately without polling\n";
        return 1;
    }

    std::cout << "T76-H2TlsEventDrivenWake PASS\n";
    return 0;
#endif
}
