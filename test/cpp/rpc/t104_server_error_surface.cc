/**
 * @file t104_server_error_surface.cc
 * @brief RPC服务器注册与启动错误传播表面测试
 */

#include "result_writer.h"

#include <galay/cpp/galay-rpc/kernel/rpc_client.h>
#include <galay/cpp/galay-rpc/kernel/rpc_server.h>
#include <galay/cpp/galay-rpc/kernel/streamsvc.h>

#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <chrono>
#include <concepts>
#include <cstring>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

using namespace galay::async;
using namespace galay::kernel;
using namespace galay::rpc;

namespace {

class EmptyService final : public RpcService {
public:
    explicit EmptyService(std::string_view name)
        : RpcService(name) {}
};

template<typename Server>
concept SharedPtrServiceRegistration = requires(
    Server& server,
    std::shared_ptr<RpcService> service) {
    server.register_service(std::move(service));
};

static_assert(std::same_as<
    decltype(std::declval<RpcServer&>().register_service(std::declval<RpcService&>())),
    std::expected<void, RpcError>>);
static_assert(std::same_as<
    decltype(std::declval<RpcStreamServer&>().register_service(std::declval<RpcService&>())),
    std::expected<void, RpcError>>);
static_assert(!SharedPtrServiceRegistration<RpcServer>);
static_assert(!SharedPtrServiceRegistration<RpcStreamServer>);
static_assert(std::same_as<
    decltype(std::declval<RpcServer&>().start()),
    std::expected<void, RpcError>>);
static_assert(std::same_as<
    decltype(std::declval<RpcStreamServer&>().start()),
    std::expected<void, RpcError>>);

std::expected<std::pair<AsyncTcpSocket, uint16_t>, std::string> reserve_port()
{
    auto listener = AsyncTcpSocket::create(IPType::IPV4);
    if (!listener.has_value()) {
        return std::unexpected("failed to create blocking listener");
    }

    Host host(IPType::IPV4, "127.0.0.1", 0);
    auto bound = listener->bind(host);
    if (!bound.has_value()) {
        return std::unexpected("failed to bind blocking listener");
    }
    auto listening = listener->listen(1);
    if (!listening.has_value()) {
        return std::unexpected("failed to listen on blocking listener");
    }

    sockaddr_in address{};
    socklen_t address_length = sizeof(address);
    const int rc = ::getsockname(
        listener->handle().fd,
        reinterpret_cast<sockaddr*>(&address),
        &address_length);
    if (rc != 0) {
        return std::unexpected("failed to query blocking listener port");
    }

    return std::pair<AsyncTcpSocket, uint16_t>(
        std::move(*listener),
        ntohs(address.sin_port));
}

void test_service_registration(test::TestResultWriter& writer)
{
    RpcServer server = RpcServerBuilder().build();
    EmptyService first("duplicate");
    EmptyService second("duplicate");

    auto registered = server.register_service(first);
    auto duplicate = server.register_service(second);
    writer.write_test_case(
        "RpcServer registration returns explicit duplicate error",
        registered.has_value() &&
            !duplicate.has_value() &&
            duplicate.error().code() == RpcErrorCode::kInvalidRequest);

    RpcStreamServer stream_server = RpcStreamServerBuilder().build();
    auto stream_registered = stream_server.register_service(first);
    auto stream_duplicate = stream_server.register_service(second);
    writer.write_test_case(
        "RpcStreamServer registration returns explicit duplicate error",
        stream_registered.has_value() &&
            !stream_duplicate.has_value() &&
            stream_duplicate.error().code() == RpcErrorCode::kInvalidRequest);
}

void test_service_capacity(test::TestResultWriter& writer)
{
    std::array<std::string, RpcServer::kMaxRegisteredServices + 1> names;
    std::array<std::optional<EmptyService>, RpcServer::kMaxRegisteredServices + 1> services;
    for (size_t i = 0; i < services.size(); ++i) {
        names[i] = "service-" + std::to_string(i);
        services[i].emplace(names[i]);
    }

    RpcServer server = RpcServerBuilder().build();
    bool unary_registered = true;
    for (size_t i = 0; i < RpcServer::kMaxRegisteredServices; ++i) {
        auto result = server.register_service(*services[i]);
        if (!result.has_value()) {
            unary_registered = false;
            break;
        }
    }
    auto unary_overflow = server.register_service(services.back().value());
    writer.write_test_case(
        "RpcServer registration capacity returns resource exhausted",
        unary_registered &&
            !unary_overflow.has_value() &&
            unary_overflow.error().code() == RpcErrorCode::kResourceExhausted);

    RpcStreamServer stream_server = RpcStreamServerBuilder().build();
    bool stream_registered = true;
    for (size_t i = 0; i < RpcStreamServer::kMaxRegisteredServices; ++i) {
        auto result = stream_server.register_service(*services[i]);
        if (!result.has_value()) {
            stream_registered = false;
            break;
        }
    }
    auto stream_overflow = stream_server.register_service(services.back().value());
    writer.write_test_case(
        "RpcStreamServer registration capacity returns resource exhausted",
        stream_registered &&
            !stream_overflow.has_value() &&
            stream_overflow.error().code() == RpcErrorCode::kResourceExhausted);
}

void test_bind_failure_propagation(test::TestResultWriter& writer)
{
    auto reserved = reserve_port();
    if (!reserved.has_value()) {
        writer.write_test_case("reserve occupied port", false);
        return;
    }

    const uint16_t port = reserved->second;
    RpcServer server = RpcServerBuilder()
                           .host("127.0.0.1")
                           .port(port)
                           .io_scheduler_count(1)
                           .parallel_scheduler_count(0)
                           .build();
    auto started = server.start();
    writer.write_test_case(
        "RpcServer start returns bind failure and remains stopped",
        !started.has_value() && !server.is_running());

    RpcStreamServer stream_server = RpcStreamServerBuilder()
                                        .host("127.0.0.1")
                                        .port(port)
                                        .io_scheduler_count(1)
                                        .parallel_scheduler_count(0)
                                        .build();
    auto stream_started = stream_server.start();
    writer.write_test_case(
        "RpcStreamServer start returns bind failure and remains stopped",
        !stream_started.has_value() && !stream_server.is_running());
}

std::expected<uint16_t, std::string> allocate_ephemeral_port()
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return std::unexpected(std::strerror(errno));
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof(address);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&address), length) != 0 ||
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) != 0) {
        std::string err = std::strerror(errno);
        if (::close(fd) != 0) {
            err += std::string("; close: ") + std::strerror(errno);
        }
        return std::unexpected(std::move(err));
    }
    if (::close(fd) != 0) {
        return std::unexpected(std::strerror(errno));
    }
    return ntohs(address.sin_port);
}

