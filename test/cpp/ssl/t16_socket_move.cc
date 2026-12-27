/**
 * @file t16_socket_move.cc
 * @brief SSL socket 移动时保持不可移动 controller 的地址和注册关系。
 */

#include <cerrno>
#include <chrono>
#include <coroutine>
#include <cstdio>
#include <cstdlib>
#include <type_traits>
#include <utility>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#ifdef GALAY_TEST_SSL_IMPORT
import galay.kernel;
import galay.ssl;
#else
#include <galay/cpp/galay-ssl/async/ssl_socket.h>
#include <galay/cpp/galay-kernel/core/runtime.h>
#endif

using namespace galay::kernel;
using namespace galay::ssl;

static_assert(!std::is_move_constructible_v<IOController>);
static_assert(!std::is_move_assignable_v<IOController>);
static_assert(std::is_nothrow_move_constructible_v<SslSocket>);
static_assert(std::is_nothrow_move_assignable_v<SslSocket>);

namespace {

void require(bool condition, const char* message)
{
    if (!condition) {
        std::fprintf(stderr, "SSL socket move: %s\n", message);
        std::exit(1);
    }
}

void check_moved_from(SslSocket& socket)
{
    require(!socket.is_valid(), "moved-from socket is invalid");
    require(socket.handle() == GHandle::invalid(), "moved-from handle is invalid");
    require(socket.controller() == nullptr, "moved-from controller is empty");
    require(!socket.engine()->is_valid(), "moved-from engine is empty");
    require(!socket.option().handle_non_block(), "moved-from option reports an error");
    const auto bound = socket.bind(Host(IPType::IPV4, "127.0.0.1", 0));
    require(!bound && bound.error().code() == kClosed, "moved-from bind reports closed");
    const auto listening = socket.listen();
    require(!listening && listening.error().code() == kClosed, "moved-from listen reports closed");
    auto closed = socket.close();
    require(closed.m_controller == nullptr, "moved-from close has no controller");

    SslOperationDriver driver(&socket);
    char byte = 0;
    driver.start_recv(&byte, 1);
    require(!driver.take_recv_result(), "moved-from recv reports an error");
    driver.start_send(&byte, 1);
    require(!driver.take_send_result(), "moved-from send reports an error");
}

Task<void> check_release_on_owner(SslContext& context)
{
    for (bool replace : {false, true}) {
        int fds[2]{};
        require(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "create socket pair");
        {
            SslSocket socket(&context, GHandle{.fd = fds[0]});
            require(socket.option().handle_non_block().has_value(), "set nonblocking");
            const auto result = co_await socket.handshake().timeout(std::chrono::milliseconds(5));
            require(!result, "handshake with idle peer must time out");
            require(socket.controller()->m_owner_scheduler.load() != nullptr,
                    "the I/O registration must record the owner");
            if (replace) {
                socket = SslSocket(&context);
            }
        }
#if defined(USE_EPOLL) || defined(USE_KQUEUE)
        require(::fcntl(fds[0], F_GETFD) == -1 && errno == EBADF, "release old descriptor");
#endif
        require(::close(fds[1]) == 0, "close peer descriptor");
    }
    co_return;
}

Task<uint16_t> arm_and_drop_listener_on_owner(SslContext& server_context)
{
    uint16_t port = 0;
    {
        SslSocket listener(&server_context);
        require(listener.is_valid(), "create listener socket");
        require(listener.option().handle_reuse_addr().has_value(), "listener reuse_addr");
        require(listener.option().handle_non_block().has_value(), "listener non_block");
        require(listener.bind(Host(IPType::IPV4, "127.0.0.1", 0)).has_value(), "listener bind");
        require(listener.listen(16).has_value(), "listener listen");

        sockaddr_in bound{};
        socklen_t bound_len = sizeof(bound);
        require(::getsockname(listener.handle().fd, reinterpret_cast<sockaddr*>(&bound), &bound_len) == 0,
                "listener getsockname");
        port = ntohs(bound.sin_port);
        require(port != 0, "listener port non-zero");

        Host client_host;
        const auto accepted = co_await listener.accept(&client_host).timeout(std::chrono::milliseconds(5));
        require(!accepted, "accept on idle listener must time out");
#if defined(USE_IOURING)
        // Exercise the USE_IOURING m_uring_multishot_scheduler owner teardown fallback directly.
        listener.controller()->m_owner_scheduler.store(nullptr, std::memory_order_relaxed);
#endif
    }
    co_return port;
}

} // namespace

int main()
{
    SslContext context(SslMethod::TLS_Client);
    require(context.is_valid(), "context creation");
    IOController* registration_owner = nullptr;
    SslSocket destination(&context, GHandle::invalid());
    int transferred_fd = -1;
    {
        SslSocket source(&context);
        require(source.is_valid(), "socket creation");
        auto* const controller = source.controller();
        auto* const engine = source.engine()->native();
        transferred_fd = source.handle().fd;
        auto close_before_move = source.close();
#if defined(USE_EPOLL) || defined(USE_KQUEUE)
        controller->bind_registration_owner_slot(&registration_owner);
#endif

        SslSocket moved(std::move(source));
        require(moved.controller() == controller, "move construction preserves controller address");
        require(moved.handle().fd == transferred_fd, "move construction transfers fd");
        require(moved.engine()->native() == engine, "move construction transfers TLS engine");
        check_moved_from(source);

        destination = std::move(moved);
        require(destination.controller() == controller, "move assignment preserves controller address");
        require(destination.handle().fd == transferred_fd, "move assignment transfers fd");
        require(destination.engine()->native() == engine, "move assignment transfers TLS engine");
        require(close_before_move.m_controller == destination.controller(),
                "pre-move awaitable still refers to the owned controller");
        check_moved_from(moved);

        SslSocket empty(std::move(source));
        check_moved_from(empty);
        moved = std::move(empty);
        check_moved_from(moved);
    }
    require(::fcntl(transferred_fd, F_GETFD) >= 0, "source destruction preserves transferred fd");
#if defined(USE_EPOLL) || defined(USE_KQUEUE)
    require(registration_owner == destination.controller(), "reactor registration survives source destruction");
#endif
    auto& self = destination;
    auto& assigned = (destination = std::move(self));
    require(&assigned == &destination && destination.is_valid(), "self-move preserves socket");
    require(destination.option().handle_non_block().has_value(), "moved socket remains usable");

    // SslSocket retains its explicit-close contract; no scheduler is needed here.
    require(::close(transferred_fd) == 0, "close transferred fd");
    destination.controller()->m_handle = GHandle::invalid();
    {
        SslSocket owner(std::move(destination));
        owner = std::move(destination);
        check_moved_from(owner);
    }
    require(registration_owner == nullptr, "replacing controller clears registration owner");
    SslContext server_context(SslMethod::TLS_Server);
    require(server_context.is_valid(), "server context creation");
    auto runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    require(runtime.start().has_value(), "start runtime");
    const auto released = runtime.block_on_io(check_release_on_owner(server_context));
    require(released.has_value(), "complete release checks");
    const auto bound_port = runtime.block_on_io(arm_and_drop_listener_on_owner(server_context));
    require(bound_port.has_value() && *bound_port != 0, "drop armed listener on owner");
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    {
        SslSocket rebound(&server_context);
        require(rebound.is_valid(), "create rebound listener");
        require(rebound.bind(Host(IPType::IPV4, "127.0.0.1", *bound_port)).has_value(),
                "rebind port immediately after owner listener teardown");
        require(rebound.listen(16).has_value(), "listen on rebound port");
    }
    runtime.stop();
    std::puts("SSL socket move PASS");
    return 0;
}
