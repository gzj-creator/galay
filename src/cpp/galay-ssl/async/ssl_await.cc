#include "ssl_await.h"
#include "ssl_socket.h"
#include "../common/ssl_log.h"
#include <algorithm>
#include <limits>
#include <new>
#include <string_view>

namespace galay::ssl
{

namespace {

constexpr size_t kCipherBufSize = 16384;

struct CipherReadPool {
    static constexpr size_t kMaxCached = 128;
    std::unique_ptr<char[]> slots[kMaxCached]{};
    size_t count = 0;

    std::unique_ptr<char[]> acquire() noexcept
    {
        if (count > 0) {
            return std::move(slots[--count]);
        }
        return std::unique_ptr<char[]>(new (std::nothrow) char[kCipherBufSize]);
    }

    void release(std::unique_ptr<char[]> buf) noexcept
    {
        if (!buf) {
            return;
        }
        if (count < kMaxCached) {
            slots[count++] = std::move(buf);
        }
    }
};

thread_local CipherReadPool t_cipher_read_pool;
#ifndef USE_IOURING
// epoll/kqueue 后端在可读就绪回调（handle_complete -> on_read）同一单线程栈帧内同步读取并喂给 rbio，
// 空闲挂起期间内核不持有缓冲区指针，因此每 IO 线程共享单个 16KB 密文接收缓冲即可实现连接空闲 0 字节驻留。
alignas(64) thread_local char t_ready_cipher_read_scratch[kCipherBufSize];
#endif

bool flush_pending_post_handshake_control(SslEngine& engine)
{
    SSL* raw = engine.native();
    if (raw == nullptr || engine.is_write_corrupted() ||
        SSL_get_key_update_type(raw) == SSL_KEY_UPDATE_NONE) {
        return true;
    }
    size_t written = 0;
    ERR_clear_error();
    if (SSL_write_ex(raw, "", 0, &written) == 1) {
        return true;
    }
    const int err = SSL_get_error(raw, 0);
    if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
        ERR_clear_error();
        return true;
    }
    return false;
}

} // namespace

SslOperationDriver::SslOperationDriver(SslSocket* socket)
    : m_socket(socket)
    , m_recv_context(nullptr, 0)
    , m_send_context(nullptr, 0)
{}

SslOperationDriver::~SslOperationDriver() noexcept
{
    release_read_buffer(false);
}

SslOperationDriver::SslOperationDriver(SslOperationDriver&& other) noexcept
    : m_socket(other.m_socket)
    , m_recv_context(std::move(other.m_recv_context))
    , m_send_context(std::move(other.m_send_context))
    , m_handshake(std::move(other.m_handshake))
    , m_recv(std::move(other.m_recv))
    , m_send(std::move(other.m_send))
    , m_shutdown(std::move(other.m_shutdown))
    , m_read_scratch(std::move(other.m_read_scratch))
    , m_operation(other.m_operation)
    , m_read_in_flight(other.m_read_in_flight)
{
    other.m_socket = nullptr;
    other.m_operation = OperationKind::kNone;
    other.m_read_in_flight = false;
    other.reset_contexts();
}

SslOperationDriver& SslOperationDriver::operator=(SslOperationDriver&& other) noexcept
{
    if (this != &other) {
        release_read_buffer(false);
        m_socket = other.m_socket;
        m_recv_context = std::move(other.m_recv_context);
        m_send_context = std::move(other.m_send_context);
        m_handshake = std::move(other.m_handshake);
        m_recv = std::move(other.m_recv);
        m_send = std::move(other.m_send);
        m_shutdown = std::move(other.m_shutdown);
        m_read_scratch = std::move(other.m_read_scratch);
        m_operation = other.m_operation;
        m_read_in_flight = other.m_read_in_flight;

        other.m_socket = nullptr;
        other.m_operation = OperationKind::kNone;
        other.m_read_in_flight = false;
        other.reset_contexts();
    }
    return *this;
}

