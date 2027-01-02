#include <galay/cpp/galay-http/server/http_server.h>
#include <galay/cpp/galay-http/builder/http_builder.h>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <iostream>
#include <memory>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace galay::async;
using namespace galay::http;
using namespace galay::kernel;

namespace {

struct TestState {
    std::atomic<int> first_count{0};
    std::atomic<int> second_count{0};
    std::atomic<int> conn_count{0};
    std::atomic<int> ordered_second_count{0};
    std::atomic<int> valid_socket_count{0};
    std::atomic<int> first_start_count{0};
    std::atomic<int> second_start_count{0};
    std::atomic<int> first_stop_count{0};
    std::atomic<int> second_stop_count{0};
};

[[noreturn]] void fail(const char* message)
{
    std::cerr << "[T81] " << message << "\n";
    std::abort();
}

uint16_t pick_free_port()
{
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        fail("socket failed while picking a free port");
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    int pton_ok = ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (pton_ok != 1) {
        ::close(fd);
        fail("inet_pton failed while picking a free port");
    }

    int rc = ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    if (rc != 0) {
        ::close(fd);
        fail("bind failed while picking a free port");
    }

    socklen_t len = sizeof(addr);
    rc = ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
    if (rc != 0) {
        ::close(fd);
        fail("getsockname failed while picking a free port");
    }

    uint16_t port = ntohs(addr.sin_port);
    ::close(fd);
    return port;
}

int connect_with_retry(uint16_t port)
{
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    int pton_ok = ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (pton_ok != 1) {
        fail("inet_pton failed while connecting client");
    }

    for (int attempt = 0; attempt < 100; ++attempt) {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            fail("socket failed while connecting client");
        }

        int rc = ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        if (rc == 0) {
            timeval timeout{};
            timeout.tv_sec = 5;
            if (::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
                ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0) {
                ::close(fd);
                fail("setsockopt timeout failed while connecting client");
            }
            return fd;
        }

        int err = errno;
        ::close(fd);
        if (err == ECONNREFUSED || err == ETIMEDOUT || err == EHOSTUNREACH || err == ENETUNREACH) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }

        std::cerr << "[T81] connect failed, errno=" << err << "\n";
        std::abort();
    }

    fail("connect retry exhausted");
}

void send_all(int fd, const std::string& data)
{
    size_t sent = 0;
    while (sent < data.size()) {
        ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, 0);
        if (n <= 0) {
            std::cerr << "[T81] send failed, errno=" << errno
                      << " (" << std::strerror(errno) << ")\n";
            std::abort();
        }
        sent += static_cast<size_t>(n);
    }
}

std::string recv_until_closed(int fd)
{
    std::string response;
    char buffer[4096];
    while (true) {
        ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
        if (n == 0) {
            break;
        }
        if (n < 0) {
            std::cerr << "[T81] recv failed, errno=" << errno
                      << " (" << std::strerror(errno) << ")\n";
            std::abort();
        }
        response.append(buffer, static_cast<size_t>(n));
    }
    return response;
}

std::string send_raw_http(uint16_t port)
{
    int fd = connect_with_retry(port);
    send_all(fd,
            "GET / HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Connection: close\r\n"
            "\r\n");
    std::string response = recv_until_closed(fd);
    ::close(fd);
    return response;
}

Task<bool> first_accept_hook(AsyncTcpSocket& socket, const Host&, TestState* state)
{
    state->first_count.fetch_add(1);
    if (socket.handle().fd >= 0) {
        state->valid_socket_count.fetch_add(1);
    }

    co_return true;
}

Task<bool> second_accept_hook(AsyncTcpSocket&, const Host&, TestState* state)
{
    int prior_second_count = state->second_count.load();
    if (state->first_count.load() > prior_second_count) {
        state->ordered_second_count.fetch_add(1);
    }
    state->second_count.fetch_add(1);

    co_return true;
}

class FirstPlugin final : public plugin::AcceptPlugin<AsyncTcpSocket> {
public:
    explicit FirstPlugin(TestState* state)
        : m_state(state) {}

    bool start(Runtime&) override {
        m_state->first_start_count.fetch_add(1);
        return true;
    }

    void stop() noexcept override {
        m_state->first_stop_count.fetch_add(1);
    }

    Task<bool> handle(Runtime&, AsyncTcpSocket& socket, const Host& client_host) override {
        auto continuing = co_await first_accept_hook(socket, client_host, m_state);
        co_return continuing.value_or(false);
    }

private:
    TestState* m_state;
};

class SecondPlugin final : public plugin::AcceptPlugin<AsyncTcpSocket> {
public:
    explicit SecondPlugin(TestState* state)
        : m_state(state) {}

    bool start(Runtime&) override {
        m_state->second_start_count.fetch_add(1);
        return true;
    }

