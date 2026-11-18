#include "check.h"
#include <galay/cpp/galay-dpdk/core/eal.h>
#include <galay/cpp/galay-dpdk/core/poll_loop.h>
#include <galay/cpp/galay-dpdk/tcp/endpoint.h>
#include "ring_fixture.h"

#include <csignal>
#include <poll.h>
#include <string_view>
#include <sys/random.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>

namespace dpdk = galay::dpdk;
namespace stack = dpdk::stack;
namespace tcp = dpdk::tcp;

namespace {

constexpr dpdk::Ipv4Address kAddress{192, 0, 2, 10};
constexpr uint16_t kEcho = 8080;
constexpr uint16_t kHttp = 8081;
constexpr uint16_t kProxy = 5201;
constexpr uint16_t kUpstream = 5202;

volatile std::sig_atomic_t stopping = 0;

void stop(int) { stopping = 1; }

struct NoUdp {
    void on_udp(dpdk::QueueContext&, dpdk::Mbuf&, const stack::UdpDatagram&) {}
};

struct Session {
    tcp::ConnectionId id;
    std::deque<tcp::TcpPayload> pending{};
    std::string headers{};
    int upstream = -1;
    bool connecting = false;
    bool peer_eof = false;
    bool upstream_eof = false;
    bool upstream_half_closed = false;
    bool write_closed = false;
    std::array<std::byte, 32768> downstream;
    size_t buffered = 0;
    size_t offset = 0;
};

struct Application {
    std::unordered_map<uint64_t, Session> sessions{};
    uint64_t echo_bytes = 0;
    uint64_t errors = 0;
    uint64_t resets = 0;
    uint64_t upstream_resets = 0;

    void release(Session& session) {
        if (session.upstream != -1 && ::close(std::exchange(session.upstream, -1)) != 0) { ++errors; }
    }

    bool connect_upstream(Session& session) {
        session.upstream = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_TCP);
        if (session.upstream < 0) { return false; }
        sockaddr_in address{.sin_family = AF_INET, .sin_port = htons(kUpstream),
                            .sin_addr = {.s_addr = htonl(INADDR_LOOPBACK)}, .sin_zero = {}};
        const auto status = ::connect(session.upstream, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
        if (status != 0 && errno != EINPROGRESS) { return false; }
        session.connecting = status != 0;
        return true;
    }

    bool finish_connect(Session& session) {
        pollfd descriptor{.fd = session.upstream, .events = POLLOUT, .revents = 0};
        const auto ready = ::poll(&descriptor, 1, 0);
        if (ready <= 0) { return ready == 0 || errno == EINTR; }
        int status = 0;
        socklen_t length = sizeof(status);
        if (::getsockopt(session.upstream, SOL_SOCKET, SO_ERROR, &status, &length) != 0 || status != 0) { return false; }
        session.connecting = false;
        return true;
    }

    std::expected<void, int> forward_to_upstream(tcp::TcpStack& socket, Session& session) {
        while (!session.pending.empty()) {
            auto& payload = session.pending.front();
            const auto sent = ::send(session.upstream, payload.bytes().data(), payload.size(), MSG_NOSIGNAL);
            if (sent <= 0) {
                const auto error = sent == 0 ? EIO : errno;
                if (error == EAGAIN || error == EWOULDBLOCK || error == EINTR) { return {}; }
                return std::unexpected(error);
            }
            if (!socket.consume(session.id, static_cast<size_t>(sent))) { return std::unexpected(EPROTO); }
            if (static_cast<size_t>(sent) < payload.size()) { payload = payload.slice(sent); break; }
            session.pending.pop_front();
        }
        if (session.peer_eof && session.pending.empty() && !session.upstream_half_closed) {
            if (::shutdown(session.upstream, SHUT_WR) != 0 && errno != ENOTCONN) { return std::unexpected(errno); }
            session.upstream_half_closed = true;
        }
        return {};
    }