void SslOperationDriver::release_read_buffer(bool completed_cleanly) noexcept
{
    m_recv_context.m_buffer = nullptr;
    m_recv_context.m_length = 0;
    if (!m_read_scratch) {
        m_read_in_flight = false;
        return;
    }
    if (!completed_cleanly && m_read_in_flight && m_socket != nullptr) {
        m_socket->m_retired_read_buffer = std::move(m_read_scratch);
    } else {
        t_cipher_read_pool.release(std::move(m_read_scratch));
    }
    m_read_in_flight = false;
}

void SslOperationDriver::reset_contexts()
{
    m_recv_context.m_buffer = nullptr;
    m_recv_context.m_length = 0;
    m_send_context.m_buffer = nullptr;
    m_send_context.m_length = 0;
}

void SslOperationDriver::reset_handshake_state()
{
    m_handshake = HandshakeState{};
}

void SslOperationDriver::reset_recv_state()
{
    m_recv = RecvState{};
}

void SslOperationDriver::reset_send_state()
{
    m_send = SendState{};
}

void SslOperationDriver::reset_shutdown_state()
{
    m_shutdown = ShutdownState{};
}

void SslOperationDriver::clear_operation()
{
    release_read_buffer(false);
    m_operation = OperationKind::kNone;
    reset_contexts();
}

void SslOperationDriver::clear_transient_buffers()
{
    release_read_buffer(true);
    reset_contexts();
}

bool SslOperationDriver::completed() const
{
    switch (m_operation) {
    case OperationKind::kHandshake:
        return m_handshake.result_set;
    case OperationKind::kRecv:
        return m_recv.result_set;
    case OperationKind::kSend:
        return m_send.result_set;
    case OperationKind::kShutdown:
        return m_shutdown.result_set;
    case OperationKind::kNone:
        return false;
    }
    return false;
}

std::expected<void, SslError> SslOperationDriver::take_handshake_result()
{
    auto result = m_handshake.result_set
        ? std::move(m_handshake.result)
        : std::unexpected(SslError(SslErrorCode::kHandshakeFailed));
    reset_handshake_state();
    clear_transient_buffers();
    clear_operation();
    return result;
}

std::expected<size_t, SslError> SslOperationDriver::take_recv_result()
{
    auto result = m_recv.result_set
        ? std::move(m_recv.result)
        : std::unexpected(SslError(SslErrorCode::kReadFailed));
    reset_recv_state();
    clear_transient_buffers();
    clear_operation();
    return result;
}

std::expected<size_t, SslError> SslOperationDriver::take_send_result()
{
    auto result = m_send.result_set
        ? std::move(m_send.result)
        : std::unexpected(SslError(SslErrorCode::kWriteFailed));
    reset_send_state();
    clear_transient_buffers();
    clear_operation();
    return result;
}

std::expected<void, SslError> SslOperationDriver::take_shutdown_result()
{
    auto result = m_shutdown.result_set
        ? std::move(m_shutdown.result)
        : std::expected<void, SslError>{};
    reset_shutdown_state();
    clear_transient_buffers();
    clear_operation();
    return result;
}

void SslOperationDriver::set_handshake_failure(SslError error)
{
    SSL_LOG_ERROR("[driver] [handshake]", "code={} detail={}", static_cast<uint32_t>(error.code()), error.ssl_error_string());
    m_handshake.result = std::unexpected(std::move(error));
    m_handshake.result_set = true;
    m_handshake.flush_success = false;
    m_handshake.wait_read_after_write = false;
    m_handshake.read_pending = false;
    reset_contexts();
}

void SslOperationDriver::set_recv_failure(SslError error)
{
    m_recv.result = std::unexpected(std::move(error));
    m_recv.result_set = true;
    m_recv.flush_success = false;
    reset_contexts();
}

void SslOperationDriver::set_send_failure(SslError error)
{
    m_send.result = std::unexpected(std::move(error));
    m_send.result_set = true;
    reset_contexts();
}

void SslOperationDriver::set_shutdown_success()
{
    m_shutdown.result = {};
    m_shutdown.result_set = true;
    m_shutdown.flush_success = false;
    m_shutdown.wait_read_after_write = false;
    m_shutdown.read_pending = false;
    reset_contexts();
}

