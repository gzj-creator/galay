#pragma once

#include <galay/cpp/galay-kernel/async/async_tcp.h>

#include <cstdint>
#include <expected>
#include <utility>

namespace test {

struct LoopbackPort {
    galay::async::AsyncTcpSocket socket;
    uint16_t port;
};

inline std::expected<LoopbackPort, galay::kernel::IOError> reserve_loopback_port()
{
    using namespace galay::kernel;
    auto socket = galay::async::AsyncTcpSocket::create(IPType::IPV4);
    if (!socket) return std::unexpected(socket.error());
    if (auto bound = socket->bind(Host(IPType::IPV4, "127.0.0.1", 0)); !bound) {
        return std::unexpected(bound.error());
    }
    const auto address = socket->local_addr();
    if (!address) return std::unexpected(address.error());
    return LoopbackPort{std::move(*socket), address->port()};
}

}