    void stop() noexcept override {
        m_state->second_stop_count.fetch_add(1);
    }

    Task<bool> handle(Runtime&, AsyncTcpSocket& socket, const Host& client_host) override {
        auto continuing = co_await second_accept_hook(socket, client_host, m_state);
        co_return continuing.value_or(false);
    }

private:
    TestState* m_state;
};

class FailingStartPlugin final : public plugin::AcceptPlugin<AsyncTcpSocket> {
public:
    explicit FailingStartPlugin(std::atomic<int>* stop_count)
        : m_stop_count(stop_count) {}

    bool start(Runtime&) override {
        return false;
    }

    void stop() noexcept override {
        m_stop_count->fetch_add(1);
    }

    Task<bool> handle(Runtime&, AsyncTcpSocket&, const Host&) override {
        co_return true;
    }

private:
    std::atomic<int>* m_stop_count;
};

Task<void> respond_ok(HttpConn conn, TestState* state)
{
    state->conn_count.fetch_add(1);

    HttpRequest request;
    auto reader = conn.get_reader();
    auto read_result = co_await reader.get_request(request);
    if (!read_result) {
        co_await conn.close();
        co_return;
    }

    auto response = Http1_1ResponseBuilder()
        .status(HttpStatusCode::OK_200)
        .header("Connection", "close")
        .text("ok")
        .build_move();

    auto writer = conn.get_writer();
    (void) co_await writer.send_response(response);
    co_await conn.close();
    co_return;
}

void wait_for_count(const std::atomic<int>& value, int expected, const char* message)
{
    for (int i = 0; i < 100; ++i) {
        if (value.load() >= expected) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    fail(message);
}

void test_start_failure_stops_already_started_plugins()
{
    TestState state;
    std::atomic<int> failing_stop_count{0};

    uint16_t port = pick_free_port();
    HttpServer server(HttpServerBuilder<>()
        .host("127.0.0.1")
        .port(port)
        .io_scheduler_count(1)
        .parallel_scheduler_count(1)
        .build_config());

    bool registered_first = server.add_accept_plugin(std::make_unique<FirstPlugin>(&state));
    bool registered_failing =
        server.add_accept_plugin(std::make_unique<FailingStartPlugin>(&failing_stop_count));
    if (!registered_first || !registered_failing) {
        fail("start-failure plugins should register before start");
    }

    server.start([&state](HttpConn conn) {
        return respond_ok(std::move(conn), &state);
    });

    if (server.is_running()) {
        fail("server should not be running after accept plugin start failure");
    }
    wait_for_count(state.first_start_count, 1, "first plugin start should run before failure");
    wait_for_count(state.first_stop_count, 1, "started plugin stop should run after failure");
    if (failing_stop_count.load() != 0) {
        fail("failing plugin stop should not run when start returned false before being counted");
    }
}

class SchedulerAffinityPlugin final : public plugin::AcceptPlugin<AsyncTcpSocket> {
public:
    SchedulerAffinityPlugin(std::atomic<Scheduler*>* last_plugin_scheduler,
                            std::atomic<int>* call_count)
        : m_last_plugin_scheduler(last_plugin_scheduler)
        , m_call_count(call_count) {}

    Task<bool> handle(Runtime&, AsyncTcpSocket&, const Host&) override {
        m_last_plugin_scheduler->store(
            galay::kernel::detail::current_scheduler(), std::memory_order_release);
        const int idx = m_call_count->fetch_add(1, std::memory_order_acq_rel);
        // Reject connection #3 (0-based idx == 3) to verify migrated plugin rejection closes cleanly
        co_return idx != 3;
    }

private:
    std::atomic<Scheduler*>* m_last_plugin_scheduler;
    std::atomic<int>* m_call_count;
};

Task<void> handle_affinity_probe_conn(
    HttpConn conn,
    std::atomic<Scheduler*>* last_handler_scheduler,
    std::atomic<int>* handler_calls)
{
    last_handler_scheduler->store(
        galay::kernel::detail::current_scheduler(), std::memory_order_release);
    handler_calls->fetch_add(1, std::memory_order_acq_rel);
    HttpRequest req;
    auto reader = conn.get_reader();
    if (co_await reader.get_request(req)) {
        auto resp = Http1_1ResponseBuilder::ok()
            .header("Connection", "close")
            .text("affinity-ok")
            .build_move();
        auto writer = conn.get_writer();
        (void)co_await writer.send_response(resp);
    }
    (void)co_await conn.close();
}

void test_multi_scheduler_accept_plugin_runs_on_target_scheduler()
{
    // R1-21: When io_scheduler_count > 1 (including macOS single-listener round-robin migration),
    // AcceptPlugin::handle must execute on the SAME target IOScheduler as the connection handler.
    std::atomic<Scheduler*> last_plugin_scheduler{nullptr};
    std::atomic<Scheduler*> last_handler_scheduler{nullptr};
    std::atomic<int> plugin_calls{0};
    std::atomic<int> handler_calls{0};

    const uint16_t port = pick_free_port();
    HttpServer server(HttpServerBuilder<>()
        .host("127.0.0.1")
        .port(port)
        .io_scheduler_count(2)
        .parallel_scheduler_count(0)
        .build_config());

    if (!server.add_accept_plugin(
            std::make_unique<SchedulerAffinityPlugin>(&last_plugin_scheduler, &plugin_calls))) {
        fail("failed to register SchedulerAffinityPlugin");
    }

    server.start([&last_handler_scheduler, &handler_calls](HttpConn conn) {
        return handle_affinity_probe_conn(std::move(conn), &last_handler_scheduler, &handler_calls);
    });

    for (int i = 0; i < 3; ++i) {
        last_plugin_scheduler.store(nullptr, std::memory_order_release);
        last_handler_scheduler.store(nullptr, std::memory_order_release);
        const std::string resp = send_raw_http(port);
        if (resp.find("affinity-ok") == std::string::npos) {
            server.stop();
            fail("R1-21 multi-scheduler connection did not return affinity-ok");
        }
        Scheduler* p_sched = last_plugin_scheduler.load(std::memory_order_acquire);
        Scheduler* h_sched = last_handler_scheduler.load(std::memory_order_acquire);
        if (p_sched == nullptr || p_sched != h_sched) {
            server.stop();
            fail("R1-21 AcceptPlugin must execute on the same IOScheduler as the connection handler");
        }
    }

    // 4th connection (idx == 3) is rejected by SchedulerAffinityPlugin (which on macOS 2-scheduler
    // round-robin runs on the migrated non-listener scheduler) and must close the socket cleanly.
    const int rejected_fd = connect_with_retry(port);
    char buf[64];
    const ssize_t n = ::recv(rejected_fd, buf, sizeof(buf), 0);
    ::close(rejected_fd);

    server.stop();

    if (n != 0) {
        fail("R1-21 migrated rejecting AcceptPlugin must close client socket with EOF");
    }
    if (plugin_calls.load(std::memory_order_acquire) != 4 ||
        handler_calls.load(std::memory_order_acquire) != 3) {
        fail("R1-21 unexpected plugin/handler call counts on multi-scheduler server");
    }
}

} // namespace