void SslOperationDriver::start_handshake()
{
    clear_operation();
    reset_handshake_state();
    reset_recv_state();
    reset_send_state();
    reset_shutdown_state();
    m_operation = OperationKind::kHandshake;

    if (m_socket == nullptr || !m_socket->is_valid() || !m_socket->init_engine()) {
        SSL_LOG_ERROR("[driver] [init]", "SslEngine initialization failed");
        set_handshake_failure(SslError(SslErrorCode::kHandshakeFailed));
    }
}

void SslOperationDriver::start_recv(char* buffer, size_t length)
{
    clear_operation();
    reset_handshake_state();
    reset_recv_state();
    reset_send_state();
    reset_shutdown_state();
    m_operation = OperationKind::kRecv;
    m_recv.plain_buffer = buffer;
    m_recv.plain_length = length;

    if (m_socket == nullptr || !m_socket->is_valid() || !m_socket->m_engineInitialized) {
        set_recv_failure(SslError(SslErrorCode::kReadFailed));
        return;
    }
    if (length == 0) {
        m_recv.result = size_t{0};
        m_recv.result_set = true;
    }
}

void SslOperationDriver::start_send(const char* buffer, size_t length)
{
    clear_operation();
    reset_handshake_state();
    reset_recv_state();
    reset_send_state();
    reset_shutdown_state();
    m_operation = OperationKind::kSend;
    m_send.plain_buffer = buffer;
    m_send.plain_length = length;

    if (m_socket == nullptr || !m_socket->is_valid() || !m_socket->m_engineInitialized) {
        set_send_failure(SslError(SslErrorCode::kWriteFailed));
        return;
    }
    if (length == 0) {
        m_send.result = size_t{0};
        m_send.result_set = true;
    }
}

void SslOperationDriver::start_shutdown()
{
    clear_operation();
    reset_handshake_state();
    reset_recv_state();
    reset_send_state();
    reset_shutdown_state();
    m_operation = OperationKind::kShutdown;

    if (m_socket == nullptr || !m_socket->is_valid() || !m_socket->m_engineInitialized) {
        set_shutdown_success();
    }
}

bool SslOperationDriver::prepare_read_buffer()
{
#ifndef USE_IOURING
    m_recv_context.m_buffer = t_ready_cipher_read_scratch;
    m_recv_context.m_length = kCipherBufSize;
    m_read_in_flight = false;
    return true;
#else
    if (!m_read_scratch) {
        m_read_scratch = t_cipher_read_pool.acquire();
        if (!m_read_scratch) {
            return false;
        }
    }
    if (m_socket != nullptr) {
        m_socket->m_retired_read_buffer.reset();
    }
    m_recv_context.m_buffer = m_read_scratch.get();
    m_recv_context.m_length = kCipherBufSize;
    m_read_in_flight = true;
    return true;
#endif
}

void SslOperationDriver::mark_send_timed_out() noexcept
{
    if (m_socket != nullptr) {
        m_socket->m_engine.mark_write_corrupted();
    }
    m_send_context.m_buffer = nullptr;
    m_send_context.m_length = 0;
}

bool SslOperationDriver::prepare_write_from_pending(size_t pending, SslErrorCode error_code)
{
    (void)error_code;
    if (pending == 0 || m_socket == nullptr || m_socket->m_engine.is_write_corrupted()) {
        return false;
    }

    const std::string_view cipher_view = m_socket->m_engine.peek_encrypted_output();
    if (cipher_view.empty()) {
        return false;
    }

    m_send_context.m_buffer = cipher_view.data();
    m_send_context.m_length = cipher_view.size();
    return true;
}

