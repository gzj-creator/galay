/**
 * @file t104_server_error_surface.cc
 * @brief RPC服务器注册与启动错误传播表面测试
 */

#include "loopback_port.h"
#include "result_writer.h"

#include <galay/cpp/galay-rpc/kernel/rpc_client.h>
#include <galay/cpp/galay-rpc/kernel/rpc_server.h>
#include <galay/cpp/galay-rpc/kernel/streamsvc.h>

#ifdef USE_KQUEUE
#include "../common/sched_access.h"
#endif

#include <arpa/inet.h>
#include <array>
#include <chrono>
#include <concepts>
#include <expected>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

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
    auto reserved = test::reserve_loopback_port();
    if (!reserved || !reserved->socket.listen(1)) {
        writer.write_test_case("reserve occupied port", false);
        return;
    }

    const uint16_t port = reserved->port;
    RpcServer server = RpcServerBuilder()
                           .host("127.0.0.1")
                           .port(port)
                           .io_scheduler_count(1)
                           .parallel_scheduler_count(0)
                           .build();
    auto started = server.start();
    writer.write_test_case(
        "RpcServer start returns bind failure and remains stopped",
        !started.has_value() && !server.is_running() && server.bound_port() == 0);

    RpcStreamServer stream_server = RpcStreamServerBuilder()
                                        .host("127.0.0.1")
                                        .port(port)
                                        .io_scheduler_count(1)
                                        .parallel_scheduler_count(0)
                                        .build();
    auto stream_started = stream_server.start();
    writer.write_test_case(
        "RpcStreamServer start returns bind failure and remains stopped",
        !stream_started.has_value() && !stream_server.is_running() && stream_server.bound_port() == 0);
}

#ifdef USE_KQUEUE
Task<bool> check_scheduler_timers_empty(IOScheduler* owner)
{
    co_return SchedulerTestAccess::timers_empty(*owner);
}

template <typename Server>
bool check_idle_listener_stop(Server& server)
{
    for (int round = 0; round < 2; ++round) {
        if (!server.start()) {
            return false;
        }
        // 单个 IO 线程上排在 accept_loop 之后执行，检查空闲监听没有注册轮询定时器。
        auto& runtime = server.runtime();
        const auto idle = runtime.block_on_io(
            check_scheduler_timers_empty(runtime.get_io_scheduler(0)));
        const bool requested = server.request_stop();
        const bool repeated = server.request_stop();
        server.stop();
        if (!idle || !*idle || !requested || repeated || server.is_running() || server.last_error()) {
            return false;
        }
    }
    return true;
}

void test_idle_listener_stop(test::TestResultWriter& writer)
{
    auto unary = RpcServerBuilder().host("127.0.0.1").port(0)
                     .io_scheduler_count(1).parallel_scheduler_count(0).build();
    auto stream = RpcStreamServerBuilder().host("127.0.0.1").port(0)
                      .io_scheduler_count(1).parallel_scheduler_count(0).build();
    writer.write_test_case("RpcServer stops and restarts an idle listener without timers",
                           check_idle_listener_stop(unary));
    writer.write_test_case("RpcStreamServer stops and restarts an idle listener without timers",
                           check_idle_listener_stop(stream));
}
#endif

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

Task<bool> request_server_stop_on_io(RpcServer* owner)
{
    co_return owner->request_stop();
}

