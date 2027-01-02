/**
 * @file t14_security_lifecycle.cc
 * @brief 锁定 OpenSSL 初始化、hostname 校验、RSA OAEP 和 BIO 生命周期边界。
 */

#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-ssl/async/ssl_socket.h>
#include <galay/cpp/galay-ssl/crypto/rsa.h>
#include <galay/cpp/galay-ssl/ssl/ssl_context.h>
#include <galay/cpp/galay-ssl/ssl/ssl_engine.h>

#include <netinet/in.h>
#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cassert>
#include <cstring>
#include <concepts>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

template <typename T, void (*Deleter)(T*)>
using OpenSslPtr = std::unique_ptr<T, decltype(Deleter)>;

void free_bio(BIO* bio)
{
    BIO_free(bio);
}

long count_bio_ops(BIO* bio, int, const char*, size_t, int, long,
                   int result, size_t*)
{
    if (auto* hits = reinterpret_cast<size_t*>(BIO_get_callback_arg(bio))) {
        ++(*hits);
    }
    return result;
}

std::string read_all(const std::filesystem::path& path)
{
    std::ifstream input(path);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

std::filesystem::path project_root()
{
    return std::filesystem::path(__FILE__).parent_path().parent_path().parent_path().parent_path();
}

OpenSslPtr<EVP_PKEY, EVP_PKEY_free> generate_rsa_key()
{
    OpenSslPtr<EVP_PKEY_CTX, EVP_PKEY_CTX_free> ctx(EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr), EVP_PKEY_CTX_free);
    assert(ctx);
    assert(EVP_PKEY_keygen_init(ctx.get()) > 0);
    assert(EVP_PKEY_CTX_set_rsa_keygen_bits(ctx.get(), 2048) > 0);

    EVP_PKEY* raw = nullptr;
    assert(EVP_PKEY_keygen(ctx.get(), &raw) > 0);
    return OpenSslPtr<EVP_PKEY, EVP_PKEY_free>(raw, EVP_PKEY_free);
}

std::string public_key_pem(EVP_PKEY* key)
{
    OpenSslPtr<BIO, free_bio> bio(BIO_new(BIO_s_mem()), free_bio);
    assert(bio);
    assert(PEM_write_bio_PUBKEY(bio.get(), key) == 1);

    BUF_MEM* memory = nullptr;
    BIO_get_mem_ptr(bio.get(), &memory);
    assert(memory != nullptr);
    return {memory->data, memory->length};
}

bool decrypts_with_oaep(EVP_PKEY* key,
                      std::string_view ciphertext,
                      const EVP_MD* digest,
                      std::string_view expectedPlaintext)
{
    OpenSslPtr<EVP_PKEY_CTX, EVP_PKEY_CTX_free> ctx(EVP_PKEY_CTX_new(key, nullptr), EVP_PKEY_CTX_free);
    if (!ctx || EVP_PKEY_decrypt_init(ctx.get()) <= 0) {
        return false;
    }
    if (EVP_PKEY_CTX_set_rsa_padding(ctx.get(), RSA_PKCS1_OAEP_PADDING) <= 0) {
        return false;
    }
    if (EVP_PKEY_CTX_set_rsa_oaep_md(ctx.get(), digest) <= 0) {
        return false;
    }
    if (EVP_PKEY_CTX_set_rsa_mgf1_md(ctx.get(), digest) <= 0) {
        return false;
    }

    std::size_t plainSize = 0;
    const auto* encrypted = reinterpret_cast<const unsigned char*>(ciphertext.data());
    if (EVP_PKEY_decrypt(ctx.get(), nullptr, &plainSize, encrypted, ciphertext.size()) <= 0) {
        return false;
    }

    std::string plaintext(plainSize, '\0');
    if (EVP_PKEY_decrypt(ctx.get(),
                         reinterpret_cast<unsigned char*>(plaintext.data()),
                         &plainSize,
                         encrypted,
                         ciphertext.size()) <= 0) {
        return false;
    }
    plaintext.resize(plainSize);
    return plaintext == expectedPlaintext;
}

void open_ssl_global_init_is_call_once()
{
    const auto source = read_all(project_root() / "src/cpp/galay-ssl/ssl/ssl_context.cc");
    assert(source.find("std::once_flag") != std::string::npos);
    assert(source.find("std::call_once") != std::string::npos);
}

void hostname_return_value_is_checked()
{
    const auto source = read_all(project_root() / "src/cpp/galay-ssl/ssl/ssl_engine.cc");
    assert(source.find("SSL_set1_host(m_ssl, hostname.c_str()) != 1") != std::string::npos);
}

void memory_bio_initialization_is_idempotent()
{
    galay::ssl::SslContext context(galay::ssl::SslMethod::TLS_Client);
    galay::ssl::SslEngine engine(&context);

    assert(engine.init_memory_bio().has_value());
    BIO* firstReadBio = SSL_get_rbio(engine.native());
    BIO* firstWriteBio = SSL_get_wbio(engine.native());
    assert(firstReadBio != nullptr);
    assert(firstWriteBio != nullptr);

    assert(engine.init_memory_bio().has_value());
    assert(SSL_get_rbio(engine.native()) == firstReadBio);
    assert(SSL_get_wbio(engine.native()) == firstWriteBio);
}

void rsa_oaep_uses_sha256_for_oaep_and_mgf1()
{
    auto key = generate_rsa_key();
    const auto publicPem = public_key_pem(key.get());
    auto encrypted = galay::ssl::rsa_oaep_encrypt_with_pem_public_key("galay-rsa-oaep-sha256", publicPem);
    assert(encrypted.has_value());
    assert(decrypts_with_oaep(key.get(), *encrypted, EVP_sha256(), "galay-rsa-oaep-sha256"));
}

void rsa_oaep_sha1_variant_uses_sha1_for_oaep_and_mgf1()
{
    auto key = generate_rsa_key();
    const auto publicPem = public_key_pem(key.get());
    auto encrypted = galay::ssl::rsa_oaep_sha1_encrypt_with_pem_public_key(
        "galay-rsa-oaep-sha1",
        publicPem);
    assert(encrypted.has_value());
    assert(decrypts_with_oaep(key.get(), *encrypted, EVP_sha1(), "galay-rsa-oaep-sha1"));
}