SslOperationDriver::RecvPollAction SslOperationDriver::drain_recv_plaintext()
{
    if (auto deferred = m_socket->m_engine.take_deferred_read_error(); deferred.has_value()) {
        set_recv_failure(std::move(*deferred));
        return RecvPollAction::kCompleted;
    }

    auto complete_or_flush_control = [this](size_t plain_bytes) -> RecvPollAction {
        if (!flush_pending_post_handshake_control(m_socket->m_engine)) {
            if (plain_bytes == 0) {
                set_recv_failure(SslError::from_open_ssl(SslErrorCode::kReadFailed));
                return RecvPollAction::kCompleted;
            }
            m_socket->m_engine.set_deferred_read_error(
                SslError::from_open_ssl(SslErrorCode::kReadFailed));
        }
        if (!m_socket->m_engine.is_write_corrupted() &&
            m_socket->m_engine.pending_encrypted_output() > 0) {
            m_recv.result = plain_bytes;
            m_recv.flush_success = true;
            return RecvPollAction::kNeedSend;
        }
        m_recv.result = plain_bytes;
        m_recv.result_set = true;
        return RecvPollAction::kCompleted;
    };

    size_t total_read = 0;
    while (total_read < m_recv.plain_length) {
        size_t bytes_read = 0;
        const SslIOResult ssl_ret = m_socket->m_engine.read(
            m_recv.plain_buffer + total_read,
            m_recv.plain_length - total_read,
            bytes_read
        );

        if (ssl_ret == SslIOResult::Success && bytes_read > 0) {
            total_read += bytes_read;
            continue;
        }

        if (ssl_ret == SslIOResult::WantRead) {
            break;
        }

        if (ssl_ret == SslIOResult::WantWrite) {
            if (total_read > 0) {
                return complete_or_flush_control(total_read);
            }
            return RecvPollAction::kNeedSend;
        }

        if (ssl_ret == SslIOResult::ZeroReturn) {
            return complete_or_flush_control(total_read);
        }

        if (total_read > 0) {
            // Preserve the OpenSSL error for the subsequent recv() after delivering already-decrypted plaintext.
            m_socket->m_engine.set_deferred_read_error(
                SslError::from_open_ssl(SslErrorCode::kReadFailed));
            m_recv.result = total_read;
            m_recv.result_set = true;
        } else {
            set_recv_failure(SslError::from_open_ssl(SslErrorCode::kReadFailed));
        }
        return RecvPollAction::kCompleted;
    }

    if (total_read > 0) {
        return complete_or_flush_control(total_read);
    }

    if (!flush_pending_post_handshake_control(m_socket->m_engine)) {
        set_recv_failure(SslError::from_open_ssl(SslErrorCode::kReadFailed));
        return RecvPollAction::kCompleted;
    }

    return RecvPollAction::kNeedRecv;
}

bool SslOperationDriver::prepare_recv_send_chunk(size_t pending)
{
    if (m_send_context.m_length > 0) {
        return true;
    }

    if (pending == 0) {
        pending = m_socket->m_engine.pending_encrypted_output();
    }
    if (pending == 0) {
        if (m_recv.flush_success) {
            m_recv.flush_success = false;
            m_recv.result_set = true;
            return false;
        }
        set_recv_failure(SslError(SslErrorCode::kReadFailed));
        return false;
    }

    if (!prepare_write_from_pending(pending, SslErrorCode::kReadFailed)) {
        if (m_recv.flush_success) {
            m_socket->m_engine.mark_write_corrupted();
            m_recv.flush_success = false;
            m_recv.result_set = true;
            return false;
        }
        set_recv_failure(SslError(SslErrorCode::kReadFailed));
        return false;
    }
    return true;
}

