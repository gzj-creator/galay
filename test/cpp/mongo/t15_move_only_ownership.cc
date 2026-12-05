#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstring>
#include <iostream>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <type_traits>
#include <unistd.h>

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
    const int listen_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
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

} // namespace

int main()
{
    std::cout << "=== T15: Mongo move-only ownership & pool close tests ===" << std::endl;
    if (!test_pool_close_wakes_queued_waiter()) {
        return 1;
    }
    std::cout << "All move-only ownership & pool close tests PASSED!" << std::endl;
    return 0;
}
