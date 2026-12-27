/**
 * @file awaitable.h
 * @brief etcd 异步客户端 Awaitable 类型定义
 * @author galay-etcd
 * @version 1.0.0
 */

#ifndef GALAY_ETCD_ASYNC_DETAILS_AWAITABLE_H
#define GALAY_ETCD_ASYNC_DETAILS_AWAITABLE_H

#include "../async/client.h"

#include <concepts>
#include <variant>

namespace galay::etcd::details
{

using ConnectIoAwaitable =
    decltype(std::declval<galay::async::AsyncTcpSocket&>().connect(
        std::declval<const galay::kernel::Host&>()));
using CloseIoAwaitable = decltype(std::declval<galay::async::AsyncTcpSocket&>().close());
using HttpSerializedRequestAwaitable =
    decltype(std::declval<galay::http::HttpSession&>().send_serialized_request(
        std::declval<std::string>()));
using HttpSerializedRequestTimeoutAwaitable =
    decltype(std::declval<HttpSerializedRequestAwaitable>().timeout(
        std::declval<std::chrono::milliseconds>()));

struct EtcdWatchDrainState
{
    std::atomic<size_t> remaining{0};
    std::atomic_flag error_lock = ATOMIC_FLAG_INIT;
    std::optional<EtcdError> close_error;
    galay::kernel::AsyncWaiter<void> waiter;
};

struct EtcdWatchWorkerState
{
    std::atomic<int> fd{-1};
    std::atomic<bool> stop{false};
    mutable std::atomic_flag drain_lock = ATOMIC_FLAG_INIT;
    bool exited = false;
    std::shared_ptr<EtcdWatchDrainState> drain;

    [[nodiscard]] bool is_exited() const noexcept;
};

struct AsyncConnectWaitState
{
    EtcdWatchWorkerState worker;
    galay::kernel::AsyncWaiter<EtcdBoolResult> waiter;
    galay::kernel::IOScheduler* scheduler = nullptr;
    std::atomic_flag state_lock = ATOMIC_FLAG_INIT;
    std::optional<galay::kernel::Host> resolved_host;
    galay::kernel::IPType ip_type = galay::kernel::IPType::IPV4;
    std::unique_ptr<galay::async::AsyncTcpSocket> socket;
    std::unique_ptr<galay::http::HttpSession> http_session;
    std::optional<EtcdError> error;
    std::atomic<bool> cancelled{false};
};

struct AsyncPostAuthWaitState
{
    EtcdWatchWorkerState worker;
    galay::kernel::AsyncWaiter<std::expected<std::string, EtcdError>> waiter;
    galay::kernel::IOScheduler* scheduler = nullptr;
    std::string api_path;
    std::string req_body;
    std::optional<std::chrono::milliseconds> req_timeout;
    std::atomic_flag state_lock = ATOMIC_FLAG_INIT;
    std::optional<galay::kernel::Host> resolved_host;
    galay::kernel::IPType ip_type = galay::kernel::IPType::IPV4;
    std::unique_ptr<galay::async::AsyncTcpSocket> socket;
    std::unique_ptr<galay::http::HttpSession> http_session;
    uint64_t auth_refreshes_delta = 0;
    std::atomic<bool> cancelled{false};
};

/**
 * @brief IO Awaitable 基类模板
 * @tparam AwaitableType 底层 IO Awaitable 类型
 */
template <typename AwaitableType>
class IoAwaitableBase
{
protected:
    explicit IoAwaitableBase(AsyncEtcdClient& client)
        : m_client(&client)
    {
    }

    void start_io(AwaitableType&& awaitable)
    {
        m_awaitable.emplace(std::move(awaitable));
    }

    bool await_ready() const noexcept
    {
        return !m_awaitable.has_value();
    }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle)
    {
        return m_awaitable->await_suspend(handle);
    }

    std::optional<AwaitableType>& awaitable()
    {
        return m_awaitable;
    }

    const std::optional<AwaitableType>& awaitable() const
    {
        return m_awaitable;
    }

    AsyncEtcdClient* m_client = nullptr;

private:
    std::optional<AwaitableType> m_awaitable;
};

/**
 * @brief 连接操作 Awaitable
 * @note 支持快路径 StateMachine 建连，以及异步 DNS / 动态鉴权慢路径协程推进。
 */
class ConnectAwaitable
{
public:
    using Result = EtcdBoolResult;

    explicit ConnectAwaitable(AsyncEtcdClient& client);

