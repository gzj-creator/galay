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