void test_stop_wakes_idle_connections(test::TestResultWriter& writer)
{
    RpcServer server = RpcServerBuilder()
                           .host("127.0.0.1")
                           .port(0)
                           .io_scheduler_count(2)
                           .parallel_scheduler_count(0)
                           .build();
    EmptyService svc("idle-stop");
    auto reg = server.register_service(svc);
    bool passed = reg.has_value();
    for (int round = 0; passed && round < 2; ++round) {
        if (auto started = server.start(); !started) {
            passed = false;
            break;
        }
        sockaddr_in peer{};
        peer.sin_family = AF_INET;
        peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        peer.sin_port = htons(server.bound_port());

        char hb_wire[RPC_HEADER_SIZE]{};
        RpcHeader hb_req;
        hb_req.m_type = static_cast<uint8_t>(RpcMessageType::HEARTBEAT);
        hb_req.m_request_id = 7;
        hb_req.m_body_length = 0;
        hb_req.serialize(hb_wire);

        // A heartbeat confirms each connection was accepted and can wait for
        // further input before shutdown starts on one of the I/O schedulers.
        std::vector<int> clients;
        for (int i = 0; i < 8; ++i) {
            const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
            if (fd < 0) {
                passed = false;
                break;
            }
            clients.push_back(fd);
            const timeval timeout{2, 0};
            char reply_bytes[RPC_HEADER_SIZE]{};
            RpcHeader reply;
            if (::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
                ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0 ||
                ::connect(fd, reinterpret_cast<const sockaddr*>(&peer), sizeof(peer)) != 0 ||
                !send_all_bytes(fd, hb_wire, sizeof(hb_wire)) ||
                !recv_all_bytes(fd, reply_bytes, sizeof(reply_bytes)) ||
                !reply.deserialize(reply_bytes) ||
                reply.m_type != static_cast<uint8_t>(RpcMessageType::HEARTBEAT) ||
                reply.m_request_id != 7) {
                passed = false;
                break;
            }
        }

        const auto stop_begin = std::chrono::steady_clock::now();
        auto requested = server.runtime().block_on_io(request_server_stop_on_io(&server));
        const bool repeated = server.request_stop();
        server.stop();
        const auto stop_elapsed = std::chrono::steady_clock::now() - stop_begin;
        passed = passed && requested && *requested && !repeated && !server.is_running() &&
            stop_elapsed < std::chrono::seconds(2);
        for (const int fd : clients) {
            char eof_probe = 0;
            const ssize_t eof = passed ? ::recv(fd, &eof_probe, 1, 0) : -1;
            const int closed = ::close(fd);
            passed = passed && eof == 0 && closed == 0;
        }
    }
    writer.write_test_case("RpcServer wakes idle connections on both I/O schedulers and restarts", passed);
}

void test_stream_server_stop_wakes_idle_connections(test::TestResultWriter& writer)
{
    RpcStreamServer server = RpcStreamServerBuilder()
                                 .host("127.0.0.1")
                                 .port(0)
                                 .io_scheduler_count(2)
                                 .parallel_scheduler_count(0)
                                 .build();
    EmptyService svc("stream-idle-stop");
    auto reg = server.register_service(svc);
    bool passed = reg.has_value();

    for (int round = 0; passed && round < 2; ++round) {
        if (auto started = server.start(); !started) {
            passed = false;
            break;
        }
        sockaddr_in peer{};
        peer.sin_family = AF_INET;
        peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        peer.sin_port = htons(server.bound_port());

        // Send a non-STREAM_INIT frame so RpcStreamServer replies STREAM_CANCEL and re-enters idle get_message().
        char bad_frame[RPC_HEADER_SIZE]{};
        RpcHeader hdr;
        hdr.m_type = static_cast<uint8_t>(RpcMessageType::STREAM_DATA);
        hdr.m_request_id = 11;
        hdr.m_body_length = 0;
        hdr.serialize(bad_frame);

        std::vector<int> clients;
        for (int i = 0; i < 6; ++i) {
            const int client_fd = ::socket(AF_INET, SOCK_STREAM, 0);
            if (client_fd < 0) {
                passed = false;
                break;
            }
            clients.push_back(client_fd);
            const timeval io_timeout{2, 0};
            char cancel_reply[RPC_HEADER_SIZE]{};
            RpcHeader reply_hdr;
            if (::setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &io_timeout, sizeof(io_timeout)) != 0 ||
                ::setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &io_timeout, sizeof(io_timeout)) != 0 ||
                ::connect(client_fd, reinterpret_cast<const sockaddr*>(&peer), sizeof(peer)) != 0 ||
                !send_all_bytes(client_fd, bad_frame, sizeof(bad_frame)) ||
                !recv_all_bytes(client_fd, cancel_reply, sizeof(cancel_reply)) ||
                !reply_hdr.deserialize(cancel_reply) ||
                reply_hdr.m_type != static_cast<uint8_t>(RpcMessageType::STREAM_CANCEL)) {
                passed = false;
                break;
            }
        }

        const auto stop_begin = std::chrono::steady_clock::now();
        server.stop();
        const auto stop_elapsed = std::chrono::steady_clock::now() - stop_begin;
        passed = passed && !server.is_running() && server.bound_port() == 0 &&
            stop_elapsed < std::chrono::seconds(2);
        for (const int client_fd : clients) {
            char eof_probe = 0;
            const ssize_t eof_rc = passed ? ::recv(client_fd, &eof_probe, 1, 0) : -1;
            const int close_rc = ::close(client_fd);
            passed = passed && eof_rc == 0 && close_rc == 0;
        }
    }

    writer.write_test_case(
        "RpcStreamServer stop wakes and closes idle client connections across I/O schedulers and restarts",
        passed);
}

