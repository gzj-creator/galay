#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <concepts>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <vector>

#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-mongo/async/client.h>
#include <galay/cpp/galay-mongo/async/conn_pool.h>
#include <galay/cpp/galay-mongo/base/mongo_value.h>
#include <galay/cpp/galay-mongo/protoc/builder.h>
#include <galay/cpp/galay-mongo/protoc/mongo_protocol.h>

using namespace galay::mongo;
using namespace galay::mongo::protocol;

namespace
{

template <typename T>
concept HasValueClone = requires(const T& value) {
    { value.clone() } -> std::same_as<T>;
};

template <typename T>
constexpr bool MoveOnlyCloneValue =
    !std::is_copy_constructible_v<T> &&
    !std::is_copy_assignable_v<T> &&
    std::is_nothrow_move_constructible_v<T> &&
    std::is_nothrow_move_assignable_v<T> &&
    HasValueClone<T>;

static_assert(!std::is_constructible_v<MongoConnectionLease, MongoConnectionPool*,
              std::shared_ptr<AsyncMongoClient>, galay::mongo::detail::MongoPoolPermitGuard>);
static_assert(MoveOnlyCloneValue<MongoValue>);
static_assert(MoveOnlyCloneValue<MongoArray>);
static_assert(MoveOnlyCloneValue<MongoDocument>);
static_assert(MoveOnlyCloneValue<MongoReply>);
static_assert(MoveOnlyCloneValue<MongoMessage>);
static_assert(MoveOnlyCloneValue<MongoCommandBuilder>);
static_assert(MoveOnlyCloneValue<MongoPipelineResponse>);

static_assert(std::is_copy_constructible_v<MongoError>);
static_assert(std::is_copy_assignable_v<MongoError>);

galay::kernel::Task<void> acquire_pool_holder(MongoConnectionPool* pool,
                                              std::atomic<bool>* finished)
{
    auto task_res = co_await pool->acquire();
    if (task_res.has_value() && task_res->has_value()) {
        task_res->value().release();
    }
    finished->store(true, std::memory_order_release);
    co_return;
}

galay::kernel::Task<void> acquire_pool_waiter(MongoConnectionPool* pool,
                                              std::atomic<bool>* entered,
                                              std::atomic<int>* err_code,
                                              std::atomic<bool>* finished)
{
    entered->store(true, std::memory_order_release);
    auto task_res = co_await pool->acquire();
    if (!task_res.has_value()) {
        err_code->store(-3, std::memory_order_release);
    } else if (!task_res->has_value()) {
        err_code->store(static_cast<int>(task_res->error().type()), std::memory_order_release);
    } else {
        err_code->store(-1, std::memory_order_release);
    }
    finished->store(true, std::memory_order_release);
    co_return;
}

galay::kernel::Task<void> close_pool_task(MongoConnectionPool* pool,
                                          std::atomic<bool>* finished)
{
    auto close_res = co_await pool->close();
    if (!close_res.has_value()) {
        std::cerr << "pool->close() task failed\n";
    }
    finished->store(true, std::memory_order_release);
    co_return;
}

bool test_pool_close_wakes_queued_waiter()
{
    const int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        std::cerr << "socket() failed in test_pool_close_wakes_queued_waiter\n";
        return false;
    }

