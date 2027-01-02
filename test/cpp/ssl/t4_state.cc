/**
 * @file t4_state.cc
 * @brief 用途：锁定 SSL 状态机公开表面与 builder 状态机入口。
 * 关键覆盖点：`SslMachineAction`、`SslStateMachineAwaitable`、`SslAwaitableBuilder::from_state_machine(...)`。
 * 通过条件：目标成功编译，静态断言成立，测试返回 0。
 */

#include <galay/cpp/galay-ssl/async/awaitable.h>
#include <galay/cpp/galay-ssl/async/ssl_socket.h>
#include <cassert>
#include <concepts>
#include <expected>
#include <stdexcept>
#include <sys/socket.h>
#include <type_traits>
#include <unistd.h>

using namespace galay::ssl;

using SurfaceResult = std::expected<size_t, SslError>;

struct MapperOnlyError {
    explicit MapperOnlyError(int) {}
};

struct SurfaceMachine {
    using result_type = SurfaceResult;

    SslMachineAction<result_type> advance()
    {
        return SslMachineAction<result_type>::complete(result_type{0});
    }

    void on_handshake(std::expected<void, SslError>) {}
    void on_recv(std::expected<size_t, SslError>) {}
    void on_send(std::expected<size_t, SslError>) {}
    void on_shutdown(std::expected<void, SslError>) {}
};

struct MapperOnlyMachine {
    using result_type = std::expected<size_t, MapperOnlyError>;

    SslMachineAction<result_type> advance()
    {
        return SslMachineAction<result_type>::fail(SslError(SslErrorCode::kUnknown));
    }

    void on_handshake(std::expected<void, SslError>) {}
    void on_recv(std::expected<size_t, SslError>) {}
    void on_send(std::expected<size_t, SslError>) {}
    void on_shutdown(std::expected<void, SslError>) {}

    MapperOnlyError map_ssl_error(const SslError&) { return MapperOnlyError(0); }
};

template <typename BuilderT>
concept HasFromStateMachine = requires(IOController* controller, SslSocket* socket, SurfaceMachine machine) {
    { BuilderT::from_state_machine(controller, socket, std::move(machine)) };
};

static_assert(std::is_same_v<decltype(SslMachineAction<SurfaceResult>::continue_()), SslMachineAction<SurfaceResult>>);
static_assert(std::is_same_v<decltype(SslMachineAction<SurfaceResult>::complete(SurfaceResult{0})), SslMachineAction<SurfaceResult>>);
static_assert(std::same_as<decltype(std::declval<AwaitContext>().scheduler), Scheduler*>);
static_assert(std::constructible_from<SslStateMachineAwaitable<SurfaceMachine>, IOController*, SslSocket*, SurfaceMachine>);
static_assert(!SslAwaitableStateMachine<MapperOnlyMachine>);
static_assert(HasFromStateMachine<SslAwaitableBuilder<SurfaceResult>>);

struct ReactivatingRecvMachine {
    using result_type = SurfaceResult;

    SslMachineAction<result_type> advance()
    {
        return SslMachineAction<result_type>::recv(m_buf, sizeof(m_buf));
    }

    void on_handshake(std::expected<void, SslError>) {}
    void on_recv(std::expected<size_t, SslError>) {}
    void on_send(std::expected<size_t, SslError>) {}
    void on_shutdown(std::expected<void, SslError>) {}

    char m_buf[16]{};
};

struct ThrowingOnTimeoutMachine {
    using result_type = SurfaceResult;

    SslMachineAction<result_type> advance()
    {
        return SslMachineAction<result_type>::recv(m_buf, sizeof(m_buf));
    }

    void on_handshake(std::expected<void, SslError>) {}
    void on_recv(std::expected<size_t, SslError> res)
    {
        if (!res.has_value() && res.error().code() == SslErrorCode::kTimeout) {
            throw std::runtime_error("simulated timeout handler exception");
        }
    }
    void on_send(std::expected<size_t, SslError>) {}
    void on_shutdown(std::expected<void, SslError>) {}

