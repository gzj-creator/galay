#include <galay/cpp/galay-kernel/async/async_tcp.h>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>

using namespace galay::async;
using namespace galay::kernel;

namespace
{

Task<bool> test_tcp_helpers()
{
    AsyncTcpSocket listener(IPType::IPV4);
    if (!listener.option().handle_reuse_addr() || !listener.option().handle_non_block()) {
        co_return false;
    }
    if (!listener.bind(Host(IPType::IPV4, "127.0.0.1", 0)) || !listener.listen(16)) {
        co_return false;
    }

    auto bound = listener.local_addr();
    if (!bound || bound->port() == 0) {
        co_return false;
    }

    AsyncTcpSocket client(IPType::IPV4);
    if (!client.option().handle_non_block()) {
        co_return false;
    }
    auto conn = co_await client.connect(*bound);
    if (!conn) {
        co_return false;
    }

    Host peer_from_accept;
    auto accepted_fd = co_await listener.accept(&peer_from_accept);
    if (!accepted_fd) {
        co_return false;
    }
    AsyncTcpSocket server_sock(*accepted_fd);
    if (!server_sock.option().handle_non_block()) {
        co_return false;
    }

    auto client_peer = client.peer_addr();
    auto client_local = client.local_addr();
    auto server_peer = server_sock.peer_addr();
    if (!client_peer || !client_local || !server_peer ||
        client_peer->port() != bound->port() ||
        server_peer->port() != client_local->port()) {
        co_return false;
    }

    // Half-close client write side -> server recv sees EOF (0).
    if (!client.shutdown(AsyncTcpSocket::ShutdownHow::kWrite)) {
        co_return false;
    }
    char buf[16]{};
    auto r = co_await server_sock.recv(buf, sizeof(buf));
    if (!r || *r != 0) {
        co_return false;
    }

    if (!co_await server_sock.close() ||
        !co_await client.close() ||
        !co_await listener.close()) {
        co_return false;
    }
    co_return true;
}

} // namespace

int main()
{
    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    auto res = runtime.block_on_io(test_tcp_helpers());
    runtime.stop();
    if (!res || !*res) {
        std::cerr << "T201-TcpSocketHelpers FAIL\n";
        return 1;
    }
    std::cout << "T201-TcpSocketHelpers PASS\n";
    return 0;
}
