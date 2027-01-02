/**
 * @file awaitable.inl
 * @brief etcd 异步客户端 Awaitable 实现
 */

details::PostJsonAwaitable::Context::Context(AsyncEtcdClient& client,
                                             std::string serialized_http_request,
                                             std::optional<std::chrono::milliseconds> timeout)
    : awaitable([&]() -> std::variant<HttpSerializedRequestAwaitable, HttpSerializedRequestTimeoutAwaitable> {
        auto op = client.m_http_session->send_serialized_request(
            std::move(serialized_http_request));
        if (timeout.has_value()) {
            return std::move(op).timeout(timeout.value());
        }
        return op;
    }())
    , owner(&client)
{
}

details::PostJsonAwaitable::PostJsonAwaitable(
    AsyncEtcdClient& client,
    std::string api_path,
    std::string body,
    std::optional<std::chrono::milliseconds> force_timeout)
    : m_client(&client)
    , m_ctx(std::nullopt)
{
    try {
        ++client.m_stats.requests;
        if (!client.m_connected || client.m_socket == nullptr || client.m_http_session == nullptr) {
            ++client.m_stats.request_failures;
            client.set_error(EtcdErrorType::kNotConnected, "etcd client is not connected");
            return;
        }

        std::optional<std::chrono::milliseconds> effective_timeout = force_timeout;
        if (!effective_timeout.has_value() && client.m_network_config.is_request_timeout_enabled()) {
            effective_timeout = client.m_network_config.request_timeout;
        }

        if (client.needs_password_auth_flow()) {
            m_auth_api_path = std::move(api_path);
            m_auth_body = std::move(body);
            m_auth_timeout = effective_timeout;
            m_use_auth_task = true;
            return;
        }

        m_ctx.emplace(
            client,
            client.build_serialized_post_request(api_path, body),
            effective_timeout);
    } catch (const std::exception& ex) {
        m_ctx.reset();
        m_use_auth_task = false;
        ++client.m_stats.request_failures;
        client.set_error(make_internal_exception_error("post awaitable init exception", ex));
    } catch (...) {
        m_ctx.reset();
        m_use_auth_task = false;
        ++client.m_stats.request_failures;
        client.set_error(EtcdError(EtcdErrorType::kInternal));
    }
}

details::PostJsonAwaitable::PostJsonAwaitable(
    PreSerializedTag,
    AsyncEtcdClient& client,
    std::string serialized_http_request,
    std::optional<std::chrono::milliseconds> force_timeout)
    : m_client(&client)
    , m_ctx(std::nullopt)
{
    try {
        ++client.m_stats.requests;
        if (!client.m_connected || client.m_socket == nullptr || client.m_http_session == nullptr) {
            ++client.m_stats.request_failures;
            client.set_error(EtcdErrorType::kNotConnected, "etcd client is not connected");
            return;
        }

        std::optional<std::chrono::milliseconds> effective_timeout = force_timeout;
        if (!effective_timeout.has_value() && client.m_network_config.is_request_timeout_enabled()) {
            effective_timeout = client.m_network_config.request_timeout;
        }

        m_ctx.emplace(client, std::move(serialized_http_request), effective_timeout);
    } catch (const std::exception& ex) {
        m_ctx.reset();
        ++client.m_stats.request_failures;
        client.set_error(make_internal_exception_error("preserialized post init exception", ex));
    } catch (...) {
        m_ctx.reset();
        ++client.m_stats.request_failures;
        client.set_error(EtcdError(EtcdErrorType::kInternal));
    }
}

details::PostJsonAwaitable::PostJsonAwaitable(PostJsonAwaitable&& other) noexcept
    : m_client(std::exchange(other.m_client, nullptr))
    , m_ctx(std::move(other.m_ctx))
    , m_auth_api_path(std::move(other.m_auth_api_path))
    , m_auth_body(std::move(other.m_auth_body))
    , m_auth_timeout(std::exchange(other.m_auth_timeout, std::nullopt))
    , m_auth_wait_state(std::move(other.m_auth_wait_state))
    , m_auth_waiter(std::move(other.m_auth_waiter))
    , m_use_auth_task(std::exchange(other.m_use_auth_task, false))
{
}

details::PostJsonAwaitable&
details::PostJsonAwaitable::operator=(PostJsonAwaitable&& other) noexcept
{
    if (this != &other) {
        cancel_auth_wait_state();
        m_client = std::exchange(other.m_client, nullptr);
        m_ctx = std::move(other.m_ctx);
        m_auth_api_path = std::move(other.m_auth_api_path);
        m_auth_body = std::move(other.m_auth_body);
        m_auth_timeout = std::exchange(other.m_auth_timeout, std::nullopt);
        m_auth_wait_state = std::move(other.m_auth_wait_state);
        m_auth_waiter = std::move(other.m_auth_waiter);
        m_use_auth_task = std::exchange(other.m_use_auth_task, false);
    }
    return *this;
}

details::PostJsonAwaitable::~PostJsonAwaitable() noexcept
{
    cancel_auth_wait_state();
}

void details::PostJsonAwaitable::cancel_auth_wait_state() noexcept
{
    m_auth_waiter.reset();
    cancel_async_wait_state(m_auth_wait_state);
}

bool details::PostJsonAwaitable::await_ready() const noexcept
{
    if (m_use_auth_task) {
        return false;
    }
    return !m_ctx.has_value();
}

