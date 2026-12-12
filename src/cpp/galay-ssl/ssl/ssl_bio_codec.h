/**
 * @file ssl_bio_codec.h
 * @brief Memory-BIO TLS 客户端会话编解码器
 */

#ifndef GALAY_SSL_BIO_CODEC_H
#define GALAY_SSL_BIO_CODEC_H

#include "ssl_context.h"
#include "ssl_engine.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <string>
#include <string_view>
#include <sys/uio.h>
#include <utility>

namespace galay::ssl
{

enum class SslHandshakeStep : uint8_t { kComplete, kNeedFlushOrRead };

struct SslMemoryBioSession
{
    using HandshakeStep = SslHandshakeStep;

    SslContext ctx{SslMethod::TLS_Client};
    SslEngine engine{nullptr};
    std::array<char, 16384> rx_cipher{};
    bool active = false;
    bool peer_closed = false;
    bool has_pending_plaintext = false;
    bool handshake_want_read = false;

    SslMemoryBioSession() = default;
    SslMemoryBioSession(const SslMemoryBioSession&) = delete;
    SslMemoryBioSession& operator=(const SslMemoryBioSession&) = delete;
    SslMemoryBioSession(SslMemoryBioSession&&) = delete;
    SslMemoryBioSession& operator=(SslMemoryBioSession&&) = delete;

    [[nodiscard]] bool has_pending_encrypted_output() const
    {
        return engine.pending_encrypted_output() > 0;
    }

    [[nodiscard]] std::expected<void, SslError> configure_client_tls(
        std::string_view ca_path, std::string_view cert_path, std::string_view key_path,
        std::string_view host, bool verify_ca, bool verify_identity)
    {
        if (!ctx.is_valid()) {
            return std::unexpected(ctx.error().is_success()
                                       ? SslError(SslErrorCode::kContextCreateFailed)
                                       : ctx.error());
        }
        if (host.empty() && verify_identity) {
            return std::unexpected(SslError(SslErrorCode::kSNISetFailed));
        }
        const bool verify_peer = verify_ca || verify_identity;
        if (!ca_path.empty()) {
            if (auto r = ctx.load_ca_certificate(std::string(ca_path)); !r) return r;
        } else if (verify_peer) {
            if (auto r = ctx.use_default_ca(); !r) return r;
        }
        if (!cert_path.empty()) {
            if (auto r = ctx.load_certificate(std::string(cert_path)); !r) return r;
        }
        if (!key_path.empty()) {
            if (auto r = ctx.load_private_key(std::string(key_path)); !r) return r;
        }
        ctx.set_verify_mode(verify_peer ? SslVerifyMode::Peer : SslVerifyMode::None);

        engine = SslEngine(&ctx);
        if (!engine.is_valid()) return std::unexpected(SslError(SslErrorCode::kSslCreateFailed));
        if (auto bio = engine.init_memory_bio(); !bio) return bio;
        engine.set_connect_state();
        active = peer_closed = has_pending_plaintext = handshake_want_read = false;

        if (host.empty()) return {};
        const std::string host_str(host);
        return verify_identity ? engine.set_hostname(host_str) : engine.set_sni_hostname(host_str);
    }

    [[nodiscard]] std::expected<void, SslError> drain_wbio(std::string& out)
    {
        while (const size_t pending = engine.pending_encrypted_output()) {
            const size_t chunk_len =
                std::min(pending, static_cast<size_t>(std::numeric_limits<int>::max()));
            const size_t old_size = out.size();
            out.resize(old_size + chunk_len);
            auto extracted = engine.extract_encrypted_output(out.data() + old_size, chunk_len);
            if (!extracted) {
                out.resize(old_size);
                return std::unexpected(extracted.error());
            }
            out.resize(old_size + *extracted);
            if (*extracted == 0) {
                break;
            }
        }
        return {};
    }

