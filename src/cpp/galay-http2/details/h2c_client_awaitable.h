#ifndef GALAY_HTTP2_DETAILS_H2C_CLIENT_AWAITABLE_H
#define GALAY_HTTP2_DETAILS_H2C_CLIENT_AWAITABLE_H

/**
 * @file h2c_client_awaitable.h
 * @brief H2c 客户端升级等待体声明
 */

#include "../client/h2c_client.h"

namespace galay::http2
{

/**
 * @brief H2c 升级 awaitable 包装器
 * @details 通过状态机挂起协程，并在 await_resume() 时完成 transport 接管。
 * @note 所有连接、超时和协议错误均以 std::expected 显式返回，不阻塞调用线程。
 */
class H2cUpgradeAwaitable
    : public SequenceAwaitableBase
    , public TimeoutMethods<H2cUpgradeAwaitable>
{
public:
    using ResultType = std::expected<bool, Http2Error>;
    using result_type = ResultType;

    H2cUpgradeAwaitable(const H2cUpgradeAwaitable&) = delete;
    H2cUpgradeAwaitable& operator=(const H2cUpgradeAwaitable&) = delete;
    H2cUpgradeAwaitable(H2cUpgradeAwaitable&& other) noexcept;
    H2cUpgradeAwaitable& operator=(H2cUpgradeAwaitable&& other) noexcept;

    H2cUpgradeAwaitable(H2cClient& client, const std::string& path);
    ~H2cUpgradeAwaitable();

    bool await_ready() const noexcept;

    template <typename Promise>
    decltype(auto) await_suspend(std::coroutine_handle<Promise> handle);

    /**
     * @brief 暂存外层 timeout 绑定，并在 await_suspend() 中转交给 inner。
     * @param timer 定时器
     * @return 无返回值
     */
    void bind_timeout_timer(TimeoutTimer* timer) noexcept;
    void bind_inline_timeout_timer(galay::kernel::InlineIoTimeoutTimer* timer) noexcept;
    void cancel_bound_timeout_timer() noexcept;

    bool owns_io_registration() noexcept;
    uint8_t owned_io_slot_mask() noexcept;
    IOController* io_registration_controller() noexcept;

    ResultType await_resume();
    void mark_timeout();

    IOTask* front() override;
    const IOTask* front() const override;
    void pop_front() override;
    bool empty() const override;

#ifdef USE_IOURING
    SequenceProgress prepare_for_submit() override;
    SequenceProgress on_active_event(struct io_uring_cqe* cqe, GHandle handle) override;
#else
    SequenceProgress prepare_for_submit(GHandle handle) override;
    SequenceProgress on_active_event(GHandle handle) override;
#endif

    std::expected<bool, IOError> m_result{true};

private:
    using InnerOperation = galay::kernel::StateMachineAwaitable<H2cUpgradeMachine>;

    static void discard_transport(H2cClient& client);
    static bool finalize_transport(H2cClient& client, Scheduler* scheduler);
    static Http2Error translate_io_error(const IOError& error);

    ResultType resume_inner();
    void cleanup_inner_if_armed();

    H2cClient* m_client = nullptr;
    std::unique_ptr<InnerOperation> m_inner_operation;
    std::optional<Http2Error> m_error;
    Scheduler* m_scheduler = nullptr;
    bool m_ready = false;
    bool m_inner_armed = false;
    bool m_inner_completed = false;
    bool m_can_discard_transport = false;
};

} // namespace galay::http2

#include "h2c_client_awaitable.inl"

#endif // GALAY_HTTP2_DETAILS_H2C_CLIENT_AWAITABLE_H