std::expected<std::string, EtcdError> details::PostJsonAwaitable::await_resume()
{
    try {
    if (m_use_auth_task) {
        if (!m_auth_waiter.has_value() || m_auth_wait_state == nullptr) {
            if (m_client != nullptr) {
                ++m_client->m_stats.request_failures;
                if (!m_client->m_last_error.is_ok()) {
                    return std::unexpected(m_client->m_last_error);
                }
            }
            return std::unexpected(
                EtcdError(EtcdErrorType::kInternal, "failed to schedule async auth request"));
        }
        auto state = std::move(m_auth_wait_state);
        auto waited = m_auth_waiter->await_resume();
        m_auth_waiter.reset();

        std::optional<galay::kernel::Host> resolved_host;
        galay::kernel::IPType ip_type = galay::kernel::IPType::IPV4;
        std::unique_ptr<galay::async::AsyncTcpSocket> returned_sock;
        std::unique_ptr<galay::http::HttpSession> returned_sess;
        uint64_t refreshes = 0;
        {
            SpinFlagGuard guard(state->state_lock);
            resolved_host = state->resolved_host;
            ip_type = state->ip_type;
            returned_sock = std::move(state->socket);
            returned_sess = std::move(state->http_session);
            refreshes = state->auth_refreshes_delta;
        }

        bool stale = false;
        if (m_client != nullptr) {
            auto& registry = *m_client->m_watch_registry;
            SpinFlagGuard lock(registry.lock);
            stale = state->worker.close_generation != registry.close_generation;
            if (!stale) {
                m_client->m_stats.auth_refreshes += refreshes;
                if (resolved_host.has_value()) {
                    m_client->m_server_host = *resolved_host;
                    m_client->m_ip_type = ip_type;
                }
                if (returned_sock != nullptr && returned_sess != nullptr &&
                    !m_client->m_connected && m_client->m_socket == nullptr) {
                    m_client->m_socket = std::move(returned_sock);
                    m_client->m_http_session = std::move(returned_sess);
                    m_client->m_connected = true;
                }
            }
        }
        if (returned_sock != nullptr) {
            returned_sess.reset();
            retire_etcd_socket_safely(state->scheduler, std::move(returned_sock));
        }

        if (stale) {
            return std::unexpected(EtcdError(EtcdErrorType::kNotConnected, "client closed during request"));
        }
        if (!waited.has_value()) {
            EtcdError err = map_kernel_io_error(waited.error(), EtcdErrorType::kInternal);
            if (m_client != nullptr) {
                ++m_client->m_stats.request_failures;
                m_client->set_error(err);
            }
            return std::unexpected(std::move(err));
        }
        if (!waited->has_value() && m_client != nullptr) {
            ++m_client->m_stats.request_failures;
            m_client->set_error(waited->error());
        }
        return std::move(*waited);
    }

    if (!m_ctx.has_value()) {
        if (m_client != nullptr && !m_client->m_last_error.is_ok()) {
            ETCD_LOG_WARN("[async] [request]", "request rejected error={}",
                          m_client->m_last_error.message());
            return std::unexpected(m_client->m_last_error);
        }
        ETCD_LOG_WARN("[async] [request]", "request rejected error=etcd client is not connected");
        return std::unexpected(EtcdError(EtcdErrorType::kNotConnected, "etcd client is not connected"));
    }

    AsyncEtcdClient* const owner = m_ctx->owner;
    auto reset_connection = [this, owner]() {
        m_ctx.reset();
        owner->retire_client_socket();
    };

    auto response_result = std::visit(
        [](auto& inner) { return inner.await_resume(); },
        m_ctx->awaitable);
    if (!response_result.has_value()) {
        const auto mapped = map_http_error(response_result.error());
        reset_connection();
        ++owner->m_stats.request_failures;
        owner->set_error(mapped);
        ETCD_LOG_ERROR("[async] [request]", "http request failed endpoint={} error={}",
                       owner->m_config.endpoint,
                       mapped.message());
        return std::unexpected(mapped);
    }

    if (!response_result->has_value()) {
        EtcdError error(EtcdErrorType::kInternal, "http response incomplete");
        reset_connection();
        ++owner->m_stats.request_failures;
        owner->set_error(error);
        ETCD_LOG_ERROR("[async] [request]", "http response incomplete endpoint={}",
                       owner->m_config.endpoint);
        return std::unexpected(error);
    }

    auto response = std::move(response_result->value());
    const int status_code = static_cast<int>(response.header().code());
    const std::string response_body = response.get_body_str();
    const bool keep_alive =
        owner->m_network_config.keepalive &&
        response.header().is_keep_alive() &&
        !response.header().is_connection_close();
    if (!keep_alive) {
        ETCD_LOG_DEBUG("[async] [request]", "closing non-keepalive connection endpoint={} status={}",
                       owner->m_config.endpoint,
                       status_code);
        reset_connection();
    }

    if (status_code < 200 || status_code >= 300) {
        EtcdError error(
            EtcdErrorType::kServer,
            "HTTP status=" + std::to_string(status_code) +
            ", body=" + response_body);
        ++owner->m_stats.request_failures;
        owner->set_error(error);
        ETCD_LOG_WARN("[async] [request]", "unexpected http status endpoint={} status={} body_size={}",
                      owner->m_config.endpoint,
                      status_code,
                      response_body.size());
        return std::unexpected(error);
    }

    ETCD_LOG_DEBUG("[async] [request]", "request completed endpoint={} status={} body_size={}",
                   owner->m_config.endpoint,
                   status_code,
                   response_body.size());

    return response_body;
    } catch (const std::exception& ex) {
        EtcdError err = make_internal_exception_error("post await_resume exception", ex);
        if (m_client != nullptr) {
            ++m_client->m_stats.request_failures;
            m_client->set_error(err);
        }
        return std::unexpected(std::move(err));
    } catch (...) {
        EtcdError err(EtcdErrorType::kInternal);
        if (m_client != nullptr) {
            ++m_client->m_stats.request_failures;
            m_client->set_error(err);
        }
        return std::unexpected(std::move(err));
    }
}

