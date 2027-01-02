#include "ssl_context.h"
#include "../common/ssl_log.h"
#include <algorithm>
#include <cstring>
#include <ctime>
#include <exception>
#include <limits>
#include <mutex>

namespace galay::ssl
{

namespace {

struct SslContextCallbackState {
    std::function<bool(bool, X509_STORE_CTX*)> verify_callback;
    std::vector<std::string> alpn_select_protocols;
};

void free_ssl_ctx_callback_state(void*, void* ptr, CRYPTO_EX_DATA*, int, long, void*) {
    delete static_cast<SslContextCallbackState*>(ptr);
}

std::once_flag g_ssl_init_once;
int g_ssl_ctx_ex_data_index = -1;

void initialize_open_ssl() {
    std::call_once(g_ssl_init_once, [] {
        SSL_library_init();
        SSL_load_error_strings();
        OpenSSL_add_all_algorithms();
        g_ssl_ctx_ex_data_index = SSL_CTX_get_ex_new_index(
            0, nullptr, nullptr, nullptr, &free_ssl_ctx_callback_state);
    });
}

int ssl_ctx_ex_data_index() noexcept {
    initialize_open_ssl();
    return g_ssl_ctx_ex_data_index;
}

SslContextCallbackState* get_or_create_callback_state(SSL_CTX* ctx) noexcept {
    if (!ctx) {
        return nullptr;
    }
    const int ex_idx = ssl_ctx_ex_data_index();
    if (ex_idx < 0) {
        return nullptr;
    }
    auto* state = static_cast<SslContextCallbackState*>(SSL_CTX_get_ex_data(ctx, ex_idx));
    if (state != nullptr) {
        return state;
    }
    auto* created = new (std::nothrow) SslContextCallbackState();
    if (created == nullptr) {
        return nullptr;
    }
    if (SSL_CTX_set_ex_data(ctx, ex_idx, created) != 1) {
        delete created;
        return nullptr;
    }
    return created;
}

const SSL_METHOD* get_method(SslMethod method) {
    switch (method) {
        case SslMethod::TLS_Client:
        case SslMethod::TLS_1_2_Client:
        case SslMethod::TLS_1_3_Client:
            return TLS_client_method();
        case SslMethod::TLS_Server:
        case SslMethod::TLS_1_2_Server:
        case SslMethod::TLS_1_3_Server:
            return TLS_server_method();
        case SslMethod::DTLS_Client:
            return DTLS_client_method();
        case SslMethod::DTLS_Server:
            return DTLS_server_method();
        default:
            return TLS_method();
    }
}

bool is_server_method(SslMethod method) {
    switch (method) {
        case SslMethod::TLS_Server:
        case SslMethod::TLS_1_2_Server:
        case SslMethod::TLS_1_3_Server:
        case SslMethod::DTLS_Server:
            return true;
        default:
            return false;
    }
}

std::string format_openssl_error(unsigned long err) {
    char buf[256]{};
    ERR_error_string_n(err, buf, sizeof(buf));
    return std::string(buf);
}

} // anonymous namespace

SslContext::SslContext(SslMethod method)
    : m_ctx(nullptr)
    , m_is_server(is_server_method(method))
{
    initialize_open_ssl();

    ERR_clear_error();
    m_ctx = SSL_CTX_new(get_method(method));
    if (!m_ctx) {
        SSL_LOG_ERROR("[context] [create]", "SSL_CTX_new failed");
        m_error = SslError::from_open_ssl(SslErrorCode::kContextCreateFailed);
        return;
    }

    // 设置默认选项
    SSL_CTX_set_options(m_ctx, SSL_OP_NO_SSLv2 | SSL_OP_NO_SSLv3);
    // 空闲连接自动释放 OpenSSL 读写缓冲，并允许 SSL_write 重试时缓冲地址变化
    SSL_CTX_set_mode(m_ctx, SSL_MODE_RELEASE_BUFFERS | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);

    // 仅在服务端启用 Session 缓存（保留自动过期清理）；客户端不被动入表
    const long target_cache_mode = m_is_server
        ? SSL_SESS_CACHE_SERVER
        : SSL_SESS_CACHE_OFF;
    SSL_CTX_set_session_cache_mode(m_ctx, target_cache_mode);
    if ((SSL_CTX_get_session_cache_mode(m_ctx) & target_cache_mode) != target_cache_mode) {
        SSL_LOG_WARN("[context] [session-cache]", "unexpected session cache mode");
    }
    SSL_CTX_set_timeout(m_ctx, 300);  // Session 有效期 5 分钟

    // Default server contexts prioritize steady-state throughput and avoid
    // post-handshake TLS 1.3 session ticket traffic on long-lived connections,
    // while initializing session_id_context so stateful session resumption works out of the box.
    if (m_is_server) {
        static constexpr unsigned char kDefaultSessionIdCtx[] = "galay-ssl";
        ERR_clear_error();
        if (SSL_CTX_set_session_id_context(
                m_ctx, kDefaultSessionIdCtx, sizeof(kDefaultSessionIdCtx) - 1) != 1) {
            m_error = SslError::from_open_ssl(SslErrorCode::kContextCreateFailed);
            SSL_CTX_free(m_ctx);
            m_ctx = nullptr;
            return;
        }
        SSL_CTX_set_options(m_ctx, SSL_OP_NO_TICKET);
        if (SSL_CTX_set_num_tickets(m_ctx, 0) != 1) {
            ERR_clear_error();
            SSL_LOG_WARN("[context] [tickets]", "failed to disable default TLS 1.3 tickets");
        }
    }

    // 根据方法设置版本限制
    switch (method) {
        case SslMethod::TLS_1_2_Client:
        case SslMethod::TLS_1_2_Server:
            if (SSL_CTX_set_min_proto_version(m_ctx, TLS1_2_VERSION) != 1 ||
                SSL_CTX_set_max_proto_version(m_ctx, TLS1_2_VERSION) != 1) {
                m_error = SslError::from_open_ssl(SslErrorCode::kContextCreateFailed);
                SSL_CTX_free(m_ctx);
                m_ctx = nullptr;
                return;
            }
            break;
        case SslMethod::TLS_1_3_Client:
        case SslMethod::TLS_1_3_Server:
            if (SSL_CTX_set_min_proto_version(m_ctx, TLS1_3_VERSION) != 1 ||
                SSL_CTX_set_max_proto_version(m_ctx, TLS1_3_VERSION) != 1) {
                m_error = SslError::from_open_ssl(SslErrorCode::kContextCreateFailed);
                SSL_CTX_free(m_ctx);
                m_ctx = nullptr;
                return;
            }
            break;
        default:
            // 使用默认版本范围
            break;
    }
}

SslContext::~SslContext()
{
    if (m_ctx) {
        SSL_CTX_free(m_ctx);
        m_ctx = nullptr;
    }
}

SslContext::SslContext(SslContext&& other) noexcept
    : m_ctx(other.m_ctx)
    , m_error(std::move(other.m_error))
    , m_is_server(other.m_is_server)
{
    other.m_ctx = nullptr;
    other.m_is_server = false;
}

SslContext& SslContext::operator=(SslContext&& other) noexcept
{
    if (this != &other) {
        if (m_ctx) {
            SSL_CTX_free(m_ctx);
        }
        m_ctx = other.m_ctx;
        m_error = std::move(other.m_error);
        m_is_server = other.m_is_server;
        other.m_ctx = nullptr;
        other.m_is_server = false;
    }
    return *this;
}

std::expected<void, SslError> SslContext::load_certificate(
    const std::string& certFile,
    SslFileType type)
{
    if (!m_ctx) {
        return std::unexpected(SslError(SslErrorCode::kContextCreateFailed));
    }

    ERR_clear_error();
    if (SSL_CTX_use_certificate_file(m_ctx, certFile.c_str(), static_cast<int>(type)) != 1) {
        unsigned long _cert_err = ERR_get_error();
        ERR_clear_error();
        SSL_LOG_ERROR("[context] [cert]", "path={} error={}", certFile, format_openssl_error(_cert_err));
        return std::unexpected(SslError(SslErrorCode::kCertificateLoadFailed, _cert_err));
    }

    return {};
}

std::expected<void, SslError> SslContext::load_certificate_chain(const std::string& certChainFile)
{
    if (!m_ctx) {
        return std::unexpected(SslError(SslErrorCode::kContextCreateFailed));
    }

    ERR_clear_error();
    if (SSL_CTX_use_certificate_chain_file(m_ctx, certChainFile.c_str()) != 1) {
        return std::unexpected(SslError::from_open_ssl(SslErrorCode::kCertificateLoadFailed));
    }

    return {};
}

std::expected<void, SslError> SslContext::load_private_key(
    const std::string& keyFile,
    SslFileType type)
{
    if (!m_ctx) {
        return std::unexpected(SslError(SslErrorCode::kContextCreateFailed));
    }

    ERR_clear_error();
    if (SSL_CTX_use_PrivateKey_file(m_ctx, keyFile.c_str(), static_cast<int>(type)) != 1) {
        unsigned long _key_err = ERR_get_error();
        ERR_clear_error();
        SSL_LOG_ERROR("[context] [key]", "path={} error={}", keyFile, format_openssl_error(_key_err));
        return std::unexpected(SslError(SslErrorCode::kPrivateKeyLoadFailed, _key_err));
    }

    // 验证私钥与证书匹配
    if (SSL_CTX_check_private_key(m_ctx) != 1) {
        unsigned long _mismatch_err = ERR_get_error();
        ERR_clear_error();
        SSL_LOG_ERROR("[context] [key]", "path={} mismatch error={}", keyFile, format_openssl_error(_mismatch_err));
        return std::unexpected(SslError(SslErrorCode::kPrivateKeyMismatch, _mismatch_err));
    }

    return {};
}

std::expected<void, SslError> SslContext::load_ca_certificate(const std::string& caFile)
{
    if (!m_ctx) {
        return std::unexpected(SslError(SslErrorCode::kContextCreateFailed));
    }

    ERR_clear_error();
    if (SSL_CTX_load_verify_locations(m_ctx, caFile.c_str(), nullptr) != 1) {
        SSL_LOG_ERROR("[context] [ca]", "path={}", caFile);
        return std::unexpected(SslError::from_open_ssl(SslErrorCode::kCACertificateLoadFailed));
    }

    return {};
}

std::expected<void, SslError> SslContext::load_ca_path(const std::string& ca_path)
{
    if (!m_ctx) {
        return std::unexpected(SslError(SslErrorCode::kContextCreateFailed));
    }

    ERR_clear_error();
    if (SSL_CTX_load_verify_locations(m_ctx, nullptr, ca_path.c_str()) != 1) {
        return std::unexpected(SslError::from_open_ssl(SslErrorCode::kCACertificateLoadFailed));
    }

    return {};
}

std::expected<void, SslError> SslContext::use_default_ca()
{
    if (!m_ctx) {
        return std::unexpected(SslError(SslErrorCode::kContextCreateFailed));
    }

    ERR_clear_error();
    if (SSL_CTX_set_default_verify_paths(m_ctx) != 1) {
        return std::unexpected(SslError::from_open_ssl(SslErrorCode::kCACertificateLoadFailed));
    }

    return {};
}

void SslContext::set_verify_mode(SslVerifyMode mode,
                                std::function<bool(bool, X509_STORE_CTX*)> callback)
{
    if (!m_ctx) return;

    if (callback) {
        auto* state = get_or_create_callback_state(m_ctx);
        if (state == nullptr) {
            // 回调状态分配失败时 fail-closed，绝不静默降级为跳过自定义校验
            SSL_CTX_set_verify(m_ctx, static_cast<int>(mode),
                [](int, X509_STORE_CTX*) -> int { return 0; });
            return;
        }
        state->verify_callback = std::move(callback);
        // 设置带回调的验证；回调状态与 SSL_CTX 同生命周期，避免 SslContext 析构/移动悬空
        SSL_CTX_set_verify(m_ctx, static_cast<int>(mode),
            [](int preverify_ok, X509_STORE_CTX* ctx) -> int {
                try {
                    SSL* ssl = static_cast<SSL*>(X509_STORE_CTX_get_ex_data(
                        ctx, SSL_get_ex_data_X509_STORE_CTX_idx()));
                    if (!ssl) return preverify_ok;

                    SSL_CTX* ssl_ctx = SSL_get_SSL_CTX(ssl);
                    if (!ssl_ctx) return preverify_ok;

                    const int ex_idx = ssl_ctx_ex_data_index();
                    if (ex_idx < 0) return preverify_ok;
                    auto* cb_state = static_cast<SslContextCallbackState*>(
                        SSL_CTX_get_ex_data(ssl_ctx, ex_idx));
                    if (!cb_state || !cb_state->verify_callback) return preverify_ok;

                    if (preverify_ok == 0) {
                        int depth = X509_STORE_CTX_get_error_depth(ctx);
                        int err = X509_STORE_CTX_get_error(ctx);
                        X509* cert = X509_STORE_CTX_get_current_cert(ctx);
                        char subject[256] = {};
                        if (cert) {
                            X509_NAME_oneline(X509_get_subject_name(cert), subject, sizeof(subject));
                        }
                        SSL_LOG_WARN("[verify]", "depth={} err={} subject={}", depth, err, subject);
                    }

                    return cb_state->verify_callback(preverify_ok != 0, ctx) ? 1 : 0;
                } catch (...) {
                    return 0;
                }
            });
    } else {
        const int ex_idx = ssl_ctx_ex_data_index();
        if (ex_idx >= 0) {
            if (auto* state = static_cast<SslContextCallbackState*>(
                    SSL_CTX_get_ex_data(m_ctx, ex_idx))) {
                state->verify_callback = nullptr;
            }
        }
        SSL_CTX_set_verify(m_ctx, static_cast<int>(mode), nullptr);
    }
}

void SslContext::set_verify_depth(int depth)
{
    if (m_ctx) {
        SSL_CTX_set_verify_depth(m_ctx, depth);
    }
}

std::expected<void, SslError> SslContext::set_ciphers(const std::string& ciphers)
{
    if (!m_ctx) {
        return std::unexpected(SslError(SslErrorCode::kContextCreateFailed));
    }

    ERR_clear_error();
    if (SSL_CTX_set_cipher_list(m_ctx, ciphers.c_str()) != 1) {
        return std::unexpected(SslError::from_open_ssl(SslErrorCode::kUnknown));
    }

    return {};
}

std::expected<void, SslError> SslContext::set_ciphersuites(const std::string& ciphersuites)
{
    if (!m_ctx) {
        return std::unexpected(SslError(SslErrorCode::kContextCreateFailed));
    }

    ERR_clear_error();
    if (SSL_CTX_set_ciphersuites(m_ctx, ciphersuites.c_str()) != 1) {
        return std::unexpected(SslError::from_open_ssl(SslErrorCode::kUnknown));
    }

    return {};
}

std::expected<void, SslError> SslContext::set_session_id_context(std::string_view context)
{
    if (!m_ctx) {
        return std::unexpected(SslError(SslErrorCode::kContextCreateFailed));
    }
    if (context.empty() || context.size() > SSL_MAX_SSL_SESSION_ID_LENGTH) {
        return std::unexpected(SslError(SslErrorCode::kUnknown));
    }
    ERR_clear_error();
    if (SSL_CTX_set_session_id_context(
            m_ctx,
            reinterpret_cast<const unsigned char*>(context.data()),
            static_cast<unsigned int>(context.size())) != 1) {
        return std::unexpected(SslError::from_open_ssl(SslErrorCode::kUnknown));
    }
    return {};
}

std::expected<void, SslError> SslContext::set_session_ticket_keys(std::span<const uint8_t, 48> keys)
{
    if (!m_ctx) {
        return std::unexpected(SslError(SslErrorCode::kContextCreateFailed));
    }
    unsigned char mutable_copy[48]{};
    std::memcpy(mutable_copy, keys.data(), sizeof(mutable_copy));
    ERR_clear_error();
    const int rc = SSL_CTX_set_tlsext_ticket_keys(m_ctx, mutable_copy, sizeof(mutable_copy));
    OPENSSL_cleanse(mutable_copy, sizeof(mutable_copy));
    if (rc != 1) {
        return std::unexpected(SslError::from_open_ssl(SslErrorCode::kUnknown));
    }
    return {};
}

std::expected<void, SslError> SslContext::set_alpn_protocols(const std::vector<std::string>& protocols)
{
    if (!m_ctx) {
        return std::unexpected(SslError(SslErrorCode::kContextCreateFailed));
    }

    try {
        // 构建 ALPN 协议字符串（长度前缀格式）
        std::vector<unsigned char> alpn;
        constexpr size_t kMaxAlpnLen = static_cast<size_t>(std::numeric_limits<unsigned int>::max());
        for (const auto& proto : protocols) {
            if (proto.empty() || proto.size() > 255) continue;
            const size_t entry_len = 1 + proto.size();
            if (entry_len > kMaxAlpnLen - alpn.size()) {
                return std::unexpected(SslError(SslErrorCode::kBufferTooLarge));
            }
            alpn.push_back(static_cast<unsigned char>(proto.size()));
            alpn.insert(alpn.end(), proto.begin(), proto.end());
        }
        if (alpn.empty()) {
            return std::unexpected(SslError(SslErrorCode::kALPNSetFailed));
        }

        ERR_clear_error();
        if (SSL_CTX_set_alpn_protos(m_ctx, alpn.data(), static_cast<unsigned int>(alpn.size())) != 0) {
            return std::unexpected(SslError::from_open_ssl(SslErrorCode::kALPNSetFailed));
        }

        return {};
    } catch (...) {
        return std::unexpected(SslError(SslErrorCode::kALPNSetFailed));
    }
}

std::expected<void, SslError> SslContext::set_alpn_select_protocols(const std::vector<std::string>& protocols)
{
    if (!m_ctx) {
        return std::unexpected(SslError(SslErrorCode::kContextCreateFailed));
    }

    try {
        std::vector<std::string> filtered;
        for (const auto& proto : protocols) {
            if (!proto.empty() && proto.size() <= 255) {
                filtered.push_back(proto);
            }
        }
        if (filtered.empty()) {
            return std::unexpected(SslError(SslErrorCode::kALPNSetFailed));
        }

        auto* state = get_or_create_callback_state(m_ctx);
        if (state == nullptr) {
            return std::unexpected(SslError(SslErrorCode::kALPNSetFailed));
        }
        state->alpn_select_protocols = std::move(filtered);
        SSL_CTX_set_alpn_select_cb(m_ctx, &SslContext::select_alpn_callback, state);
        return {};
    } catch (...) {
        return std::unexpected(SslError(SslErrorCode::kALPNSetFailed));
    }
}

int SslContext::select_alpn_callback(SSL*,
                                   const unsigned char** out,
                                   unsigned char* outlen,
                                   const unsigned char* in,
                                   unsigned int inlen,
                                   void* arg)
{
    auto* state = static_cast<SslContextCallbackState*>(arg);
    if (!state || !out || !outlen || !in) {
        return SSL_TLSEXT_ERR_NOACK;
    }

    for (const auto& preferred : state->alpn_select_protocols) {
        unsigned int offset = 0;
        while (offset < inlen) {
            const unsigned int len = in[offset++];
            if (offset + len > inlen) {
                return SSL_TLSEXT_ERR_NOACK;
            }
            if (len == preferred.size() &&
                std::equal(preferred.begin(), preferred.end(), in + offset)) {
                *out = in + offset;
                *outlen = static_cast<unsigned char>(len);
                return SSL_TLSEXT_ERR_OK;
            }
            offset += len;
        }
    }

    return SSL_TLSEXT_ERR_NOACK;
}

std::expected<void, SslError> SslContext::set_min_protocol_version(int version)
{
    if (!m_ctx) {
        return std::unexpected(SslError(SslErrorCode::kContextCreateFailed));
    }
    ERR_clear_error();
    if (SSL_CTX_set_min_proto_version(m_ctx, version) != 1) {
        return std::unexpected(SslError::from_open_ssl(SslErrorCode::kContextCreateFailed));
    }
    return {};
}

std::expected<void, SslError> SslContext::set_max_protocol_version(int version)
{
    if (!m_ctx) {
        return std::unexpected(SslError(SslErrorCode::kContextCreateFailed));
    }
    ERR_clear_error();
    if (SSL_CTX_set_max_proto_version(m_ctx, version) != 1) {
        return std::unexpected(SslError::from_open_ssl(SslErrorCode::kContextCreateFailed));
    }
    return {};
}

void SslContext::set_session_cache_mode(long mode)
{
    if (m_ctx) {
        SSL_CTX_set_session_cache_mode(m_ctx, mode);
    }
}

void SslContext::set_session_timeout(long timeout)
{
    if (m_ctx) {
        SSL_CTX_set_timeout(m_ctx, timeout);
    }
}

void SslContext::disable_session_cache()
{
    if (m_ctx) {
        SSL_CTX_set_session_cache_mode(m_ctx, SSL_SESS_CACHE_OFF);
    }
}

void SslContext::flush_sessions(long tm)
{
    if (m_ctx) {
        const std::time_t cutoff = (tm == 0) ? std::time(nullptr) : static_cast<std::time_t>(tm);
#if defined(OPENSSL_VERSION_NUMBER) && OPENSSL_VERSION_NUMBER >= 0x30400000L
        SSL_CTX_flush_sessions_ex(m_ctx, cutoff);
#else
        SSL_CTX_flush_sessions(m_ctx, static_cast<long>(cutoff));
#endif
    }
}

std::expected<void, SslError> SslContext::disable_session_tickets()
{
    if (!m_ctx) {
        return std::unexpected(SslError(SslErrorCode::kContextCreateFailed));
    }
    SSL_CTX_set_options(m_ctx, SSL_OP_NO_TICKET);
    ERR_clear_error();
    if (SSL_CTX_set_num_tickets(m_ctx, 0) != 1) {
        auto err = SslError::from_open_ssl(SslErrorCode::kUnknown);
        SSL_LOG_WARN("[context] [disable-tickets]", "SSL_CTX_set_num_tickets(0) failed");
        return std::unexpected(std::move(err));
    }
    return {};
}

std::expected<void, SslError> SslContext::enable_session_tickets(size_t num_tickets)
{
    if (!m_ctx) {
        return std::unexpected(SslError(SslErrorCode::kContextCreateFailed));
    }
    ERR_clear_error();
    if (SSL_CTX_set_num_tickets(m_ctx, num_tickets) != 1) {
        auto err = SslError::from_open_ssl(SslErrorCode::kUnknown);
        SSL_LOG_WARN("[context] [enable-tickets]", "SSL_CTX_set_num_tickets({}) failed", num_tickets);
        return std::unexpected(std::move(err));
    }
    SSL_CTX_clear_options(m_ctx, SSL_OP_NO_TICKET);
    return {};
}

std::expected<void, SslError> SslContext::enable_ktls([[maybe_unused]] bool enable_tx_zerocopy_sendfile)
{
    if (!m_ctx) {
        return std::unexpected(SslError(SslErrorCode::kContextCreateFailed));
    }
#ifdef SSL_OP_ENABLE_KTLS
    uint64_t opts = SSL_OP_ENABLE_KTLS;
#ifdef SSL_OP_ENABLE_KTLS_TX_ZEROCOPY_SENDFILE
    if (enable_tx_zerocopy_sendfile) {
        opts |= SSL_OP_ENABLE_KTLS_TX_ZEROCOPY_SENDFILE;
    }
#endif
    if ((SSL_CTX_set_options(m_ctx, opts) & opts) != opts) {
        return std::unexpected(SslError(SslErrorCode::kUnknown));
    }
    return {};
#else
    return std::unexpected(SslError(SslErrorCode::kUnknown));
#endif
}

bool SslContext::is_ktls_enabled() const noexcept
{
#ifdef SSL_OP_ENABLE_KTLS
    return m_ctx != nullptr && ((SSL_CTX_get_options(m_ctx) & SSL_OP_ENABLE_KTLS) != 0);
#else
    return false;
#endif
}

} // namespace galay::ssl
