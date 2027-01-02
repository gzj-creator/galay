/**
 * @file t15_engine_bio_boundaries.cc
 * @brief 覆盖 SslEngine Memory BIO 边界错误必须显式返回。
 */

#include <galay/cpp/galay-ssl/ssl/ssl_bio_codec.h>
#include <galay/cpp/galay-ssl/ssl/ssl_context.h>
#include <galay/cpp/galay-ssl/ssl/ssl_engine.h>

#include <array>
#include <climits>
#include <string_view>
#include <expected>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

using namespace galay::ssl;

namespace {

bool expect(bool condition, const char* message)
{
    if (!condition) {
        std::cerr << message << '\n';
        return false;
    }
    return true;
}

long reject_bio_read(BIO*, int operation, const char*, size_t, int, long,
                     int result, size_t*)
{
    return operation == BIO_CB_READ ? -1 : result;
}

long hide_mem_data_ctrl(BIO*, int operation, const char*, size_t, int argi, long,
                        int result, size_t*)
{
    if (operation == (BIO_CB_CTRL | BIO_CB_RETURN) && argi == BIO_CTRL_INFO) {
        return 0;
    }
    return result;
}

long stop_bio_write(BIO*, int operation, const char*, size_t, int, long,
                    int result, size_t*)
{
    return operation == BIO_CB_WRITE ? 0 : result;
}

long count_bio_ops(BIO* bio, int, const char*, size_t, int, long,
                   int result, size_t*)
{
    if (auto* hits = reinterpret_cast<size_t*>(BIO_get_callback_arg(bio))) {
        ++(*hits);
    }
    return result;
}

long short_first_bio_write(BIO* bio, int operation, const char* data, size_t, int, long,
                           int result, size_t* processed)
{
    if (operation != (BIO_CB_WRITE | BIO_CB_RETURN) || result != 1 || *processed <= 2) {
        return result;
    }
    // Replace the first write into this initially empty BIO with its prefix.
    BIO_set_callback_ex(bio, nullptr);
    if (BIO_reset(bio) != 1 || BIO_write(bio, data, 2) != 2) {
        return -1;
    }
    *processed = 2;
    return result;
}

} // namespace

