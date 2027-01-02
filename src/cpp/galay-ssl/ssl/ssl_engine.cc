#include "ssl_engine.h"
#include "../common/ssl_log.h"
#include <algorithm>
#include <arpa/inet.h>
#include <cstring>
#include <limits>
#include <openssl/x509v3.h>

namespace galay::ssl
{

namespace {

void clear_open_ssl_error_queue_if_needed()
{
    if (ERR_peek_error() != 0) {
        ERR_clear_error();
    }
}

} // namespace

SslEngine::SslEngine(SslContext* ctx)
    : m_ssl(nullptr)
    , m_handshakeState(SslHandshakeState::NotStarted)
{
    if (ctx && ctx->is_valid()) {
        ERR_clear_error();
        m_ssl = SSL_new(ctx->native());
    }
    if (!m_ssl) {
        ERR_clear_error();
        SSL_LOG_ERROR("[engine] [create]", "SSL_new failed");
    }
}

SslEngine::~SslEngine()
{
    if (m_ssl) {
        SSL_free(m_ssl);
        m_ssl = nullptr;
    }
}

SslEngine::SslEngine(SslEngine&& other) noexcept
    : m_ssl(other.m_ssl)
    , m_rbio(other.m_rbio)
    , m_wbio(other.m_wbio)
    , m_handshakeState(other.m_handshakeState)
    , m_deferred_read_error(std::move(other.m_deferred_read_error))
    , m_input_eof(other.m_input_eof)
    , m_write_corrupted(other.m_write_corrupted)
    , m_read_corrupted(other.m_read_corrupted)
{
    other.m_ssl = nullptr;
    other.m_handshakeState = SslHandshakeState::NotStarted;
    other.m_rbio = nullptr;
    other.m_wbio = nullptr;
    other.m_deferred_read_error.reset();
    other.m_input_eof = false;
    other.m_write_corrupted = false;
    other.m_read_corrupted = false;
}

SslEngine& SslEngine::operator=(SslEngine&& other) noexcept
{
    if (this != &other) {
        if (m_ssl) {
            SSL_free(m_ssl);
        }
        m_ssl = other.m_ssl;
        m_handshakeState = other.m_handshakeState;
        m_rbio = other.m_rbio;
        m_wbio = other.m_wbio;
        m_deferred_read_error = std::move(other.m_deferred_read_error);
        m_input_eof = other.m_input_eof;
        m_write_corrupted = other.m_write_corrupted;
        m_read_corrupted = other.m_read_corrupted;
        other.m_ssl = nullptr;
        other.m_handshakeState = SslHandshakeState::NotStarted;
        other.m_rbio = nullptr;
        other.m_wbio = nullptr;
        other.m_deferred_read_error.reset();
        other.m_input_eof = false;
        other.m_write_corrupted = false;
        other.m_read_corrupted = false;
    }
    return *this;
}

std::expected<void, SslError> SslEngine::set_fd(int fd)
{
    if (!m_ssl) {
        return std::unexpected(SslError(SslErrorCode::kSslCreateFailed));
    }

    // SSL_set_fd replaces and frees any previously attached BIOs on m_ssl.
    m_rbio = nullptr;
    m_wbio = nullptr;
    m_input_eof = false;
    ERR_clear_error();
    if (SSL_set_fd(m_ssl, fd) != 1) {
        return std::unexpected(SslError::from_open_ssl(SslErrorCode::kSslSetFdFailed));
    }

    return {};
}

std::expected<void, SslError> SslEngine::init_memory_bio()
{
    if (!m_ssl) {
        return std::unexpected(SslError(SslErrorCode::kSslCreateFailed));
    }
    if (m_rbio && m_wbio) {
        return {};
    }
    if (m_rbio || m_wbio) {
        return std::unexpected(SslError(SslErrorCode::kSslCreateFailed));
    }

    ERR_clear_error();
    m_rbio = BIO_new(BIO_s_mem());
    m_wbio = BIO_new(BIO_s_mem());
    if (!m_rbio || !m_wbio) {
        ERR_clear_error();
        SSL_LOG_ERROR("[engine] [bio]", "BIO_new failed");
        if (m_rbio) BIO_free(m_rbio);
        if (m_wbio) BIO_free(m_wbio);
        m_rbio = nullptr;
        m_wbio = nullptr;
        return std::unexpected(SslError(SslErrorCode::kSslCreateFailed));
    }

    m_input_eof = false;
    // SSL_set_bio 接管 BIO 生命周期，SSL_free 时自动释放
    SSL_set_bio(m_ssl, m_rbio, m_wbio);
    return {};
}

std::expected<size_t, SslError> SslEngine::feed_encrypted_input(const char* data, size_t length)
{
    if (!m_rbio) {
        return std::unexpected(SslError(SslErrorCode::kReadFailed));
    }
    if (length > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return std::unexpected(SslError(SslErrorCode::kBufferTooLarge));
    }

    for (size_t offset = 0; offset < length;) {
        clear_open_ssl_error_queue_if_needed();
        const int written = BIO_write(m_rbio, data + offset, static_cast<int>(length - offset));
        if (written <= 0) {
            return std::unexpected(SslError::from_open_ssl(SslErrorCode::kReadFailed));
        }
        offset += static_cast<size_t>(written);
    }
    return length;
}

std::expected<size_t, SslError> SslEngine::extract_encrypted_output(char* buffer, size_t length)
{
    if (!m_wbio) {
        return std::unexpected(SslError(SslErrorCode::kWriteFailed));
    }
    if (length > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return std::unexpected(SslError(SslErrorCode::kBufferTooLarge));
    }

    clear_open_ssl_error_queue_if_needed();
    const int read = BIO_read(m_wbio, buffer, static_cast<int>(length));
    if (read < 0) {
        return std::unexpected(SslError::from_open_ssl(SslErrorCode::kWriteFailed));
    }
    return static_cast<size_t>(read);
}

size_t SslEngine::pending_encrypted_output() const
{
    if (!m_wbio) return 0;
    return BIO_ctrl_pending(m_wbio);
}

std::string_view SslEngine::peek_encrypted_output() const noexcept
{
    if (!m_wbio) {
        return {};
    }
    char* ptr = nullptr;
    const long len = BIO_get_mem_data(m_wbio, &ptr);
    if (len <= 0 || ptr == nullptr) {
        return {};
    }
    return std::string_view(ptr, static_cast<size_t>(len));
}

void SslEngine::consume_encrypted_output(size_t bytes) noexcept
{
    if (!m_wbio || bytes == 0) {
        return;
    }
    const size_t pending = BIO_ctrl_pending(m_wbio);
    if (bytes > pending) {
        return;
    }
    if (bytes == pending) {
        (void)BIO_reset(m_wbio);
        return;
    }
    const long current_offset = BIO_ctrl(m_wbio, BIO_C_FILE_TELL, 0, nullptr);
    if (current_offset >= 0 &&
        bytes <= static_cast<size_t>(std::numeric_limits<long>::max() - current_offset)) {
        const long target_offset = current_offset + static_cast<long>(bytes);
        if (BIO_ctrl(m_wbio, BIO_C_FILE_SEEK, target_offset, nullptr) >= 0) {
            return;
        }
    }
    size_t remaining = bytes;
    char scratch[4096];
    while (remaining > 0) {
        const int chunk = static_cast<int>(std::min(remaining, sizeof(scratch)));
        const int consumed = BIO_read(m_wbio, scratch, chunk);
        if (consumed <= 0) {
            break;
        }
        remaining -= static_cast<size_t>(consumed);
    }
}

size_t SslEngine::pending_encrypted_input() const noexcept
{
    if (!m_rbio) {
        return 0;
    }
    return BIO_ctrl_pending(m_rbio);
}

void SslEngine::mark_input_eof() noexcept
{
    if (!m_rbio) {
        return;
    }
    // BIO_set_mem_eof_return(0) signals real transport EOF to OpenSSL record layer.
    (void)BIO_set_mem_eof_return(m_rbio, 0);
    m_input_eof = true;
}

bool SslEngine::has_received_close_notify() const noexcept
{
    return m_ssl != nullptr && (SSL_get_shutdown(m_ssl) & SSL_RECEIVED_SHUTDOWN) != 0;
}

namespace {

std::string_view strip_ipv6_brackets(std::string_view host) noexcept
{
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
        return host.substr(1, host.size() - 2);
    }
    return host;
}

bool is_ip_literal(std::string_view host, char (&normalized_ip)[64]) noexcept
{
    const std::string_view stripped = strip_ipv6_brackets(host);
    if (stripped.empty() || stripped.size() >= sizeof(normalized_ip) ||
        stripped.find('\0') != std::string_view::npos) {
        return false;
    }
    std::memcpy(normalized_ip, stripped.data(), stripped.size());
    normalized_ip[stripped.size()] = '\0';
    unsigned char buf[16]{};
    return ::inet_pton(AF_INET, normalized_ip, buf) == 1 ||
           ::inet_pton(AF_INET6, normalized_ip, buf) == 1;
}

} // namespace

