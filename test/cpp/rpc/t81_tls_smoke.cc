#include <galay/cpp/galay-rpc/kernel/rpc_tls.h>

#include <cassert>
#include <iostream>

#if defined(GALAY_SSL_FEATURE_ENABLED)
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <unistd.h>

namespace {

struct TempTlsFiles {
    std::filesystem::path cert_path;
    std::filesystem::path key_path;

    ~TempTlsFiles() {
        std::error_code ec;
        if (!cert_path.empty()) {
            std::filesystem::remove(cert_path, ec);
        }
        if (!key_path.empty()) {
            std::filesystem::remove(key_path, ec);
        }
    }
};

bool generate_self_signed_cert(const std::filesystem::path& cert_path,
                               const std::filesystem::path& key_path) {
    using PkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
    using PkeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
    using X509Ptr = std::unique_ptr<X509, decltype(&X509_free)>;

    PkeyCtxPtr kctx(EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr), &EVP_PKEY_CTX_free);
    if (!kctx || EVP_PKEY_keygen_init(kctx.get()) <= 0 ||
        EVP_PKEY_CTX_set_rsa_keygen_bits(kctx.get(), 2048) <= 0) {
        return false;
    }
    EVP_PKEY* raw_key = nullptr;
    if (EVP_PKEY_keygen(kctx.get(), &raw_key) <= 0 || raw_key == nullptr) {
        return false;
    }
    PkeyPtr pkey(raw_key, &EVP_PKEY_free);

    X509Ptr cert(X509_new(), &X509_free);
    if (!cert) {
        return false;
    }
    X509_set_version(cert.get(), 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1);
    X509_gmtime_adj(X509_get_notBefore(cert.get()), 0);
    X509_gmtime_adj(X509_get_notAfter(cert.get()), 86400);
    X509_set_pubkey(cert.get(), pkey.get());

    X509_NAME* name = X509_get_subject_name(cert.get());
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0);
    X509_set_issuer_name(cert.get(), name);

    X509V3_CTX v3ctx;
    X509V3_set_ctx_nodb(&v3ctx);
    X509V3_set_ctx(&v3ctx, cert.get(), cert.get(), nullptr, nullptr, 0);
    if (X509_EXTENSION* san = X509V3_EXT_conf_nid(nullptr, &v3ctx, NID_subject_alt_name,
                                                  "DNS:localhost,IP:127.0.0.1");
        san != nullptr) {
        X509_add_ext(cert.get(), san, -1);
        X509_EXTENSION_free(san);
    }
    if (X509_sign(cert.get(), pkey.get(), EVP_sha256()) == 0) {
        return false;
    }

    FILE* key_fp = std::fopen(key_path.c_str(), "wb");
    if (!key_fp) {
        return false;
    }
    const bool key_ok = PEM_write_PrivateKey(key_fp, pkey.get(), nullptr, nullptr, 0, nullptr, nullptr) == 1;
    std::fclose(key_fp);

    FILE* cert_fp = std::fopen(cert_path.c_str(), "wb");
    if (!cert_fp) {
        return false;
    }
    const bool cert_ok = PEM_write_X509(cert_fp, cert.get()) == 1;
    std::fclose(cert_fp);
    return key_ok && cert_ok;
}

class TlsEchoService : public galay::rpc::RpcService {
public:
    TlsEchoService() : galay::rpc::RpcService("TlsEcho") {
        register_method("echo", &TlsEchoService::echo);
    }

    galay::kernel::Task<void> echo(galay::rpc::RpcContext& ctx) {
        const auto& req = ctx.request();
        const std::string reply = "tls:" + std::string(req.payload().data(), req.payload().size());
        ctx.response().payload(reply.data(), reply.size());
        co_return;
    }
};