details::JsonOpAwaitableBase::JsonOpAwaitableBase(AsyncEtcdClient& client)
    : m_client(&client)
{
}

bool details::JsonOpAwaitableBase::fail_if_disconnected()
{
    if (!m_client->m_connected ||
        m_client->m_socket == nullptr ||
        m_client->m_http_session == nullptr) {
        ++m_client->m_stats.requests;
        ++m_client->m_stats.request_failures;
        m_client->set_error(EtcdErrorType::kNotConnected, "etcd client is not connected");
        return true;
    }
    return false;
}

void details::JsonOpAwaitableBase::start_post(
    std::string api_path,
    std::string body,
    std::optional<std::chrono::milliseconds> force_timeout)
{
    m_post_awaitable.emplace(*m_client, std::move(api_path), std::move(body), force_timeout);
}

void details::JsonOpAwaitableBase::start_preserialized_post(
    std::string serialized_request,
    std::optional<std::chrono::milliseconds> force_timeout)
{
    m_post_awaitable.emplace(
        PostJsonAwaitable::PreSerializedTag{},
        *m_client,
        std::move(serialized_request),
        force_timeout);
}

bool details::JsonOpAwaitableBase::await_ready() const noexcept
{
    return !m_post_awaitable.has_value() || m_post_awaitable->await_ready();
}

std::expected<std::string, EtcdError> details::JsonOpAwaitableBase::resume_post()
{
    return m_client->resume_post_or_current(
        m_post_awaitable.has_value() ? &*m_post_awaitable : nullptr);
}

details::PutAwaitable::PutAwaitable(AsyncEtcdClient& client,
                                   std::string_view key,
                                   std::string_view value,
                                   std::optional<int64_t> lease_id)
    : JsonOpAwaitableBase(client)
{
    try {
        m_client->reset_last_operation();
        if (fail_if_disconnected()) {
            return;
        }
        if (m_client->needs_password_auth_flow()) {
            auto body = build_put_request_body(key, value, lease_id);
            if (!body.has_value()) {
                m_client->set_error(body.error());
                return;
            }
            start_post("/kv/put", std::move(body.value()));
            return;
        }

        std::string serialized;
        auto built = serialize_put_http_request(
            serialized,
            m_client->m_api_prefix,
            m_client->m_host_header,
            m_client->m_network_config.keepalive,
            m_client->static_auth_token_view(),
            key,
            value,
            lease_id);
        if (!built.has_value()) {
            m_client->set_error(built.error());
            return;
        }
        start_preserialized_post(std::move(serialized));
    } catch (const std::exception& ex) {
        m_client->set_error(make_internal_exception_error("put awaitable init exception", ex));
    } catch (...) {
        m_client->set_error(EtcdError(EtcdErrorType::kInternal));
    }
}

bool details::PutAwaitable::await_ready() const noexcept
{
    return JsonOpAwaitableBase::await_ready();
}

EtcdBoolResult details::PutAwaitable::await_resume()
{
    try {
        auto response_body = resume_post();
        if (!response_body.has_value()) {
            return std::unexpected(response_body.error());
        }

        auto put_result = parse_put_response(response_body.value());
        if (!put_result.has_value()) {
            ++m_client->m_stats.request_failures;
            m_client->set_error(put_result.error());
            return std::unexpected(put_result.error());
        }

        return true;
    } catch (const std::exception& ex) {
        ++m_client->m_stats.request_failures;
        EtcdError err = make_internal_exception_error("put await_resume exception", ex);
        m_client->set_error(err);
        return std::unexpected(std::move(err));
    } catch (...) {
        ++m_client->m_stats.request_failures;
        EtcdError err(EtcdErrorType::kInternal);
        m_client->set_error(err);
        return std::unexpected(std::move(err));
    }
}

details::ConnectAwaitable::SharedState::SharedState(AsyncEtcdClient& owner)
    : client(&owner)
{
    client->reset_last_operation();
    if (client->m_scheduler == nullptr) {
        EtcdError error(EtcdErrorType::kInternal, "IOScheduler is null");
        client->set_error(error);
        ETCD_LOG_ERROR("[async] [connect]", "scheduler is null endpoint={}",
                       client->m_config.endpoint);
        result = std::unexpected(error);
        return;
    }

    if (client->m_connected && client->m_socket != nullptr && client->m_http_session != nullptr) {
        ETCD_LOG_DEBUG("[async] [connect]", "already connected endpoint={}",
                       client->m_config.endpoint);
        result = true;
        return;
    }

    if (!client->m_endpoint_valid || !client->m_server_host.has_value()) {
        const std::string message = client->m_endpoint_error.empty()
            ? "invalid endpoint"
            : client->m_endpoint_error;
        EtcdError error(EtcdErrorType::kInvalidEndpoint, message);
        client->set_error(error);
        ETCD_LOG_ERROR("[async] [connect]", "invalid endpoint endpoint={} error={}",
                       client->m_config.endpoint,
                       error.message());
        result = std::unexpected(error);
        return;
    }

    client->retire_client_socket();
    client->m_socket.reset(new (std::nothrow) galay::async::AsyncTcpSocket(client->m_ip_type));
    if (!client->m_socket || client->m_socket->handle().fd < 0) {
        EtcdError error(EtcdErrorType::kConnection, "Failed to create TCP socket");
        client->set_error(error);
        ETCD_LOG_ERROR("[async] [connect]", "prepare connect failed endpoint={} error={}",
                       client->m_config.endpoint,
                       error.message());
        client->retire_client_socket();
        result = std::unexpected(error);
        return;
    }

    auto nonblock_result = client->m_socket->option().handle_non_block();
    if (!nonblock_result.has_value()) {
        EtcdError error = map_kernel_io_error(nonblock_result.error(), EtcdErrorType::kConnection);
        client->set_error(error);
        ETCD_LOG_ERROR("[async] [connect]", "set nonblocking failed endpoint={} error={}",
                       client->m_config.endpoint,
                       error.message());
        client->retire_client_socket();
        result = std::unexpected(error);
        return;
    }

    if (client->m_network_config.tcp_no_delay) {
        auto nodelay_result = client->m_socket->option().handle_tcp_no_delay();
        if (!nodelay_result.has_value()) {
            EtcdError error = map_kernel_io_error(nodelay_result.error(), EtcdErrorType::kConnection);
            client->set_error(error);
            ETCD_LOG_ERROR("[async] [connect]", "set TCP_NODELAY failed endpoint={} error={}",
                           client->m_config.endpoint,
                           error.message());
            client->retire_client_socket();
            result = std::unexpected(error);
            return;
        }
    }

    host = client->m_server_host.value();
    phase = Phase::Connect;
    ETCD_LOG_INFO("[async] [connect]", "connecting endpoint={}",
                  client->m_config.endpoint);
}