std::expected<void, SslError> SslEngine::set_sni_hostname(const std::string& hostname)
{
    if (!m_ssl) {
        return std::unexpected(SslError(SslErrorCode::kSslCreateFailed));
    }
    if (hostname.find('\0') != std::string::npos) {
        return std::unexpected(SslError(SslErrorCode::kSNISetFailed));
    }
    char normalized_ip[64]{};
    if (hostname.empty() || is_ip_literal(hostname, normalized_ip)) {
        // RFC 6066 §3 forbids literal IPv4/IPv6 addresses in TLS SNI HostName.
        return {};
    }
    clear_open_ssl_error_queue_if_needed();
    if (SSL_set_tlsext_host_name(m_ssl, hostname.c_str()) != 1) {
        return std::unexpected(SslError::from_open_ssl(SslErrorCode::kSNISetFailed));
    }
    return {};
}

std::expected<void, SslError> SslEngine::set_hostname(const std::string& hostname)
{
    if (!m_ssl) {
        return std::unexpected(SslError(SslErrorCode::kSslCreateFailed));
    }
    if (hostname.empty() || hostname.find('\0') != std::string::npos) {
        return std::unexpected(SslError(SslErrorCode::kSNISetFailed));
    }

    clear_open_ssl_error_queue_if_needed();
    char normalized_ip[64]{};
    if (is_ip_literal(hostname, normalized_ip)) {
        X509_VERIFY_PARAM* param = SSL_get0_param(m_ssl);
        if (!param || SSL_set1_host(m_ssl, nullptr) != 1 ||
            SSL_set_tlsext_host_name(m_ssl, nullptr) != 1 ||
            X509_VERIFY_PARAM_set1_ip_asc(param, normalized_ip) != 1) {
            return std::unexpected(SslError::from_open_ssl(SslErrorCode::kSNISetFailed));
        }
        return {};
    }

    if (X509_VERIFY_PARAM* param = SSL_get0_param(m_ssl)) {
        (void)X509_VERIFY_PARAM_set1_ip(param, nullptr, 0);
    }

    // 设置 SNI
    if (SSL_set_tlsext_host_name(m_ssl, hostname.c_str()) != 1) {
        return std::unexpected(SslError::from_open_ssl(SslErrorCode::kSNISetFailed));
    }

    // 设置主机名验证
    if (SSL_set1_host(m_ssl, hostname.c_str()) != 1) {
        return std::unexpected(SslError::from_open_ssl(SslErrorCode::kSNISetFailed));
    }

    return {};
}