bool SslOperationDriver::fill_send_chunk(size_t pending)
{
    while (true) {
        if (m_send_context.m_length > 0) {
            return true;
        }

        if (pending == 0) {
            pending = m_socket->m_engine.pending_encrypted_output();
        }
        if (pending > 0) {
            if (!prepare_write_from_pending(pending, SslErrorCode::kWriteFailed)) {
                set_send_failure(SslError(SslErrorCode::kWriteFailed));
                return false;
            }
            return true;
        }

        if (m_send.plain_offset >= m_send.plain_length) {
            m_send.result = m_send.plain_length;
            m_send.result_set = true;
            return false;
        }

        size_t bytes_written = 0;
        const SslIOResult ssl_ret = m_socket->m_engine.write(
            m_send.plain_buffer + m_send.plain_offset,
            m_send.plain_length - m_send.plain_offset,
            bytes_written
        );

        if (ssl_ret == SslIOResult::Success && bytes_written > 0) {
            m_send.plain_offset += bytes_written;
            pending = 0;
            continue;
        }

        if (ssl_ret == SslIOResult::WantRead) {
            pending = m_socket->m_engine.pending_encrypted_output();
            if (pending > 0) {
                continue;
            }
            m_send.read_pending = true;
            return false;
        }

        if (ssl_ret == SslIOResult::WantWrite) {
            pending = m_socket->m_engine.pending_encrypted_output();
            if (pending > 0) {
                continue;
            }
        }

        set_send_failure(SslError::from_open_ssl(SslErrorCode::kWriteFailed));
        return false;
    }
}

SslOperationDriver::WaitAction SslOperationDriver::poll()
{
    switch (m_operation) {
    case OperationKind::kHandshake:
        return poll_handshake();
    case OperationKind::kRecv:
        return poll_recv();
    case OperationKind::kSend:
        return poll_send();
    case OperationKind::kShutdown:
        return poll_shutdown();
    case OperationKind::kNone:
        return {};
    }
    return {};
}

SslOperationDriver::WaitAction SslOperationDriver::poll_handshake()
{
    if (m_handshake.result_set) {
        return {};
    }
    if (m_send_context.m_length > 0) {
        return {&m_send_context, WaitKind::kWrite};
    }
    if (m_handshake.read_pending) {
        if (!prepare_read_buffer()) {
            set_handshake_failure(SslError(SslErrorCode::kHandshakeFailed));
            return {};
        }
        m_handshake.read_pending = false;
        return {&m_recv_context, WaitKind::kRead};
    }

    const SslIOResult ret = m_socket->m_engine.do_handshake();
    switch (ret) {
    case SslIOResult::Success:
        {
            const size_t pending = m_socket->m_engine.pending_encrypted_output();
            if (pending > 0) {
                if (!prepare_write_from_pending(pending, SslErrorCode::kHandshakeFailed)) {
                    set_handshake_failure(SslError(SslErrorCode::kHandshakeFailed));
                    return {};
                }
                m_handshake.flush_success = true;
                return {&m_send_context, WaitKind::kWrite};
            }
        }
        m_handshake.result = {};
        m_handshake.result_set = true;
        return {};
    case SslIOResult::WantWrite:
        {
            const size_t pending = m_socket->m_engine.pending_encrypted_output();
            if (!prepare_write_from_pending(pending, SslErrorCode::kHandshakeFailed)) {
                set_handshake_failure(SslError::from_open_ssl(SslErrorCode::kHandshakeFailed));
                return {};
            }
        }
        m_handshake.flush_success = false;
        m_handshake.wait_read_after_write = false;
        return {&m_send_context, WaitKind::kWrite};
    case SslIOResult::WantRead:
        {
            const size_t pending = m_socket->m_engine.pending_encrypted_output();
            if (pending > 0) {
                if (!prepare_write_from_pending(pending, SslErrorCode::kHandshakeFailed)) {
                    set_handshake_failure(SslError::from_open_ssl(SslErrorCode::kHandshakeFailed));
                    return {};
                }
                m_handshake.wait_read_after_write = true;
                return {&m_send_context, WaitKind::kWrite};
            }
        }
        if (!prepare_read_buffer()) {
            set_handshake_failure(SslError(SslErrorCode::kHandshakeFailed));
            return {};
        }
        return {&m_recv_context, WaitKind::kRead};
    case SslIOResult::ZeroReturn:
        set_handshake_failure(SslError(SslErrorCode::kPeerClosed));
        return {};
    case SslIOResult::Syscall:
    case SslIOResult::Error:
        set_handshake_failure(SslError::from_open_ssl(SslErrorCode::kHandshakeFailed));
        return {};
    }

    set_handshake_failure(SslError(SslErrorCode::kHandshakeFailed));
    return {};
}

