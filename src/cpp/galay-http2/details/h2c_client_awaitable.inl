#ifndef GALAY_HTTP2_DETAILS_H2C_CLIENT_AWAITABLE_INL
#define GALAY_HTTP2_DETAILS_H2C_CLIENT_AWAITABLE_INL

namespace galay::http2
{

inline H2cUpgradeAwaitable::H2cUpgradeAwaitable(
    H2cClient& client,
    const std::string& path)
    : SequenceAwaitableBase(client.m_socket ? client.m_socket->controller() : nullptr)
    , m_client(&client)
{
    if (client.m_socket == nullptr || client.m_ring_buffer == nullptr) {
        m_ready = true;
        m_error = Http2Error(Http2ErrorCode::kConnectError, "not connected");
        return;
    }

    m_inner_operation = std::make_unique<InnerOperation>(
        AwaitableBuilder<ResultType>::from_state_machine(
            client.m_socket->controller(),
            H2cUpgradeMachine(client, path))
            .build());
}

inline H2cUpgradeAwaitable::~H2cUpgradeAwaitable()
{
    cleanup_inner_if_armed();
}

inline bool H2cUpgradeAwaitable::await_ready() const noexcept
{
    return m_ready || (m_inner_operation != nullptr && m_inner_operation->await_ready());
}

template<typename Promise>
decltype(auto) H2cUpgradeAwaitable::await_suspend(
    std::coroutine_handle<Promise> handle)
{
    if (m_inner_operation == nullptr) {
        cancel_bound_timeout_timer();
        return false;
    }
    forward_bound_timeout_timer(*m_inner_operation);
    m_scheduler = handle.promise().task_ref_view().belong_scheduler();
    m_inner_armed = true;
    return m_inner_operation->await_suspend(handle);
}

inline void H2cUpgradeAwaitable::bind_timeout_timer(TimeoutTimer* timer) noexcept
{
    SequenceAwaitableBase::bind_timeout_timer(timer);
}

inline void H2cUpgradeAwaitable::bind_inline_timeout_timer(
    galay::kernel::InlineIoTimeoutTimer* timer) noexcept
{
    if (m_inner_operation != nullptr) {
        m_inner_operation->bind_inline_timeout_timer(timer);
    } else {
        SequenceAwaitableBase::bind_inline_timeout_timer(timer);
    }
}

inline void H2cUpgradeAwaitable::cancel_bound_timeout_timer() noexcept
{
    if (m_inner_operation != nullptr) {
        m_inner_operation->cancel_bound_timeout_timer();
    }
    SequenceAwaitableBase::cancel_bound_timeout_timer();
}

inline bool H2cUpgradeAwaitable::owns_io_registration() noexcept
{
    return m_inner_operation != nullptr &&
           galay::kernel::detail::awaitable_still_owns_io_registration(*m_inner_operation);
}

inline uint8_t H2cUpgradeAwaitable::owned_io_slot_mask() noexcept
{
    return m_inner_operation != nullptr
        ? galay::kernel::detail::owned_io_slot_mask(*m_inner_operation)
        : uint8_t{0};
}

inline IOController* H2cUpgradeAwaitable::io_registration_controller() noexcept
{
    return m_inner_operation != nullptr
        ? galay::kernel::detail::io_registration_controller(*m_inner_operation)
        : m_controller;
}

inline void H2cUpgradeAwaitable::mark_timeout()
{
    m_result = std::unexpected(IOError(kTimeout, 0));
    if (m_inner_operation != nullptr) {
        m_inner_operation->mark_timeout();
    }
}

inline galay::kernel::SequenceAwaitableBase::IOTask*
H2cUpgradeAwaitable::front()
{
    return m_inner_operation ? m_inner_operation->front() : nullptr;
}

inline const galay::kernel::SequenceAwaitableBase::IOTask*
H2cUpgradeAwaitable::front() const
{
    return m_inner_operation ? m_inner_operation->front() : nullptr;
}

inline void H2cUpgradeAwaitable::pop_front()
{
    if (m_inner_operation) {
        m_inner_operation->pop_front();
    }
}

inline bool H2cUpgradeAwaitable::empty() const
{
    return m_inner_operation == nullptr || m_inner_operation->empty();
}

#ifdef USE_IOURING
inline SequenceProgress H2cUpgradeAwaitable::prepare_for_submit()
{
    return m_inner_operation ? m_inner_operation->prepare_for_submit()
                             : SequenceProgress::kCompleted;
}

inline SequenceProgress H2cUpgradeAwaitable::on_active_event(
    struct io_uring_cqe* cqe,
    GHandle handle)
{
    return m_inner_operation ? m_inner_operation->on_active_event(cqe, handle)
                             : SequenceProgress::kCompleted;
}
#else
inline SequenceProgress H2cUpgradeAwaitable::prepare_for_submit(GHandle handle)
{
    return m_inner_operation ? m_inner_operation->prepare_for_submit(handle)
                             : SequenceProgress::kCompleted;
}

inline SequenceProgress H2cUpgradeAwaitable::on_active_event(GHandle handle)
{
    return m_inner_operation ? m_inner_operation->on_active_event(handle)
                             : SequenceProgress::kCompleted;
}
#endif

inline H2cUpgradeAwaitable::ResultType
H2cUpgradeAwaitable::resume_inner()
{
    m_inner_completed = true;
    return m_inner_operation->await_resume();
}

inline void H2cUpgradeAwaitable::cleanup_inner_if_armed()
{
    if (m_inner_operation != nullptr && m_inner_armed && !m_inner_completed) {
        m_inner_operation->on_completed();
        m_inner_completed = true;
    }
}

inline void H2cUpgradeAwaitable::discard_transport(H2cClient& client)
{
    // AsyncTcpSocket 析构函数自动单次关闭 fd 并置 invalid，避免手工 ::close 触发 Double-Close
    client.m_conn.reset();
    client.m_socket.reset();
    client.m_ring_buffer.reset();
    client.m_upgraded = false;
}

inline bool H2cUpgradeAwaitable::finalize_transport(
    H2cClient& client,
    Scheduler* scheduler)
{
    if (scheduler == nullptr) {
        scheduler = client.m_scheduler;
    }
    if (scheduler == nullptr || client.m_socket == nullptr || client.m_ring_buffer == nullptr) {
        return false;
    }

    client.m_conn = std::make_unique<Http2ConnImpl<AsyncTcpSocket>>(
        std::move(*client.m_socket), std::move(*client.m_ring_buffer));
    auto local_settings = Http2Conn::make_settings_frame_from_config(client.m_config, 0);
    if (client.m_conn->apply_local_settings(local_settings) != Http2ErrorCode::kNoError) {
        return false;
    }
    if (client.m_pending_peer_settings.has_value() &&
        client.m_conn->apply_peer_settings(*client.m_pending_peer_settings) != Http2ErrorCode::kNoError) {
        return false;
    }
    client.m_conn->runtime_config().from(client.m_config);
    client.m_conn->mark_settings_sent();
    client.m_conn->set_is_client(true);
    client.m_conn->init_stream_manager();

    auto* manager = client.m_conn->stream_manager();
    if (manager == nullptr) {
        return false;
    }
    // RFC 9113 / RFC 7540 §3.2: HTTP/1.1 Upgrade request occupies Stream 1
    // (already HalfClosedLocal); subsequent client streams MUST start at Stream 3.
    client.m_next_stream_id = 3;
    manager->set_next_local_stream_id(3);
    auto upgrade_stream = client.m_conn->create_stream(1);
    upgrade_stream->set_state(Http2StreamState::HalfClosedLocal);
    upgrade_stream->set_end_stream_sent();
    client.m_upgrade_stream = std::move(upgrade_stream);

    if (!manager->start_with_scheduler(
            scheduler,
            [](Http2Stream::ptr) -> Task<void> { co_return; })) {
        client.m_upgrade_stream.reset();
        return false;
    }

    client.m_socket.reset();
    client.m_ring_buffer.reset();
    client.m_pending_peer_settings.reset();
    client.m_upgraded = true;
    return true;
}

inline Http2Error H2cUpgradeAwaitable::translate_io_error(const IOError& error)
{
    if (IOError::contains(error.code(), kTimeout)) {
        return Http2Error(Http2ErrorCode::kConnectError, "upgrade timeout");
    }
    if (IOError::contains(error.code(), kDisconnectError)) {
        return Http2Error(Http2ErrorCode::kConnectError, error.message());
    }
    return Http2Error(Http2ErrorCode::kInternalError, error.message());
}

inline std::expected<bool, Http2Error> H2cUpgradeAwaitable::await_resume()
{
    const auto fail = [this](Http2Error error) -> ResultType {
        discard_transport(*m_client);
        return std::unexpected(std::move(error));
    };

    if (!m_result.has_value()) {
        cleanup_inner_if_armed();
        return fail(translate_io_error(m_result.error()));
    }
    if (m_error.has_value()) {
        cleanup_inner_if_armed();
        return fail(*m_error);
    }
    if (m_ready) {
        return fail(Http2Error(Http2ErrorCode::kConnectError, "not connected"));
    }
    if (m_inner_operation != nullptr && m_inner_operation->m_error.has_value()) {
        cleanup_inner_if_armed();
        return fail(translate_io_error(*m_inner_operation->m_error));
    }

    auto result = resume_inner();
    if (!result) {
        return fail(result.error());
    }
    if (!finalize_transport(*m_client, m_scheduler)) {
        return fail(Http2Error(Http2ErrorCode::kInternalError,
                               "failed to finalize h2c transport"));
    }
    return result;
}

inline H2cUpgradeAwaitable H2cClient::upgrade(const std::string& path)
{
    return H2cUpgradeAwaitable(*this, path);
}

} // namespace galay::http2

#endif // GALAY_HTTP2_DETAILS_H2C_CLIENT_AWAITABLE_INL