    char m_buf[16]{};
};

void test_mark_timeout_clears_active_task_on_fallback_and_exception()
{
    SslContext srv_ctx(SslMethod::TLS_Server);
    assert(srv_ctx.is_valid());

    // (a) Fallback branch: machine re-requests recv inside mark_timeout() -> pump() activates read task
    //     while leaving m_result_set == false; mark_timeout() must clear active task and set kTimeout.
    {
        int fds[2]{-1, -1};
        assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        SslSocket sock(&srv_ctx, GHandle{.fd = fds[0]});
        assert(sock.is_valid());
        assert(sock.option().handle_non_block().has_value());

        SslStateMachineAwaitable<ReactivatingRecvMachine> awaitable(
            sock.controller(), &sock, ReactivatingRecvMachine{});
#ifdef USE_IOURING
        const auto progress = awaitable.prepare_for_submit();
#else
        const auto progress = awaitable.prepare_for_submit(sock.handle());
#endif
        assert(progress == SequenceProgress::kNeedWait);
        assert(!awaitable.empty() && awaitable.front() != nullptr);

        awaitable.mark_timeout();
        assert(awaitable.empty());
        assert(awaitable.front() == nullptr);
        assert(awaitable.await_ready());
        const auto res = awaitable.await_resume();
        assert(!res.has_value() && res.error().code() == SslErrorCode::kTimeout);
        assert(::close(fds[1]) == 0);
    }

    // (b) Catch branch: machine throws during mark_timeout(); no exception escapes, active task is cleared,
    //     and result is kTimeout.
    {
        int fds[2]{-1, -1};
        assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        SslSocket sock(&srv_ctx, GHandle{.fd = fds[0]});
        assert(sock.is_valid());
        assert(sock.option().handle_non_block().has_value());

        SslStateMachineAwaitable<ThrowingOnTimeoutMachine> awaitable(
            sock.controller(), &sock, ThrowingOnTimeoutMachine{});
#ifdef USE_IOURING
        const auto progress = awaitable.prepare_for_submit();
#else
        const auto progress = awaitable.prepare_for_submit(sock.handle());
#endif
        assert(progress == SequenceProgress::kNeedWait);
        assert(!awaitable.empty() && awaitable.front() != nullptr);

        awaitable.mark_timeout();
        assert(awaitable.empty());
        assert(awaitable.front() == nullptr);
        assert(awaitable.await_ready());
        const auto res = awaitable.await_resume();
        assert(!res.has_value() && res.error().code() == SslErrorCode::kTimeout);
        assert(::close(fds[1]) == 0);
    }
}

struct ThrowingAdvanceMachine {
    using result_type = SurfaceResult;

    SslMachineAction<result_type> advance()
    {
        throw std::runtime_error("simulated advance exception");
    }

    void on_handshake(std::expected<void, SslError>) {}
    void on_recv(std::expected<size_t, SslError>) {}
    void on_send(std::expected<size_t, SslError>) {}
    void on_shutdown(std::expected<void, SslError>) {}
};

struct ThrowingOnSendMachine {
    using result_type = SurfaceResult;

    SslMachineAction<result_type> advance()
    {
        return SslMachineAction<result_type>::send("", 0);
    }

    void on_handshake(std::expected<void, SslError>) {}
    void on_recv(std::expected<size_t, SslError>) {}
    void on_send(std::expected<size_t, SslError>)
    {
        throw std::runtime_error("simulated on_send exception");
    }
    void on_shutdown(std::expected<void, SslError>) {}
};

struct ThrowingOnRecvMachine {
    using result_type = SurfaceResult;

    SslMachineAction<result_type> advance()
    {
        return SslMachineAction<result_type>::recv(m_buf, 0);
    }