int main()
{
    SslContext ctx(SslMethod::TLS_Client);
    if (!expect(ctx.is_valid(), "ssl context invalid")) {
        return 1;
    }

    SslEngine engine(&ctx);
    if (!expect(engine.is_valid(), "ssl engine invalid")) {
        return 1;
    }

    std::expected<size_t, SslError> uninitialized_feed = engine.feed_encrypted_input("x", 1);
    if (!expect(!uninitialized_feed, "feed without rbio should fail")) {
        return 1;
    }
    if (!expect(uninitialized_feed.error().code() == SslErrorCode::kReadFailed,
                "feed without rbio returned unexpected error")) {
        return 1;
    }

    char out = '\0';
    std::expected<size_t, SslError> uninitialized_extract = engine.extract_encrypted_output(&out, 1);
    if (!expect(!uninitialized_extract, "extract without wbio should fail")) {
        return 1;
    }
    if (!expect(uninitialized_extract.error().code() == SslErrorCode::kWriteFailed,
                "extract without wbio returned unexpected error")) {
        return 1;
    }

    if (!expect(engine.init_memory_bio().has_value(), "initMemoryBIO failed")) {
        return 1;
    }

    BIO* output = SSL_get_wbio(engine.native());
    if (!expect(BIO_write(output, "abcdefghij", 10) == 10, "seed wbio")) return 1;
    BIO_set_callback_ex(output, reject_bio_read);
    engine.consume_encrypted_output(2); engine.consume_encrypted_output(3);
    BIO_set_callback_ex(output, nullptr);
    if (!expect(engine.peek_encrypted_output() == "fghij",
                "partial consumption must advance without a scratch BIO_read")) return 1;
    if (!expect(BIO_write(output, "kl", 2) == 2, "append after partial send")) return 1;
    engine.consume_encrypted_output(8); engine.consume_encrypted_output(1);
    std::array<char, 6> tail{};
    auto extracted = engine.extract_encrypted_output(tail.data(), tail.size());
    if (!expect(extracted && *extracted == tail.size() &&
                std::string_view(tail.data(), tail.size()) == "ghijkl",
                "extract after partial send and append must preserve ciphertext order")) return 1;

    BIO* input = SSL_get_rbio(engine.native());
    BIO_set_callback_ex(input, stop_bio_write);
    const auto stalled = engine.feed_encrypted_input("x", 1);
    BIO_set_callback_ex(input, nullptr);
    if (!expect(!stalled && stalled.error().code() == SslErrorCode::kReadFailed,
                "BIO write with no progress must report a read failure")) {
        return 1;
    }

    BIO_set_callback_ex(input, short_first_bio_write);
    const auto complete = engine.feed_encrypted_input("abcdef", 6);
    BIO_set_callback_ex(input, nullptr);
    std::array<char, 6> received{};
    if (!expect(complete && *complete == received.size() &&
                    BIO_read(input, received.data(), static_cast<int>(received.size())) ==
                        static_cast<int>(received.size()) &&
                    std::string_view(received.data(), received.size()) == "abcdef",
                "feeding a short BIO write must preserve the entire input in order")) {
        return 1;
    }

    std::expected<size_t, SslError> oversized_feed =
        engine.feed_encrypted_input("x", static_cast<size_t>(INT_MAX) + 1U);
    if (!expect(!oversized_feed, "oversized feed should fail")) {
        return 1;
    }
    if (!expect(oversized_feed.error().code() == SslErrorCode::kBufferTooLarge,
                "oversized feed returned unexpected error")) {
        return 1;
    }

    std::expected<size_t, SslError> oversized_extract =
        engine.extract_encrypted_output(&out, static_cast<size_t>(INT_MAX) + 1U);
    if (!expect(!oversized_extract, "oversized extract should fail")) {
        return 1;
    }
    if (!expect(oversized_extract.error().code() == SslErrorCode::kBufferTooLarge,
                "oversized extract returned unexpected error")) {
        return 1;
    }

    // R1-65: SslMemoryBioSession::drain_wbio fast-paths memory BIO via peek + append + consume
    // without zero-filling or invoking BIO_read, while keeping extract_encrypted_output fallback.
    {
        SslMemoryBioSession bio_session;
        bio_session.engine = SslEngine(&ctx);
        if (!expect(bio_session.engine.init_memory_bio().has_value(), "bio_session init_memory_bio failed")) {
            return 1;
        }
        BIO* wbio = SSL_get_wbio(bio_session.engine.native());
        if (!expect(BIO_write(wbio, "zero-fill-free", 14) == 14, "seed bio_session wbio failed")) {
            return 1;
        }
        BIO_set_callback_ex(wbio, reject_bio_read);
        std::string drained_out = "hdr:";
        const auto fast_drained = bio_session.drain_wbio(drained_out);
        BIO_set_callback_ex(wbio, nullptr);
        if (!expect(fast_drained.has_value() &&
                        drained_out == "hdr:zero-fill-free" &&
                        bio_session.engine.pending_encrypted_output() == 0,
                    "drain_wbio memory-BIO fast path failed or invoked BIO_read")) {
            return 1;
        }

        if (!expect(BIO_write(wbio, ":fallback", 9) == 9, "seed fallback wbio failed")) {
            return 1;
        }
        BIO_set_callback_ex(wbio, hide_mem_data_ctrl);
        const auto fallback_drained = bio_session.drain_wbio(drained_out);
        BIO_set_callback_ex(wbio, nullptr);
        if (!expect(fallback_drained.has_value() &&
                        drained_out == "hdr:zero-fill-free:fallback" &&
                        bio_session.engine.pending_encrypted_output() == 0,
                    "drain_wbio fallback path for non-peekable BIO failed")) {
            return 1;
        }

        // SSL-R1-03: feed_ciphertext rejects n > rx_cipher.size() and accepts n == rx_cipher.size().
        const auto over_feed = bio_session.feed_ciphertext(bio_session.rx_cipher.size() + 1);
        if (!expect(!over_feed.has_value() &&
                        over_feed.error().code() == SslErrorCode::kBufferTooLarge,
                    "feed_ciphertext must reject lengths exceeding rx_cipher.size()")) {
            return 1;
        }
        bio_session.rx_cipher.fill('z');
        const auto max_feed = bio_session.feed_ciphertext(bio_session.rx_cipher.size());
        if (!expect(max_feed.has_value() &&
                        bio_session.engine.pending_encrypted_input() == bio_session.rx_cipher.size(),
                    "feed_ciphertext must accept n == rx_cipher.size()")) {
            return 1;
        }
    }

    // SSL-R1-05: SslEngine move constructor and move assignment transfer m_read_corrupted and m_write_corrupted.
    {
        SslEngine src(&ctx);
        if (!expect(src.is_valid(), "src engine invalid")) {
            return 1;
        }
        src.mark_read_corrupted();
        src.mark_write_corrupted();
        if (!expect(src.is_read_corrupted() && src.is_write_corrupted(),
                    "src engine corruption flags not set")) {
            return 1;
        }

        SslEngine moved_ctor(std::move(src));
        if (!expect(moved_ctor.is_read_corrupted() && moved_ctor.is_write_corrupted() &&
                        !src.is_read_corrupted() && !src.is_write_corrupted(),
                    "SslEngine move constructor did not transfer/reset corruption flags")) {
            return 1;
        }

        SslEngine moved_assign(&ctx);
        moved_assign = std::move(moved_ctor);
        if (!expect(moved_assign.is_read_corrupted() && moved_assign.is_write_corrupted() &&
                        !moved_ctor.is_read_corrupted() && !moved_ctor.is_write_corrupted(),
                    "SslEngine move assignment did not transfer/reset corruption flags")) {
            return 1;
        }

        SslEngine clean(&ctx);
        moved_assign = std::move(clean);
        if (!expect(!moved_assign.is_read_corrupted() && !moved_assign.is_write_corrupted(),
                    "moving clean SslEngine over corrupted one must clear corruption flags")) {
            return 1;
        }
    }

    // SSL-R1-09: SslContext ALPN boundaries and SslMemoryBioSession error boundaries.
    {
        SslContext alpn_ctx(SslMethod::TLS_Client);
        if (!expect(alpn_ctx.is_valid(), "alpn_ctx invalid")) {
            return 1;
        }
        const auto empty_alpn = alpn_ctx.set_alpn_protocols({});
        if (!expect(!empty_alpn.has_value() && empty_alpn.error().code() == SslErrorCode::kALPNSetFailed,
                    "empty set_alpn_protocols must fail with kALPNSetFailed")) {
            return 1;
        }
        const auto too_long_alpn = alpn_ctx.set_alpn_protocols({std::string(256, 'a')});
        if (!expect(!too_long_alpn.has_value() && too_long_alpn.error().code() == SslErrorCode::kALPNSetFailed,
                    "oversized element set_alpn_protocols must fail with kALPNSetFailed")) {
            return 1;
        }
        if (!expect(alpn_ctx.set_alpn_protocols({"h2", "http/1.1"}).has_value(),
                    "valid set_alpn_protocols failed")) {
            return 1;
        }

        SslContext srv_alpn_ctx(SslMethod::TLS_Server);
        const auto empty_sel = srv_alpn_ctx.set_alpn_select_protocols({});
        if (!expect(!empty_sel.has_value() && empty_sel.error().code() == SslErrorCode::kALPNSetFailed,
                    "empty set_alpn_select_protocols must fail with kALPNSetFailed")) {
            return 1;
        }
        const auto too_long_sel = srv_alpn_ctx.set_alpn_select_protocols({std::string(256, 'b')});
        if (!expect(!too_long_sel.has_value() && too_long_sel.error().code() == SslErrorCode::kALPNSetFailed,
                    "oversized element set_alpn_select_protocols must fail with kALPNSetFailed")) {
            return 1;
        }
        if (!expect(srv_alpn_ctx.set_alpn_select_protocols({"h2", "http/1.1"}).has_value(),
                    "valid set_alpn_select_protocols failed")) {
            return 1;
        }

        SslMemoryBioSession cfg_session;
        const auto missing_host = cfg_session.configure_client_tls("", "", "", "", false, true);
        if (!expect(!missing_host.has_value() && missing_host.error().code() == SslErrorCode::kSNISetFailed,
                    "configure_client_tls with empty host and verify_identity must fail with kSNISetFailed")) {
            return 1;
        }
        const std::string nul_host("example.com\0evil", 16);
        const auto bad_host = cfg_session.configure_client_tls("", "", "", nul_host, false, false);
        if (!expect(!bad_host.has_value() && bad_host.error().code() == SslErrorCode::kSNISetFailed,
                    "configure_client_tls with embedded NUL host must fail with kSNISetFailed")) {
            return 1;
        }
        if (!expect(cfg_session.configure_client_tls("", "", "", "example.com", false, false).has_value(),
                    "configure_client_tls with valid host failed")) {
            return 1;
        }

        std::string hs_tx;
        const auto step1 = cfg_session.advance_handshake(hs_tx);
        if (!expect(step1.has_value() && *step1 == SslHandshakeStep::kNeedFlushOrRead && !hs_tx.empty(),
                    "advance_handshake should emit ClientHello")) {
            return 1;
        }
        const std::string_view garbage = "not-a-valid-tls-record-header-bytes";
        std::copy(garbage.begin(), garbage.end(), cfg_session.rx_cipher.begin());
        if (!expect(cfg_session.feed_ciphertext(garbage.size()).has_value(),
                    "feed_ciphertext for garbage failed")) {
            return 1;
        }
        std::string err_tx;
        const auto bad_hs = cfg_session.advance_handshake(err_tx);
        if (!expect(!bad_hs.has_value() && bad_hs.error().code() == SslErrorCode::kHandshakeFailed,
                    "advance_handshake on garbage ciphertext must return kHandshakeFailed")) {
            return 1;
        }

        cfg_session.rx_triggered_tx = "pending-ctrl";
        cfg_session.rx_triggered_tx_sent = 0;
        cfg_session.engine.mark_write_corrupted();
        std::string enc_payload = "data";
        const auto bad_enc = cfg_session.encrypt_with_scratch(enc_payload);
        if (!expect(!bad_enc.has_value() && bad_enc.error().code() == SslErrorCode::kWriteFailed,
                    "encrypt_with_scratch on write-corrupted engine must return kWriteFailed")) {
            return 1;
        }
    }

    // SSL-R2-02: SslEngine::read() resets bytesRead and enforces m_read_corrupted;
    // SslMemoryBioSession::decrypt_into() fails cleanly with kReadFailed when read-corrupted.
    {
        SslEngine src_eng(&ctx);
        if (!expect(src_eng.is_valid(), "src_eng invalid")) {
            return 1;
        }
        SslEngine moved_eng(std::move(src_eng));
        char buf[16]{};
        size_t bytes_read = 99;
        if (!expect(src_eng.read(buf, sizeof(buf), bytes_read) == SslIOResult::Error && bytes_read == 0,
                    "read() on moved-from SslEngine must reset bytesRead to 0 and return Error")) {
            return 1;
        }

        if (!expect(moved_eng.init_memory_bio().has_value(), "moved_eng init_memory_bio failed")) {
            return 1;
        }
        moved_eng.mark_read_corrupted();
        BIO* rbio = SSL_get_rbio(moved_eng.native());
        BIO_set_callback_ex(rbio, reject_bio_read);
        bytes_read = 77;
        const auto corrupted_res = moved_eng.read(buf, sizeof(buf), bytes_read);
        BIO_set_callback_ex(rbio, nullptr);
        if (!expect(corrupted_res == SslIOResult::Error && bytes_read == 0,
                    "read() after mark_read_corrupted() must reset bytesRead to 0 and return Error")) {
            return 1;
        }

        struct ScratchRingBuffer {
            std::array<char, 64> storage{};
            size_t produced = 0;

            size_t get_write_iovecs(struct iovec* iovecs, size_t max_iovecs)
            {
                if (max_iovecs == 0 || produced >= storage.size()) {
                    return 0;
                }
                iovecs[0].iov_base = storage.data() + produced;
                iovecs[0].iov_len = storage.size() - produced;
                return 1;
            }

            void produce(size_t n) { produced += n; }
        };

        SslMemoryBioSession corrupted_session;
        corrupted_session.engine = SslEngine(&ctx);
        if (!expect(corrupted_session.engine.init_memory_bio().has_value(),
                    "corrupted_session init_memory_bio failed")) {
            return 1;
        }
        corrupted_session.engine.mark_read_corrupted();
        ScratchRingBuffer ring;
        const auto dec_res = corrupted_session.decrypt_into(ring);
        if (!expect(!dec_res.has_value() &&
                        dec_res.error().code() == SslErrorCode::kReadFailed &&
                        ring.produced == 0,
                    "decrypt_into() after mark_read_corrupted() must fail cleanly with kReadFailed")) {
            return 1;
        }
    }

    // SSL-R3-01: SslEngine::do_handshake() must reject corrupted write/read streams
    // without invoking SSL_do_handshake() or touching rbio/wbio.
    for (const bool corrupt_write : {true, false}) {
        SslEngine hs_eng(&ctx);
        if (!expect(hs_eng.is_valid() && hs_eng.init_memory_bio().has_value(),
                    "hs_eng init_memory_bio failed")) {
            return 1;
        }
        hs_eng.set_connect_state();
        if (corrupt_write) {
            hs_eng.mark_write_corrupted();
        } else {
            hs_eng.mark_read_corrupted();
        }

        size_t bio_hits = 0;
        BIO* rbio = SSL_get_rbio(hs_eng.native());
        BIO* wbio = SSL_get_wbio(hs_eng.native());
        BIO_set_callback_arg(rbio, reinterpret_cast<char*>(&bio_hits));
        BIO_set_callback_ex(rbio, count_bio_ops);
        BIO_set_callback_arg(wbio, reinterpret_cast<char*>(&bio_hits));
        BIO_set_callback_ex(wbio, count_bio_ops);

        const auto hs_res = hs_eng.do_handshake();

        BIO_set_callback_ex(rbio, nullptr);
        BIO_set_callback_arg(rbio, nullptr);
        BIO_set_callback_ex(wbio, nullptr);
        BIO_set_callback_arg(wbio, nullptr);

        if (!expect(hs_res == SslIOResult::Error &&
                        hs_eng.handshake_state() == SslHandshakeState::Failed &&
                        bio_hits == 0,
                    "do_handshake() on corrupted SslEngine must fail immediately without touching BIO")) {
            return 1;
        }
    }

    // SSL-R4-01: SslMemoryBioSession::encrypt_with_scratch() must reject write-corrupted
    // or invalid engines upfront for both empty and non-empty payloads without mutating
    // payload, rx_triggered_tx, rx_triggered_tx_sent, tx_cipher_scratch, or wbio.
    {
        // (a) Write-corrupted initialized engine with seeded rx_triggered_tx, tx_cipher_scratch, and wbio.
        SslMemoryBioSession corrupted_tx_session;
        corrupted_tx_session.engine = SslEngine(&ctx);
        if (!expect(corrupted_tx_session.engine.is_valid() &&
                        corrupted_tx_session.engine.init_memory_bio().has_value(),
                    "corrupted_tx_session init_memory_bio failed")) {
            return 1;
        }
        BIO* wbio = SSL_get_wbio(corrupted_tx_session.engine.native());
        if (!expect(BIO_write(wbio, "seeded-wbio", 11) == 11,
                    "seed corrupted_tx_session wbio failed")) {
            return 1;
        }
        corrupted_tx_session.rx_triggered_tx = "pending-rx-tx";
        corrupted_tx_session.rx_triggered_tx_sent = 0;
        corrupted_tx_session.tx_cipher_scratch = "existing-scratch";
        corrupted_tx_session.engine.mark_write_corrupted();

        std::string empty_payload;
        const auto empty_res = corrupted_tx_session.encrypt_with_scratch(empty_payload);
        if (!expect(!empty_res.has_value() &&
                        empty_res.error().code() == SslErrorCode::kWriteFailed &&
                        empty_payload.empty() &&
                        corrupted_tx_session.rx_triggered_tx == "pending-rx-tx" &&
                        corrupted_tx_session.rx_triggered_tx_sent == 0 &&
                        corrupted_tx_session.tx_cipher_scratch == "existing-scratch" &&
                        corrupted_tx_session.engine.pending_encrypted_output() == 11,
                    "encrypt_with_scratch(empty) on write-corrupted engine must fail without mutating state")) {
            return 1;
        }

        std::string non_empty_payload = "hello";
        const auto non_empty_res = corrupted_tx_session.encrypt_with_scratch(non_empty_payload);
        if (!expect(!non_empty_res.has_value() &&
                        non_empty_res.error().code() == SslErrorCode::kWriteFailed &&
                        non_empty_payload == "hello" &&
                        corrupted_tx_session.rx_triggered_tx == "pending-rx-tx" &&
                        corrupted_tx_session.rx_triggered_tx_sent == 0 &&
                        corrupted_tx_session.tx_cipher_scratch == "existing-scratch" &&
                        corrupted_tx_session.engine.pending_encrypted_output() == 11,
                    "encrypt_with_scratch(non-empty) on write-corrupted engine must fail without mutating state")) {
            return 1;
        }

        // (b) Invalid (default-constructed) engine with seeded rx_triggered_tx and tx_cipher_scratch.
        SslMemoryBioSession invalid_session;
        if (!expect(!invalid_session.engine.is_valid(), "default SslMemoryBioSession engine must be invalid")) {
            return 1;
        }
        invalid_session.rx_triggered_tx = "invalid-rx-tx";
        invalid_session.rx_triggered_tx_sent = 0;
        invalid_session.tx_cipher_scratch = "invalid-scratch";

        std::string invalid_empty;
        const auto invalid_empty_res = invalid_session.encrypt_with_scratch(invalid_empty);
        if (!expect(!invalid_empty_res.has_value() &&
                        invalid_empty_res.error().code() == SslErrorCode::kWriteFailed &&
                        invalid_empty.empty() &&
                        invalid_session.rx_triggered_tx == "invalid-rx-tx" &&
                        invalid_session.rx_triggered_tx_sent == 0 &&
                        invalid_session.tx_cipher_scratch == "invalid-scratch",
                    "encrypt_with_scratch(empty) on invalid engine must fail without mutating state")) {
            return 1;
        }

        std::string invalid_non_empty = "hello";
        const auto invalid_non_empty_res = invalid_session.encrypt_with_scratch(invalid_non_empty);
        if (!expect(!invalid_non_empty_res.has_value() &&
                        invalid_non_empty_res.error().code() == SslErrorCode::kWriteFailed &&
                        invalid_non_empty == "hello" &&
                        invalid_session.rx_triggered_tx == "invalid-rx-tx" &&
                        invalid_session.rx_triggered_tx_sent == 0 &&
                        invalid_session.tx_cipher_scratch == "invalid-scratch",
                    "encrypt_with_scratch(non-empty) on invalid engine must fail without mutating state")) {
            return 1;
        }
    }

    const std::filesystem::path source_path =
        std::filesystem::path(__FILE__).parent_path().parent_path().parent_path().parent_path() /
        "src/cpp/galay-ssl/async/ssl_await.h";
    std::ifstream source(source_path);
    if (!expect(source.good(), "failed to open ssl_await.h")) {
        return 1;
    }
    const std::string source_text((std::istreambuf_iterator<char>(source)),
                                  std::istreambuf_iterator<char>());
    if (!expect(source_text.find("std::abort()") == std::string::npos,
                "SSL awaitable error propagation must not abort the process")) {
        return 1;
    }

    return 0;
}