bool send_all_bytes(int fd, const char* data, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        const ssize_t n = ::send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n <= 0) {
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool recv_all_bytes(int fd, char* data, size_t len)
{
    size_t got = 0;
    while (got < len) {
        const ssize_t n = ::recv(fd, data + got, len - got, 0);
        if (n <= 0) {
            return false;
        }
        got += static_cast<size_t>(n);
    }
    return true;
}

void test_stop_wakes_idle_connections(test::TestResultWriter& writer)
{
    auto port_res = allocate_ephemeral_port();
    if (!port_res.has_value()) {
        writer.write_test_case("RpcServer stop wakes and closes idle client connections", false);
        return;
    }
    const uint16_t port = *port_res;

    RpcServer server = RpcServerBuilder()
                           .host("127.0.0.1")
                           .port(port)
                           .io_scheduler_count(2)
                           .parallel_scheduler_count(0)
                           .build();
    EmptyService svc("idle-stop");
    auto reg = server.register_service(svc);
    auto started = server.start();
    if (!reg.has_value() || !started.has_value()) {
        server.stop();
        writer.write_test_case("RpcServer stop wakes and closes idle client connections", false);
        return;
    }

    const int client_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (client_fd < 0) {
        server.stop();
        writer.write_test_case("RpcServer stop wakes and closes idle client connections", false);
        return;
    }

    timeval io_timeout{};
    io_timeout.tv_sec = 2;
    io_timeout.tv_usec = 0;
    const bool sockopt_ok =
        (::setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &io_timeout, sizeof(io_timeout)) == 0) &&
        (::setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &io_timeout, sizeof(io_timeout)) == 0);

    sockaddr_in peer{};
    peer.sin_family = AF_INET;
    peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    peer.sin_port = htons(port);
    const bool connected = sockopt_ok &&
        (::connect(client_fd, reinterpret_cast<const sockaddr*>(&peer), sizeof(peer)) == 0);

    // 通过一次心跳往返确认服务端已接受连接并重新挂起在空闲 readv 上
    char hb_wire[RPC_HEADER_SIZE]{};
    RpcHeader hb_req;
    hb_req.m_type = static_cast<uint8_t>(RpcMessageType::HEARTBEAT);
    hb_req.m_request_id = 7;
    hb_req.m_body_length = 0;
    hb_req.serialize(hb_wire);

    char hb_reply_wire[RPC_HEADER_SIZE]{};
    RpcHeader hb_reply;
    const bool heartbeat_ok = connected &&
        send_all_bytes(client_fd, hb_wire, sizeof(hb_wire)) &&
        recv_all_bytes(client_fd, hb_reply_wire, sizeof(hb_reply_wire)) &&
        hb_reply.deserialize(hb_reply_wire) &&
        hb_reply.m_type == static_cast<uint8_t>(RpcMessageType::HEARTBEAT) &&
        hb_reply.m_request_id == 7;

    const auto stop_begin = std::chrono::steady_clock::now();
    server.stop();
    const auto stop_elapsed = std::chrono::steady_clock::now() - stop_begin;

    char eof_probe = 0;
    const ssize_t eof_rc = heartbeat_ok ? ::recv(client_fd, &eof_probe, 1, 0) : -1;
    const int close_rc = ::close(client_fd);

    writer.write_test_case(
        "RpcServer stop wakes and closes idle client connections",
        heartbeat_ok &&
            !server.is_running() &&
            stop_elapsed < std::chrono::seconds(2) &&
            eof_rc == 0 &&
            close_rc == 0);
}