    void on_handshake(std::expected<void, SslError>) {}
    void on_recv(std::expected<size_t, SslError>)
    {
        throw std::runtime_error("simulated on_recv exception");
    }
    void on_send(std::expected<size_t, SslError>) {}
    void on_shutdown(std::expected<void, SslError>) {}

    char m_buf[16]{};
};

void test_pump_catches_callback_exceptions_and_latches_send_corruption()
{
    SslContext srv_ctx(SslMethod::TLS_Server);
    assert(srv_ctx.is_valid());

    // (a) advance() throws -> caught in pump(), returns kCompleted, active task cleared, kUnknown.
    {
        int fds[2]{-1, -1};
        assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        SslSocket sock(&srv_ctx, GHandle{.fd = fds[0]});
        assert(sock.is_valid());
        assert(sock.option().handle_non_block().has_value());

        SslStateMachineAwaitable<ThrowingAdvanceMachine> awaitable(
            sock.controller(), &sock, ThrowingAdvanceMachine{});
#ifdef USE_IOURING
        const auto progress = awaitable.prepare_for_submit();
#else
        const auto progress = awaitable.prepare_for_submit(sock.handle());
#endif
        assert(progress == SequenceProgress::kCompleted);
        assert(awaitable.empty());
        assert(awaitable.front() == nullptr);
        assert(awaitable.await_ready());
        assert(!sock.engine()->is_write_corrupted());
        const auto res = awaitable.await_resume();
        assert(!res.has_value() && res.error().code() == SslErrorCode::kUnknown);
        assert(::close(fds[1]) == 0);
    }

    // (b) on_send() throws while m_running_signal == kSend -> caught in pump(), latches write corruption, kUnknown.
    {
        int fds[2]{-1, -1};
        assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        SslSocket sock(&srv_ctx, GHandle{.fd = fds[0]});
        assert(sock.is_valid());
        assert(sock.option().handle_non_block().has_value());

        SslStateMachineAwaitable<ThrowingOnSendMachine> awaitable(
            sock.controller(), &sock, ThrowingOnSendMachine{});
#ifdef USE_IOURING
        const auto progress = awaitable.prepare_for_submit();
#else
        const auto progress = awaitable.prepare_for_submit(sock.handle());
#endif
        assert(progress == SequenceProgress::kCompleted);
        assert(awaitable.empty());
        assert(awaitable.front() == nullptr);
        assert(awaitable.await_ready());
        assert(sock.engine()->is_write_corrupted());
        const auto res = awaitable.await_resume();
        assert(!res.has_value() && res.error().code() == SslErrorCode::kUnknown);
        assert(::close(fds[1]) == 0);
    }

    // (c) on_recv() throws -> caught in pump(), kUnknown, and write corruption is not spuriously latched.
    {
        int fds[2]{-1, -1};
        assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        SslSocket sock(&srv_ctx, GHandle{.fd = fds[0]});
        assert(sock.is_valid());
        assert(sock.option().handle_non_block().has_value());

        SslStateMachineAwaitable<ThrowingOnRecvMachine> awaitable(
            sock.controller(), &sock, ThrowingOnRecvMachine{});
#ifdef USE_IOURING
        const auto progress = awaitable.prepare_for_submit();
#else
        const auto progress = awaitable.prepare_for_submit(sock.handle());
#endif
        assert(progress == SequenceProgress::kCompleted);
        assert(awaitable.empty());
        assert(awaitable.front() == nullptr);
        assert(awaitable.await_ready());
        assert(!sock.engine()->is_write_corrupted());
        const auto res = awaitable.await_resume();
        assert(!res.has_value() && res.error().code() == SslErrorCode::kUnknown);
        assert(::close(fds[1]) == 0);
    }
}

int main()
{
    test_mark_timeout_clears_active_task_on_fallback_and_exception();
    test_pump_catches_callback_exceptions_and_latches_send_corruption();
    return 0;
}