    std::expected<void, int> forward_to_client(tcp::TcpStack& socket, Session& session) {
        if (!session.buffered && !session.upstream_eof) {
            const auto count = ::recv(session.upstream, session.downstream.data(), session.downstream.size(), 0);
            if (count < 0) {
                const auto error = errno;
                if (error == EAGAIN || error == EWOULDBLOCK || error == EINTR) { return {}; }
                return std::unexpected(error);
            }
            session.upstream_eof = count == 0;
            session.offset = 0;
            session.buffered = static_cast<size_t>(count);
        }
        if (session.buffered) {
            const auto sent = socket.send(session.id, std::span{session.downstream}.subspan(session.offset, session.buffered));
            if (!sent) {
                if (sent.error() == tcp::TcpErrorCode::kWouldBlock) { return {}; }
                return std::unexpected(EPROTO);
            }
            session.buffered -= *sent;
            session.offset += *sent;
        } else if (session.upstream_eof && !session.write_closed) {
            if (!socket.shutdown_write(session.id)) { return std::unexpected(EPROTO); }
            session.write_closed = true;
        }
        return {};
    }

    bool flush_echo(tcp::TcpStack& socket, Session& session) {
        while (!session.pending.empty()) {
            auto& payload = session.pending.front();
            const auto sent = socket.send(session.id, payload);
            if (!sent) { return sent.error() == tcp::TcpErrorCode::kWouldBlock; }
            echo_bytes += *sent;
            if (!socket.consume(session.id, *sent)) { return false; }
            if (*sent < payload.size()) { payload = payload.slice(*sent); break; }
            session.pending.pop_front();
        }
        if (session.peer_eof && !session.write_closed && session.pending.empty()) {
            if (!socket.shutdown_write(session.id)) { return false; }
            session.write_closed = true;
        }
        return true;
    }

    bool answer_http(tcp::TcpStack& socket, Session& session, const tcp::TcpPayload& payload) {
        if (!socket.consume(session.id, payload.size())) { return false; }
        if (session.write_closed) { return true; }
        if (payload.size() > 8192 - session.headers.size()) { return false; }
        session.headers.append(reinterpret_cast<const char*>(payload.bytes().data()), payload.size());
        if (session.headers.find("\r\n\r\n") == std::string::npos) { return true; }
        constexpr std::string_view response = "HTTP/1.1 200 OK\r\nContent-Length: 11\r\nConnection: close\r\n\r\ngalay-dpdk\n";
        session.write_closed = true;
        return socket.send(session.id, std::as_bytes(std::span{response})) == response.size() && socket.shutdown_write(session.id);
    }

    void fail(tcp::TcpStack& socket, Session& session) {
        ++errors;
        if (!socket.reset(session.id)) { ++errors; }
    }

    void on_tcp_event(tcp::TcpStack& socket, tcp::TcpEvent event) {
        if (event.type == tcp::TcpEventType::kConnected) {
            auto [found, inserted] = sessions.try_emplace(event.connection.generation, Session{.id = event.connection, .downstream = {}});
            if (!inserted || (event.connection.flow.local_port == kProxy && !connect_upstream(found->second))) {
                fail(socket, found->second);
            }
            return;
        }
        const auto found = sessions.find(event.connection.generation);
        if (found == sessions.end()) { return; }
        auto& session = found->second;
        if (event.type == tcp::TcpEventType::kClosed || event.type == tcp::TcpEventType::kError) {
            if (event.error == tcp::TcpErrorCode::kReset) { ++resets; }
            if (event.error == tcp::TcpErrorCode::kTimedOut) { ++errors; }
            release(session);
            sessions.erase(found);
            return;
        }
        if (event.type == tcp::TcpEventType::kPeerClosed) { session.peer_eof = true; }
        if (event.type == tcp::TcpEventType::kData) {
            if (session.id.flow.local_port == kHttp) {
                if (!answer_http(socket, session, event.data)) { fail(socket, session); }
            } else {
                session.pending.push_back(std::move(event.data));
            }
        }
        if (session.id.flow.local_port == kEcho && !flush_echo(socket, session)) { fail(socket, session); }
        if (session.id.flow.local_port == kHttp && session.peer_eof && !session.write_closed) {
            session.write_closed = true;
            if (!socket.shutdown_write(session.id)) { fail(socket, session); }
        }
    }