SslOperationDriver::WaitAction SslOperationDriver::poll_recv()
{
    if (m_recv.result_set) {
        return {};
    }
    if (m_send_context.m_length > 0) {
        return {&m_send_context, WaitKind::kWrite};
    }

    switch (drain_recv_plaintext()) {
    case RecvPollAction::kCompleted:
        return {};
    case RecvPollAction::kNeedSend:
        if (!prepare_recv_send_chunk(0)) {
            return {};
        }
        return {&m_send_context, WaitKind::kWrite};
    case RecvPollAction::kNeedRecv:
        {
            const size_t pending = m_socket->m_engine.pending_encrypted_output();
            if (pending > 0) {
                if (!prepare_recv_send_chunk(pending)) {
                    return {};
                }
                return {&m_send_context, WaitKind::kWrite};
            }
        }
        if (m_socket->m_engine.is_input_eof()) {
            set_recv_failure(SslError::from_open_ssl(SslErrorCode::kReadFailed));
            return {};
        }
        if (!prepare_read_buffer()) {
            set_recv_failure(SslError(SslErrorCode::kReadFailed));
            return {};
        }
        return {&m_recv_context, WaitKind::kRead};
    }

    set_recv_failure(SslError(SslErrorCode::kReadFailed));
    return {};
}

SslOperationDriver::WaitAction SslOperationDriver::poll_send()
{
    if (m_send.result_set) {
        return {};
    }
    if (m_send.read_pending) {
        if (!prepare_read_buffer()) {
            set_send_failure(SslError(SslErrorCode::kWriteFailed));
            return {};
        }
        m_send.read_pending = false;
        return {&m_recv_context, WaitKind::kRead};
    }
    if (m_send_context.m_length > 0) {
        return {&m_send_context, WaitKind::kWrite};
    }
    if (fill_send_chunk()) {
        return {&m_send_context, WaitKind::kWrite};
    }
    if (m_send.read_pending) {
        if (!prepare_read_buffer()) {
            set_send_failure(SslError(SslErrorCode::kWriteFailed));
            return {};
        }
        m_send.read_pending = false;
        return {&m_recv_context, WaitKind::kRead};
    }
    return {};
}

SslOperationDriver::WaitAction SslOperationDriver::poll_shutdown()
{
    if (m_shutdown.result_set) {
        return {};
    }
    if (m_send_context.m_length > 0) {
        return {&m_send_context, WaitKind::kWrite};
    }
    if (m_shutdown.read_pending) {
        if (!prepare_read_buffer()) {
            set_shutdown_success();
            return {};
        }
        m_shutdown.read_pending = false;
        return {&m_recv_context, WaitKind::kRead};
    }

    const SslIOResult ret = m_socket->m_engine.shutdown();
    switch (ret) {
    case SslIOResult::Success:
    case SslIOResult::ZeroReturn:
        {
            const size_t pending = m_socket->m_engine.pending_encrypted_output();
            if (pending > 0) {
                if (!prepare_write_from_pending(pending, SslErrorCode::kShutdownFailed)) {
                    set_shutdown_success();
                    return {};
                }
                m_shutdown.flush_success = true;
                return {&m_send_context, WaitKind::kWrite};
            }
        }
        set_shutdown_success();
        return {};
    case SslIOResult::WantWrite:
        {
            const size_t pending = m_socket->m_engine.pending_encrypted_output();
            if (!prepare_write_from_pending(pending, SslErrorCode::kShutdownFailed)) {
                ERR_clear_error();
                set_shutdown_success();
                return {};
            }
        }
        m_shutdown.wait_read_after_write = false;
        return {&m_send_context, WaitKind::kWrite};
    case SslIOResult::WantRead:
        {
            const size_t pending = m_socket->m_engine.pending_encrypted_output();
            if (pending > 0) {
                if (!prepare_write_from_pending(pending, SslErrorCode::kShutdownFailed)) {
                    ERR_clear_error();
                    set_shutdown_success();
                    return {};
                }
                m_shutdown.wait_read_after_write = true;
                return {&m_send_context, WaitKind::kWrite};
            }
        }
        if (!prepare_read_buffer()) {
            set_shutdown_success();
            return {};
        }
        return {&m_recv_context, WaitKind::kRead};
    case SslIOResult::Syscall:
    case SslIOResult::Error:
        ERR_clear_error();
        set_shutdown_success();
        return {};
    }

    ERR_clear_error();
    set_shutdown_success();
    return {};
}

