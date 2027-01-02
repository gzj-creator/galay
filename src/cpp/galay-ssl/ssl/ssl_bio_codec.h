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
#include <exception>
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
    std::string rx_triggered_tx;
    std::string tx_cipher_scratch;
    size_t rx_triggered_tx_sent = 0;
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
        try {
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
            rx_triggered_tx.clear();
            tx_cipher_scratch.clear();
            rx_triggered_tx_sent = 0;
            active = peer_closed = has_pending_plaintext = handshake_want_read = false;

            if (host.empty()) return {};
            const std::string host_str(host);
            return verify_identity ? engine.set_hostname(host_str) : engine.set_sni_hostname(host_str);
        } catch (...) {
            return std::unexpected(SslError(SslErrorCode::kSslCreateFailed));
        }
    }

    [[nodiscard]] std::expected<void, SslError> drain_wbio(std::string& out)
    {
        try {
            while (const size_t pending = engine.pending_encrypted_output()) {
                if (const std::string_view view = engine.peek_encrypted_output();
                    !view.empty() && view.size() <= pending) {
                    out.append(view);
                    engine.consume_encrypted_output(view.size());
                    continue;
                }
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
        } catch (...) {
            return std::unexpected(SslError(SslErrorCode::kWriteFailed));
        }
    }

    [[nodiscard]] bool has_pending_rx_triggered_tx() const noexcept
    {
        return rx_triggered_tx_sent < rx_triggered_tx.size();
    }

    [[nodiscard]] std::string_view pending_rx_triggered_tx() const noexcept
    {
        if (!has_pending_rx_triggered_tx()) {
            return {};
        }
        return std::string_view(rx_triggered_tx.data() + rx_triggered_tx_sent,
                                rx_triggered_tx.size() - rx_triggered_tx_sent);
    }

    void advance_rx_triggered_tx(size_t bytes_sent) noexcept
    {
        rx_triggered_tx_sent += bytes_sent;
        if (rx_triggered_tx_sent >= rx_triggered_tx.size()) {
            rx_triggered_tx.clear();
            rx_triggered_tx_sent = 0;
        }
    }

    [[nodiscard]] std::expected<std::string_view, SslError> drain_rx_triggered_tx()
    {
        if (has_pending_encrypted_output()) {
            if (auto drained = drain_wbio(rx_triggered_tx); !drained) {
                return std::unexpected(drained.error());
            }
        }
        return pending_rx_triggered_tx();
    }

    [[nodiscard]] std::expected<void, SslError> encrypt_with_scratch(std::string& payload)
    {
        try {
            if (!engine.is_valid() || engine.is_write_corrupted()) {
                return std::unexpected(SslError(SslErrorCode::kWriteFailed));
            }
            auto& cipher = tx_cipher_scratch;
            cipher.clear();
            const size_t pending_rx_tx =
                has_pending_rx_triggered_tx() ? (rx_triggered_tx.size() - rx_triggered_tx_sent) : 0;
            const size_t blocks = (payload.size() >> 14) + 1;
            if (blocks > std::numeric_limits<size_t>::max() / 64) {
                return std::unexpected(SslError(SslErrorCode::kBufferTooLarge));
            }
            const size_t overhead = blocks * 64;
            if (overhead > std::numeric_limits<size_t>::max() - payload.size()) {
                return std::unexpected(SslError(SslErrorCode::kBufferTooLarge));
            }
            const size_t payload_with_overhead = payload.size() + overhead;
            if (pending_rx_tx > std::numeric_limits<size_t>::max() - payload_with_overhead) {
                return std::unexpected(SslError(SslErrorCode::kBufferTooLarge));
            }
            const size_t needed = payload_with_overhead + pending_rx_tx;
            if (needed > cipher.max_size()) {
                return std::unexpected(SslError(SslErrorCode::kBufferTooLarge));
            }
            if (cipher.capacity() < needed) {
                cipher.reserve(needed);
            }
            if (pending_rx_tx > 0) {
                cipher.append(rx_triggered_tx.data() + rx_triggered_tx_sent, pending_rx_tx);
                rx_triggered_tx.clear();
                rx_triggered_tx_sent = 0;
            }
            if (auto drained = drain_wbio(cipher); !drained) {
                return drained;
            }
            for (size_t offset = 0; offset < payload.size();) {
                size_t written = 0;
                const auto res = engine.write(
                    payload.data() + offset, payload.size() - offset, written);
                if ((res == SslIOResult::Success || res == SslIOResult::WantWrite ||
                     res == SslIOResult::WantRead) &&
                    written > 0) {
                    if (auto drained = drain_wbio(cipher); !drained) {
                        return drained;
                    }
                    offset += written;
                    continue;
                }
                if (res == SslIOResult::WantWrite) {
                    const size_t before = cipher.size();
                    if (auto drained = drain_wbio(cipher); !drained) {
                        return drained;
                    }
                    if (cipher.size() > before) {
                        continue;
                    }
                }
                const auto err = SslError::from_open_ssl(SslErrorCode::kWriteFailed);
                (void)drain_wbio(cipher); // 错误已捕获，尽力清理残留 wbio 输出
                return std::unexpected(err);
            }
            if (auto drained = drain_wbio(cipher); !drained) {
                return drained;
            }
            std::swap(payload, cipher);
            return {};
        } catch (...) {
            return std::unexpected(SslError(SslErrorCode::kWriteFailed));
        }
    }

    [[nodiscard]] std::expected<void, SslError> feed_ciphertext(size_t n)
    {
        if (n > rx_cipher.size()) {
            return std::unexpected(SslError(SslErrorCode::kBufferTooLarge));
        }
        handshake_want_read = false;
        auto fed = engine.feed_encrypted_input(rx_cipher.data(), n);
        if (!fed) return std::unexpected(fed.error());
        return {};
    }

    [[nodiscard]] std::expected<void, SslError> flush_post_handshake_control()
    {
        return engine.flush_post_handshake_control();
    }

    template <typename RingBuf>
    [[nodiscard]] std::expected<bool, SslError> decrypt_into(RingBuf& ring_buffer)
    {
        if (auto deferred = engine.take_deferred_read_error()) {
            has_pending_plaintext = false;
            return std::unexpected(std::move(*deferred));
        }
        size_t total_produced = 0;
        while (true) {
            struct iovec iovecs[2]{};
            if (ring_buffer.get_write_iovecs(iovecs, 2) == 0) {
                has_pending_plaintext = true;
                if (auto flushed = flush_post_handshake_control(); !flushed) {
                    if (total_produced > 0) {
                        engine.set_deferred_read_error(std::move(flushed.error()));
                        return true;
                    }
                    has_pending_plaintext = false;
                    return std::unexpected(std::move(flushed.error()));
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
                    if (total_produced > 0) {
                        engine.set_deferred_read_error(std::move(flushed.error()));
                        has_pending_plaintext = true;
                        return true;
                    }
                    return std::unexpected(std::move(flushed.error()));
                }
                return true;
            }
            if (res == SslIOResult::ZeroReturn) {
                peer_closed = true;
                return total_produced > 0;
            }
            auto err = SslError::from_open_ssl(SslErrorCode::kReadFailed);
            if (total_produced > 0) {
                engine.set_deferred_read_error(std::move(err));
                has_pending_plaintext = true;
                return true;
            }
            return std::unexpected(std::move(err));
        }
    }

    [[nodiscard]] std::expected<SslHandshakeStep, SslError> advance_handshake(std::string& tx_out)
    {
        try {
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
        } catch (...) {
            return std::unexpected(SslError(SslErrorCode::kHandshakeFailed));
        }
    }
};

} // namespace galay::ssl

#endif // GALAY_SSL_BIO_CODEC_H