void test_stream_server_stop_wakes_idle_connections(test::TestResultWriter& writer)
{
    auto port_res = allocate_ephemeral_port();
    if (!port_res.has_value()) {
        writer.write_test_case("RpcStreamServer stop wakes and closes idle client connections", false);
        return;
    }
    const uint16_t port = *port_res;

    RpcStreamServer server = RpcStreamServerBuilder()
                                 .host("127.0.0.1")
                                 .port(port)
                                 .io_scheduler_count(1)
                                 .parallel_scheduler_count(0)
                                 .build();
    EmptyService svc("stream-idle-stop");
    auto reg = server.register_service(svc);
    auto started = server.start();
    if (!reg.has_value() || !started.has_value()) {
        server.stop();
        writer.write_test_case("RpcStreamServer stop wakes and closes idle client connections", false);
        return;
    }

    const int client_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (client_fd < 0) {
        server.stop();
        writer.write_test_case("RpcStreamServer stop wakes and closes idle client connections", false);
        return;
    }

    timeval io_timeout{};
    io_timeout.tv_sec = 2;
    io_timeout.tv_usec = 0;
    const bool sockopt_ok =
        (::setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &io_timeout, sizeof(io_timeout)) == 0) &&
        (::setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &io_timeout, sizeof(io_timeout)) == 0);

    sockaddr_in peer{};
    peer.sin_family = AF_INET;
    peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    peer.sin_port = htons(port);
    const bool connected = sockopt_ok &&
        (::connect(client_fd, reinterpret_cast<const sockaddr*>(&peer), sizeof(peer)) == 0);

    // Send a non-STREAM_INIT frame so RpcStreamServer replies STREAM_CANCEL and re-enters idle get_message().
    char bad_frame[RPC_HEADER_SIZE]{};
    RpcHeader hdr;
    hdr.m_type = static_cast<uint8_t>(RpcMessageType::STREAM_DATA);
    hdr.m_request_id = 11;
    hdr.m_body_length = 0;
    hdr.serialize(bad_frame);

    char cancel_reply[RPC_HEADER_SIZE]{};
    RpcHeader reply_hdr;
    const bool active_ok = connected &&
        send_all_bytes(client_fd, bad_frame, sizeof(bad_frame)) &&
        recv_all_bytes(client_fd, cancel_reply, sizeof(cancel_reply)) &&
        reply_hdr.deserialize(cancel_reply) &&
        reply_hdr.m_type == static_cast<uint8_t>(RpcMessageType::STREAM_CANCEL);

    const auto stop_begin = std::chrono::steady_clock::now();
    server.stop();
    const auto stop_elapsed = std::chrono::steady_clock::now() - stop_begin;

    char eof_probe = 0;
    const ssize_t eof_rc = active_ok ? ::recv(client_fd, &eof_probe, 1, 0) : -1;
    const int close_rc = ::close(client_fd);

    writer.write_test_case(
        "RpcStreamServer stop wakes and closes idle client connections",
        active_ok &&
            !server.is_running() &&
            stop_elapsed < std::chrono::seconds(2) &&
            eof_rc == 0 &&
            close_rc == 0);
}

