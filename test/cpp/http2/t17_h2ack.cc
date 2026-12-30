#include <sstream>

#define private public
#include <galay/cpp/galay-http2/kernel/stream_manager.h>
#undef private

#include <cassert>
#include <chrono>
#include <iostream>

using namespace galay::http2;

int main() {
    galay::async::AsyncTcpSocket socket(GHandle{-1});
    Http2Conn conn(std::move(socket));
    Http2StreamManager manager(conn);

    conn.runtime_config().settings_ack_timeout = std::chrono::seconds(10);
    conn.runtime_config().ping_enabled = false;
    conn.mark_settings_sent();
    conn.m_settings_sent_at -= std::chrono::seconds(1);

    const auto sent_at = conn.settings_sent_at();

    manager.prepare_for_start(false);
    assert(manager.next_monitor_deadline(sent_at + std::chrono::seconds(1)) == std::chrono::seconds(9));
    assert(manager.should_enforce_settings_ack_timeout(sent_at + std::chrono::seconds(11)));

    manager.m_last_frame_recv_at = sent_at + std::chrono::milliseconds(1);
    assert(!manager.next_monitor_deadline(sent_at + std::chrono::seconds(1)));
    assert(!manager.should_enforce_settings_ack_timeout(sent_at + std::chrono::seconds(11)));

    conn.mark_settings_ack_received();
    assert(!manager.should_enforce_settings_ack_timeout(sent_at + std::chrono::seconds(11)));

    std::cout << "T58-H2SettingsAckTimeout PASS\n";
    return 0;
}
