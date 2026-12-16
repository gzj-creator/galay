/**
 * @file t240_udp_receive_fairness.cc
 * @brief 两个接收协程共享单个调度器。预先发完所有包，轮换后不会有新边沿救活等待者。
 */
#include <galay/cpp/galay-kernel/async/async_udp.h>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-kernel/core/when_all.hpp>

#include <array>
#include <chrono>
#include <iostream>
#include <netinet/in.h>
#include <sys/socket.h>

using namespace galay::async;
using namespace galay::kernel;
using namespace std::chrono_literals;

namespace {

constexpr unsigned kPackets = 128;

bool preload(AsyncUdpSocket& receiver, AsyncUdpSocket& sender, unsigned count)
{
    if (!receiver.bind(Host(IPType::IPV4, "127.0.0.1", 0))) {
        return false;
    }
    sockaddr_in dest{};
    socklen_t len = sizeof(dest);
    if (::getsockname(receiver.handle().fd, reinterpret_cast<sockaddr*>(&dest), &len) != 0) {
        return false;
    }
    for (unsigned i = 0; i < count; ++i) {
        const char value = static_cast<char>(i);
        if (::sendto(sender.handle().fd, &value, 1, 0,
                     reinterpret_cast<const sockaddr*>(&dest), len) != 1) {
            return false;
        }
    }
    return true;
}

Task<bool> drain(AsyncUdpSocket& socket, unsigned& consumed, bool batched)
{
    while (consumed < kPackets) {
        std::array<char, 2> data{};
        if (batched) {
            std::array<UdpRecvPacket, 2> packets{};
            for (size_t i = 0; i < packets.size(); ++i) {
                packets[i].buffer = std::span<char>(&data[i], 1);
            }
            auto result = co_await socket.recv_batch(packets).timeout(500ms);
            if (!result || *result == 0 || *result > packets.size()) {
                co_return false;
            }
            for (size_t i = 0; i < *result; ++i) {
                if (packets[i].bytes != 1 || data[i] != static_cast<char>(consumed)) {
                    co_return false;
                }
                ++consumed;
            }
        } else {
            Host from;
            auto result = co_await socket.recvfrom(data.data(), 1, &from).timeout(500ms);
            if (!result || *result != 1 || data[0] != static_cast<char>(consumed)) {
                co_return false;
            }
            ++consumed;
        }
    }
    char extra{};
    auto idle = co_await socket.recvfrom(&extra, 1, nullptr).timeout(5ms);
    co_return !idle && IOError::contains(idle.error().code(), kTimeout);
}

Task<bool> receive_one(AsyncUdpSocket& socket, const unsigned& consumed, unsigned& observed)
{
    char value = -1;
    auto result = co_await socket.recvfrom(&value, 1, nullptr).timeout(500ms);
    observed = consumed;
    co_return result && *result == 1 && value == 0;
}

Task<bool> check_progress(bool batched)
{
    auto hot = AsyncUdpSocket::create();
    auto cold = AsyncUdpSocket::create();
    auto sender = AsyncUdpSocket::create();
    if (!hot || !cold || !sender || !preload(*hot, *sender, kPackets) || !preload(*cold, *sender, 1)) {
        std::cerr << "UDP preload failed\n";
        co_return false;
    }
    unsigned consumed = 0;
    unsigned observed = kPackets;
    auto [a, b] = co_await when_all(drain(*hot, consumed, batched), receive_one(*cold, consumed, observed));
    const auto closed_hot = co_await hot->close();
    const auto closed_cold = co_await cold->close();
    const auto closed_sender = co_await sender->close();
    std::cout << "batched=" << batched << " hot_before_cold=" << observed
              << " total=" << consumed << '\n';
    co_return a && *a && b && *b && consumed == kPackets && observed < kPackets &&
              closed_hot && closed_cold && closed_sender;
}

} // namespace

int main()
{
    auto runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    auto single = runtime.block_on_io(check_progress(false));
    auto batch = runtime.block_on_io(check_progress(true));
    runtime.stop();
    if (!single || !*single || !batch || !*batch) {
        std::cerr << "UDP receive starvation, lost datagram or incorrect timeout\n";
        return 1;
    }
    return 0;
}