class SimpleUnaryService final : public RpcService {
public:
    SimpleUnaryService()
        : RpcService("NullInterceptorSvc")
    {
        register_method("ping", &SimpleUnaryService::ping);
    }

    Task<void> ping(RpcContext& ctx)
    {
        ctx.set_payload("pong");
        co_return;
    }
};

void test_null_interceptor_request_handling(test::TestResultWriter& writer)
{
    auto port_res = allocate_ephemeral_port();
    if (!port_res.has_value()) {
        writer.write_test_case("RpcServer with empty interceptor handles unary request", false);
        return;
    }
    const uint16_t port = *port_res;

    RpcServer server = RpcServerBuilder()
                           .host("127.0.0.1")
                           .port(port)
                           .io_scheduler_count(1)
                           .parallel_scheduler_count(0)
                           .interceptor({})
                           .build();
    SimpleUnaryService svc;
    if (!server.register_service(svc).has_value() || !server.start().has_value()) {
        server.stop();
        writer.write_test_case("RpcServer with empty interceptor handles unary request", false);
        return;
    }

    Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    auto call_ok = rt.block_on_io([port]() -> Task<bool> {
        RpcClient client;
        auto conn = co_await client.connect("127.0.0.1", port);
        if (!conn.has_value() || !conn->has_value()) {
            co_return false;
        }
        auto resp = co_await client.call("NullInterceptorSvc", "ping", "");
        auto cl = co_await client.close();
        if (!cl.has_value() || !cl->has_value()) {
            co_return false;
        }
        if (!resp.has_value() || !resp->has_value() || !resp->value().has_value()) {
            co_return false;
        }
        const auto& p = resp->value()->payload();
        co_return resp->value()->is_ok() && std::string(p.begin(), p.end()) == "pong";
    }());
    rt.stop();
    server.stop();

    writer.write_test_case(
        "RpcServer with empty interceptor handles unary request",
        call_ok.has_value() && *call_ok);
}

} // namespace

int main()
{
    test::TestResultWriter writer("t104_server_error_surface.result");
    test_service_registration(writer);
    test_service_capacity(writer);
    test_bind_failure_propagation(writer);
    test_stop_wakes_idle_connections(writer);
    test_stream_server_stop_wakes_idle_connections(writer);
    test_null_interceptor_request_handling(writer);
    writer.write_summary();
    return writer.failed() == 0 ? 0 : 1;
}