void SslEngine::set_connect_state()
{
    if (m_ssl) {
        SSL_set_connect_state(m_ssl);
    }
}

void SslEngine::set_accept_state()
{
    if (m_ssl) {
        SSL_set_accept_state(m_ssl);
    }
}

SslIOResult SslEngine::do_handshake()
{
    if (!m_ssl) {
        return SslIOResult::Error;
    }
    if (m_write_corrupted || m_read_corrupted) {
        m_handshakeState = SslHandshakeState::Failed;
        return SslIOResult::Error;
    }

    m_handshakeState = SslHandshakeState::InProgress;

    ERR_clear_error();
    int ret = SSL_do_handshake(m_ssl);
    if (ret == 1) {
        m_handshakeState = SslHandshakeState::Completed;
        SSL_LOG_DEBUG("[handshake] [ok]", "protocol={} cipher={}", get_protocol_version(), get_cipher());
        return SslIOResult::Success;
    }

    int err = SSL_get_error(m_ssl, ret);
    SslIOResult result = ssl_error_to_result(err);

    if (result == SslIOResult::Error ||
        result == SslIOResult::Syscall ||
        result == SslIOResult::ZeroReturn) {
        m_handshakeState = SslHandshakeState::Failed;
        SSL_LOG_ERROR("[handshake] [fail]", "ssl_error={}", static_cast<int>(result));
    }

    return result;
}

SslIOResult SslEngine::read(char* buffer, size_t length, size_t& bytesRead)
{
    bytesRead = 0;
    if (!m_ssl || m_read_corrupted) {
        return SslIOResult::Error;
    }

    const int clamped_len = static_cast<int>(
        std::min(length, static_cast<size_t>(std::numeric_limits<int>::max())));
    clear_open_ssl_error_queue_if_needed();
    int ret = SSL_read(m_ssl, buffer, clamped_len);

    if (ret > 0) {
        bytesRead = static_cast<size_t>(ret);
        return SslIOResult::Success;
    }

    int err = SSL_get_error(m_ssl, ret);

    // 当 ret == 0 且 err == SSL_ERROR_ZERO_RETURN 时表示对端发送了 close_notify 正常关闭
    if (ret == 0 && err == SSL_ERROR_ZERO_RETURN) {
        return SslIOResult::ZeroReturn;
    }

    return ssl_error_to_result(err);
}

