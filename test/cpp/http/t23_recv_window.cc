#include <iostream>
#include <string_view>

#include <sstream>

#define private public
#include <galay/cpp/galay-ws/kernel/ws_reader.h>
#undef private

using galay::utils::RingBuffer;
using namespace galay::websocket;

namespace {

bool write_all(RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>& ring, std::string_view bytes) {
    return ring.try_write_batch(bytes.data(), bytes.size()) == bytes.size();
}

bool check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "[T66] " << message << "\n";
        return false;
    }
    return true;
}

} // namespace

int main() {
    WsReaderSetting setting;

    {
        RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> ring(8);
        if (!check(write_all(ring, "abcdef"), "failed to seed wrapped frame buffer")) {
            return 1;
        }
        ring.consume(4);

        WsFrame frame;
        galay::websocket::detail::WsFrameReadState state(ring, setting, frame, true);
        char* buffer = nullptr;
        size_t length = 0;
        if (!check(state.prepare_recv_window(buffer, length), "frame state should expose recv window")) {
            return 1;
        }
        if (!check(state.recv_iovecs_count() == 2, "frame state should expose wrapped vector write segments")) {
            return 1;
        }
        const auto* iovs = state.recv_iovecs_data();
        if (!check(length == iovs[0].iov_len &&
                   iovs[0].iov_len + iovs[1].iov_len == ring.writable(),
                   "frame state should bind first segment without losing writable capacity")) {
            return 1;
        }
        if (!check(buffer == static_cast<char*>(iovs[0].iov_base),
                   "frame state should bind directly into ring buffer write segment without staging")) {
            return 1;
        }
        static_assert(![]<typename T = decltype(state)> {
            return requires(T s) { s.m_recv_staged; } || requires(T s) { s.m_ssl_recv_scratch; };
        }());
    }

    {
        RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> ring(8);
        if (!check(write_all(ring, "abcdef"), "failed to seed wrapped message buffer")) {
            return 1;
        }
        ring.consume(4);

        std::string message;
        WsOpcode opcode = WsOpcode::Close;
        galay::websocket::detail::WsMessageReadState state(
            ring, setting, message, opcode, true);
        char* buffer = nullptr;
        size_t length = 0;
        if (!check(state.prepare_recv_window(buffer, length), "message state should expose recv window")) {
            return 1;
        }
        if (!check(state.recv_iovecs_count() == 2, "message state should expose wrapped vector write segments")) {
            return 1;
        }
        const auto* iovs = state.recv_iovecs_data();
        if (!check(length == iovs[0].iov_len &&
                   iovs[0].iov_len + iovs[1].iov_len == ring.writable(),
                   "message state should bind first segment without losing writable capacity")) {
            return 1;
        }
        if (!check(buffer == static_cast<char*>(iovs[0].iov_base),
                   "message state should bind directly into ring buffer write segment without staging")) {
            return 1;
        }
        static_assert(![]<typename T = decltype(state)> {
            return requires(T s) { s.m_recv_staged; } || requires(T s) { s.m_ssl_recv_scratch; };
        }());
    }

    std::cout << "T66-WssReaderRecvWindowNoStaging PASS\n";
    return 0;
}