void rsa_oaep_encrypts_empty_payload_with_null_data_pointer()
{
    auto key = generate_rsa_key();
    const auto public_pem = public_key_pem(key.get());
    const std::string_view empty_payload{};
    assert(empty_payload.data() == nullptr && empty_payload.empty());

    const auto encrypted_sha256 = galay::ssl::rsa_oaep_encrypt_with_pem_public_key(empty_payload, public_pem);
    assert(encrypted_sha256.has_value());
    assert(decrypts_with_oaep(key.get(), *encrypted_sha256, EVP_sha256(), ""));

    const auto encrypted_sha1 = galay::ssl::rsa_oaep_sha1_encrypt_with_pem_public_key(empty_payload, public_pem);
    assert(encrypted_sha1.has_value());
    assert(decrypts_with_oaep(key.get(), *encrypted_sha1, EVP_sha1(), ""));
}

void rsa_oaep_rejects_empty_and_oversized_pem_public_key()
{
    const auto empty_sha256 = galay::ssl::rsa_oaep_encrypt_with_pem_public_key("payload", "");
    assert(!empty_sha256.has_value() && empty_sha256.error() == "empty RSA public key");
    const auto empty_sha1 = galay::ssl::rsa_oaep_sha1_encrypt_with_pem_public_key("payload", "");
    assert(!empty_sha1.has_value() && empty_sha1.error() == "empty RSA public key");

    const size_t oversized_len = static_cast<size_t>(std::numeric_limits<int>::max()) + 1U;
    void* mapped = ::mmap(nullptr, oversized_len, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    const char fallback_byte = 'x';
    const std::string_view oversized_pem(
        mapped != MAP_FAILED ? static_cast<const char*>(mapped) : &fallback_byte,
        oversized_len);

    const auto over_sha256 = galay::ssl::rsa_oaep_encrypt_with_pem_public_key("payload", oversized_pem);
    assert(!over_sha256.has_value() && over_sha256.error() == "RSA public key exceeds maximum BIO size");
    const auto over_sha1 = galay::ssl::rsa_oaep_sha1_encrypt_with_pem_public_key("payload", oversized_pem);
    assert(!over_sha1.has_value() && over_sha1.error() == "RSA public key exceeds maximum BIO size");

    if (mapped != MAP_FAILED) {
        assert(::munmap(mapped, oversized_len) == 0);
    }

    // SSL-R1-01: Malformed PEM public key and oversized plaintext payload return error cleanly without leaks.
    const std::string_view malformed_pem =
        "-----BEGIN PUBLIC KEY-----\nnot-valid-base64-key\n-----END PUBLIC KEY-----\n";
    const auto bad_pem_sha256 = galay::ssl::rsa_oaep_encrypt_with_pem_public_key("payload", malformed_pem);
    assert(!bad_pem_sha256.has_value() && !bad_pem_sha256.error().empty());
    const auto bad_pem_sha1 = galay::ssl::rsa_oaep_sha1_encrypt_with_pem_public_key("payload", malformed_pem);
    assert(!bad_pem_sha1.has_value() && !bad_pem_sha1.error().empty());

    auto key = generate_rsa_key();
    const auto public_pem = public_key_pem(key.get());
    const std::string oversized_plaintext(512, 'A');
    const auto too_big_sha256 = galay::ssl::rsa_oaep_encrypt_with_pem_public_key(oversized_plaintext, public_pem);
    assert(!too_big_sha256.has_value() && !too_big_sha256.error().empty());
    const auto too_big_sha1 = galay::ssl::rsa_oaep_sha1_encrypt_with_pem_public_key(oversized_plaintext, public_pem);
    assert(!too_big_sha1.has_value() && !too_big_sha1.error().empty());
}

template <typename T>
concept HasLegacySetSessionTickets = requires(T& ctx) {
    ctx.set_session_tickets(true, 2);
};
static_assert(!HasLegacySetSessionTickets<galay::ssl::SslContext>);
static_assert(std::same_as<
              decltype(std::declval<galay::ssl::SslContext&>().enable_session_tickets(2)),
              std::expected<void, galay::ssl::SslError>>);
static_assert(std::same_as<
              decltype(std::declval<galay::ssl::SslContext&>().disable_session_tickets()),
              std::expected<void, galay::ssl::SslError>>);

void ktls_and_session_tickets_controls_work()
{
    galay::ssl::SslContext serverCtx(galay::ssl::SslMethod::TLS_Server);
    assert(serverCtx.is_valid());
    assert(!serverCtx.is_ktls_enabled());
    assert((SSL_CTX_get_options(serverCtx.native()) & SSL_OP_NO_TICKET) != 0);
    assert(SSL_CTX_get_num_tickets(serverCtx.native()) == 0);

    assert(serverCtx.enable_session_tickets(2).has_value());
    assert((SSL_CTX_get_options(serverCtx.native()) & SSL_OP_NO_TICKET) == 0);
    assert(SSL_CTX_get_num_tickets(serverCtx.native()) == 2);
    assert(serverCtx.error().is_success());

    assert(serverCtx.disable_session_tickets().has_value());
    assert((SSL_CTX_get_options(serverCtx.native()) & SSL_OP_NO_TICKET) != 0);
    assert(SSL_CTX_get_num_tickets(serverCtx.native()) == 0);
    assert(serverCtx.error().is_success());

    {
        galay::ssl::SslContext tempCtx(galay::ssl::SslMethod::TLS_Server);
        galay::ssl::SslContext movedTarget(std::move(tempCtx));
        assert(movedTarget.is_valid() && !tempCtx.is_valid());
        const auto enableOnMoved = tempCtx.enable_session_tickets(2);
        assert(!enableOnMoved.has_value() &&
               enableOnMoved.error().code() == galay::ssl::SslErrorCode::kContextCreateFailed);
        const auto disableOnMoved = tempCtx.disable_session_tickets();
        assert(!disableOnMoved.has_value() &&
               disableOnMoved.error().code() == galay::ssl::SslErrorCode::kContextCreateFailed);
        assert(tempCtx.error().is_success());
    }

    {
        const auto ctxSource = read_all(project_root() / "src/cpp/galay-ssl/ssl/ssl_context.cc");
        const auto fnPos = ctxSource.find("SslContext::enable_session_tickets");
        assert(fnPos != std::string::npos);
        const auto setNumPos = ctxSource.find("SSL_CTX_set_num_tickets(m_ctx, num_tickets)", fnPos);
        const auto clearOptPos = ctxSource.find("SSL_CTX_clear_options(m_ctx, SSL_OP_NO_TICKET)", fnPos);
        assert(setNumPos != std::string::npos && clearOptPos != std::string::npos && setNumPos < clearOptPos);
    }

#ifdef SSL_OP_ENABLE_KTLS
    auto ktlsRes = serverCtx.enable_ktls(true);
    assert(ktlsRes.has_value());
    assert(serverCtx.is_ktls_enabled());
#endif

    galay::ssl::SslEngine engine(&serverCtx);
    assert(engine.init_memory_bio().has_value());
    assert(!engine.is_ktls_send_enabled());
    assert(!engine.is_ktls_recv_enabled());

    galay::ssl::SslContext clientCtx(galay::ssl::SslMethod::TLS_Client);
    galay::ssl::SslEngine clientEngine(&clientCtx);
    assert(clientEngine.set_hostname("127.0.0.1").has_value());
    assert(SSL_get_servername(clientEngine.native(), TLSEXT_NAMETYPE_host_name) == nullptr);
    assert(clientEngine.set_hostname("::1").has_value());
    assert(SSL_get_servername(clientEngine.native(), TLSEXT_NAMETYPE_host_name) == nullptr);
    assert(clientEngine.set_hostname("[::1]").has_value());
    assert(SSL_get_servername(clientEngine.native(), TLSEXT_NAMETYPE_host_name) == nullptr);
    assert(clientEngine.set_sni_hostname("127.0.0.1").has_value());
    assert(SSL_get_servername(clientEngine.native(), TLSEXT_NAMETYPE_host_name) == nullptr);
    assert(clientEngine.set_sni_hostname("::1").has_value());
    assert(SSL_get_servername(clientEngine.native(), TLSEXT_NAMETYPE_host_name) == nullptr);
    assert(clientEngine.set_sni_hostname("[::1]").has_value());
    assert(SSL_get_servername(clientEngine.native(), TLSEXT_NAMETYPE_host_name) == nullptr);
    assert(clientEngine.set_sni_hostname("api.example.com").has_value());
    assert(std::string_view(SSL_get_servername(clientEngine.native(), TLSEXT_NAMETYPE_host_name)) ==
           "api.example.com");

    // SSL-R1-04: Reject embedded NUL bytes in both set_sni_hostname and set_hostname.
    const std::string nul_domain("api.example.com\0evil.com", 24);
    const std::string nul_ipv4("127.0.0.1\0extra", 15);
    const std::string nul_ipv6("[::1\0]", 6);
    for (const auto& bad_host : {nul_domain, nul_ipv4, nul_ipv6}) {
        const auto sni_res = clientEngine.set_sni_hostname(bad_host);
        assert(!sni_res.has_value() && sni_res.error().code() == galay::ssl::SslErrorCode::kSNISetFailed);
        const auto host_res = clientEngine.set_hostname(bad_host);
        assert(!host_res.has_value() && host_res.error().code() == galay::ssl::SslErrorCode::kSNISetFailed);
    }
}

bool pump_bio_bytes(galay::ssl::SslEngine& from, galay::ssl::SslEngine& to)
{
    std::vector<char> scratch(16384);
    bool moved = false;
    while (from.pending_encrypted_output() > 0) {
        auto out = from.extract_encrypted_output(scratch.data(), scratch.size());
        assert(out.has_value() && *out > 0);
        auto in = to.feed_encrypted_input(scratch.data(), *out);
        assert(in.has_value() && *in == *out);
        moved = true;
    }
    return moved;
}

void complete_in_memory_handshake(galay::ssl::SslEngine& client, galay::ssl::SslEngine& server)
{
    for (int step = 0; step < 32; ++step) {
        const auto c_res = client.is_handshake_completed()
            ? galay::ssl::SslIOResult::Success
            : client.do_handshake();
        const bool c_moved = pump_bio_bytes(client, server);
        const auto s_res = server.is_handshake_completed()
            ? galay::ssl::SslIOResult::Success
            : server.do_handshake();
        const bool s_moved = pump_bio_bytes(server, client);
        if (c_res == galay::ssl::SslIOResult::Success &&
            s_res == galay::ssl::SslIOResult::Success &&
            !c_moved && !s_moved) {
            return;
        }
    }
    assert(false && "in-memory TLS handshake did not converge");
}

void engine_read_write_clamp_oversized_length()
{
    const auto certs_dir = project_root() / "test/cpp/ssl/certs";
    galay::ssl::SslContext srv_ctx(galay::ssl::SslMethod::TLS_Server);
    galay::ssl::SslContext cli_ctx(galay::ssl::SslMethod::TLS_Client);
    assert(srv_ctx.is_valid() && cli_ctx.is_valid());
    assert(srv_ctx.load_certificate((certs_dir / "server.crt").string()).has_value());
    assert(srv_ctx.load_private_key((certs_dir / "server.key").string()).has_value());
    srv_ctx.set_verify_mode(galay::ssl::SslVerifyMode::None);
    cli_ctx.set_verify_mode(galay::ssl::SslVerifyMode::None);

    galay::ssl::SslEngine srv(&srv_ctx);
    galay::ssl::SslEngine cli(&cli_ctx);
    assert(srv.init_memory_bio().has_value());
    assert(cli.init_memory_bio().has_value());
    srv.set_accept_state();
    cli.set_connect_state();
    complete_in_memory_handshake(cli, srv);

    const size_t oversized = static_cast<size_t>(std::numeric_limits<int>::max()) + 1024U;
    char plain_buf[64]{};
    size_t bytes_read = 99;
    // Empty rbio with length > INT_MAX must clamp to INT_MAX and return WantRead, not Error.
    assert(srv.read(plain_buf, oversized, bytes_read) == galay::ssl::SslIOResult::WantRead);
    assert(bytes_read == 0);

    size_t bytes_written = 0;
    assert(cli.write("clamp", 5, bytes_written) == galay::ssl::SslIOResult::Success);
    assert(bytes_written == 5);
    assert(pump_bio_bytes(cli, srv));

    assert(srv.read(plain_buf, oversized, bytes_read) == galay::ssl::SslIOResult::Success);
    assert(bytes_read == 5);
    assert(std::string_view(plain_buf, bytes_read) == "clamp");
}

void poll_recv_flushes_pending_wbio_before_read()
{
    const auto certs_dir = project_root() / "test/cpp/ssl/certs";
    galay::ssl::SslContext srv_ctx(galay::ssl::SslMethod::TLS_Server);
    galay::ssl::SslContext cli_ctx(galay::ssl::SslMethod::TLS_Client);
    assert(srv_ctx.load_certificate((certs_dir / "server.crt").string()).has_value());
    assert(srv_ctx.load_private_key((certs_dir / "server.key").string()).has_value());
    srv_ctx.set_verify_mode(galay::ssl::SslVerifyMode::None);
    cli_ctx.set_verify_mode(galay::ssl::SslVerifyMode::None);

    galay::ssl::SslSocket cli_sock(&cli_ctx);
    assert(cli_sock.is_valid());
    galay::ssl::SslOperationDriver driver(&cli_sock);
    driver.start_handshake();

    galay::ssl::SslEngine srv(&srv_ctx);
    assert(srv.init_memory_bio().has_value());
    srv.set_accept_state();
    complete_in_memory_handshake(*cli_sock.engine(), srv);

    // Queue pending encrypted output in wbio while rbio is empty, simulating a post-handshake
    // protocol record (e.g. TLS 1.3 KeyUpdate response) generated before SSL_read returns WantRead.
    assert(SSL_key_update(cli_sock.engine()->native(), SSL_KEY_UPDATE_NOT_REQUESTED) == 1);
    assert(cli_sock.engine()->do_handshake() == galay::ssl::SslIOResult::Success ||
           cli_sock.engine()->pending_encrypted_output() > 0);
    if (cli_sock.engine()->pending_encrypted_output() == 0) {
        assert(BIO_write(SSL_get_wbio(cli_sock.engine()->native()), "pending", 7) == 7);
    }
    assert(cli_sock.engine()->pending_encrypted_output() > 0);

    char recv_buf[32]{};
    driver.start_recv(recv_buf, sizeof(recv_buf));
    const auto action = driver.poll();
    assert(action.kind == galay::ssl::SslOperationDriver::WaitKind::kWrite);
    assert(driver.send_context().m_length > 0);

    const int raw_fd = cli_sock.handle().fd;
    if (raw_fd >= 0) {
        assert(::close(raw_fd) == 0);
    }
}

void poll_recv_skips_wbio_flush_when_write_corrupted()
{
    const auto certs_dir = project_root() / "test/cpp/ssl/certs";
    galay::ssl::SslContext srv_ctx(galay::ssl::SslMethod::TLS_Server);
    galay::ssl::SslContext cli_ctx(galay::ssl::SslMethod::TLS_Client);
    assert(srv_ctx.load_certificate((certs_dir / "server.crt").string()).has_value());
    assert(srv_ctx.load_private_key((certs_dir / "server.key").string()).has_value());
    srv_ctx.set_verify_mode(galay::ssl::SslVerifyMode::None);
    cli_ctx.set_verify_mode(galay::ssl::SslVerifyMode::None);

    galay::ssl::SslSocket cli_sock(&cli_ctx);
    assert(cli_sock.is_valid());
    galay::ssl::SslOperationDriver driver(&cli_sock);
    driver.start_handshake();

    galay::ssl::SslEngine srv(&srv_ctx);
    assert(srv.init_memory_bio().has_value());
    srv.set_accept_state();
    complete_in_memory_handshake(*cli_sock.engine(), srv);

    // Queue residual wbio bytes with empty rbio, then latch write corruption.
    assert(BIO_write(SSL_get_wbio(cli_sock.engine()->native()), "pending", 7) == 7);
    assert(cli_sock.engine()->pending_encrypted_output() > 0);
    cli_sock.engine()->mark_write_corrupted();

    char recv_buf[32]{};
    driver.start_recv(recv_buf, sizeof(recv_buf));
    const auto action = driver.poll();
    assert(!driver.completed());
    assert(action.kind == galay::ssl::SslOperationDriver::WaitKind::kRead);
    assert(action.context == &driver.recv_context());

    // Peer sends application data; recv completes normally despite corrupted write stream.
    size_t written = 0;
    assert(srv.write("peer-ok", 7, written) == galay::ssl::SslIOResult::Success && written == 7);
    std::vector<char> cipher(srv.pending_encrypted_output());
    const auto extracted = srv.extract_encrypted_output(cipher.data(), cipher.size());
    assert(extracted.has_value() && *extracted > 0 && *extracted <= driver.recv_context().m_length);
    std::memcpy(driver.recv_context().m_buffer, cipher.data(), *extracted);
    driver.on_read(*extracted);

    const auto action2 = driver.poll();
    assert(action2.kind == galay::ssl::SslOperationDriver::WaitKind::kNone);
    assert(driver.completed());
    const auto res = driver.take_recv_result();
    assert(res.has_value() && *res == 7 && std::string_view(recv_buf, 7) == "peer-ok");

    const int raw_fd = cli_sock.handle().fd;
    if (raw_fd >= 0) {
        assert(::close(raw_fd) == 0);
    }
}

void write_timeout_latches_write_corruption_and_ctx_callbacks_outlive_ssl_context()
{
    const auto certs_dir = project_root() / "test/cpp/ssl/certs";

    // P0-20 regression: heap-allocate SslContext, register ALPN select list, ticket keys,
    // and custom verify callback, construct SslEngines (retaining SSL_CTX via OpenSSL refcount),
    // then DESTROY SslContext BEFORE running the handshake that invokes those callbacks!
    std::unique_ptr<galay::ssl::SslEngine> srv_engine;
    std::unique_ptr<galay::ssl::SslEngine> cli_engine;
    std::atomic<int> verify_hits{0};

    {
        auto srv_ctx = std::make_unique<galay::ssl::SslContext>(galay::ssl::SslMethod::TLS_Server);
        auto cli_ctx = std::make_unique<galay::ssl::SslContext>(galay::ssl::SslMethod::TLS_Client);
        assert(srv_ctx->is_valid() && cli_ctx->is_valid());
        assert(srv_ctx->load_certificate((certs_dir / "server.crt").string()).has_value());
        assert(srv_ctx->load_private_key((certs_dir / "server.key").string()).has_value());
        assert(cli_ctx->load_ca_certificate((certs_dir / "ca.crt").string()).has_value());

        assert(srv_ctx->enable_session_tickets(1).has_value());
        assert(srv_ctx->set_alpn_select_protocols({"h2", "http/1.1"}).has_value());
        cli_ctx->set_verify_mode(galay::ssl::SslVerifyMode::Peer, [&verify_hits](bool, X509_STORE_CTX*) -> bool {
            verify_hits.fetch_add(1, std::memory_order_relaxed);
            return true;
        });
        assert(cli_ctx->set_alpn_protocols({"h2", "http/1.1"}).has_value());

        srv_engine = std::make_unique<galay::ssl::SslEngine>(srv_ctx.get());
        cli_engine = std::make_unique<galay::ssl::SslEngine>(cli_ctx.get());
        assert(srv_engine->init_memory_bio().has_value());
        assert(cli_engine->init_memory_bio().has_value());
        assert(cli_engine->set_sni_hostname("localhost").has_value());
        srv_engine->set_accept_state();
        cli_engine->set_connect_state();
    } // Both SslContext instances destroyed here while SslEngines remain alive!

    complete_in_memory_handshake(*cli_engine, *srv_engine);
    assert(cli_engine->get_alpn_protocol() == "h2");
    assert(verify_hits.load(std::memory_order_relaxed) >= 1);

    // P0-19 regression: SslOperationDriver::mark_send_timed_out() during an active SEND
    // permanently latches write corruption on SslEngine so subsequent sends fail closed.
    galay::ssl::SslContext srv_ctx2(galay::ssl::SslMethod::TLS_Server);
    assert(srv_ctx2.load_certificate((certs_dir / "server.crt").string()).has_value());
    assert(srv_ctx2.load_private_key((certs_dir / "server.key").string()).has_value());
    srv_ctx2.set_verify_mode(galay::ssl::SslVerifyMode::None);
    galay::ssl::SslEngine srv_engine2(&srv_ctx2);
    assert(srv_engine2.init_memory_bio().has_value());
    srv_engine2.set_accept_state();

    galay::ssl::SslContext sock_ctx(galay::ssl::SslMethod::TLS_Client);
    sock_ctx.set_verify_mode(galay::ssl::SslVerifyMode::None);
    galay::ssl::SslSocket sock(&sock_ctx);
    assert(sock.is_valid());
    galay::ssl::SslOperationDriver driver(&sock);
    driver.start_handshake();
    complete_in_memory_handshake(*sock.engine(), srv_engine2);
    assert(!sock.engine()->is_write_corrupted());

    driver.start_send("hello-tls", 9);
    const auto first_wait = driver.poll();
    assert(first_wait.kind == galay::ssl::SslOperationDriver::WaitKind::kWrite);
    driver.mark_send_timed_out();
    assert(sock.engine()->is_write_corrupted());

    size_t written = 99;
    assert(sock.engine()->write("retry", 5, written) == galay::ssl::SslIOResult::Error);
    assert(written == 0);

    galay::ssl::SslOperationDriver driver2(&sock);
    driver2.start_send("retry", 5);
    const auto second_wait = driver2.poll();
    assert(second_wait.kind == galay::ssl::SslOperationDriver::WaitKind::kNone);
    assert(driver2.completed());
    assert(!driver2.take_send_result().has_value());

    const int raw_fd = sock.handle().fd;
    if (raw_fd >= 0) {
        assert(::close(raw_fd) == 0);
    }
}

galay::kernel::Task<void> large_payload_server_task(galay::ssl::SslSocket accept_sock,
                                                     galay::ssl::SslContext* ctx_ptr,
                                                     std::atomic<bool>* ok_out,
                                                     size_t large_send_bytes,
                                                     size_t large_echo_bytes)
{
    galay::kernel::Host client_host;
    auto acc = co_await accept_sock.accept(&client_host);
    if (!acc.has_value()) {
        auto l_cl = co_await accept_sock.close();
        assert(l_cl.has_value());
        co_return;
    }
    galay::ssl::SslSocket conn(ctx_ptr, *acc);
    if (!conn.option().handle_non_block().has_value() || !(co_await conn.handshake()).has_value()) {
        auto c_cl = co_await conn.close();
        auto l_cl = co_await accept_sock.close();
        assert(c_cl.has_value() && l_cl.has_value());
        co_return;
    }

    std::vector<char> received(large_send_bytes, '\0');
    size_t offset = 0;
    while (offset < received.size()) {
        auto r = co_await conn.recv(received.data() + offset, received.size() - offset);
        if (!r.has_value() || *r == 0) {
            break;
        }
        offset += *r;
    }

    bool pattern_matches = (offset == large_send_bytes);
    for (size_t i = 0; pattern_matches && i < received.size(); ++i) {
        if (received[i] != static_cast<char>((i * 131U + 17U) & 0x7fU)) {
            pattern_matches = false;
        }
    }

    bool echo_sent = false;
    if (pattern_matches) {
        auto s = co_await conn.send(received.data(), large_echo_bytes);
        echo_sent = s.has_value() && *s == large_echo_bytes;
    }

    auto sd = co_await conn.shutdown();
    auto c_cl = co_await conn.close();
    auto l_cl = co_await accept_sock.close();
    if (sd.has_value() && c_cl.has_value() && l_cl.has_value() && echo_sent) {
        ok_out->store(true, std::memory_order_release);
    }
    co_return;
}

galay::kernel::Task<bool> large_payload_client_task(galay::ssl::SslContext* cli_ctx,
                                                    uint16_t port,
                                                    size_t large_send_bytes,
                                                    size_t large_echo_bytes)
{
    galay::ssl::SslSocket client(cli_ctx);
    if (!client.is_valid() || !client.option().handle_non_block().has_value()) {
        co_return false;
    }
    if (!(co_await client.connect(galay::kernel::Host(galay::kernel::IPType::IPV4, "127.0.0.1", port))).has_value() ||
        !(co_await client.handshake()).has_value()) {
        auto cl = co_await client.close();
        co_return cl.has_value() && false;
    }

    std::vector<char> payload(large_send_bytes);
    for (size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<char>((i * 131U + 17U) & 0x7fU);
    }

    // Single >4MB send() must not fail with SslErrorCode::kUnknown at 64 x 64KB chunks.
    auto sent = co_await client.send(payload.data(), payload.size());
    if (!sent.has_value() || *sent != payload.size()) {
        auto cl = co_await client.close();
        co_return cl.has_value() && false;
    }

    std::vector<char> echoed(large_echo_bytes, '\0');
    size_t got = 0;
    while (got < echoed.size()) {
        auto r = co_await client.recv(echoed.data() + got, echoed.size() - got);
        if (!r.has_value() || *r == 0) {
            auto cl = co_await client.close();
            co_return cl.has_value() && false;
        }
        got += *r;
    }

    for (size_t i = 0; i < echoed.size(); ++i) {
        if (echoed[i] != payload[i]) {
            auto cl = co_await client.close();
            co_return cl.has_value() && false;
        }
    }

    auto sd = co_await client.shutdown();
    auto cl = co_await client.close();
    co_return sd.has_value() && cl.has_value();
}

void large_payload_loopback_succeeds()
{
    static constexpr size_t kLargeSendBytes = 5 * 1024 * 1024; // > 4MB (80 x 64KB chunks > 64)
    static constexpr size_t kLargeEchoBytes = 2 * 1024 * 1024; // > 1MB (128 x 16KB chunks > 64)

    const auto certs_dir = project_root() / "test/cpp/ssl/certs";
    galay::ssl::SslContext srv_ctx(galay::ssl::SslMethod::TLS_Server);
    galay::ssl::SslContext cli_ctx(galay::ssl::SslMethod::TLS_Client);
    assert(srv_ctx.load_certificate((certs_dir / "server.crt").string()).has_value());
    assert(srv_ctx.load_private_key((certs_dir / "server.key").string()).has_value());
    srv_ctx.set_verify_mode(galay::ssl::SslVerifyMode::None);
    cli_ctx.set_verify_mode(galay::ssl::SslVerifyMode::None);

    galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(2)
        .parallel_scheduler_count(0)
        .build();
    assert(rt.start().has_value());

    galay::ssl::SslSocket listener(&srv_ctx);
    assert(listener.is_valid());
    assert(listener.option().handle_reuse_addr().has_value());
    assert(listener.option().handle_non_block().has_value());
    assert(listener.bind(galay::kernel::Host(galay::kernel::IPType::IPV4, "127.0.0.1", 0)).has_value());
    assert(listener.listen(16).has_value());

    sockaddr_in bound{};
    socklen_t bound_len = sizeof(bound);
    assert(::getsockname(listener.handle().fd, reinterpret_cast<sockaddr*>(&bound), &bound_len) == 0);
    const uint16_t port = ntohs(bound.sin_port);
    assert(port != 0);

    std::atomic<bool> server_ok{false};
    auto server_join = rt.spawn_io(large_payload_server_task(
        std::move(listener), &srv_ctx, &server_ok, kLargeSendBytes, kLargeEchoBytes));
    assert(server_join.has_value());

    auto client_ok = rt.block_on_io(large_payload_client_task(
        &cli_ctx, port, kLargeSendBytes, kLargeEchoBytes));

    assert(server_join->join().has_value());
    rt.stop();
    assert(client_ok.has_value() && *client_ok);
    assert(server_ok.load(std::memory_order_acquire));
}

void p1_shutdown_buffered_close_notify_keyupdate_and_threadsafe_err()
{
    const auto certs_dir = project_root() / "test/cpp/ssl/certs";

    // P1-21: Concurrent failed load_certificate / load_private_key across threads must be race-free
    {
        std::vector<std::thread> workers;
        for (int t = 0; t < 4; ++t) {
            workers.emplace_back([t]() {
                for (int i = 0; i < 8; ++i) {
                    galay::ssl::SslContext ctx(galay::ssl::SslMethod::TLS_Server);
                    assert(!ctx.load_certificate("/nonexistent/cert_" + std::to_string(t) + ".pem").has_value());
                    assert(!ctx.load_private_key("/nonexistent/key_" + std::to_string(t) + ".pem").has_value());
                }
            });
        }
        for (auto& w : workers) {
            w.join();
        }
    }

    // P1-20 & P1-19: In-memory TLS 1.3 driver verification
    galay::ssl::SslContext srv_ctx(galay::ssl::SslMethod::TLS_1_3_Server);
    galay::ssl::SslContext cli_ctx(galay::ssl::SslMethod::TLS_1_3_Client);
    assert(srv_ctx.load_certificate((certs_dir / "server.crt").string()).has_value());
    assert(srv_ctx.load_private_key((certs_dir / "server.key").string()).has_value());
    srv_ctx.set_verify_mode(galay::ssl::SslVerifyMode::None);
    cli_ctx.set_verify_mode(galay::ssl::SslVerifyMode::None);

    galay::ssl::SslSocket cli_sock(&cli_ctx);
    assert(cli_sock.is_valid());
    galay::ssl::SslOperationDriver driver(&cli_sock);
    driver.start_handshake();

    galay::ssl::SslEngine srv(&srv_ctx);
    assert(srv.init_memory_bio().has_value());
    srv.set_accept_state();
    complete_in_memory_handshake(*cli_sock.engine(), srv);

    // P1-20: Peer sends KeyUpdate(update_requested) + application data; pure recv must flush KeyUpdate reply!
    assert(SSL_key_update(srv.native(), SSL_KEY_UPDATE_REQUESTED) == 1);
    size_t srv_written = 0;
    assert(srv.write("key-upd", 7, srv_written) == galay::ssl::SslIOResult::Success && srv_written == 7);
    assert(pump_bio_bytes(srv, *cli_sock.engine()));

    char rbuf[32]{};
    driver.start_recv(rbuf, sizeof(rbuf));
    auto recv_act = driver.poll();
    assert(!driver.completed());
    assert(recv_act.kind == galay::ssl::SslOperationDriver::WaitKind::kWrite);
    const size_t ku_reply_len = driver.send_context().m_length;
    assert(ku_reply_len > 0);
    // Feed client's KeyUpdate response to server and mark write done on driver
    assert(srv.feed_encrypted_input(driver.send_context().m_buffer, ku_reply_len).has_value());
    driver.on_write(ku_reply_len);
    assert(driver.completed());
    auto recv_res = driver.take_recv_result();
    assert(recv_res.has_value() && *recv_res == 7 && std::string_view(rbuf, 7) == "key-upd");

    // P1-19: Peer sends close_notify into client's rbio BEFORE client starts shutdown.
    // After client flushes its own close_notify, second SSL_shutdown() must complete immediately without WaitKind::kRead!
    (void)srv.shutdown();
    assert(pump_bio_bytes(srv, *cli_sock.engine()));

    driver.start_shutdown();
    auto sd_act1 = driver.poll();
    assert(!driver.completed());
    assert(sd_act1.kind == galay::ssl::SslOperationDriver::WaitKind::kWrite);
    const size_t cn_len = driver.send_context().m_length;
    assert(cn_len > 0);
    driver.on_write(cn_len);

    auto sd_act2 = driver.poll();
    assert(sd_act2.kind == galay::ssl::SslOperationDriver::WaitKind::kNone);
    assert(driver.completed());
    assert(driver.take_shutdown_result().has_value());

    for (const bool zero_write : {false, true}) {
        galay::ssl::SslSocket client(&cli_ctx);
        galay::ssl::SslOperationDriver closing(&client);
        closing.start_handshake();
        galay::ssl::SslEngine peer(&srv_ctx);
        assert(peer.init_memory_bio().has_value());
        peer.set_accept_state();
        complete_in_memory_handshake(*client.engine(), peer);
        closing.start_shutdown();
        assert(closing.poll().kind == galay::ssl::SslOperationDriver::WaitKind::kWrite);
        if (zero_write) {
            closing.on_write(size_t{0});
        } else {
            closing.on_write(std::unexpected(galay::kernel::IOError(galay::kernel::kSendFailed, EPIPE)));
        }
        assert(closing.completed());
        assert(client.engine()->is_write_corrupted());
        assert(closing.send_context().m_buffer == nullptr && closing.send_context().m_length == 0);
        const auto failed = closing.take_shutdown_result();
        assert(!failed && failed.error().code() == galay::ssl::SslErrorCode::kShutdownFailed);
    }

    // SSL-R1-06: on_read in OperationKind::kNone releases read buffer without polluting send_context.
    {
        galay::ssl::SslSocket idle_sock(&cli_ctx);
        assert(idle_sock.is_valid());
        galay::ssl::SslOperationDriver idle_driver(&idle_sock);
        char sentinel_recv[8]{};
        const char sentinel_send[8]{};
        for (const bool use_error : {false, true}) {
            idle_driver.recv_context().m_buffer = sentinel_recv;
            idle_driver.recv_context().m_length = sizeof(sentinel_recv);
            idle_driver.send_context().m_buffer = sentinel_send;
            idle_driver.send_context().m_length = sizeof(sentinel_send);
            if (use_error) {
                idle_driver.on_read(std::unexpected(galay::kernel::IOError(galay::kernel::kReadFailed, EIO)));
            } else {
                idle_driver.on_read(size_t{0});
            }
            assert(!idle_driver.completed());
            assert(idle_driver.recv_context().m_buffer == nullptr && idle_driver.recv_context().m_length == 0);
            assert(idle_driver.send_context().m_buffer == sentinel_send &&
                   idle_driver.send_context().m_length == sizeof(sentinel_send));
        }
    }

    // SSL-R1-07: on_handshake_write and on_send_write failures latch write corruption and clear send_context.
    for (const bool zero_write : {false, true}) {
        galay::ssl::SslSocket hs_client(&cli_ctx);
        assert(hs_client.is_valid());
        galay::ssl::SslOperationDriver hs_driver(&hs_client);
        hs_driver.start_handshake();
        assert(hs_driver.poll().kind == galay::ssl::SslOperationDriver::WaitKind::kWrite);
        assert(!hs_client.engine()->is_write_corrupted());
        if (zero_write) {
            hs_driver.on_write(size_t{0});
        } else {
            hs_driver.on_write(std::unexpected(galay::kernel::IOError(galay::kernel::kSendFailed, EPIPE)));
        }
        assert(hs_driver.completed());
        assert(hs_client.engine()->is_write_corrupted());
        assert(hs_driver.send_context().m_buffer == nullptr && hs_driver.send_context().m_length == 0);
        const auto hs_res = hs_driver.take_handshake_result();
        assert(!hs_res && hs_res.error().code() == galay::ssl::SslErrorCode::kHandshakeFailed);

        galay::ssl::SslSocket send_client(&cli_ctx);
        assert(send_client.is_valid());
        galay::ssl::SslOperationDriver send_driver(&send_client);
        send_driver.start_handshake();
        galay::ssl::SslEngine send_peer(&srv_ctx);
        assert(send_peer.init_memory_bio().has_value());
        send_peer.set_accept_state();
        complete_in_memory_handshake(*send_client.engine(), send_peer);
        send_driver.start_send("hello", 5);
        assert(send_driver.poll().kind == galay::ssl::SslOperationDriver::WaitKind::kWrite);
        assert(!send_client.engine()->is_write_corrupted());
        if (zero_write) {
            send_driver.on_write(size_t{0});
        } else {
            send_driver.on_write(std::unexpected(galay::kernel::IOError(galay::kernel::kSendFailed, EPIPE)));
        }
        assert(send_driver.completed());
        assert(send_client.engine()->is_write_corrupted());
        assert(send_driver.send_context().m_buffer == nullptr && send_driver.send_context().m_length == 0);
        const auto send_res = send_driver.take_send_result();
        assert(!send_res && send_res.error().code() == galay::ssl::SslErrorCode::kWriteFailed);
    }

    // Also verify that if post-handshake control write fails AFTER plaintext was already decrypted,
    // driver still delivers the decrypted plaintext, clears send_context, and marks write corrupted.
    for (const bool zero_write : {false, true}) {
        galay::ssl::SslSocket cli_sock2(&cli_ctx);
        galay::ssl::SslOperationDriver driver2(&cli_sock2);
        driver2.start_handshake();
        galay::ssl::SslEngine srv2(&srv_ctx);
        assert(srv2.init_memory_bio().has_value());
        srv2.set_accept_state();
        complete_in_memory_handshake(*cli_sock2.engine(), srv2);

        assert(SSL_key_update(srv2.native(), SSL_KEY_UPDATE_REQUESTED) == 1);
        size_t w2 = 0;
        assert(srv2.write("kept", 4, w2) == galay::ssl::SslIOResult::Success && w2 == 4);
        assert(pump_bio_bytes(srv2, *cli_sock2.engine()));

        char rbuf2[16]{};
        driver2.start_recv(rbuf2, sizeof(rbuf2));
        auto act2 = driver2.poll();
        assert(act2.kind == galay::ssl::SslOperationDriver::WaitKind::kWrite);
        if (zero_write) {
            driver2.on_write(size_t{0});
        } else {
            driver2.on_write(std::unexpected(galay::kernel::IOError(galay::kernel::kSendFailed, EPIPE)));
        }
        assert(driver2.completed());
        assert(driver2.send_context().m_buffer == nullptr && driver2.send_context().m_length == 0);
        auto res2 = driver2.take_recv_result();
        assert(res2.has_value() && *res2 == 4 && std::string_view(rbuf2, 4) == "kept");
        assert(cli_sock2.engine()->is_write_corrupted());
        if (cli_sock2.handle().fd >= 0) {
            assert(::close(cli_sock2.handle().fd) == 0);
        }
    }

    // SSL-R2-05: on_recv_write() failure with null socket must not dereference null and must clear send_context.
    for (const bool zero_write : {false, true}) {
        galay::ssl::SslOperationDriver null_driver(nullptr);
        char rbuf_null[8]{};
        null_driver.start_recv(rbuf_null, sizeof(rbuf_null));
        const char sentinel_tx[4]{'a', 'b', 'c', 'd'};
        null_driver.send_context().m_buffer = sentinel_tx;
        null_driver.send_context().m_length = sizeof(sentinel_tx);
        if (zero_write) {
            null_driver.on_write(size_t{0});
        } else {
            null_driver.on_write(std::unexpected(galay::kernel::IOError(galay::kernel::kSendFailed, EPIPE)));
        }
        assert(null_driver.completed());
        assert(null_driver.send_context().m_buffer == nullptr && null_driver.send_context().m_length == 0);
        const auto null_res = null_driver.take_recv_result();
        assert(!null_res.has_value() && null_res.error().code() == galay::ssl::SslErrorCode::kReadFailed);
    }

    // SSL-R3-01 (driver level): start_handshake() on write-corrupted or read-corrupted socket
    // must fail immediately with kHandshakeFailed without invoking SSL_do_handshake() or RECV.
    {
        galay::ssl::SslSocket write_corrupt_sock(&cli_ctx);
        assert(write_corrupt_sock.is_valid());
        galay::ssl::SslOperationDriver driver_wc(&write_corrupt_sock);
        driver_wc.start_handshake();
        assert(driver_wc.poll().kind == galay::ssl::SslOperationDriver::WaitKind::kWrite);
        driver_wc.on_write(std::unexpected(galay::kernel::IOError(galay::kernel::kSendFailed, EPIPE)));
        assert(driver_wc.completed());
        assert(write_corrupt_sock.engine()->is_write_corrupted());
        const auto first_fail = driver_wc.take_handshake_result();
        assert(!first_fail && first_fail.error().code() == galay::ssl::SslErrorCode::kHandshakeFailed);

        size_t bio_hits = 0;
        BIO* rbio = SSL_get_rbio(write_corrupt_sock.engine()->native());
        BIO* wbio = SSL_get_wbio(write_corrupt_sock.engine()->native());
        BIO_set_callback_arg(rbio, reinterpret_cast<char*>(&bio_hits));
        BIO_set_callback_ex(rbio, count_bio_ops);
        BIO_set_callback_arg(wbio, reinterpret_cast<char*>(&bio_hits));
        BIO_set_callback_ex(wbio, count_bio_ops);

        driver_wc.start_handshake();
        assert(driver_wc.completed());
        const auto retry_act = driver_wc.poll();
        assert(retry_act.kind == galay::ssl::SslOperationDriver::WaitKind::kNone);
        const auto retry_res = driver_wc.take_handshake_result();
        assert(!retry_res && retry_res.error().code() == galay::ssl::SslErrorCode::kHandshakeFailed);

        BIO_set_callback_ex(rbio, nullptr);
        BIO_set_callback_arg(rbio, nullptr);
        BIO_set_callback_ex(wbio, nullptr);
        BIO_set_callback_arg(wbio, nullptr);
        assert(bio_hits == 0);
        if (write_corrupt_sock.handle().fd >= 0) {
            assert(::close(write_corrupt_sock.handle().fd) == 0);
        }
    }
    {
        galay::ssl::SslSocket read_corrupt_sock(&cli_ctx);
        assert(read_corrupt_sock.is_valid());
        galay::ssl::SslOperationDriver driver_rc(&read_corrupt_sock);
        driver_rc.start_handshake();
        read_corrupt_sock.engine()->mark_read_corrupted();

        size_t bio_hits = 0;
        BIO* rbio = SSL_get_rbio(read_corrupt_sock.engine()->native());
        BIO* wbio = SSL_get_wbio(read_corrupt_sock.engine()->native());
        BIO_set_callback_arg(rbio, reinterpret_cast<char*>(&bio_hits));
        BIO_set_callback_ex(rbio, count_bio_ops);
        BIO_set_callback_arg(wbio, reinterpret_cast<char*>(&bio_hits));
        BIO_set_callback_ex(wbio, count_bio_ops);

        driver_rc.start_handshake();
        assert(driver_rc.completed());
        const auto rc_act = driver_rc.poll();
        assert(rc_act.kind == galay::ssl::SslOperationDriver::WaitKind::kNone);
        const auto rc_res = driver_rc.take_handshake_result();
        assert(!rc_res && rc_res.error().code() == galay::ssl::SslErrorCode::kHandshakeFailed);

        BIO_set_callback_ex(rbio, nullptr);
        BIO_set_callback_arg(rbio, nullptr);
        BIO_set_callback_ex(wbio, nullptr);
        BIO_set_callback_arg(wbio, nullptr);
        assert(bio_hits == 0);
        if (read_corrupt_sock.handle().fd >= 0) {
            assert(::close(read_corrupt_sock.handle().fd) == 0);
        }
    }

    // SSL-R3-02: Zero-length start_send() on a write-corrupted initialized socket must fail with kWriteFailed.
    for (const bool via_timeout : {false, true}) {
        galay::ssl::SslSocket zero_send_sock(&cli_ctx);
        assert(zero_send_sock.is_valid());
        galay::ssl::SslOperationDriver zs_driver(&zero_send_sock);
        zs_driver.start_handshake();
        galay::ssl::SslEngine zs_peer(&srv_ctx);
        assert(zs_peer.init_memory_bio().has_value());
        zs_peer.set_accept_state();
        complete_in_memory_handshake(*zero_send_sock.engine(), zs_peer);

        if (via_timeout) {
            zs_driver.start_send("ping", 4);
            assert(zs_driver.poll().kind == galay::ssl::SslOperationDriver::WaitKind::kWrite);
            zs_driver.mark_send_timed_out();
        } else {
            zero_send_sock.engine()->mark_write_corrupted();
        }
        assert(zero_send_sock.engine()->is_write_corrupted());

        for (const char* zero_buf : {static_cast<const char*>(nullptr), ""}) {
            zs_driver.start_send(zero_buf, 0);
            assert(zs_driver.completed());
            assert(zs_driver.poll().kind == galay::ssl::SslOperationDriver::WaitKind::kNone);
            const auto zs_res = zs_driver.take_send_result();
            assert(!zs_res.has_value() && zs_res.error().code() == galay::ssl::SslErrorCode::kWriteFailed);
        }

        if (zero_send_sock.handle().fd >= 0) {
            assert(::close(zero_send_sock.handle().fd) == 0);
        }
    }

    const int raw_fd = cli_sock.handle().fd;
    if (raw_fd >= 0) {
        assert(::close(raw_fd) == 0);
    }
}

} // namespace