SslIOResult SslEngine::write(const char* buffer, size_t length, size_t& bytesWritten)
{
    bytesWritten = 0;
    if (!m_ssl || m_write_corrupted) {
        return SslIOResult::Error;
    }

    const int clamped_len = static_cast<int>(
        std::min(length, static_cast<size_t>(std::numeric_limits<int>::max())));
    clear_open_ssl_error_queue_if_needed();
    int ret = SSL_write(m_ssl, buffer, clamped_len);

    if (ret > 0) {
        bytesWritten = static_cast<size_t>(ret);
        return SslIOResult::Success;
    }

    return ssl_error_to_result(SSL_get_error(m_ssl, ret));
}

std::expected<void, SslError> SslEngine::flush_post_handshake_control(SslErrorCode failure_code)
{
    if (!m_ssl || m_write_corrupted || SSL_get_key_update_type(m_ssl) == SSL_KEY_UPDATE_NONE) {
        return {};
    }
    size_t written = 0;
    ERR_clear_error();
    if (SSL_write_ex(m_ssl, "", 0, &written) == 1) {
        return {};
    }
    const int err = SSL_get_error(m_ssl, 0);
    if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
        ERR_clear_error();
        return {};
    }
    return std::unexpected(SslError::from_open_ssl(failure_code));
}

SslIOResult SslEngine::shutdown()
{
    if (!m_ssl) {
        return SslIOResult::Success;
    }
    if (m_write_corrupted) {
        return SslIOResult::Error;
    }

    ERR_clear_error();
    int ret = SSL_shutdown(m_ssl);

    if (ret == 1) {
        // 完全关闭
        return SslIOResult::Success;
    } else if (ret == 0) {
        // 需要再次调用
        return SslIOResult::WantRead;
    }

    return ssl_error_to_result(SSL_get_error(m_ssl, ret));
}

X509* SslEngine::get_peer_certificate() const
{
    if (!m_ssl) {
        return nullptr;
    }
    return SSL_get_peer_certificate(m_ssl);
}

long SslEngine::get_verify_result() const
{
    if (!m_ssl) {
        return X509_V_ERR_APPLICATION_VERIFICATION;
    }
    return SSL_get_verify_result(m_ssl);
}

std::string SslEngine::get_protocol_version() const
{
    if (!m_ssl) {
        return "";
    }
    return SSL_get_version(m_ssl);
}

std::string SslEngine::get_cipher() const
{
    if (!m_ssl) {
        return "";
    }
    const SSL_CIPHER* cipher = SSL_get_current_cipher(m_ssl);
    if (!cipher) {
        return "";
    }
    return SSL_CIPHER_get_name(cipher);
}

std::string SslEngine::get_alpn_protocol() const
{
    if (!m_ssl) {
        return "";
    }

    const unsigned char* data = nullptr;
    unsigned int len = 0;
    SSL_get0_alpn_selected(m_ssl, &data, &len);

    if (data && len > 0) {
        return std::string(reinterpret_cast<const char*>(data), len);
    }
    return "";
}

int SslEngine::get_error(int ret) const
{
    if (!m_ssl) {
        return SSL_ERROR_SSL;
    }
    return SSL_get_error(m_ssl, ret);
}

size_t SslEngine::pending() const
{
    if (!m_ssl) {
        return 0;
    }
    return static_cast<size_t>(SSL_pending(m_ssl));
}

bool SslEngine::set_session(SSL_SESSION* session)
{
    if (!m_ssl || !session) {
        return false;
    }
    return SSL_set_session(m_ssl, session) == 1;
}

SSL_SESSION* SslEngine::get_session() const
{
    if (!m_ssl) {
        return nullptr;
    }
    return SSL_get1_session(m_ssl);
}

bool SslEngine::is_session_reused() const
{
    if (!m_ssl) {
        return false;
    }
    return SSL_session_reused(m_ssl) == 1;
}

bool SslEngine::is_ktls_send_enabled() const noexcept
{
#ifdef BIO_get_ktls_send
    if (!m_ssl) {
        return false;
    }
    BIO* wbio = SSL_get_wbio(m_ssl);
    return wbio != nullptr && BIO_get_ktls_send(wbio) != 0;
#else
    return false;
#endif
}

bool SslEngine::is_ktls_recv_enabled() const noexcept
{
#ifdef BIO_get_ktls_recv
    if (!m_ssl) {
        return false;
    }
    BIO* rbio = SSL_get_rbio(m_ssl);
    return rbio != nullptr && BIO_get_ktls_recv(rbio) != 0;
#else
    return false;
#endif
}

} // namespace galay::ssl