    ConnectAwaitable(const ConnectAwaitable&) = delete;
    ConnectAwaitable& operator=(const ConnectAwaitable&) = delete;
    ConnectAwaitable(ConnectAwaitable&& other) noexcept;
    ConnectAwaitable& operator=(ConnectAwaitable&& other) noexcept;
    ~ConnectAwaitable() noexcept;

    bool await_ready() noexcept;
    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle)
    {
        if (m_use_async_flow) {
            if (!m_client->start_async_connect_task(m_async_state)) {
                return false;
            }
            m_async_waiter.emplace(m_async_state->waiter.wait());
            if (m_async_waiter->await_ready()) {
                return false;
            }
            return m_async_waiter->await_suspend(handle);
        }
        return m_inner->await_suspend(handle);
    }
    Result await_resume();

private:
    enum class Phase {
        Connect,
        Done
    };

    struct SharedState {
        explicit SharedState(AsyncEtcdClient& client);

        galay::kernel::Host host;
        std::optional<Result> result;
        AsyncEtcdClient* client = nullptr;
        Phase phase = Phase::Done;
    };

    struct Machine {
        using result_type = Result;
        static constexpr galay::kernel::SequenceOwnerDomain kSequenceOwnerDomain =
            galay::kernel::SequenceOwnerDomain::Write;

        explicit Machine(SharedState state);

        galay::kernel::MachineAction<result_type> advance();
        void on_connect(std::expected<void, galay::kernel::IOError> result);
        void on_read(std::expected<size_t, galay::kernel::IOError>);
        void on_write(std::expected<size_t, galay::kernel::IOError>);

    private:
        SharedState m_state;
    };

    using InnerAwaitable = galay::kernel::StateMachineAwaitable<Machine>;
    using AsyncWaitAwaitable = galay::kernel::AsyncWaiterAwaitable<EtcdBoolResult>;

    static InnerAwaitable build_inner(AsyncEtcdClient& client);
    void cancel_async_state() noexcept;

    AsyncEtcdClient* m_client = nullptr;
    std::optional<InnerAwaitable> m_inner;
    std::shared_ptr<AsyncConnectWaitState> m_async_state;
    std::optional<AsyncWaitAwaitable> m_async_waiter;
    bool m_use_async_flow = false;
};

/**
 * @brief 关闭连接 Awaitable
 * @note 构造阶段不修改 socket 或 watch 状态；关闭与跨调度器排空统一在 await_suspend 中确定性发起。
 */
class CloseAwaitable : private IoAwaitableBase<CloseIoAwaitable>
{
public:
    explicit CloseAwaitable(AsyncEtcdClient& client);

    CloseAwaitable(const CloseAwaitable&) = delete;
    CloseAwaitable& operator=(const CloseAwaitable&) = delete;
    CloseAwaitable(CloseAwaitable&&) noexcept = default;
    CloseAwaitable& operator=(CloseAwaitable&&) noexcept = default;

    bool await_ready() const noexcept;

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle)
    {
        if (m_already_closed) {
            return false;
        }
        m_initiated = true;
        m_client->reset_last_operation();
        m_client->disable_watch_callbacks();

        galay::kernel::Scheduler* belong = handle.promise().task_ref_view().belong_scheduler();
        const bool on_owner_scheduler =
            m_client->m_scheduler != nullptr &&
            belong == m_client->m_scheduler &&
            galay::kernel::detail::current_scheduler() == m_client->m_scheduler;

        if (on_owner_scheduler && !m_client->has_active_watch_workers()) {
            m_client->m_http_session.reset();
            m_client->m_connected = false;
            if (m_client->m_socket != nullptr) {
                auto sock = std::move(m_client->m_socket);
                start_io(sock->close());
                return IoAwaitableBase::await_suspend(handle);
            }
            return false;
        }

        m_drain_state = m_client->begin_close_and_watch_drain();
        if (m_drain_state != nullptr) {
            m_drain_await.emplace(m_drain_state->waiter.wait());
            if (m_drain_await->await_ready()) {
                return false;
            }
            return m_drain_await->await_suspend(handle);
        }
        return false;
    }

    EtcdBoolResult await_resume();

private:
    using DrainWaitAwaitable =
        decltype(std::declval<galay::kernel::AsyncWaiter<void>&>().wait());
    std::shared_ptr<EtcdWatchDrainState> m_drain_state;
    std::optional<DrainWaitAwaitable> m_drain_await;
    bool m_already_closed = false;
    bool m_initiated = false;
};

/**
 * @brief JSON POST 请求 Awaitable
 * @note 支持直接传入单缓冲区预序列化报文，并在动态密码鉴权模式下自动处理 401 续签重试。
 */