    void pump_proxy(tcp::TcpStack& socket) {
        for (auto& entry : sessions) {
            auto& session = entry.second;
            if (session.upstream == -1 || !socket.connection_info(session.id)) { continue; }
            if (session.connecting && !finish_connect(session)) {
                fail(socket, session);
                continue;
            }
            if (session.connecting) { continue; }
            const auto status = forward_to_upstream(socket, session).and_then([&] { return forward_to_client(socket, session); });
            if (!status) {
                if (status.error() == EPIPE || status.error() == ECONNRESET) {
                    ++upstream_resets;
                    if (!socket.reset(session.id)) { ++errors; }
                } else {
                    if (std::fprintf(stderr, "proxy I/O error: %d\n", status.error()) < 0) { ++errors; }
                    fail(socket, session);
                }
            }
        }
    }
};

} // namespace

int main(int argc, char** argv) {
    struct sigaction action{};
    action.sa_handler = stop;
    CHECK(sigemptyset(&action.sa_mask) == 0 && sigaction(SIGTERM, &action, nullptr) == 0);
    auto config = dpdk::example::ring_eal_config();
    config.arguments.emplace_back("--vdev=net_tap0,iface=galay_tap");
    if (argc == 2) {
        config.arguments.emplace_back("-d");
        config.arguments.emplace_back(argv[1]);
    }
    auto eal = dpdk::Eal::init(config);
    if (!eal) { return dpdk::example::example_error(eal.error()); }
    uint16_t port_id = 0;
    CHECK(rte_eth_dev_get_port_by_name("net_tap0", &port_id) == 0);
    auto pool = dpdk::Mempool::create({.capacity = 8191});
    if (!pool) { return dpdk::example::example_error(pool.error()); }
    auto port = dpdk::Port::start({.port_id = port_id}, *pool);
    if (!port) { return dpdk::example::example_error(port.error()); }
    const auto mac = port->mac_address();
    CHECK(mac);
    auto context = dpdk::QueueContext::create(*port, 0, 128);
    CHECK(context);
    tcp::TcpConfig tcp_config{.address = kAddress, .receive_capacity = 524288, .send_capacity = 524288,
        .initial_rto_ms = 200, .delayed_ack_ms = 4, .time_wait_ms = 500, .fin_wait_ms = 5000, .nagle = false};
    CHECK(getrandom(tcp_config.isn_secret.data(), sizeof(tcp_config.isn_secret), 0) == sizeof(tcp_config.isn_secret));
    auto socket = tcp::TcpStack::create(tcp_config);
    CHECK(socket && socket->listen({.port = kEcho}) && socket->listen({.port = kHttp}) && socket->listen({.port = kProxy}));
    Application app;
    const auto hz = rte_get_tsc_hz();
    tcp::TcpEndpoint endpoint{*socket, *mac, app, hz};
    stack::UdpEndpoint<NoUdp> udp;
    stack::Ipv4Router router{kAddress, *mac, udp, hz, nullptr, &endpoint};
    dpdk::PollLoop loop{router, *context, {.rx_burst = 64}};
    CHECK(std::puts("dpdk_tap_ready") >= 0 && std::fflush(stdout) == 0);
    while (!stopping) {
        const auto iteration = loop.poll_once();
        app.pump_proxy(*socket);
        if (!iteration.received && !iteration.tx.sent) { rte_pause(); }
    }
    const auto stats = context->stats();
    CHECK(socket->connection_count() == 0 && app.sessions.empty() && app.errors == 0 && port->close());
    const auto& tx_error = endpoint.stats().last_tx_error;
    CHECK(std::printf("echo_bytes=%lu rx_packets=%lu tx_packets=%lu tx_dropped=%lu endpoint_errors=%lu last_tx_errno=%d "
                      "connections=%zu pool_available=%u app_errors=%lu resets=%lu upstream_resets=%lu\n",
                      app.echo_bytes, stats.rx_packets, stats.tx_packets, stats.tx_dropped, endpoint.stats().tx_errors,
                      tx_error ? tx_error->rte_errno_value() : 0, socket->connection_count(), pool->available(),
                      app.errors, app.resets, app.upstream_resets) >= 0);
    CHECK(pool->available() == 8191 && pool->close() && eal->close());
    return 0;
}