details::ConnectAwaitable::Machine::Machine(SharedState state)
    : m_state(std::move(state))
{
}

galay::kernel::MachineAction<details::ConnectAwaitable::Result>
details::ConnectAwaitable::Machine::advance()
{
    if (m_state.result.has_value()) {
        return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
    }

    if (m_state.phase == Phase::Connect) {
        return galay::kernel::MachineAction<result_type>::wait_connect(m_state.host);
    }

    m_state.result = m_state.client->current_bool_result();
    return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
}

void details::ConnectAwaitable::Machine::on_connect(
    std::expected<void, galay::kernel::IOError> result)
{
    if (!result.has_value()) {
        EtcdError error = map_kernel_io_error(result.error());
        m_state.client->set_error(error);
        ETCD_LOG_ERROR("[async] [connect]", "connect failed endpoint={} error={}",
                       m_state.client->m_config.endpoint,
                       error.message());
        m_state.client->retire_client_socket();
        m_state.result = std::unexpected(error);
        m_state.phase = Phase::Done;
        return;
    }

    m_state.client->m_http_session.reset(
        new (std::nothrow) galay::http::HttpSession(
            *m_state.client->m_socket,
            m_state.client->m_network_config.buffer_size));
    if (!m_state.client->m_http_session) {
        EtcdError error(EtcdErrorType::kInternal, "create http session failed: out of memory");
        m_state.client->set_error(error);
        ETCD_LOG_ERROR("[async] [connect]", "create http session failed endpoint={} error={}",
                       m_state.client->m_config.endpoint,
                       error.message());
        m_state.client->retire_client_socket();
        m_state.result = std::unexpected(error);
        m_state.phase = Phase::Done;
        return;
    }
    (void)m_state.client->ensure_watch_alive_gate();
    m_state.client->m_connected = true;
    m_state.result = true;
    ETCD_LOG_INFO("[async] [connect]", "connected endpoint={}",
                  m_state.client->m_config.endpoint);

    m_state.phase = Phase::Done;
}

void details::ConnectAwaitable::Machine::on_read(
    std::expected<size_t, galay::kernel::IOError>)
{
}

void details::ConnectAwaitable::Machine::on_write(
    std::expected<size_t, galay::kernel::IOError>)
{
}

details::ConnectAwaitable::InnerAwaitable
details::ConnectAwaitable::build_inner(AsyncEtcdClient& client)
{
    SharedState state(client);
    auto* controller =
        client.m_socket != nullptr ? client.m_socket->controller() : &invalid_controller();
    return galay::kernel::AwaitableBuilder<Result>::from_state_machine(
               controller,
               Machine(std::move(state)))
        .build();
}

details::ConnectAwaitable::ConnectAwaitable(AsyncEtcdClient& client)
    : m_client(&client)
{
    try {
        if (client.m_scheduler != nullptr &&
            client.m_endpoint_valid &&
            !(client.m_connected && client.m_socket != nullptr && client.m_http_session != nullptr) &&
            (!client.m_server_host.has_value() ||
             client.needs_password_auth_flow() ||
             client.m_network_config.is_request_timeout_enabled())) {
            m_use_async_flow = true;
            return;
        }
        m_inner.emplace(build_inner(client));
    } catch (const std::exception& ex) {
        m_use_async_flow = false;
        m_inner.reset();
        client.set_error(make_internal_exception_error("connect awaitable init exception", ex));
    } catch (...) {
        m_use_async_flow = false;
        m_inner.reset();
        client.set_error(EtcdError(EtcdErrorType::kInternal));
    }
}

details::ConnectAwaitable::ConnectAwaitable(ConnectAwaitable&& other) noexcept
    : m_client(std::exchange(other.m_client, nullptr))
    , m_inner(std::move(other.m_inner))
    , m_async_state(std::move(other.m_async_state))
    , m_async_waiter(std::move(other.m_async_waiter))
    , m_use_async_flow(std::exchange(other.m_use_async_flow, false))
{
}

details::ConnectAwaitable&
details::ConnectAwaitable::operator=(ConnectAwaitable&& other) noexcept
{
    if (this != &other) {
        cancel_async_state();
        m_client = std::exchange(other.m_client, nullptr);
        m_inner = std::move(other.m_inner);
        m_async_state = std::move(other.m_async_state);
        m_async_waiter = std::move(other.m_async_waiter);
        m_use_async_flow = std::exchange(other.m_use_async_flow, false);
    }
    return *this;
}

details::ConnectAwaitable::~ConnectAwaitable() noexcept
{
    cancel_async_state();
}

void details::ConnectAwaitable::cancel_async_state() noexcept
{
    m_async_waiter.reset();
    cancel_async_wait_state(m_async_state);
}