    [[nodiscard]] std::expected<void, SslError> encrypt_in_place(std::string& payload)
    {
        std::string cipher;
        cipher.reserve(payload.size() + ((payload.size() >> 14) + 1) * 64);
        if (auto drained = drain_wbio(cipher); !drained) return drained;
        for (size_t offset = 0; offset < payload.size();) {
            size_t written = 0;
            const auto res = engine.write(payload.data() + offset, payload.size() - offset, written);
            if ((res == SslIOResult::Success || res == SslIOResult::WantWrite ||
                 res == SslIOResult::WantRead) && written > 0) {
                if (auto drained = drain_wbio(cipher); !drained) return drained;
                offset += written;
                continue;
            }
            const auto err = SslError::from_open_ssl(SslErrorCode::kWriteFailed);
            (void)drain_wbio(cipher);
            return std::unexpected(err);
        }
        if (auto drained = drain_wbio(cipher); !drained) return drained;
        payload = std::move(cipher);
        return {};
    }

    [[nodiscard]] std::expected<void, SslError> feed_ciphertext(size_t n)
    {
        handshake_want_read = false;
        for (size_t fed = 0; fed < n;) {
            auto r = engine.feed_encrypted_input(rx_cipher.data() + fed, n - fed);
            if (!r) return std::unexpected(r.error());
            if (*r == 0) return std::unexpected(SslError(SslErrorCode::kReadFailed));
            fed += *r;
        }
        return {};
    }

    [[nodiscard]] std::expected<void, SslError> flush_post_handshake_control()
    {
        SSL* raw = engine.native();
        if (raw == nullptr || SSL_get_key_update_type(raw) == SSL_KEY_UPDATE_NONE) {
            return {};
        }
        size_t written = 0;
        ERR_clear_error();
        if (SSL_write_ex(raw, "", 0, &written) == 1) {
            return {};
        }
        const int err = SSL_get_error(raw, 0);
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
            return {};
        }
        return std::unexpected(SslError::from_open_ssl(SslErrorCode::kWriteFailed));
    }

    template <typename RingBuf>
    [[nodiscard]] std::expected<bool, SslError> decrypt_into(RingBuf& ring_buffer)
    {
        size_t total_produced = 0;
        while (true) {
            struct iovec iovecs[2]{};
            if (ring_buffer.get_write_iovecs(iovecs, 2) == 0) {
                has_pending_plaintext = true;
                if (auto flushed = flush_post_handshake_control(); !flushed) {
                    return std::unexpected(flushed.error());
                }
                return true;
            }
            size_t decrypted = 0;
            const auto res = engine.read(
                static_cast<char*>(iovecs[0].iov_base), iovecs[0].iov_len, decrypted);
            if (res == SslIOResult::Success && decrypted > 0) {
                ring_buffer.produce(decrypted);
                total_produced += decrypted;
                continue;
            }
            has_pending_plaintext = false;
            if (res == SslIOResult::Success || res == SslIOResult::WantRead ||
                res == SslIOResult::WantWrite) {
                if (auto flushed = flush_post_handshake_control(); !flushed) {
                    return std::unexpected(flushed.error());
                }
                return true;
            }
            if (res == SslIOResult::ZeroReturn) {
                peer_closed = true;
                return total_produced > 0;
            }
            return std::unexpected(SslError::from_open_ssl(SslErrorCode::kReadFailed));
        }
    }

    [[nodiscard]] std::expected<SslHandshakeStep, SslError> advance_handshake(std::string& tx_out)
    {
        if (std::exchange(handshake_want_read, false)) return SslHandshakeStep::kNeedFlushOrRead;
        const auto hs = engine.do_handshake();
        if (hs == SslIOResult::Success) {
            if (auto drained = drain_wbio(tx_out); !drained) return std::unexpected(drained.error());
            active = true;
            return SslHandshakeStep::kComplete;
        }
        if (hs == SslIOResult::WantRead || hs == SslIOResult::WantWrite) {
            if (auto drained = drain_wbio(tx_out); !drained) return std::unexpected(drained.error());
            handshake_want_read = (!tx_out.empty() && hs == SslIOResult::WantRead);
            return SslHandshakeStep::kNeedFlushOrRead;
        }
        const auto err = SslError::from_open_ssl(SslErrorCode::kHandshakeFailed);
        (void)drain_wbio(tx_out);
        return std::unexpected(err);
    }
};

} // namespace galay::ssl

#endif // GALAY_SSL_BIO_CODEC_H