int main()
{
    open_ssl_global_init_is_call_once();
    hostname_return_value_is_checked();
    {
        using namespace galay::ssl;
        SslContext server(SslMethod::TLS_Server);
        assert(server.is_valid());
        server.set_verify_mode(SslVerifyMode::FailIfNoPeerCert);
        assert(SSL_CTX_get_verify_mode(server.native()) ==
               (SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT));
        server.set_verify_mode(SslVerifyMode::ClientOnce);
        assert(SSL_CTX_get_verify_mode(server.native()) ==
               (SSL_VERIFY_PEER | SSL_VERIFY_CLIENT_ONCE));
    }
    memory_bio_initialization_is_idempotent();
    rsa_oaep_uses_sha256_for_oaep_and_mgf1();
    rsa_oaep_sha1_variant_uses_sha1_for_oaep_and_mgf1();
    rsa_oaep_encrypts_empty_payload_with_null_data_pointer();
    rsa_oaep_rejects_empty_and_oversized_pem_public_key();
    ktls_and_session_tickets_controls_work();
    engine_read_write_clamp_oversized_length();
    poll_recv_flushes_pending_wbio_before_read();
    poll_recv_skips_wbio_flush_when_write_corrupted();
    write_timeout_latches_write_corruption_and_ctx_callbacks_outlive_ssl_context();
    large_payload_loopback_succeeds();
    p1_shutdown_buffered_close_notify_keyupdate_and_threadsafe_err();
    std::cout << "T14-SslSecurityLifecycle PASS\n";
    return 0;
}
