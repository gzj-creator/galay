#ifndef GALAY_TEST_H2C_TEST_SERVER_H
#define GALAY_TEST_H2C_TEST_SERVER_H

#include <galay/cpp/galay-http2/server/http2_server.h>
#include <cstdint>
#include <expected>
#include <string>

namespace galay::test {

class H2cTestServer final : public http2::H2cServer {
public:
    using H2cServer::H2cServer;

    // 让内核分配端口，直接读取已监听的套接字，避免探测后再绑定的竞争窗口。
    std::expected<uint16_t, std::string> start_on_loopback() {
        if (auto started = start(); !started) {
            return std::unexpected(started.error().message);
        }
        if (m_listeners.size() != 1) {
            return std::unexpected("expected one loopback listener");
        }
        auto address = m_listeners.front().local_addr();
        if (!address) {
            return std::unexpected(address.error().message());
        }
        if (address->port() == 0) {
            return std::unexpected("listener has no assigned port");
        }
        return address->port();
    }
};

} // namespace galay::test

#endif