class PostJsonAwaitable
{
public:
    struct PreSerializedTag
    {
    };

    PostJsonAwaitable(AsyncEtcdClient& client,
                      std::string api_path,
                      std::string body,
                      std::optional<std::chrono::milliseconds> force_timeout);

    PostJsonAwaitable(PreSerializedTag,
                      AsyncEtcdClient& client,
                      std::string serialized_http_request,
                      std::optional<std::chrono::milliseconds> force_timeout);

    PostJsonAwaitable(const PostJsonAwaitable&) = delete;
    PostJsonAwaitable& operator=(const PostJsonAwaitable&) = delete;
    PostJsonAwaitable(PostJsonAwaitable&& other) noexcept;
    PostJsonAwaitable& operator=(PostJsonAwaitable&& other) noexcept;
    ~PostJsonAwaitable() noexcept;

    bool await_ready() const noexcept;
    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle)
    {
        if (m_use_auth_task) {
            if (!m_client->start_async_post_with_auth_task(
                    std::move(m_auth_api_path),
                    std::move(m_auth_body),
                    m_auth_timeout,
                    m_auth_wait_state)) {
                return false;
            }
            m_auth_waiter.emplace(m_auth_wait_state->waiter.wait());
            if (m_auth_waiter->await_ready()) {
                return false;
            }
            return m_auth_waiter->await_suspend(handle);
        }
        return std::visit(
            [handle](auto& inner) { return inner.await_suspend(handle); },
            m_ctx->awaitable);
    }
    std::expected<std::string, EtcdError> await_resume();

private:
    struct Context
    {
        Context(AsyncEtcdClient& client,
                std::string serialized_http_request,
                std::optional<std::chrono::milliseconds> timeout);

        std::variant<HttpSerializedRequestAwaitable, HttpSerializedRequestTimeoutAwaitable> awaitable;
        AsyncEtcdClient* owner = nullptr;
    };

    using AuthWaitAwaitable =
        galay::kernel::AsyncWaiterAwaitable<std::expected<std::string, EtcdError>>;

    void cancel_auth_wait_state() noexcept;

    AsyncEtcdClient* m_client = nullptr;
    std::optional<Context> m_ctx;
    std::string m_auth_api_path;
    std::string m_auth_body;
    std::optional<std::chrono::milliseconds> m_auth_timeout;
    std::shared_ptr<AsyncPostAuthWaitState> m_auth_wait_state;
    std::optional<AuthWaitAwaitable> m_auth_waiter;
    bool m_use_auth_task = false;
};

/**
 * @brief JSON 操作 Awaitable 公共基类
 */
class JsonOpAwaitableBase
{
protected:
    explicit JsonOpAwaitableBase(AsyncEtcdClient& client);

    [[nodiscard]] bool fail_if_disconnected();
    void start_post(std::string api_path,
                    std::string body,
                    std::optional<std::chrono::milliseconds> force_timeout = std::nullopt);
    void start_preserialized_post(
        std::string serialized_request,
        std::optional<std::chrono::milliseconds> force_timeout = std::nullopt);
    bool await_ready() const noexcept;
    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle)
    {
        return m_post_awaitable->await_suspend(handle);
    }
    std::expected<std::string, EtcdError> resume_post();

    std::optional<PostJsonAwaitable> m_post_awaitable;
    AsyncEtcdClient* m_client = nullptr;
};

/**
 * @brief Put 操作 Awaitable
 */
class PutAwaitable : private JsonOpAwaitableBase
{
public:
    PutAwaitable(AsyncEtcdClient& client,
                 std::string_view key,
                 std::string_view value,
                 std::optional<int64_t> lease_id);

    PutAwaitable(const PutAwaitable&) = delete;
    PutAwaitable& operator=(const PutAwaitable&) = delete;
    PutAwaitable(PutAwaitable&&) noexcept = default;
    PutAwaitable& operator=(PutAwaitable&&) noexcept = default;

    bool await_ready() const noexcept;
    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle)
    {
        return JsonOpAwaitableBase::await_suspend(handle);
    }
    EtcdBoolResult await_resume();
};

/**
 * @brief Get 操作 Awaitable
 */
class GetAwaitable : private JsonOpAwaitableBase
{
public:
    GetAwaitable(AsyncEtcdClient& client,
                 std::string_view key,
                 bool prefix,
                 std::optional<int64_t> limit);