bool details::ConnectAwaitable::await_ready() noexcept
{
    if (m_use_async_flow) {
        return false;
    }
    if (!m_inner.has_value()) {
        return true;
    }
    return m_inner->await_ready();
}

EtcdBoolResult details::ConnectAwaitable::await_resume()
{
    try {
    if (m_use_async_flow) {
        if (!m_async_waiter.has_value() || m_async_state == nullptr) {
            if (m_client != nullptr && !m_client->m_last_error.is_ok()) {
                return std::unexpected(m_client->m_last_error);
            }
            return std::unexpected(
                EtcdError(EtcdErrorType::kInternal, "failed to start async connect flow"));
        }
        auto state = std::move(m_async_state);
        auto waited = m_async_waiter->await_resume();
        m_async_waiter.reset();

        std::optional<galay::kernel::Host> resolved_host;
        galay::kernel::IPType ip_type = galay::kernel::IPType::IPV4;
        std::unique_ptr<galay::async::AsyncTcpSocket> connected_sock;
        std::unique_ptr<galay::http::HttpSession> connected_sess;
        std::optional<EtcdError> state_err;
        {
            SpinFlagGuard guard(state->state_lock);
            resolved_host = state->resolved_host;
            ip_type = state->ip_type;
            connected_sock = std::move(state->socket);
            connected_sess = std::move(state->http_session);
            state_err = std::move(state->error);
        }

        if (!waited.has_value()) {
            connected_sess.reset();
            if (connected_sock != nullptr) {
                retire_etcd_socket_safely(state->scheduler, std::move(connected_sock));
            }
            EtcdError err = map_kernel_io_error(waited.error());
            if (m_client != nullptr) {
                m_client->set_error(err);
            }
            return std::unexpected(std::move(err));
        }

        if (!waited->has_value() || connected_sock == nullptr || connected_sess == nullptr) {
            connected_sess.reset();
            if (connected_sock != nullptr) {
                retire_etcd_socket_safely(state->scheduler, std::move(connected_sock));
            }
            EtcdError err = !waited->has_value()
                ? waited->error()
                : state_err.value_or(EtcdError(EtcdErrorType::kConnection, "async connect incomplete"));
            if (m_client != nullptr) {
                m_client->set_error(err);
            }
            return std::unexpected(std::move(err));
        }

        bool adopted = false;
        if (m_client != nullptr) {
            auto& registry = *m_client->m_watch_registry;
            SpinFlagGuard lock(registry.lock);
            if (state->worker.close_generation == registry.close_generation) {
                if (resolved_host.has_value()) {
                    m_client->m_server_host = *resolved_host;
                    m_client->m_ip_type = ip_type;
                }
                m_client->m_socket.swap(connected_sock);
                m_client->m_http_session.swap(connected_sess);
                m_client->m_connected = true;
                adopted = true;
            }
        }
        connected_sess.reset();
        if (connected_sock != nullptr) {
            retire_etcd_socket_safely(state->scheduler, std::move(connected_sock));
        }
        if (!adopted) {
            return std::unexpected(EtcdError(EtcdErrorType::kNotConnected, "client closed during connect"));
        }
        return std::move(*waited);
    }
    if (!m_inner.has_value()) {
        if (m_client != nullptr && !m_client->m_last_error.is_ok()) {
            return std::unexpected(m_client->m_last_error);
        }
        return std::unexpected(EtcdError(EtcdErrorType::kInternal, "connect awaitable not initialized"));
    }
    return m_inner->await_resume();
    } catch (const std::exception& ex) {
        EtcdError err = make_internal_exception_error("connect await_resume exception", ex);
        if (m_client != nullptr) {
            m_client->set_error(err);
        }
        return std::unexpected(std::move(err));
    } catch (...) {
        EtcdError err(EtcdErrorType::kInternal);
        if (m_client != nullptr) {
            m_client->set_error(err);
        }
        return std::unexpected(std::move(err));
    }
}

details::CloseAwaitable::CloseAwaitable(AsyncEtcdClient& client)
    : IoAwaitableBase(client)
{
}

bool details::CloseAwaitable::await_ready() const noexcept
{
    auto& registry = *m_client->m_watch_registry;
    SpinFlagGuard lock(registry.lock);
    if (!registry.active_drain.expired() || m_client->m_connected || m_client->m_socket) {
        return false;
    }
    registry.prune_exited_locked();
    if (!registry.workers.empty()) {
        return false;
    }
    // Workers may exit before their caller resumes to adopt the socket.
    ++registry.close_generation;
    return true;
}

void details::CloseAwaitable::prepare_close(
    const galay::kernel::TaskState* caller, bool on_owner_scheduler)
{
    try {
        auto& registry = *m_client->m_watch_registry;
        SpinFlagGuard lock(registry.lock);
        if (!registry.active_drain.expired()) {
            m_phase = Phase::kRejected;
            return;
        }
        registry.prune_exited_locked();
        if (!registry.workers.empty() && caller != nullptr) {
            const auto root_id = caller->await_root_id();
            for (const auto& worker : registry.workers) {
                if (worker->handler_root_id == root_id) {
                    m_phase = Phase::kRejected;
                    return;
                }
            }
        }
        ++registry.close_generation;
        m_phase = Phase::kClosing;
        m_client->reset_last_operation();
        registry.watch_alive->store(false, std::memory_order_seq_cst);
        if (on_owner_scheduler && registry.workers.empty()) {
            m_client->m_http_session.reset();
            m_client->m_connected = false;
            if (auto socket = std::move(m_client->m_socket)) {
                start_io(socket->close());
            }
            return;
        }
        m_drain_state = std::make_shared<EtcdWatchDrainState>();
        m_drain_state->remaining.store(1, std::memory_order_relaxed);
        registry.active_drain = m_drain_state;
    } catch (const std::exception& ex) {
        m_drain_state.reset();
        m_phase = Phase::kClosing;
        m_client->set_error(make_internal_exception_error("prepare close exception", ex));
    } catch (...) {
        m_drain_state.reset();
        m_phase = Phase::kClosing;
        m_client->set_error(EtcdError(EtcdErrorType::kInternal));
    }
}