class HoldStreamService final : public RpcService {
public:
    HoldStreamService()
        : RpcService("HoldStreamSvc")
    {
        register_stream_method("hold", &HoldStreamService::hold);
    }

    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};

    Task<void> hold(RpcStream& stream)
    {
        entered.store(true, std::memory_order_release);
        entered.notify_all();
        while (!release.load(std::memory_order_acquire)) {
            co_await galay::kernel::sleep(std::chrono::milliseconds(5));
        }
        (void)co_await stream.send_end();
        co_return;
    }
};

Task<void> run_hold_stream_client(uint16_t target_port)
{
    RpcClient client;
    if ((co_await client.connect("127.0.0.1", target_port)).has_value()) {
        if (auto s = client.create_stream(1, "HoldStreamSvc", "hold"); s.has_value()) {
            RpcStream stream = std::move(*s);
            if ((co_await stream.send_init()).has_value()) {
                StreamMessage msg;
                (void)co_await stream.read(msg);
                (void)co_await stream.read(msg);
            }
        }
    }
    (void)co_await client.close();
    co_return;
}

void test_stream_server_start_rejects_while_draining(test::TestResultWriter& writer)
{
    RpcStreamServer server = RpcStreamServerBuilder()
                                 .host("127.0.0.1")
                                 .port(0)
                                 .io_scheduler_count(1)
                                 .parallel_scheduler_count(0)
                                 .build();
    HoldStreamService svc;
    if (!server.register_service(svc).has_value() || !server.start().has_value()) {
        server.stop();
        writer.write_test_case("RpcStreamServer start rejects with kUnavailable while draining", false);
        return;
    }

    Runtime cli_rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!cli_rt.start().has_value()) {
        server.stop();
        writer.write_test_case("RpcStreamServer start rejects with kUnavailable while draining", false);
        return;
    }
    const uint16_t port = server.bound_port();
    auto cli_join = cli_rt.spawn_io(run_hold_stream_client(port));
    if (!cli_join.has_value()) {
        cli_rt.stop();
        server.stop();
        writer.write_test_case("RpcStreamServer start rejects with kUnavailable while draining", false);
        return;
    }

    svc.entered.wait(false, std::memory_order_acquire);
    const bool stop_requested = server.request_stop();
    const auto premature_start = server.start();
    const bool rejected = stop_requested &&
        !server.is_running() &&
        server.bound_port() == 0 &&
        !premature_start.has_value() &&
        premature_start.error().code() == RpcErrorCode::kUnavailable;

    svc.release.store(true, std::memory_order_release);
    (void)cli_join->join();
    cli_rt.stop();
    server.stop();

    const auto clean_restart = server.start();
    const bool restarted_ok = clean_restart.has_value() && server.bound_port() != 0;
    server.stop();

    writer.write_test_case(
        "RpcStreamServer start rejects with kUnavailable while draining",
        rejected && restarted_ok && server.bound_port() == 0);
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

Task<bool> run_null_interceptor_ping(uint16_t port)
{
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
}

void test_null_interceptor_request_handling(test::TestResultWriter& writer)
{
    RpcServer server = RpcServerBuilder()
                           .host("127.0.0.1")
                           .port(0)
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
    auto call_ok = rt.block_on_io(run_null_interceptor_ping(server.bound_port()));
    rt.stop();
    server.stop();

    writer.write_test_case(
        "RpcServer with empty interceptor handles unary request",
        call_ok.has_value() && *call_ok);
}

class FailingStreamService final : public RpcService {
public:
    FailingStreamService()
        : RpcService("FailStreamSvc")
    {
        register_stream_method("boom", &FailingStreamService::boom);
    }

    Task<void> boom(RpcStream&)
    {
        throw std::runtime_error("stream-handler-boom");
        co_return;
    }
};

