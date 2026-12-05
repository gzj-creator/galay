/**
 * @file t14_security_lifecycle.cc
 * @brief 锁定 OpenSSL 初始化、hostname 校验、RSA OAEP 和 BIO 生命周期边界。
 */

#include <galay/cpp/galay-ssl/crypto/rsa.h>
#include <galay/cpp/galay-ssl/ssl/ssl_context.h>
#include <galay/cpp/galay-ssl/ssl/ssl_engine.h>

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace {

template <typename T, void (*Deleter)(T*)>
using OpenSslPtr = std::unique_ptr<T, decltype(Deleter)>;

void free_bio(BIO* bio)
{
    BIO_free(bio);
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

void ktls_and_session_tickets_controls_work()
{
    galay::ssl::SslContext serverCtx(galay::ssl::SslMethod::TLS_Server);
    assert(serverCtx.is_valid());
    assert(!serverCtx.is_ktls_enabled());
    assert((SSL_CTX_get_options(serverCtx.native()) & SSL_OP_NO_TICKET) != 0);
    assert(SSL_CTX_get_num_tickets(serverCtx.native()) == 0);

    serverCtx.enable_session_tickets(2);
    assert((SSL_CTX_get_options(serverCtx.native()) & SSL_OP_NO_TICKET) == 0);
    assert(SSL_CTX_get_num_tickets(serverCtx.native()) == 2);

    serverCtx.disable_session_tickets();
    assert((SSL_CTX_get_options(serverCtx.native()) & SSL_OP_NO_TICKET) != 0);
    assert(SSL_CTX_get_num_tickets(serverCtx.native()) == 0);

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
    assert(clientEngine.set_sni_hostname("127.0.0.1").has_value());
    assert(SSL_get_servername(clientEngine.native(), TLSEXT_NAMETYPE_host_name) == nullptr);
    assert(clientEngine.set_sni_hostname("api.example.com").has_value());
    assert(std::string_view(SSL_get_servername(clientEngine.native(), TLSEXT_NAMETYPE_host_name)) ==
           "api.example.com");
}

} // namespace

int main()
{
    open_ssl_global_init_is_call_once();
    hostname_return_value_is_checked();
    memory_bio_initialization_is_idempotent();
    rsa_oaep_uses_sha256_for_oaep_and_mgf1();
    rsa_oaep_sha1_variant_uses_sha1_for_oaep_and_mgf1();
    ktls_and_session_tickets_controls_work();
    std::cout << "T14-SslSecurityLifecycle PASS\n";
    return 0;
}
