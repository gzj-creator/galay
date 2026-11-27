/**
 * @file t4_state.cc
 * @brief 用途：锁定 SSL 状态机公开表面与 builder 状态机入口。
 * 关键覆盖点：`SslMachineAction`、`SslStateMachineAwaitable`、`SslAwaitableBuilder::from_state_machine(...)`。
 * 通过条件：目标成功编译，静态断言成立，测试返回 0。
 */

#include <galay/cpp/galay-ssl/async/awaitable.h>
#include <concepts>
#include <expected>
#include <type_traits>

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

int main()
{
    return 0;
}