EtcdBoolResult details::CloseAwaitable::await_resume()
{
    try {
    if (m_phase == Phase::kRejected) {
        return std::unexpected(EtcdError(
            EtcdErrorType::kInvalidParam, "close is already draining or called from its watch handler"));
    }
    if (m_phase == Phase::kIdle) {
        m_client->reset_last_operation();
        return true;
    }

    EtcdBoolResult result = true;
    if (m_drain_await.has_value()) {
        auto drain_res = m_drain_await->await_resume();
        if (!drain_res.has_value()) {
            EtcdError error(EtcdErrorType::kInternal, drain_res.error().message());
            m_client->set_error(error);
            result = std::unexpected(error);
        } else if (m_drain_state != nullptr) {
            SpinFlagGuard err_guard(m_drain_state->error_lock);
            if (m_drain_state->close_error.has_value()) {
                m_client->set_error(*m_drain_state->close_error);
                result = std::unexpected(*m_drain_state->close_error);
            }
        }
    } else {
        auto& io_awaitable = awaitable();
        if (io_awaitable.has_value()) {
            auto close_result = io_awaitable->await_resume();
            if (!close_result.has_value()) {
                EtcdError error = map_kernel_io_error(close_result.error());
                m_client->set_error(error);
                ETCD_LOG_ERROR("[async] [close]", "close failed endpoint={} error={}",
                               m_client->m_config.endpoint,
                               error.message());
                result = std::unexpected(error);
            }
        } else {
            result = m_client->current_bool_result();
        }
    }

    m_client->stop_watch_workers();
    m_client->retire_client_socket();
    if (m_drain_state) {
        auto& registry = *m_client->m_watch_registry;
        SpinFlagGuard lock(registry.lock);
        registry.active_drain.reset();
    }
    ETCD_LOG_INFO("[async] [close]", "closed endpoint={}", m_client->m_config.endpoint);
    return result;
    } catch (const std::exception& ex) {
        EtcdError err = make_internal_exception_error("close await_resume exception", ex);
        m_client->set_error(err);
        return std::unexpected(std::move(err));
    } catch (...) {
        EtcdError err(EtcdErrorType::kInternal);
        m_client->set_error(err);
        return std::unexpected(std::move(err));
    }
}

details::GetAwaitable::GetAwaitable(AsyncEtcdClient& client,
                                   std::string_view key,
                                   bool prefix,
                                   std::optional<int64_t> limit)
    : JsonOpAwaitableBase(client)
{
    try {
        m_client->reset_last_operation();
        if (fail_if_disconnected()) {
            return;
        }
        if (m_client->needs_password_auth_flow()) {
            auto body = build_get_request_body(key, prefix, limit);
            if (!body.has_value()) {
                m_client->set_error(body.error());
                return;
            }
            start_post("/kv/range", std::move(body.value()));
            return;
        }

        std::string serialized;
        auto built = serialize_get_http_request(
            serialized,
            m_client->m_api_prefix,
            m_client->m_host_header,
            m_client->m_network_config.keepalive,
            m_client->static_auth_token_view(),
            key,
            prefix,
            limit);
        if (!built.has_value()) {
            m_client->set_error(built.error());
            return;
        }
        start_preserialized_post(std::move(serialized));
    } catch (const std::exception& ex) {
        m_client->set_error(make_internal_exception_error("get awaitable init exception", ex));
    } catch (...) {
        m_client->set_error(EtcdError(EtcdErrorType::kInternal));
    }
}

bool details::GetAwaitable::await_ready() const noexcept
{
    return JsonOpAwaitableBase::await_ready();
}

EtcdGetResult details::GetAwaitable::await_resume()
{
    try {
        auto response_body = resume_post();
        if (!response_body.has_value()) {
            return std::unexpected(response_body.error());
        }

        auto kvs_result = parse_get_response_kvs(response_body.value());
        if (!kvs_result.has_value()) {
            ++m_client->m_stats.request_failures;
            m_client->set_error(kvs_result.error());
            return std::unexpected(kvs_result.error());
        }

        return std::move(kvs_result.value());
    } catch (const std::exception& ex) {
        ++m_client->m_stats.request_failures;
        EtcdError err = make_internal_exception_error("get await_resume exception", ex);
        m_client->set_error(err);
        return std::unexpected(std::move(err));
    } catch (...) {
        ++m_client->m_stats.request_failures;
        EtcdError err(EtcdErrorType::kInternal);
        m_client->set_error(err);
        return std::unexpected(std::move(err));
    }
}

details::DeleteAwaitable::DeleteAwaitable(AsyncEtcdClient& client,
                                         std::string_view key,
                                         bool prefix)
    : JsonOpAwaitableBase(client)
{
    try {
        m_client->reset_last_operation();
        if (fail_if_disconnected()) {
            return;
        }
        if (m_client->needs_password_auth_flow()) {
            auto body = build_delete_request_body(key, prefix);
            if (!body.has_value()) {
                m_client->set_error(body.error());
                return;
            }
            start_post("/kv/deleterange", std::move(body.value()));
            return;
        }

        std::string serialized;
        auto built = serialize_delete_http_request(
            serialized,
            m_client->m_api_prefix,
            m_client->m_host_header,
            m_client->m_network_config.keepalive,
            m_client->static_auth_token_view(),
            key,
            prefix);
        if (!built.has_value()) {
            m_client->set_error(built.error());
            return;
        }
        start_preserialized_post(std::move(serialized));
    } catch (const std::exception& ex) {
        m_client->set_error(make_internal_exception_error("delete awaitable init exception", ex));
    } catch (...) {
        m_client->set_error(EtcdError(EtcdErrorType::kInternal));
    }
}

