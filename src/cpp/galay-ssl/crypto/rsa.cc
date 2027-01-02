#include "rsa.h"

#include <exception>
#include <limits>
#include <memory>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>

namespace galay::ssl
{

namespace {

struct BioDeleter {
    void operator()(BIO* bio) const noexcept { BIO_free(bio); }
};

struct EvpPkeyDeleter {
    void operator()(EVP_PKEY* pkey) const noexcept { EVP_PKEY_free(pkey); }
};

struct EvpPkeyCtxDeleter {
    void operator()(EVP_PKEY_CTX* ctx) const noexcept { EVP_PKEY_CTX_free(ctx); }
};

using BioPtr = std::unique_ptr<BIO, BioDeleter>;
using EvpPkeyPtr = std::unique_ptr<EVP_PKEY, EvpPkeyDeleter>;
using EvpPkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, EvpPkeyCtxDeleter>;

std::string get_open_ssl_error()
{
    const unsigned long error = ERR_get_error();
    ERR_clear_error();
    if (error == 0) {
        return "unknown OpenSSL error";
    }
    char buffer[256];
    ERR_error_string_n(error, buffer, sizeof(buffer));
    return std::string(buffer);
}

std::expected<std::string, std::string> rsa_oaep_encrypt_with_pem_public_key_and_digest(
    std::string_view payload,
    std::string_view pem_public_key,
    const EVP_MD* digest)
{
    try {
        if (pem_public_key.empty()) {
            return std::unexpected("empty RSA public key");
        }
        if (pem_public_key.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
            return std::unexpected("RSA public key exceeds maximum BIO size");
        }

        ERR_clear_error();
        BioPtr bio(BIO_new_mem_buf(pem_public_key.data(), static_cast<int>(pem_public_key.size())));
        if (!bio) {
            return std::unexpected("BIO_new_mem_buf failed: " + get_open_ssl_error());
        }

        EvpPkeyPtr pkey(PEM_read_bio_PUBKEY(bio.get(), nullptr, nullptr, nullptr));
        bio.reset();
        if (!pkey) {
            return std::unexpected("PEM_read_bio_PUBKEY failed: " + get_open_ssl_error());
        }

        EvpPkeyCtxPtr ctx(EVP_PKEY_CTX_new(pkey.get(), nullptr));
        if (!ctx) {
            return std::unexpected("EVP_PKEY_CTX_new failed: " + get_open_ssl_error());
        }

        if (EVP_PKEY_encrypt_init(ctx.get()) <= 0) {
            return std::unexpected("EVP_PKEY_encrypt_init failed: " + get_open_ssl_error());
        }

        if (EVP_PKEY_CTX_set_rsa_padding(ctx.get(), RSA_PKCS1_OAEP_PADDING) <= 0) {
            return std::unexpected("EVP_PKEY_CTX_set_rsa_padding failed: " + get_open_ssl_error());
        }
        if (EVP_PKEY_CTX_set_rsa_oaep_md(ctx.get(), digest) <= 0) {
            return std::unexpected("EVP_PKEY_CTX_set_rsa_oaep_md failed: " + get_open_ssl_error());
        }
        if (EVP_PKEY_CTX_set_rsa_mgf1_md(ctx.get(), digest) <= 0) {
            return std::unexpected("EVP_PKEY_CTX_set_rsa_mgf1_md failed: " + get_open_ssl_error());
        }

        static constexpr unsigned char kEmptyPayload = 0;
        const unsigned char* input_data = payload.empty()
            ? &kEmptyPayload
            : reinterpret_cast<const unsigned char*>(payload.data());

        size_t encrypted_size = 0;
        if (EVP_PKEY_encrypt(ctx.get(),
                             nullptr,
                             &encrypted_size,
                             input_data,
                             payload.size()) <= 0) {
            return std::unexpected("EVP_PKEY_encrypt(size) failed: " + get_open_ssl_error());
        }

        std::string encrypted(encrypted_size, '\0');
        if (EVP_PKEY_encrypt(ctx.get(),
                             reinterpret_cast<unsigned char*>(encrypted.data()),
                             &encrypted_size,
                             input_data,
                             payload.size()) <= 0) {
            return std::unexpected("EVP_PKEY_encrypt(data) failed: " + get_open_ssl_error());
        }

        encrypted.resize(encrypted_size);
        return encrypted;
    } catch (const std::bad_alloc&) {
        return std::unexpected("out of memory");
    } catch (const std::exception&) {
        return std::unexpected("rsa error");
    }
}

} // namespace

std::expected<std::string, std::string> rsa_oaep_encrypt_with_pem_public_key(
    std::string_view payload,
    std::string_view pem_public_key)
{
    return rsa_oaep_encrypt_with_pem_public_key_and_digest(payload, pem_public_key, EVP_sha256());
}

std::expected<std::string, std::string> rsa_oaep_sha1_encrypt_with_pem_public_key(
    std::string_view payload,
    std::string_view pem_public_key)
{
    return rsa_oaep_encrypt_with_pem_public_key_and_digest(payload, pem_public_key, EVP_sha1());
}

} // namespace galay::ssl