void SslOperationDriver::on_read(std::expected<size_t, IOError> result)
{
    switch (m_operation) {
    case OperationKind::kHandshake:
        on_handshake_read(std::move(result));
        return;
    case OperationKind::kRecv:
        on_recv_read(std::move(result));
        return;
    case OperationKind::kSend:
        on_send_read(std::move(result));
        return;
    case OperationKind::kShutdown:
        on_shutdown_read(std::move(result));
        return;
    case OperationKind::kNone:
        release_read_buffer(true);
        set_send_failure(SslError(SslErrorCode::kWriteFailed));
        return;
    }
}

void SslOperationDriver::on_write(std::expected<size_t, IOError> result)
{
    switch (m_operation) {
    case OperationKind::kHandshake:
        on_handshake_write(std::move(result));
        return;
    case OperationKind::kRecv:
        on_recv_write(std::move(result));
        return;
    case OperationKind::kSend:
        on_send_write(std::move(result));
        return;
    case OperationKind::kShutdown:
        on_shutdown_write(std::move(result));
        return;
    case OperationKind::kNone:
        return;
    }
}

void SslOperationDriver::on_handshake_read(std::expected<size_t, IOError> result)
{
    if (!result || result.value() == 0) {
        release_read_buffer(true);
        set_handshake_failure(SslError(SslErrorCode::kHandshakeFailed));
        return;
    }

    const auto fed = m_socket->m_engine.feed_encrypted_input(m_recv_context.m_buffer, result.value());
    release_read_buffer(true);
    if (!fed || *fed == 0) {
        set_handshake_failure(SslError(SslErrorCode::kHandshakeFailed));
    }
}

void SslOperationDriver::on_handshake_write(std::expected<size_t, IOError> result)
{
    if (!result || result.value() == 0) {
        set_handshake_failure(SslError(SslErrorCode::kHandshakeFailed));
        return;
    }

    const size_t sent = result.value();
    m_send_context.m_buffer = nullptr;
    m_send_context.m_length = 0;
    m_socket->m_engine.consume_encrypted_output(sent);

    const size_t pending = m_socket->m_engine.pending_encrypted_output();
    if (pending > 0) {
        if (!prepare_write_from_pending(pending, SslErrorCode::kHandshakeFailed)) {
            set_handshake_failure(SslError(SslErrorCode::kHandshakeFailed));
        }
        return;
    }

    if (m_handshake.flush_success) {
        m_handshake.result = {};
        m_handshake.result_set = true;
        m_handshake.flush_success = false;
        return;
    }

    if (m_handshake.wait_read_after_write) {
        m_handshake.wait_read_after_write = false;
        m_handshake.read_pending = true;
    }
}

void SslOperationDriver::on_recv_read(std::expected<size_t, IOError> result)
{
    if (!result) {
        release_read_buffer(true);
        if (IOError::contains(result.error().code(), kDisconnectError)) {
            if (m_socket->m_engine.has_received_close_notify() &&
                m_socket->m_engine.pending_encrypted_input() == 0) {
                m_recv.result = size_t{0};
                m_recv.result_set = true;
            } else if (m_socket->m_engine.pending_encrypted_input() > 0) {
                set_recv_failure(SslError(SslErrorCode::kReadFailed));
            } else {
                m_socket->m_engine.mark_input_eof();
            }
        } else {
            set_recv_failure(SslError(SslErrorCode::kReadFailed));
        }
        return;
    }

    if (result.value() == 0) {
        release_read_buffer(true);
        if (m_socket->m_engine.has_received_close_notify() &&
            m_socket->m_engine.pending_encrypted_input() == 0) {
            m_recv.result = size_t{0};
            m_recv.result_set = true;
        } else if (m_socket->m_engine.pending_encrypted_input() > 0) {
            set_recv_failure(SslError(SslErrorCode::kReadFailed));
        } else {
            m_socket->m_engine.mark_input_eof();
        }
        return;
    }

    const auto fed = m_socket->m_engine.feed_encrypted_input(m_recv_context.m_buffer, result.value());
    release_read_buffer(true);
    if (!fed || *fed == 0) {
        set_recv_failure(SslError(SslErrorCode::kReadFailed));
    }
}