    GetAwaitable(const GetAwaitable&) = delete;
    GetAwaitable& operator=(const GetAwaitable&) = delete;
    GetAwaitable(GetAwaitable&&) noexcept = default;
    GetAwaitable& operator=(GetAwaitable&&) noexcept = default;

    bool await_ready() const noexcept;
    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle)
    {
        return JsonOpAwaitableBase::await_suspend(handle);
    }
    EtcdGetResult await_resume();
};

/**
 * @brief Delete 操作 Awaitable
 */
class DeleteAwaitable : private JsonOpAwaitableBase
{
public:
    DeleteAwaitable(AsyncEtcdClient& client,
                    std::string_view key,
                    bool prefix);

    DeleteAwaitable(const DeleteAwaitable&) = delete;
    DeleteAwaitable& operator=(const DeleteAwaitable&) = delete;
    DeleteAwaitable(DeleteAwaitable&&) noexcept = default;
    DeleteAwaitable& operator=(DeleteAwaitable&&) noexcept = default;

    bool await_ready() const noexcept;
    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle)
    {
        return JsonOpAwaitableBase::await_suspend(handle);
    }
    EtcdDeleteResult await_resume();
};

/**
 * @brief GrantLease 操作 Awaitable
 */
class GrantLeaseAwaitable : private JsonOpAwaitableBase
{
public:
    GrantLeaseAwaitable(AsyncEtcdClient& client, int64_t ttl_seconds);

    GrantLeaseAwaitable(const GrantLeaseAwaitable&) = delete;
    GrantLeaseAwaitable& operator=(const GrantLeaseAwaitable&) = delete;
    GrantLeaseAwaitable(GrantLeaseAwaitable&&) noexcept = default;
    GrantLeaseAwaitable& operator=(GrantLeaseAwaitable&&) noexcept = default;

    bool await_ready() const noexcept;
    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle)
    {
        return JsonOpAwaitableBase::await_suspend(handle);
    }
    EtcdLeaseGrantResult await_resume();
};

/**
 * @brief KeepAlive 操作 Awaitable
 */
class KeepAliveAwaitable : private JsonOpAwaitableBase
{
public:
    KeepAliveAwaitable(AsyncEtcdClient& client, int64_t lease_id);

    KeepAliveAwaitable(const KeepAliveAwaitable&) = delete;
    KeepAliveAwaitable& operator=(const KeepAliveAwaitable&) = delete;
    KeepAliveAwaitable(KeepAliveAwaitable&&) noexcept = default;
    KeepAliveAwaitable& operator=(KeepAliveAwaitable&&) noexcept = default;

    bool await_ready() const noexcept;
    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle)
    {
        return JsonOpAwaitableBase::await_suspend(handle);
    }
    EtcdLeaseGrantResult await_resume();

private:
    int64_t m_lease_id = 0;
};

/**
 * @brief RevokeLease 操作 Awaitable
 */
class RevokeLeaseAwaitable : private JsonOpAwaitableBase
{
public:
    RevokeLeaseAwaitable(AsyncEtcdClient& client, int64_t lease_id);

    RevokeLeaseAwaitable(const RevokeLeaseAwaitable&) = delete;
    RevokeLeaseAwaitable& operator=(const RevokeLeaseAwaitable&) = delete;
    RevokeLeaseAwaitable(RevokeLeaseAwaitable&&) noexcept = default;
    RevokeLeaseAwaitable& operator=(RevokeLeaseAwaitable&&) noexcept = default;

    bool await_ready() const noexcept;
    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle)
    {
        return JsonOpAwaitableBase::await_suspend(handle);
    }
    EtcdBoolResult await_resume();
};

/**
 * @brief Pipeline 操作 Awaitable
 */
class PipelineAwaitable : private JsonOpAwaitableBase
{
public:
    PipelineAwaitable(AsyncEtcdClient& client, std::span<const PipelineOp> operations);
    PipelineAwaitable(AsyncEtcdClient& client, std::vector<PipelineOp> operations);

    PipelineAwaitable(const PipelineAwaitable&) = delete;
    PipelineAwaitable& operator=(const PipelineAwaitable&) = delete;
    PipelineAwaitable(PipelineAwaitable&&) noexcept = default;
    PipelineAwaitable& operator=(PipelineAwaitable&&) noexcept = default;

    bool await_ready() const noexcept;
    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle)
    {
        return JsonOpAwaitableBase::await_suspend(handle);
    }
    EtcdPipelineResult await_resume();

private:
    std::vector<PipelineOpType> m_operation_types;
};

} // namespace galay::etcd::details

#endif // GALAY_ETCD_ASYNC_DETAILS_AWAITABLE_H