Task<bool> run_failing_stream_client(uint16_t target_port)
{
    RpcClient client;
    auto conn = co_await client.connect("127.0.0.1", target_port);
    if (!conn.has_value() || !conn->has_value()) {
        co_return false;
    }
    auto s = client.create_stream(1, "FailStreamSvc", "boom");
    if (!s.has_value()) {
        (void)co_await client.close();
        co_return false;
    }
    RpcStream stream = std::move(*s);
    auto init_sent = co_await stream.send_init();
    if (!init_sent.has_value()) {
        (void)co_await client.close();
        co_return false;
    }
    StreamMessage ack_msg;
    auto ack_res = co_await stream.read(ack_msg);
    if (!ack_res.has_value() || ack_msg.message_type() != RpcMessageType::STREAM_INIT_ACK) {
        (void)co_await client.close();
        co_return false;
    }
    StreamMessage after_fail;
    auto close_res = co_await stream.read(after_fail);
    const bool observed_close = !close_res.has_value();
    (void)co_await client.close();
    co_return observed_close;
}

void test_stream_handler_failure_surface(test::TestResultWriter& writer)
{
    {
        RpcServer server = RpcServerBuilder()
                               .host("127.0.0.1")
                               .port(0)
                               .io_scheduler_count(1)
                               .parallel_scheduler_count(0)
                               .build();
        FailingStreamService svc;
        bool ok = server.register_service(svc).has_value() && server.start().has_value();
        if (ok) {
            Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
            ok = rt.start().has_value();
            if (ok) {
                auto cli_ok = rt.block_on_io(run_failing_stream_client(server.bound_port()));
                rt.stop();
                const auto recorded = server.last_error();
                ok = cli_ok.has_value() && *cli_ok &&
                     recorded.has_value() &&
                     recorded->code() == RpcErrorCode::kInternalError;
            }
        }
        server.stop();
        writer.write_test_case(
            "RpcServer records kInternalError and closes connection on stream handler failure",
            ok && !server.is_running() && server.bound_port() == 0);
    }

    {
        RpcStreamServer server = RpcStreamServerBuilder()
                                     .host("127.0.0.1")
                                     .port(0)
                                     .io_scheduler_count(1)
                                     .parallel_scheduler_count(0)
                                     .build();
        FailingStreamService svc;
        bool ok = server.register_service(svc).has_value() && server.start().has_value();
        if (ok) {
            Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
            ok = rt.start().has_value();
            if (ok) {
                auto cli_ok = rt.block_on_io(run_failing_stream_client(server.bound_port()));
                rt.stop();
                const auto recorded = server.last_error();
                ok = cli_ok.has_value() && *cli_ok &&
                     recorded.has_value() &&
                     recorded->code() == RpcErrorCode::kInternalError;
            }
        }
        server.stop();
        writer.write_test_case(
            "RpcStreamServer records kInternalError and closes connection on stream handler failure",
            ok && !server.is_running() && server.bound_port() == 0);
    }
}

class LargePayloadUnaryService final : public RpcService {
public:
    LargePayloadUnaryService()
        : RpcService("BurstFlushSvc")
        , m_payload(64 * 1024, 'R')
    {
        register_method("large", &LargePayloadUnaryService::large);
    }

    Task<void> large(RpcContext& ctx)
    {
        ctx.response().payload(m_payload.data(), m_payload.size());
        co_return;
    }

private:
    std::string m_payload;
};