void SslOperationDriver::on_recv_write(std::expected<size_t, IOError> result)
{
    if (!result || result.value() == 0) {
        m_socket->m_engine.mark_write_corrupted();
        if (m_recv.flush_success) {
            m_recv.flush_success = false;
            m_recv.result_set = true;
            return;
        }
        set_recv_failure(SslError(SslErrorCode::kReadFailed));
        return;
    }

    const size_t sent = result.value();
    m_send_context.m_buffer = nullptr;
    m_send_context.m_length = 0;
    m_socket->m_engine.consume_encrypted_output(sent);

    const size_t pending = m_socket->m_engine.pending_encrypted_output();
    if (pending > 0) {
        prepare_recv_send_chunk(pending);
        return;
    }
    if (m_recv.flush_success) {
        m_recv.flush_success = false;
        m_recv.result_set = true;
    }
}

void SslOperationDriver::on_send_read(std::expected<size_t, IOError> result)
{
    if (!result || result.value() == 0) {
        release_read_buffer(true);
        set_send_failure(SslError(SslErrorCode::kWriteFailed));
        return;
    }

    const auto fed = m_socket->m_engine.feed_encrypted_input(m_recv_context.m_buffer, result.value());
    release_read_buffer(true);
    if (!fed || *fed == 0) {
        set_send_failure(SslError(SslErrorCode::kWriteFailed));
    }
}

void SslOperationDriver::on_send_write(std::expected<size_t, IOError> result)
{
    if (!result || result.value() == 0) {
        set_send_failure(SslError(SslErrorCode::kWriteFailed));
        return;
    }

    const size_t sent = result.value();
    m_send_context.m_buffer = nullptr;
    m_send_context.m_length = 0;
    m_socket->m_engine.consume_encrypted_output(sent);

    fill_send_chunk(m_socket->m_engine.pending_encrypted_output());
}

void SslOperationDriver::on_shutdown_read(std::expected<size_t, IOError> result)
{
    if (!result || result.value() == 0) {
        release_read_buffer(true);
        set_shutdown_success();
        return;
    }

    const auto fed = m_socket->m_engine.feed_encrypted_input(m_recv_context.m_buffer, result.value());
    release_read_buffer(true);
    if (!fed || *fed == 0) {
        set_shutdown_success();
    }
}

void SslOperationDriver::on_shutdown_write(std::expected<size_t, IOError> result)
{
    if (!result || result.value() == 0) {
        set_shutdown_success();
        return;
    }

    const size_t sent = result.value();
    m_send_context.m_buffer = nullptr;
    m_send_context.m_length = 0;
    m_socket->m_engine.consume_encrypted_output(sent);

    const size_t pending = m_socket->m_engine.pending_encrypted_output();
    if (pending > 0) {
        if (!prepare_write_from_pending(pending, SslErrorCode::kShutdownFailed)) {
            set_shutdown_success();
        }
        return;
    }

    if (m_shutdown.flush_success) {
        set_shutdown_success();
        return;
    }

    // Do not set read_pending here: after flushing our outbound close_notify, poll_shutdown()
    // must invoke SSL_shutdown() a second time so any already-buffered peer close_notify in
    // m_rbio completes immediately without blocking on a redundant socket read.
    m_shutdown.wait_read_after_write = false;
}

} // namespace galay::ssl