    int reuse = 1;
    if (::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) != 0) {
        ::close(listen_fd);
        return false;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(listen_fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listen_fd, 4) != 0) {
        ::close(listen_fd);
        return false;
    }

    socklen_t addr_len = sizeof(addr);
    if (::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &addr_len) != 0) {
        ::close(listen_fd);
        return false;
    }
    const uint16_t port = ntohs(addr.sin_port);

    auto rt = galay::kernel::RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start()) {
        ::close(listen_fd);
        return false;
    }

    MongoConnectionPoolConfig pool_cfg;
    pool_cfg.max_connections = 1;
    pool_cfg.mongo.host = "127.0.0.1";
    pool_cfg.mongo.port = port;
    pool_cfg.mongo.connect_timeout_ms = 2000;
    pool_cfg.async_config.recv_timeout = std::chrono::milliseconds(3000);
    pool_cfg.async_config.send_timeout = std::chrono::milliseconds(2000);

    MongoConnectionPool pool(rt.get_io_scheduler(0), pool_cfg);

    std::atomic<bool> holder_done{false};
    std::atomic<bool> waiter_entered{false};
    std::atomic<int> waiter_err{-2};
    std::atomic<bool> waiter_done{false};
    std::atomic<bool> close_done{false};

    if (!rt.spawn_io(acquire_pool_holder(&pool, &holder_done))) {
        rt.stop();
        ::close(listen_fd);
        return false;
    }

    for (int i = 0; i < 200 && pool.available_permits() != 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (pool.available_permits() != 0) {
        rt.stop();
        ::close(listen_fd);
        std::cerr << "holder did not consume sole pool permit\n";
        return false;
    }

    if (!rt.spawn_io(acquire_pool_waiter(&pool, &waiter_entered, &waiter_err, &waiter_done))) {
        rt.stop();
        ::close(listen_fd);
        return false;
    }
    for (int i = 0; i < 100 && !waiter_entered.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(15));

    const auto close_start = std::chrono::steady_clock::now();
    if (!rt.spawn_io(close_pool_task(&pool, &close_done))) {
        rt.stop();
        ::close(listen_fd);
        return false;
    }

    for (int i = 0; i < 100 && !waiter_done.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const auto wake_elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - close_start).count();

    sockaddr_in peer{};
    socklen_t peer_len = sizeof(peer);
    const int accepted_fd = ::accept(listen_fd, reinterpret_cast<sockaddr*>(&peer), &peer_len);
    if (accepted_fd >= 0) {
        ::close(accepted_fd);
    }
    ::close(listen_fd);

    for (int i = 0;
         i < 200 && (!holder_done.load(std::memory_order_acquire) ||
                     !close_done.load(std::memory_order_acquire));
         ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    rt.stop();

    if (!waiter_done.load(std::memory_order_acquire) ||
        waiter_err.load(std::memory_order_acquire) != static_cast<int>(MongoErrorType::kConnectionClosed) ||
        wake_elapsed_ms >= 1000) {
        std::cerr << "pool.close() failed to wake queued waiter promptly: done="
                  << waiter_done.load() << " err=" << waiter_err.load()
                  << " elapsed_ms=" << wake_elapsed_ms << "\n";
        return false;
    }
    return true;
}

bool recv_exact_bytes(int fd, char* dst, size_t len)
{
    size_t got = 0;
    while (got < len) {
        const ssize_t n = ::recv(fd, dst + got, len - got, 0);
        if (n <= 0) {
            return false;
        }
        got += static_cast<size_t>(n);
    }
    return true;
}

bool send_all_bytes(int fd, std::string_view bytes)
{
    size_t sent = 0;
    while (sent < bytes.size()) {
        const ssize_t n = ::send(fd, bytes.data() + sent, bytes.size() - sent, 0);
        if (n <= 0) {
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool read_and_reply_ok(int fd, const MongoDocument& reply_doc)
{
    char len_buf[4]{};
    if (!recv_exact_bytes(fd, len_buf, sizeof(len_buf))) {
        return false;
    }
    const int32_t msg_len = static_cast<int32_t>(
        (static_cast<uint32_t>(static_cast<uint8_t>(len_buf[0]))      ) |
        (static_cast<uint32_t>(static_cast<uint8_t>(len_buf[1])) <<  8) |
        (static_cast<uint32_t>(static_cast<uint8_t>(len_buf[2])) << 16) |
        (static_cast<uint32_t>(static_cast<uint8_t>(len_buf[3])) << 24));
    if (msg_len < 16 || msg_len > 1024 * 1024) {
        return false;
    }
    std::string frame(static_cast<size_t>(msg_len), '\0');
    std::memcpy(frame.data(), len_buf, sizeof(len_buf));
    if (!recv_exact_bytes(fd, frame.data() + 4, static_cast<size_t>(msg_len - 4))) {
        return false;
    }
    auto decoded = MongoProtocol::decode_message(frame.data(), frame.size());
    if (!decoded) {
        return false;
    }

    std::string reply_wire;
    auto enc = MongoProtocol::append_op_msg(reply_wire, 100, reply_doc);
    if (!enc || reply_wire.size() < 12) {
        return false;
    }
    const int32_t response_to = decoded->header.request_id;
    std::memcpy(reply_wire.data() + 8, &response_to, sizeof(response_to));
    return send_all_bytes(fd, reply_wire);
}

std::pair<int, uint16_t> create_tcp_listener()
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return {-1, 0};
    }
    int reuse = 1;
    if (::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) != 0) {
        ::close(fd);
        return {-1, 0};
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(fd, 8) != 0) {
        ::close(fd);
        return {-1, 0};
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        ::close(fd);
        return {-1, 0};
    }
    return {fd, ntohs(addr.sin_port)};
}

galay::kernel::Task<void> run_pool_acquire_release_worker(MongoConnectionPool* p,
                                                          std::atomic<int>* done_cnt,
                                                          std::atomic<bool>* failed)
{
    for (int iter = 0; iter < 80; ++iter) {
        auto acq = co_await p->acquire();
        if (!acq || !*acq || !(*acq)->valid()) {
            failed->store(true, std::memory_order_release);
            break;
        }
        if (p->idle_count() > 2) {
            failed->store(true, std::memory_order_release);
            break;
        }
        (*acq)->release();
    }
    done_cnt->fetch_add(1, std::memory_order_acq_rel);
    co_return;
}

galay::kernel::Task<bool> verify_close_while_lease_held(MongoConnectionPool* pool)
{
    auto held = co_await pool->acquire();
    if (!held || !*held || !(*held)->valid()) {
        co_return false;
    }
    auto c1 = co_await pool->close();
    if (!c1.has_value()) {
        co_return false;
    }
    (*held)->release();
    if ((*held)->valid() || pool->idle_count() != 0) {
        co_return false;
    }
    co_return true;
}

galay::kernel::Task<void> run_inflight_pool_acquire(MongoConnectionPool* p,
                                                    std::atomic<int>* err_out,
                                                    std::atomic<bool>* done_out)
{
    auto res = co_await p->acquire();
    if (!res) {
        err_out->store(-2, std::memory_order_release);
    } else if (!*res) {
        err_out->store(static_cast<int>(res->error().type()), std::memory_order_release);
    } else {
        err_out->store(-1, std::memory_order_release);
    }
    done_out->store(true, std::memory_order_release);
    co_return;
}

galay::kernel::Task<bool> close_pool_and_signal(MongoConnectionPool* pool,
                                                std::atomic<bool>* closed_signal)
{
    auto res = co_await pool->close();
    closed_signal->store(true, std::memory_order_release);
    co_return res.has_value();
}

galay::kernel::Task<bool> run_reconnect_and_wire_cap_scenario(
    galay::kernel::IOScheduler* scheduler,
    uint16_t port,
    std::string big_payload)
{
    AsyncMongoClient client = AsyncMongoClientBuilder()
        .scheduler(scheduler)
        .buffer_size(4096)
        .build();

    // Conn 1 + incremental large_frame (>4096 ring buffer)
    auto c1 = co_await client.connect("127.0.0.1", port, "admin");
    if (!c1 || !*c1 || !**c1) {
        co_return false;
    }
    auto p1 = co_await client.ping("admin");
    if (!p1 || !*p1 || (*p1)->document().get_string("blob") != big_payload) {
        co_return false;
    }
    auto closed1 = co_await client.close();
    if (!closed1 && !client.is_closed()) {
        co_return false;
    }

    // Conn 2: reconnect after close()
    auto c2 = co_await client.connect("127.0.0.1", port, "admin");
    if (!c2 || !*c2 || !**c2) {
        co_return false;
    }
    auto p2 = co_await client.ping("admin");
    if (!p2 || !*p2) {
        co_return false;
    }

    // Conn 3: reconnect while already connected + >48 MiB wire header cap
    auto c3 = co_await client.connect("127.0.0.1", port, "admin");
    if (!c3 || !*c3 || !**c3) {
        co_return false;
    }
    auto p3 = co_await client.ping("admin");
    if (!p3 || p3->has_value() || p3->error().type() != MongoErrorType::kProtocol || !client.is_closed()) {
        co_return false;
    }
    co_return true;
}

bool test_pool_idle_count_and_close_races()
{
    auto [listen1, port1] = create_tcp_listener();
    auto [listen2, port2] = create_tcp_listener();
    if (listen1 < 0 || listen2 < 0) {
        if (listen1 >= 0) ::close(listen1);
        if (listen2 >= 0) ::close(listen2);
        return false;
    }

    std::atomic<bool> stop_servers{false};
    std::atomic<bool> pool2_closed_signal{false};
    std::atomic<bool> pool2_accepted_signal{false};
    bool server_ok = true;

    std::thread server1([&] {
        std::vector<int> fds;
        while (!stop_servers.load(std::memory_order_acquire)) {
            pollfd pfd{};
            pfd.fd = listen1;
            pfd.events = POLLIN;
            const int pr = ::poll(&pfd, 1, 10);
            if (pr <= 0 || (pfd.revents & POLLIN) == 0) {
                continue;
            }
            const int cfd = ::accept(listen1, nullptr, nullptr);
            if (cfd < 0) {
                break;
            }
            MongoDocument ok_doc;
            ok_doc.append("ok", 1.0);
            if (!read_and_reply_ok(cfd, ok_doc)) {
                server_ok = false;
            }
            fds.push_back(cfd);
        }
        for (int cfd : fds) {
            if (::shutdown(cfd, SHUT_RDWR) != 0 && errno != ENOTCONN) {}
            ::close(cfd);
        }
    });

    std::thread server2([&] {
        // Accept 1 connection for in-flight connect vs close() race:
        // read hello request, wait until pool2.close() completes, then send hello reply!
        int cfd = -1;
        while (!stop_servers.load(std::memory_order_acquire)) {
            pollfd pfd{};
            pfd.fd = listen2;
            pfd.events = POLLIN;
            const int pr = ::poll(&pfd, 1, 10);
            if (pr > 0 && (pfd.revents & POLLIN) != 0) {
                cfd = ::accept(listen2, nullptr, nullptr);
                break;
            }
        }
        if (cfd >= 0) {
            pool2_accepted_signal.store(true, std::memory_order_release);
            for (int i = 0;
                 i < 400 && !pool2_closed_signal.load(std::memory_order_acquire) &&
                 !stop_servers.load(std::memory_order_acquire);
                 ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            MongoDocument ok_doc;
            ok_doc.append("ok", 1.0);
            if (!read_and_reply_ok(cfd, ok_doc)) {
                server_ok = false;
            }
            while (!stop_servers.load(std::memory_order_acquire)) {
                pollfd rpfd{};
                rpfd.fd = cfd;
                rpfd.events = POLLIN;
                const int rpr = ::poll(&rpfd, 1, 10);
                if (rpr > 0) {
                    char sink[16]{};
                    if (::recv(cfd, sink, sizeof(sink), 0) <= 0) {
                        break;
                    }
                }
            }
            ::close(cfd);
        }
    });

    auto rt = galay::kernel::RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start()) {
        stop_servers.store(true, std::memory_order_release);
        ::close(listen1);
        ::close(listen2);
        server1.join();
        server2.join();
        return false;
    }

    MongoConnectionPoolConfig cfg1;
    cfg1.max_connections = 2;
    cfg1.mongo.host = "127.0.0.1";
    cfg1.mongo.port = port1;
    MongoConnectionPool pool1(rt.get_io_scheduler(0), cfg1);

    std::atomic<bool> stop_sampling{false};
    std::atomic<bool> saw_underflow{false};
    std::thread sampler([&] {
        while (!stop_sampling.load(std::memory_order_acquire)) {
            if (pool1.idle_count() > 2) {
                saw_underflow.store(true, std::memory_order_release);
                break;
            }
            std::this_thread::yield();
        }
    });

    constexpr int kWorkers = 4;
    std::atomic<int> workers_done{0};
    std::atomic<bool> worker_failed{false};
    for (int w = 0; w < kWorkers; ++w) {
        if (!rt.spawn_io(run_pool_acquire_release_worker(&pool1, &workers_done, &worker_failed))) {
            worker_failed.store(true, std::memory_order_release);
            workers_done.fetch_add(1, std::memory_order_acq_rel);
        }
    }

    for (int i = 0; i < 600 && workers_done.load(std::memory_order_acquire) < kWorkers; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    stop_sampling.store(true, std::memory_order_release);
    sampler.join();

    // Verify return_connection() after pool.close() closes the leased client and leaves idle_count == 0
    auto check_close_race = rt.spawn_io(verify_close_while_lease_held(&pool1));
    bool close_return_ok = false;
    if (check_close_race) {
        auto j = check_close_race->join();
        close_return_ok = j.has_value() && *j;
    }

    // Verify acquire() rejects and closes fresh client when pool2.close() happens mid-connect
    MongoConnectionPoolConfig cfg2;
    cfg2.max_connections = 2;
    cfg2.mongo.host = "127.0.0.1";
    cfg2.mongo.port = port2;
    MongoConnectionPool pool2(rt.get_io_scheduler(0), cfg2);

    std::atomic<int> inflight_err{0};
    std::atomic<bool> inflight_done{false};
    bool spawned2 = rt.spawn_io(run_inflight_pool_acquire(&pool2, &inflight_err, &inflight_done)).has_value();
    for (int i = 0; i < 200 && !pool2_accepted_signal.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    auto close2_join = rt.spawn_io(close_pool_and_signal(&pool2, &pool2_closed_signal));
    bool close2_ok = false;
    if (close2_join) {
        auto j2 = close2_join->join();
        close2_ok = j2.has_value() && *j2;
    }
    for (int i = 0; i < 200 && !inflight_done.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    stop_servers.store(true, std::memory_order_release);
    rt.stop();
    ::close(listen1);
    ::close(listen2);
    server1.join();
    server2.join();

    if (!server_ok ||
        saw_underflow.load(std::memory_order_acquire) ||
        worker_failed.load(std::memory_order_acquire) ||
        workers_done.load(std::memory_order_acquire) != kWorkers ||
        !close_return_ok ||
        !spawned2 ||
        !close2_ok ||
        !inflight_done.load(std::memory_order_acquire) ||
        inflight_err.load(std::memory_order_acquire) != static_cast<int>(MongoErrorType::kConnectionClosed) ||
        pool2.idle_count() != 0) {
        std::cerr << "test_pool_idle_count_and_close_races failed: underflow=" << saw_underflow.load()
                  << " worker_failed=" << worker_failed.load()
                  << " close_return_ok=" << close_return_ok
                  << " inflight_err=" << inflight_err.load() << "\n";
        return false;
    }
    return true;
}

bool test_client_reconnect_and_wire_cap()
{
    auto [listen_fd, port] = create_tcp_listener();
    if (listen_fd < 0) {
        return false;
    }

    const std::string big_payload(80 * 1024, 'm');
    bool server_ok = true;
    std::thread server_thread([&] {
        // Conn 1: hello + ping returning >ring_buffer (80 KiB) valid BSON reply (incremental large_frame)
        const int fd1 = ::accept(listen_fd, nullptr, nullptr);
        if (fd1 >= 0) {
            MongoDocument ok_doc;
            ok_doc.append("ok", 1.0);
            MongoDocument large_doc;
            large_doc.append("ok", 1.0);
            large_doc.append("blob", big_payload);
            if (!read_and_reply_ok(fd1, ok_doc) || !read_and_reply_ok(fd1, large_doc)) {
                server_ok = false;
            }
            ::close(fd1);
        }

        // Conn 2: reconnect after close() -> hello + ping
        const int fd2 = ::accept(listen_fd, nullptr, nullptr);
        if (fd2 >= 0) {
            MongoDocument ok_doc;
            ok_doc.append("ok", 1.0);
            if (!read_and_reply_ok(fd2, ok_doc) || !read_and_reply_ok(fd2, ok_doc)) {
                server_ok = false;
            }
            char sink[16]{};
            while (::recv(fd2, sink, sizeof(sink), 0) > 0) {}
            ::close(fd2);
        }

        // Conn 3: reconnect while already connected -> hello, then ping gets >48 MiB header
        const int fd3 = ::accept(listen_fd, nullptr, nullptr);
        if (fd3 >= 0) {
            MongoDocument ok_doc;
            ok_doc.append("ok", 1.0);
            if (!read_and_reply_ok(fd3, ok_doc)) {
                server_ok = false;
            }
            char req_hdr[4]{};
            if (recv_exact_bytes(fd3, req_hdr, sizeof(req_hdr))) {
                const int32_t req_len = static_cast<int32_t>(
                    (static_cast<uint32_t>(static_cast<uint8_t>(req_hdr[0]))      ) |
                    (static_cast<uint32_t>(static_cast<uint8_t>(req_hdr[1])) <<  8) |
                    (static_cast<uint32_t>(static_cast<uint8_t>(req_hdr[2])) << 16) |
                    (static_cast<uint32_t>(static_cast<uint8_t>(req_hdr[3])) << 24));
                if (req_len >= 16) {
                    std::string rest(static_cast<size_t>(req_len - 4), '\0');
                    if (!recv_exact_bytes(fd3, rest.data(), rest.size())) {
                        server_ok = false;
                    }
                }
                // Send 16-byte header claiming 48 MiB + 1 bytes (must fail immediately with kProtocol!)
                char oversize_hdr[16]{};
                const uint32_t oversize_len = 48u * 1024u * 1024u + 1u;
                oversize_hdr[0] = static_cast<char>(oversize_len & 0xFFu);
                oversize_hdr[1] = static_cast<char>((oversize_len >> 8) & 0xFFu);
                oversize_hdr[2] = static_cast<char>((oversize_len >> 16) & 0xFFu);
                oversize_hdr[3] = static_cast<char>((oversize_len >> 24) & 0xFFu);
                if (!send_all_bytes(fd3, std::string_view(oversize_hdr, sizeof(oversize_hdr)))) {
                    server_ok = false;
                }
            }
            ::close(fd3);
        }
    });

    auto rt = galay::kernel::RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start()) {
        ::close(listen_fd);
        server_thread.join();
        return false;
    }

    auto* scheduler = rt.get_io_scheduler(0);
    auto join = rt.spawn_io(run_reconnect_and_wire_cap_scenario(scheduler, port, big_payload));

    bool ok = false;
    if (join) {
        auto j = join->join();
        ok = j.has_value() && *j;
    }
    rt.stop();
    ::close(listen_fd);
    server_thread.join();

    if (!ok || !server_ok) {
        std::cerr << "test_client_reconnect_and_wire_cap failed\n";
        return false;
    }
    return true;
}

size_t count_open_fds()
{
    size_t count = 0;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd", ec)) {
        (void)entry;
        ++count;
    }
    return count;
}

galay::kernel::Task<bool> run_failed_reconnect_cleanup_scenario(
    galay::kernel::IOScheduler* scheduler,
    uint16_t live_port,
    uint16_t refused_port)
{
    AsyncMongoClient client(scheduler);

    // 1) Connect cleanly, then attempt reconnect with half-empty credentials (fails in state.initialize()).
    auto c1 = co_await client.connect("127.0.0.1", live_port, "admin");
    if (!c1 || !*c1 || !**c1) {
        co_return false;
    }
    MongoConfig bad_auth = MongoConfig::create("127.0.0.1", live_port, "admin");
    bad_auth.username = "only_user";
    bad_auth.password.clear();
    auto r1 = co_await client.connect(bad_auth);
    if (!r1 || r1->has_value() || r1->error().type() != MongoErrorType::kInvalidParam || !client.is_closed()) {
        co_return false;
    }

    // 2) Reconnect cleanly, then attempt reconnect to refused port (fails in connect_socket()).
    auto c2 = co_await client.connect("127.0.0.1", live_port, "admin");
    if (!c2 || !*c2 || !**c2) {
        co_return false;
    }
    MongoConfig refused_cfg = MongoConfig::create("127.0.0.1", refused_port, "admin");
    refused_cfg.connect_timeout_ms = 1000;
    auto r2 = co_await client.connect(refused_cfg);
    if (!r2 || r2->has_value() || !client.is_closed()) {
        co_return false;
    }

    auto closed = co_await client.close();
    co_return closed.has_value() || client.is_closed();
}

bool test_unbound_close_and_failed_reconnect_fd_cleanup()
{
    // 1) [MONGO-R1-02] Unbound AsyncMongoClient(nullptr) holding real socket fd must close
    //    immediately on close() and close_detached() BEFORE object destruction.
    {
        const int raw_fd1 = ::socket(AF_INET, SOCK_STREAM, 0);
        const int raw_fd2 = ::socket(AF_INET, SOCK_STREAM, 0);
        if (raw_fd1 < 0 || raw_fd2 < 0) {
            if (raw_fd1 >= 0) ::close(raw_fd1);
            if (raw_fd2 >= 0) ::close(raw_fd2);
            std::cerr << "socket() failed in unbound close test\n";
            return false;
        }

        AsyncMongoClient client1(nullptr);
        AsyncMongoClient client2(nullptr);
        client1.socket() = AsyncTcpSocket(GHandle{raw_fd1});
        client2.socket() = AsyncTcpSocket(GHandle{raw_fd2});

        auto close_aw = client1.close();
        if (!close_aw.await_ready()) {
            std::cerr << "unbound client1.close() must complete synchronously\n";
            return false;
        }
        auto close_res = close_aw.await_resume();
        errno = 0;
        const int fcntl1 = ::fcntl(raw_fd1, F_GETFD);
        const int errno1 = errno;
        if (!close_res.has_value() || fcntl1 != -1 || errno1 != EBADF || !client1.is_closed()) {
            std::cerr << "unbound client1.close() did not immediately close raw_fd1\n";
            return false;
        }

        client2.close_detached();
        errno = 0;
        const int fcntl2 = ::fcntl(raw_fd2, F_GETFD);
        const int errno2 = errno;
        if (fcntl2 != -1 || errno2 != EBADF || !client2.is_closed()) {
            std::cerr << "unbound client2.close_detached() did not immediately close raw_fd2\n";
            return false;
        }
    }

    // 2) [MONGO-R1-02] Failed reconnects must close previous socket (peer observes EOF) and leak 0 fds.
    auto [listen_fd, live_port] = create_tcp_listener();
    auto [refused_fd, refused_port] = create_tcp_listener();
    if (listen_fd < 0 || refused_fd < 0) {
        if (listen_fd >= 0) ::close(listen_fd);
        if (refused_fd >= 0) ::close(refused_fd);
        return false;
    }
    ::close(refused_fd);

    std::atomic<bool> eof1_observed{false};
    std::atomic<bool> eof2_observed{false};
    bool server_ok = true;
    std::thread server_thread([&] {
        MongoDocument ok_doc;
        ok_doc.append("ok", 1.0);

        const int fd1 = ::accept(listen_fd, nullptr, nullptr);
        if (fd1 >= 0) {
            if (!read_and_reply_ok(fd1, ok_doc)) {
                server_ok = false;
            }
            pollfd pfd{fd1, POLLIN, 0};
            if (::poll(&pfd, 1, 2000) > 0) {
                char buf[16]{};
                if (::recv(fd1, buf, sizeof(buf), 0) == 0) {
                    eof1_observed.store(true, std::memory_order_release);
                }
            }
            ::close(fd1);
        }

        const int fd2 = ::accept(listen_fd, nullptr, nullptr);
        if (fd2 >= 0) {
            if (!read_and_reply_ok(fd2, ok_doc)) {
                server_ok = false;
            }
            pollfd pfd{fd2, POLLIN, 0};
            if (::poll(&pfd, 1, 2000) > 0) {
                char buf[16]{};
                if (::recv(fd2, buf, sizeof(buf), 0) == 0) {
                    eof2_observed.store(true, std::memory_order_release);
                }
            }
            ::close(fd2);
        }
    });

    auto rt = galay::kernel::RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start()) {
        ::close(listen_fd);
        server_thread.join();
        return false;
    }
    const size_t fds_before = count_open_fds();
    auto join = rt.spawn_io(
        run_failed_reconnect_cleanup_scenario(rt.get_io_scheduler(0), live_port, refused_port));
    bool client_ok = false;
    if (join) {
        auto j = join->join();
        client_ok = j.has_value() && *j;
    }
    server_thread.join();
    const size_t fds_after = count_open_fds();
    rt.stop();
    ::close(listen_fd);

    if (!client_ok || !server_ok ||
        !eof1_observed.load(std::memory_order_acquire) ||
        !eof2_observed.load(std::memory_order_acquire) ||
        fds_after > fds_before) {
        std::cerr << "test_unbound_close_and_failed_reconnect_fd_cleanup failed: client_ok="
                  << client_ok << " server_ok=" << server_ok
                  << " eof1=" << eof1_observed.load() << " eof2=" << eof2_observed.load()
                  << " fds_before=" << fds_before << " fds_after=" << fds_after << "\n";
        return false;
    }
    return true;
}

} // namespace

int main()
{
    std::cout << "=== T15: Mongo move-only ownership & pool close tests ===" << std::endl;
    if (!test_pool_close_wakes_queued_waiter()) {
        return 1;
    }
    if (!test_pool_idle_count_and_close_races()) {
        return 1;
    }
    if (!test_client_reconnect_and_wire_cap()) {
        return 1;
    }
    if (!test_unbound_close_and_failed_reconnect_fd_cleanup()) {
        return 1;
    }
    std::cout << "All move-only ownership & pool close tests PASSED!" << std::endl;
    return 0;
}