void test_pipeline_flush_error_surface(test::TestResultWriter& writer)
{
    RpcServer server = RpcServerBuilder()
                           .host("127.0.0.1")
                           .port(0)
                           .io_scheduler_count(1)
                           .parallel_scheduler_count(0)
                           .build();
    LargePayloadUnaryService svc;
    bool ok = server.register_service(svc).has_value() && server.start().has_value();

    if (ok) {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            ok = false;
        } else {
            const int rcvbuf = 4096;
            (void)::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
            const timeval timeout{2, 0};
            (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

            sockaddr_in peer{};
            peer.sin_family = AF_INET;
            peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            peer.sin_port = htons(server.bound_port());

            std::vector<char> burst_wire;
            for (uint32_t i = 1; i <= 24; ++i) {
                RpcRequest req;
                req.request_id(i);
                req.service_name(std::string_view("BurstFlushSvc"));
                req.method_name(std::string_view("large"));
                if (!req.append_serialized(burst_wire).has_value()) {
                    ok = false;
                    break;
                }
            }

            ok = ok &&
                 ::connect(fd, reinterpret_cast<const sockaddr*>(&peer), sizeof(peer)) == 0 &&
                 send_all_bytes(fd, burst_wire.data(), burst_wire.size());

            // Force TCP RST without reading server responses so buffered pipeline flush fails cleanly.
            const linger rst_linger{1, 0};
            (void)::setsockopt(fd, SOL_SOCKET, SO_LINGER, &rst_linger, sizeof(rst_linger));
            (void)::close(fd);
        }

        if (ok) {
            for (int i = 0; i < 400 && !server.last_error().has_value(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            const auto recorded = server.last_error();
            ok = recorded.has_value();
        }
    }

    const auto stop_begin = std::chrono::steady_clock::now();
    server.stop();
    const auto stop_elapsed = std::chrono::steady_clock::now() - stop_begin;

    writer.write_test_case(
        "RpcServer pipeline flush error records last_error and drains cleanly on peer RST",
        ok && !server.is_running() && server.bound_port() == 0 &&
            stop_elapsed < std::chrono::seconds(2));
}

void test_server_flush_and_stream_result_contract(test::TestResultWriter& writer)
{
    const auto repo_root =
        std::filesystem::path(__FILE__).parent_path().parent_path().parent_path().parent_path();
    const auto server_header = repo_root / "src/cpp/galay-rpc/kernel/rpc_server.h";
    std::ifstream input(server_header);
    if (!input.is_open()) {
        writer.write_test_case(
            "RpcServer checks all flush_pipeline_writes and handle_stream_connection results",
            false);
        return;
    }

    std::ostringstream buffer;
    buffer << input.rdbuf();
    const std::string content = buffer.str();

    size_t checked_flush_calls = 0;
    size_t bare_flush_calls = 0;
    size_t checked_stream_calls = 0;
    size_t bare_stream_calls = 0;
    size_t flush_failure_handler_calls = 0;

    std::istringstream lines(content);
    std::string line;
    while (std::getline(lines, line)) {
        const size_t first = line.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) {
            continue;
        }
        const std::string trimmed = line.substr(first);
        if (trimmed.find("co_await flush_pipeline_writes(&state)") != std::string::npos) {
            if (trimmed.rfind("co_await flush_pipeline_writes(&state)", 0) == 0) {
                ++bare_flush_calls;
            } else {
                ++checked_flush_calls;
            }
        }
        if (trimmed.find("co_await handle_stream_connection(conn)") != std::string::npos) {
            if (trimmed.rfind("co_await handle_stream_connection(conn)", 0) == 0) {
                ++bare_stream_calls;
            } else {
                ++checked_stream_calls;
            }
        }
        if (trimmed.find("handle_pipeline_flush_failure(state,") != std::string::npos) {
            ++flush_failure_handler_calls;
        }
    }

    const bool has_helper_def =
        content.find("void handle_pipeline_flush_failure(") != std::string::npos;
    const bool has_flush_log =
        content.find("[server] [send] [flush-task-fail]") != std::string::npos;
    const bool has_stream_log =
        content.find("[server] [stream] [fail]") != std::string::npos;

    writer.write_test_case(
        "RpcServer checks all flush_pipeline_writes and handle_stream_connection results",
        has_helper_def &&
            has_flush_log &&
            has_stream_log &&
            bare_flush_calls == 0 &&
            bare_stream_calls == 0 &&
            checked_flush_calls >= 6 &&
            checked_stream_calls >= 1 &&
            flush_failure_handler_calls >= 6);
}

} // namespace

int main()
{
    test::TestResultWriter writer("t104_server_error_surface.result");
    test_service_registration(writer);
    test_service_capacity(writer);
    test_bind_failure_propagation(writer);
#ifdef USE_KQUEUE
    test_idle_listener_stop(writer);
#endif
    test_stop_wakes_idle_connections(writer);
    test_stream_server_stop_wakes_idle_connections(writer);
    test_stream_server_start_rejects_while_draining(writer);
    test_null_interceptor_request_handling(writer);
    test_stream_handler_failure_surface(writer);
    test_pipeline_flush_error_surface(writer);
    test_server_flush_and_stream_result_contract(writer);
    writer.write_summary();
    return writer.failed() == 0 ? 0 : 1;
}