int main()
{
    test_start_failure_stops_already_started_plugins();
    test_multi_scheduler_accept_plugin_runs_on_target_scheduler();

    TestState state;

    uint16_t port = pick_free_port();
    HttpServer server(HttpServerBuilder<>()
        .host("127.0.0.1")
        .port(port)
        .io_scheduler_count(1)
        .parallel_scheduler_count(1)
        .build_config());

    if (server.add_accept_plugin(nullptr)) {
        fail("null plugin registration should be rejected");
    }

    bool registered_first = server.add_accept_plugin(std::make_unique<FirstPlugin>(&state));
    bool registered_second = server.add_accept_plugin(std::make_unique<SecondPlugin>(&state));

    if (!registered_first || !registered_second) {
        fail("accept handlers should register before start");
    }

    server.start([&state](HttpConn conn) {
        return respond_ok(std::move(conn), &state);
    });

    bool registered_after_start = server.add_accept_plugin(
        std::make_unique<FirstPlugin>(&state));
    if (registered_after_start) {
        fail("accept handler registration after start should be rejected");
    }

    std::string first_response = send_raw_http(port);
    std::string second_response = send_raw_http(port);

    server.stop();

    if (first_response.find("HTTP/1.1 200 OK") == std::string::npos ||
        second_response.find("HTTP/1.1 200 OK") == std::string::npos) {
        fail("server should respond after accept hooks run");
    }

    wait_for_count(state.first_count, 2, "first hook did not run twice");
    wait_for_count(state.second_count, 2, "second hook did not run twice");
    wait_for_count(state.conn_count, 2, "connection handler did not run twice");
    wait_for_count(state.first_start_count, 1, "first plugin start should run once");
    wait_for_count(state.second_start_count, 1, "second plugin start should run once");
    wait_for_count(state.first_stop_count, 1, "first plugin stop should run once");
    wait_for_count(state.second_stop_count, 1, "second plugin stop should run once");

    if (state.valid_socket_count.load() != 2) {
        fail("accept hook should receive a valid AsyncTcpSocket");
    }
    if (state.ordered_second_count.load() != 2) {
        fail("second hook should run after first hook for each accept");
    }

    std::cout << "T81-AcceptHook PASS\n";
    return 0;
}