bool details::DeleteAwaitable::await_ready() const noexcept
{
    return JsonOpAwaitableBase::await_ready();
}

EtcdDeleteResult details::DeleteAwaitable::await_resume()
{
    try {
        auto response_body = resume_post();
        if (!response_body.has_value()) {
            return std::unexpected(response_body.error());
        }

        auto deleted_result = parse_delete_response_deleted_count(response_body.value());
        if (!deleted_result.has_value()) {
            ++m_client->m_stats.request_failures;
            m_client->set_error(deleted_result.error());
            return std::unexpected(deleted_result.error());
        }
        return deleted_result.value();
    } catch (const std::exception& ex) {
        ++m_client->m_stats.request_failures;
        EtcdError err = make_internal_exception_error("delete await_resume exception", ex);
        m_client->set_error(err);
        return std::unexpected(std::move(err));
    } catch (...) {
        ++m_client->m_stats.request_failures;
        EtcdError err(EtcdErrorType::kInternal);
        m_client->set_error(err);
        return std::unexpected(std::move(err));
    }
}

details::GrantLeaseAwaitable::GrantLeaseAwaitable(
    AsyncEtcdClient& client,
    int64_t ttl_seconds)
    : JsonOpAwaitableBase(client)
{
    try {
        m_client->reset_last_operation();
        if (fail_if_disconnected()) {
            return;
        }
        if (m_client->needs_password_auth_flow()) {
            auto body = build_lease_grant_request_body(ttl_seconds);
            if (!body.has_value()) {
                m_client->set_error(body.error());
                return;
            }
            start_post("/lease/grant", std::move(body.value()));
            return;
        }

        std::string serialized;
        auto built = serialize_lease_grant_http_request(
            serialized,
            m_client->m_api_prefix,
            m_client->m_host_header,
            m_client->m_network_config.keepalive,
            m_client->static_auth_token_view(),
            ttl_seconds);
        if (!built.has_value()) {
            m_client->set_error(built.error());
            return;
        }
        start_preserialized_post(std::move(serialized));
    } catch (const std::exception& ex) {
        m_client->set_error(make_internal_exception_error("grant_lease awaitable init exception", ex));
    } catch (...) {
        m_client->set_error(EtcdError(EtcdErrorType::kInternal));
    }
}

bool details::GrantLeaseAwaitable::await_ready() const noexcept
{
    return JsonOpAwaitableBase::await_ready();
}

EtcdLeaseGrantResult details::GrantLeaseAwaitable::await_resume()
{
    try {
        auto response_body = resume_post();
        if (!response_body.has_value()) {
            return std::unexpected(response_body.error());
        }

        auto lease_result = parse_lease_grant_response_id(response_body.value());
        if (!lease_result.has_value()) {
            ++m_client->m_stats.request_failures;
            m_client->set_error(lease_result.error());
            return std::unexpected(lease_result.error());
        }
        return lease_result.value();
    } catch (const std::exception& ex) {
        ++m_client->m_stats.request_failures;
        EtcdError err = make_internal_exception_error("grant_lease await_resume exception", ex);
        m_client->set_error(err);
        return std::unexpected(std::move(err));
    } catch (...) {
        ++m_client->m_stats.request_failures;
        EtcdError err(EtcdErrorType::kInternal);
        m_client->set_error(err);
        return std::unexpected(std::move(err));
    }
}

details::KeepAliveAwaitable::KeepAliveAwaitable(
    AsyncEtcdClient& client,
    int64_t lease_id)
    : JsonOpAwaitableBase(client)
    , m_lease_id(lease_id)
{
    try {
        m_client->reset_last_operation();
        if (fail_if_disconnected()) {
            return;
        }
        std::optional<std::chrono::milliseconds> timeout = std::nullopt;
        if (!m_client->m_network_config.is_request_timeout_enabled()) {
            timeout = std::chrono::seconds(5);
        }

        if (m_client->needs_password_auth_flow()) {
            auto body = build_lease_keep_alive_request_body(m_lease_id);
            if (!body.has_value()) {
                m_client->set_error(body.error());
                return;
            }
            start_post("/lease/keepalive", std::move(body.value()), timeout);
            return;
        }

        std::string serialized;
        auto built = serialize_lease_id_http_request(
            serialized,
            m_client->m_api_prefix,
            "lease/keepalive",
            m_client->m_host_header,
            m_client->m_network_config.keepalive,
            m_client->static_auth_token_view(),
            m_lease_id);
        if (!built.has_value()) {
            m_client->set_error(built.error());
            return;
        }
        start_preserialized_post(std::move(serialized), timeout);
    } catch (const std::exception& ex) {
        m_client->set_error(make_internal_exception_error("keepalive awaitable init exception", ex));
    } catch (...) {
        m_client->set_error(EtcdError(EtcdErrorType::kInternal));
    }
}

bool details::KeepAliveAwaitable::await_ready() const noexcept
{
    return JsonOpAwaitableBase::await_ready();
}