galay::kernel::Task<bool> run_tls_client(uint16_t port, std::string ca_path) {
    galay::rpc::RpcTlsConfig client_tls;
    client_tls.enabled = true;
    client_tls.ca_path = ca_path;
    client_tls.verify_peer = true;
    client_tls.sni_hostname = "localhost";

    galay::rpc::RpcTlsClient client(client_tls);
    auto conn = co_await client.connect("127.0.0.1", port);
    if (!conn || !*conn) {
        std::cerr << "TLS connect failed: "
                  << (conn ? conn->error().message() : std::string("task failed")) << "\n";
        co_return false;
    }

    auto hb = co_await client.send_heartbeat();
    if (!hb || !*hb) {
        std::cerr << "TLS heartbeat failed: "
                  << (hb ? hb->error().message() : std::string("task failed")) << "\n";
        (void)co_await client.close();
        co_return false;
    }

    auto resp = co_await client.call("TlsEcho", "echo", "secret-payload");
    if (!resp || !*resp || !(*resp)->is_ok()) {
        std::cerr << "TLS echo call failed: "
                  << (!resp ? std::string("task failed")
                            : (!*resp ? resp->error().message()
                                      : std::to_string(static_cast<int>((*resp)->error_code()))))
                  << "\n";
        (void)co_await client.close();
        co_return false;
    }
    const std::string payload((*resp)->payload().data(), (*resp)->payload().size());
    if (payload != "tls:secret-payload") {
        std::cerr << "TLS echo payload mismatch: " << payload << "\n";
        (void)co_await client.close();
        co_return false;
    }

    auto missing = co_await client.call("TlsEcho", "missing", "");
    if (!missing || !*missing || (*missing)->error_code() != galay::rpc::RpcErrorCode::kMethodNotFound) {
        std::cerr << "TLS missing method call failed\n";
        (void)co_await client.close();
        co_return false;
    }

    auto closed = co_await client.close();
    if (!closed.has_value() || !closed->has_value()) {
        std::cerr << "TLS close failed\n";
        co_return false;
    }
    co_return true;
}

} // namespace
#endif

int main()
{
    if (!galay::rpc::rpc_tls_compiled()) {
        std::cout << "RPC TLS smoke SKIP: TLS support is not compiled into rpc target\n";
        return 0;
    }

#if defined(GALAY_SSL_FEATURE_ENABLED)
    TempTlsFiles files;
    const auto base = std::filesystem::temp_directory_path() /
                      ("galay_rpc_tls_" + std::to_string(static_cast<long>(::getpid())));
    files.cert_path = base.string() + ".crt";
    files.key_path = base.string() + ".key";
    if (!generate_self_signed_cert(files.cert_path, files.key_path)) {
        std::cerr << "Failed to generate temporary TLS certificate\n";
        return 1;
    }

    galay::rpc::RpcServerConfig server_cfg;
    server_cfg.host = "127.0.0.1";
    server_cfg.port = 0;
    server_cfg.io_scheduler_count = 1;
    server_cfg.parallel_scheduler_count = 0;

    galay::rpc::RpcTlsConfig server_tls;
    server_tls.enabled = true;
    server_tls.cert_path = files.cert_path.string();
    server_tls.key_path = files.key_path.string();
    server_tls.verify_peer = false;

    galay::rpc::RpcTlsServer server(server_cfg, server_tls);
    TlsEchoService echo_service;
    assert(server.register_service(echo_service).has_value());
    auto started = server.start();
    if (!started) {
        std::cerr << "RpcTlsServer start failed: " << started.error().message() << "\n";
        return 1;
    }
    const uint16_t port = server.bound_port();
    assert(port != 0);

    galay::kernel::RuntimeConfig client_rt_cfg;
    client_rt_cfg.io_scheduler_count = 1;
    client_rt_cfg.parallel_scheduler_count = 0;
    galay::kernel::Runtime client_rt(client_rt_cfg);
    assert(client_rt.start().has_value());

    auto join = client_rt.spawn_io(run_tls_client(port, files.cert_path.string()));
    assert(join.has_value());
    auto ok = join->join();

    client_rt.stop();
    server.stop();

    if (!ok.has_value() || !*ok) {
        std::cerr << "RPC TLS loopback test FAILED\n";
        return 1;
    }
#endif

    std::cout << "RPC TLS smoke PASS\n";
    return 0;
}