EtcdLeaseGrantResult details::KeepAliveAwaitable::await_resume()
{
    try {
        auto response_body = resume_post();
        if (!response_body.has_value()) {
            ++m_client->m_stats.lease_keepalive_failures;
            return std::unexpected(response_body.error());
        }

        auto keepalive_result = parse_lease_keep_alive_response_id(response_body.value(), m_lease_id);
        if (!keepalive_result.has_value()) {
            ++m_client->m_stats.request_failures;
            ++m_client->m_stats.lease_keepalive_failures;
            m_client->set_error(keepalive_result.error());
            return std::unexpected(keepalive_result.error());
        }

        ++m_client->m_stats.lease_keepalive_successes;
        return keepalive_result.value();
    } catch (const std::exception& ex) {
        ++m_client->m_stats.request_failures;
        ++m_client->m_stats.lease_keepalive_failures;
        EtcdError err = make_internal_exception_error("keepalive await_resume exception", ex);
        m_client->set_error(err);
        return std::unexpected(std::move(err));
    } catch (...) {
        ++m_client->m_stats.request_failures;
        ++m_client->m_stats.lease_keepalive_failures;
        EtcdError err(EtcdErrorType::kInternal);
        m_client->set_error(err);
        return std::unexpected(std::move(err));
    }
}

details::RevokeLeaseAwaitable::RevokeLeaseAwaitable(
    AsyncEtcdClient& client,
    int64_t lease_id)
    : JsonOpAwaitableBase(client)
{
    try {
        m_client->reset_last_operation();
        if (fail_if_disconnected()) {
            return;
        }
        if (m_client->needs_password_auth_flow()) {
            auto body = build_lease_revoke_request_body(lease_id);
            if (!body.has_value()) {
                m_client->set_error(body.error());
                return;
            }
            start_post("/lease/revoke", std::move(body.value()));
            return;
        }

        std::string serialized;
        auto built = serialize_lease_id_http_request(
            serialized,
            m_client->m_api_prefix,
            "lease/revoke",
            m_client->m_host_header,
            m_client->m_network_config.keepalive,
            m_client->static_auth_token_view(),
            lease_id);
        if (!built.has_value()) {
            m_client->set_error(built.error());
            return;
        }
        start_preserialized_post(std::move(serialized));
    } catch (const std::exception& ex) {
        m_client->set_error(make_internal_exception_error("revoke_lease awaitable init exception", ex));
    } catch (...) {
        m_client->set_error(EtcdError(EtcdErrorType::kInternal));
    }
}

bool details::RevokeLeaseAwaitable::await_ready() const noexcept
{
    return JsonOpAwaitableBase::await_ready();
}

EtcdBoolResult details::RevokeLeaseAwaitable::await_resume()
{
    try {
        auto response_body = resume_post();
        if (!response_body.has_value()) {
            return std::unexpected(response_body.error());
        }

        auto revoke_result = parse_lease_revoke_response(response_body.value());
        if (!revoke_result.has_value()) {
            ++m_client->m_stats.request_failures;
            m_client->set_error(revoke_result.error());
            return std::unexpected(revoke_result.error());
        }

        return true;
    } catch (const std::exception& ex) {
        ++m_client->m_stats.request_failures;
        EtcdError err = make_internal_exception_error("revoke_lease await_resume exception", ex);
        m_client->set_error(err);
        return std::unexpected(std::move(err));
    } catch (...) {
        ++m_client->m_stats.request_failures;
        EtcdError err(EtcdErrorType::kInternal);
        m_client->set_error(err);
        return std::unexpected(std::move(err));
    }
}

details::PipelineAwaitable::PipelineAwaitable(AsyncEtcdClient& client,
                                              std::span<const PipelineOp> operations)
    : JsonOpAwaitableBase(client)
{
    try {
        m_client->reset_last_operation();
        if (fail_if_disconnected()) {
            return;
        }
        m_operation_types.reserve(operations.size());
        for (const auto& op : operations) {
            m_operation_types.push_back(op.type);
        }

        if (m_client->needs_password_auth_flow()) {
            auto body = build_txn_body(operations);
            if (!body.has_value()) {
                m_client->set_error(body.error());
                return;
            }
            start_post("/kv/txn", std::move(body.value()));
            return;
        }

        std::string serialized;
        auto built = serialize_txn_http_request(
            serialized,
            m_client->m_api_prefix,
            m_client->m_host_header,
            m_client->m_network_config.keepalive,
            m_client->static_auth_token_view(),
            operations);
        if (!built.has_value()) {
            m_client->set_error(built.error());
            return;
        }
        start_preserialized_post(std::move(serialized));
    } catch (const std::exception& ex) {
        m_client->set_error(make_internal_exception_error("pipeline awaitable init exception", ex));
    } catch (...) {
        m_client->set_error(EtcdError(EtcdErrorType::kInternal));
    }
}

details::PipelineAwaitable::PipelineAwaitable(AsyncEtcdClient& client,
                                              std::vector<PipelineOp> operations)
    : PipelineAwaitable(client, std::span<const PipelineOp>(operations.data(), operations.size()))
{
}

bool details::PipelineAwaitable::await_ready() const noexcept
{
    return JsonOpAwaitableBase::await_ready();
}

EtcdPipelineResult details::PipelineAwaitable::await_resume()
{
    try {
        auto response_body = resume_post();
        if (!response_body.has_value()) {
            return std::unexpected(response_body.error());
        }

        auto pipeline_results = parse_pipeline_txn_response(
            response_body.value(),
            std::span<const PipelineOpType>(m_operation_types.data(), m_operation_types.size()));
        if (!pipeline_results.has_value()) {
            ++m_client->m_stats.request_failures;
            m_client->set_error(pipeline_results.error());
            return std::unexpected(pipeline_results.error());
        }

        return std::move(pipeline_results.value());
    } catch (const std::exception& ex) {
        ++m_client->m_stats.request_failures;
        EtcdError err = make_internal_exception_error("pipeline await_resume exception", ex);
        m_client->set_error(err);
        return std::unexpected(std::move(err));
    } catch (...) {
        ++m_client->m_stats.request_failures;
        EtcdError err(EtcdErrorType::kInternal);
        m_client->set_error(err);
        return std::unexpected(std::move(err));
    }
}
