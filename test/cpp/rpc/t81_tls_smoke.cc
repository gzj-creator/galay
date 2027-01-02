#include <galay/cpp/galay-rpc/kernel/rpc_tls.h>

#include <cassert>
#include <iostream>

#if defined(GALAY_SSL_FEATURE_ENABLED)
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <atomic>
#include <algorithm>
#include <cstring>
#include <vector>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <stdexcept>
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
        register_method("echo_meta", &TlsEchoService::echo_meta);
        register_method("slow", &TlsEchoService::slow);
        register_method("hold_drain", &TlsEchoService::hold_drain);
        register_method("fail_throw", &TlsEchoService::fail_throw);
    }

    std::atomic<bool> drain_entered{false};
    std::atomic<bool> drain_release{false};

    galay::kernel::Task<void> echo(galay::rpc::RpcContext& ctx) {
        const auto& req = ctx.request();
        const std::string reply = "tls:" + std::string(req.payload().data(), req.payload().size());
        ctx.response().payload(reply.data(), reply.size());
        co_return;
    }

    galay::kernel::Task<void> echo_meta(galay::rpc::RpcContext& ctx) {
        const auto& req = ctx.request();
        const auto trace = req.metadata().get("x-trace-id");
        const std::string reply =
            "meta:" + std::string(trace.value_or("missing")) + ":" +
            std::string(req.payload().data(), req.payload().size());
        ctx.response().payload(reply.data(), reply.size());
        co_return;
    }

    galay::kernel::Task<void> slow(galay::rpc::RpcContext& ctx) {
        co_await galay::kernel::sleep(std::chrono::milliseconds(200));
        const std::string reply = "tls:slow";
        ctx.response().payload(reply.data(), reply.size());
        co_return;
    }

    galay::kernel::Task<void> hold_drain(galay::rpc::RpcContext& ctx) {
        drain_entered.store(true, std::memory_order_release);
        drain_entered.notify_all();
        while (!drain_release.load(std::memory_order_acquire)) {
            co_await galay::kernel::sleep(std::chrono::milliseconds(5));
        }
        const std::string reply = "tls:held";
        ctx.response().payload(reply.data(), reply.size());
        co_return;
    }

    galay::kernel::Task<void> fail_throw(galay::rpc::RpcContext&) {
        throw std::runtime_error("tls-handler-boom");
        co_return;
    }
};

struct ConcurrentCloseState {
    std::atomic<bool> done{false};
    std::atomic<bool> failed_as_expected{false};
};

galay::kernel::Task<void> run_inflight_slow_call(galay::rpc::RpcTlsClient* client,
                                                 ConcurrentCloseState* state) {
    auto resp = co_await client->call("TlsEcho", "slow", "inflight");
    if (resp.has_value() && !resp->has_value()) {
        state->failed_as_expected.store(true, std::memory_order_release);
    }
    state->done.store(true, std::memory_order_release);
    co_return;
}

galay::kernel::Task<void> cleanup_tls_client(galay::rpc::RpcTlsClient& client) {
    auto cl = co_await client.close();
    if (!cl.has_value() || !cl->has_value()) {
        std::cerr << "TLS cleanup close reported error\n";
    }
    co_return;
}

galay::kernel::Task<bool> connect_idle_tls_client(galay::rpc::RpcTlsClient* client, uint16_t port) {
    auto conn = co_await client->connect("127.0.0.1", port);
    if (!conn || !*conn) {
        co_return false;
    }
    auto hb = co_await client->send_heartbeat();
    co_return hb.has_value() && hb->has_value();
}

galay::kernel::Task<bool> close_idle_tls_client(galay::rpc::RpcTlsClient* client) {
    auto cl = co_await client->close();
    co_return cl.has_value() && cl->has_value();
}

galay::kernel::Task<bool> run_tls_client(uint16_t port, std::string ca_path) {
    // 不手动设置 sni_hostname，直接校验 127.0.0.1 IP-SAN 证书匹配且跳过非法 IP SNI 扩展
    galay::rpc::RpcTlsConfig client_tls;
    client_tls.enabled = true;
    client_tls.ca_path = ca_path;
    client_tls.verify_peer = true;
    assert(client_tls.sni_hostname.empty());

    galay::rpc::RpcTlsClient client(client_tls);
    auto conn = co_await client.connect("127.0.0.1", port);
    if (!conn || !*conn) {
        std::cerr << "TLS IP-SAN connect failed: "
                  << (conn ? conn->error().message() : std::string("task failed")) << "\n";
        co_return false;
    }

    auto hb = co_await client.send_heartbeat();
    if (!hb || !*hb) {
        std::cerr << "TLS heartbeat failed: "
                  << (hb ? hb->error().message() : std::string("task failed")) << "\n";
        co_await cleanup_tls_client(client);
        co_return false;
    }

    auto resp = co_await client.call("TlsEcho", "echo", "secret-payload");
    if (!resp || !*resp || !(*resp)->is_ok()) {
        std::cerr << "TLS echo call failed: "
                  << (!resp ? std::string("task failed")
                            : (!*resp ? resp->error().message()
                                      : std::to_string(static_cast<int>((*resp)->error_code()))))
                  << "\n";
        co_await cleanup_tls_client(client);
        co_return false;
    }
    const std::string payload((*resp)->payload().data(), (*resp)->payload().size());
    if (payload != "tls:secret-payload") {
        std::cerr << "TLS echo payload mismatch: " << payload << "\n";
        co_await cleanup_tls_client(client);
        co_return false;
    }

    galay::rpc::RpcCallOptions meta_opts;
    if (!meta_opts.metadata().insert("x-trace-id", "trace-42").has_value()) {
        std::cerr << "Failed to insert TLS call metadata\n";
        co_await cleanup_tls_client(client);
        co_return false;
    }
    auto meta_resp = co_await client.call("TlsEcho", "echo_meta", "hello-meta", meta_opts);
    if (!meta_resp || !*meta_resp || !(*meta_resp)->is_ok()) {
        std::cerr << "TLS metadata call failed\n";
        co_await cleanup_tls_client(client);
        co_return false;
    }
    const std::string meta_payload((*meta_resp)->payload().data(), (*meta_resp)->payload().size());
    if (meta_payload != "meta:trace-42:hello-meta") {
        std::cerr << "TLS metadata payload mismatch: " << meta_payload << "\n";
        co_await cleanup_tls_client(client);
        co_return false;
    }

    auto missing = co_await client.call("TlsEcho", "missing", "");
    if (!missing || !*missing || (*missing)->error_code() != galay::rpc::RpcErrorCode::kMethodNotFound) {
        std::cerr << "TLS missing method call failed\n";
        co_await cleanup_tls_client(client);
        co_return false;
    }

    galay::rpc::RpcCallOptions timeout_opts;
    timeout_opts.timeout(std::chrono::milliseconds(30));
    auto timed_out = co_await client.call("TlsEcho", "slow", "timeout-check", timeout_opts);
    if (!timed_out || timed_out->has_value() ||
        timed_out->error().code() != galay::rpc::RpcErrorCode::kDeadlineExceeded) {
        std::cerr << "TLS timeout call did not return kDeadlineExceeded\n";
        co_await cleanup_tls_client(client);
        co_return false;
    }

    // 超时中断后重连并验证并发 close() 可安全唤醒并串行回收底层 SslSocket
    auto reconn = co_await client.connect("127.0.0.1", port);
    if (!reconn || !*reconn) {
        std::cerr << "TLS reconnect failed: "
                  << (reconn ? reconn->error().message() : std::string("task failed")) << "\n";
        co_return false;
    }

    auto rt_handle = galay::kernel::RuntimeHandle::current();
    if (!rt_handle.has_value()) {
        co_await cleanup_tls_client(client);
        co_return false;
    }

    ConcurrentCloseState close_state;
    auto inflight = rt_handle->spawn_io(run_inflight_slow_call(&client, &close_state));
    if (!inflight.has_value()) {
        co_await cleanup_tls_client(client);
        co_return false;
    }
    co_await galay::kernel::sleep(std::chrono::milliseconds(20));

    auto closed = co_await client.close();
    if (!closed.has_value() || !closed->has_value()) {
        std::cerr << "TLS concurrent close failed\n";
        co_return false;
    }

    for (int i = 0; i < 200 && !close_state.done.load(std::memory_order_acquire); ++i) {
        co_await galay::kernel::sleep(std::chrono::milliseconds(2));
    }
    if (!close_state.done.load(std::memory_order_acquire) ||
        !close_state.failed_as_expected.load(std::memory_order_acquire)) {
        std::cerr << "In-flight TLS call did not terminate cleanly on concurrent close\n";
        co_return false;
    }

    // 回归验证 1：畸形 HEARTBEAT（m_body_length != 0）必须被服务端立即拒绝，不得回包 pong
    galay::ssl::SslContext raw_ctx(galay::ssl::SslMethod::TLS_Client);
    if (!raw_ctx.is_valid() || !raw_ctx.load_ca_certificate(ca_path).has_value()) {
        std::cerr << "Failed to initialize raw SSL client context\n";
        co_return false;
    }
    raw_ctx.set_verify_mode(galay::ssl::SslVerifyMode::Peer);
    galay::ssl::SslSocket raw_sock(&raw_ctx, galay::kernel::IPType::IPV4);
    if (!raw_sock.is_valid() ||
        !raw_sock.option().handle_non_block().has_value() ||
        !raw_sock.set_hostname("127.0.0.1").has_value()) {
        std::cerr << "Failed to configure raw SSL client socket\n";
        co_return false;
    }
    if (!(co_await raw_sock.connect(galay::kernel::Host(galay::kernel::IPType::IPV4, "127.0.0.1", port))).has_value() ||
        !(co_await raw_sock.handshake()).has_value()) {
        std::cerr << "Raw SSL client connect/handshake failed\n";
        auto cl = co_await raw_sock.close();
        if (!cl.has_value()) {
            std::cerr << "Raw SSL close failed\n";
        }
        co_return false;
    }
    char bad_hb[galay::rpc::RPC_HEADER_SIZE + 4]{};
    galay::rpc::RpcHeader bad_hdr;
    bad_hdr.m_type = static_cast<uint8_t>(galay::rpc::RpcMessageType::HEARTBEAT);
    bad_hdr.m_request_id = 99;
    bad_hdr.m_body_length = 4;
    bad_hdr.serialize(bad_hb);
    std::memcpy(bad_hb + galay::rpc::RPC_HEADER_SIZE, "junk", 4);
    auto sent_bad = co_await galay::rpc::tls_detail::write_exact(raw_sock, bad_hb, sizeof(bad_hb));
    if (!sent_bad.has_value() || !sent_bad->has_value()) {
        std::cerr << "Failed to send malformed heartbeat frame\n";
        auto cl = co_await raw_sock.close();
        if (!cl.has_value()) {
            std::cerr << "Raw SSL close failed\n";
        }
        co_return false;
    }
    char reply_probe[galay::rpc::RPC_HEADER_SIZE]{};
    auto probe_res = co_await raw_sock.recv(reply_probe, sizeof(reply_probe));
    auto raw_closed = co_await raw_sock.close();
    if (!raw_closed.has_value()) {
        std::cerr << "Raw SSL close after malformed heartbeat failed\n";
        co_return false;
    }
    if (probe_res.has_value() && *probe_res != 0) {
        std::cerr << "Server failed to reject HEARTBEAT frame with non-zero body length\n";
        co_return false;
    }

    co_return true;
}

galay::kernel::Task<void> run_close_notify_peer(galay::async::AsyncTcpSocket accept_sock,
                                                galay::ssl::SslContext* ctx_ptr,
                                                std::atomic<bool>* notify_out,
                                                std::atomic<bool>* done_out) {
    galay::kernel::Host peer_host;
    auto acc = co_await accept_sock.accept(&peer_host);
    if (acc.has_value()) {
        galay::ssl::SslSocket ssl_peer(ctx_ptr, *acc);
        if (ssl_peer.is_valid() && ssl_peer.option().handle_non_block().has_value()) {
            if ((co_await ssl_peer.handshake()).has_value()) {
                char buf[16]{};
                auto r = co_await ssl_peer.recv(buf, sizeof(buf));
                if (r.has_value() && *r == 0 &&
                    (SSL_get_shutdown(ssl_peer.engine()->native()) & SSL_RECEIVED_SHUTDOWN) != 0) {
                    notify_out->store(true, std::memory_order_release);
                }
                auto sd = co_await ssl_peer.shutdown();
                if (!sd.has_value()) {
                    notify_out->store(false, std::memory_order_release);
                }
            }
        }
        auto peer_cl = co_await ssl_peer.close();
        if (!peer_cl.has_value()) {
            notify_out->store(false, std::memory_order_release);
        }
    }
    auto l_cl = co_await accept_sock.close();
    if (!l_cl.has_value()) {
        notify_out->store(false, std::memory_order_release);
    }
    done_out->store(true, std::memory_order_release);
    co_return;
}

galay::kernel::Task<void> run_hold_drain_tls_client(uint16_t target_port, std::string ca) {
    galay::rpc::RpcTlsConfig tls_cfg;
    tls_cfg.enabled = true;
    tls_cfg.ca_path = std::move(ca);
    tls_cfg.verify_peer = true;
    galay::rpc::RpcTlsClient cli(tls_cfg);
    if (auto c = co_await cli.connect("127.0.0.1", target_port); c && *c) {
        [[maybe_unused]] auto r = co_await cli.call("TlsEcho", "hold_drain", "x");
    }
    [[maybe_unused]] auto cl = co_await cli.close();
    co_return;
}

// RPC-005 mock AsyncByteStream that delivers a 16-byte header claiming 16MB body and then EOF.
struct TruncatedOversizedStream {
    struct ReadyIo {
        std::expected<size_t, galay::kernel::IOError> result;
        bool await_ready() const noexcept { return true; }
        void await_suspend(std::coroutine_handle<>) const noexcept {}
        std::expected<size_t, galay::kernel::IOError> await_resume() noexcept { return result; }
    };
    struct ReadyClose {
        bool await_ready() const noexcept { return true; }
        void await_suspend(std::coroutine_handle<>) const noexcept {}
        std::expected<void, galay::kernel::IOError> await_resume() noexcept { return {}; }
    };

    std::vector<char> bytes;
    size_t offset = 0;

    ReadyIo recv(char* dst, size_t len) noexcept {
        if (offset >= bytes.size()) {
            return ReadyIo{size_t{0}};
        }
        const size_t take = std::min(len, bytes.size() - offset);
        std::memcpy(dst, bytes.data() + offset, take);
        offset += take;
        return ReadyIo{take};
    }

    ReadyIo send(const char*, size_t len) noexcept { return ReadyIo{len}; }
    ReadyClose close() noexcept { return ReadyClose{}; }
};

galay::kernel::Task<bool> verify_tls_progressive_alloc_and_metadata_lifetime(uint16_t port,
                                                                             std::string ca_path) {
    // RPC-005(1): 16-byte header claiming 16MB body followed by immediate EOF must cap body_out capacity <= 64KB.
    {
        TruncatedOversizedStream mock_stream;
        mock_stream.bytes.resize(galay::rpc::RPC_HEADER_SIZE);
        galay::rpc::RpcHeader hdr;
        hdr.m_type = static_cast<uint8_t>(galay::rpc::RpcMessageType::RESPONSE);
        hdr.m_request_id = 77;
        hdr.m_body_length = galay::rpc::RPC_MAX_BODY_SIZE;
        hdr.serialize(mock_stream.bytes.data());

        std::vector<char> body_out;
        auto frame_res = co_await galay::rpc::tls_detail::read_rpc_frame(
            mock_stream, body_out, galay::rpc::RpcMessageType::RESPONSE);
        if (!frame_res.has_value() || frame_res->has_value() ||
            frame_res->error().code() != galay::rpc::RpcErrorCode::kConnectionClosed ||
            body_out.capacity() > galay::rpc::tls_detail::kInitialBodyChunk) {
            std::cerr << "RPC-005 progressive read_rpc_frame check failed\n";
            co_return false;
        }

        std::vector<char> oversized_buf(128 * 1024, 'z');
        galay::rpc::tls_detail::shrink_buffer_if_oversized(oversized_buf);
        if (oversized_buf.capacity() > galay::rpc::tls_detail::kMaxRetainedBufferCapacity) {
            std::cerr << "RPC-005 shrink_buffer_if_oversized did not release capacity\n";
            co_return false;
        }
    }

    galay::rpc::RpcTlsConfig client_tls;
    client_tls.enabled = true;
    client_tls.ca_path = std::move(ca_path);
    client_tls.verify_peer = true;
    galay::rpc::RpcTlsClient client(client_tls);
    if (auto conn = co_await client.connect("127.0.0.1", port); !conn || !*conn) {
        co_return false;
    }

    // RPC-005(2): >64KB TLS roundtrip followed by normal small frame call.
    const std::string big_payload(128 * 1024, 'T');
    auto big_resp = co_await client.call("TlsEcho", "echo", big_payload);
    if (!big_resp || !*big_resp || !(*big_resp)->is_ok()) {
        co_await cleanup_tls_client(client);
        co_return false;
    }
    const std::string big_reply((*big_resp)->payload().data(), (*big_resp)->payload().size());
    if (big_reply != "tls:" + big_payload) {
        co_await cleanup_tls_client(client);
        co_return false;
    }
    auto small_resp = co_await client.call("TlsEcho", "echo", "small-after-big");
    if (!small_resp || !*small_resp || !(*small_resp)->is_ok() ||
        std::string((*small_resp)->payload().data(), (*small_resp)->payload().size()) != "tls:small-after-big") {
        co_await cleanup_tls_client(client);
        co_return false;
    }

    // RPC-002: Queue a call behind a slow call, destroy the caller's RpcCallOptions while queued
    // on m_io_mutex, and verify the server still receives the copied metadata without UAF.
    auto rt = galay::kernel::RuntimeHandle::current();
    if (!rt.has_value()) {
        co_await cleanup_tls_client(client);
        co_return false;
    }
    auto slow_join = rt->spawn_io(client.call("TlsEcho", "slow", "hold-lock"));
    if (!slow_join.has_value()) {
        co_await cleanup_tls_client(client);
        co_return false;
    }
    co_await galay::kernel::sleep(std::chrono::milliseconds(15));

    std::optional<galay::rpc::RpcCallOptions> ephemeral_opts;
    ephemeral_opts.emplace();
    if (!ephemeral_opts->metadata().insert("x-trace-id", "ephemeral-99").has_value()) {
        (void)co_await *slow_join;
        co_await cleanup_tls_client(client);
        co_return false;
    }
    auto queued_join = rt->spawn_io(client.call("TlsEcho", "echo_meta", "queued", *ephemeral_opts));
    if (!queued_join.has_value()) {
        (void)co_await *slow_join;
        co_await cleanup_tls_client(client);
        co_return false;
    }
    // Let queued call start, copy metadata, and park on m_io_mutex while slow call still holds lock.
    co_await galay::kernel::sleep(std::chrono::milliseconds(15));
    ephemeral_opts.reset();

    auto slow_res = co_await *slow_join;
    auto queued_res = co_await *queued_join;
    co_await cleanup_tls_client(client);
    if (!slow_res || !*slow_res || !(*slow_res)->is_ok() ||
        !queued_res || !*queued_res || !(*queued_res)->is_ok()) {
        co_return false;
    }
    const std::string queued_reply((*queued_res)->payload().data(), (*queued_res)->payload().size());
    co_return queued_reply == "meta:ephemeral-99:queued";
}

// RPC-R2-002 regression: handler coroutine failure must set kInternalError and record last_error.
galay::kernel::Task<bool> verify_tls_handler_failure_surface(uint16_t port,
                                                             std::string ca_path,
                                                             const galay::rpc::RpcTlsServer* server) {
    galay::rpc::RpcTlsConfig client_tls;
    client_tls.enabled = true;
    client_tls.ca_path = std::move(ca_path);
    client_tls.verify_peer = true;
    galay::rpc::RpcTlsClient client(client_tls);
    if (auto conn = co_await client.connect("127.0.0.1", port); !conn || !*conn) {
        co_return false;
    }

    auto fail_resp = co_await client.call("TlsEcho", "fail_throw", "boom");
    if (!fail_resp || !*fail_resp ||
        (*fail_resp)->error_code() != galay::rpc::RpcErrorCode::kInternalError) {
        std::cerr << "TLS failing handler did not return kInternalError\n";
        co_await cleanup_tls_client(client);
        co_return false;
    }

    const auto recorded = server->last_error();
    if (!recorded.has_value() || recorded->code() != galay::rpc::RpcErrorCode::kInternalError) {
        std::cerr << "RpcTlsServer::last_error() did not record kInternalError on handler failure\n";
        co_await cleanup_tls_client(client);
        co_return false;
    }

    auto echo_resp = co_await client.call("TlsEcho", "echo", "after-fail");
    co_await cleanup_tls_client(client);
    if (!echo_resp || !*echo_resp || !(*echo_resp)->is_ok()) {
        std::cerr << "TLS echo after handler failure failed\n";
        co_return false;
    }
    const std::string reply((*echo_resp)->payload().data(), (*echo_resp)->payload().size());
    co_return reply == "tls:after-fail";
}

galay::kernel::Task<bool> verify_graceful_close_sends_close_notify(std::string cert_path,
                                                                   std::string key_path) {
    galay::ssl::SslContext srv_ctx(galay::ssl::SslMethod::TLS_Server);
    if (!srv_ctx.is_valid() ||
        !srv_ctx.load_certificate(cert_path).has_value() ||
        !srv_ctx.load_private_key(key_path).has_value()) {
        co_return false;
    }
    srv_ctx.set_verify_mode(galay::ssl::SslVerifyMode::None);

    auto listener_res = galay::async::AsyncTcpSocket::create(galay::kernel::IPType::IPV4);
    if (!listener_res.has_value()) {
        co_return false;
    }
    auto listener = std::move(*listener_res);
    if (!listener.option().handle_reuse_addr().has_value() ||
        !listener.option().handle_non_block().has_value() ||
        !listener.bind(galay::kernel::Host(galay::kernel::IPType::IPV4, "127.0.0.1", 0)).has_value() ||
        !listener.listen(8).has_value()) {
        auto cl = co_await listener.close();
        co_return cl.has_value() && false;
    }
    auto bound = listener.local_addr();
    if (!bound.has_value()) {
        auto cl = co_await listener.close();
        co_return cl.has_value() && false;
    }

    auto rt = galay::kernel::RuntimeHandle::current();
    if (!rt.has_value()) {
        auto cl = co_await listener.close();
        co_return cl.has_value() && false;
    }

    std::atomic<bool> peer_done{false};
    std::atomic<bool> received_close_notify{false};
    auto peer_task = rt->spawn_io(
        run_close_notify_peer(std::move(listener), &srv_ctx, &received_close_notify, &peer_done));

    if (!peer_task.has_value()) {
        co_return false;
    }

    galay::rpc::RpcTlsConfig cli_cfg;
    cli_cfg.enabled = true;
    cli_cfg.ca_path = cert_path;
    cli_cfg.verify_peer = true;
    galay::rpc::RpcTlsClient cli(cli_cfg);
    auto conn = co_await cli.connect("127.0.0.1", bound->port());
    if (!conn.has_value() || !conn->has_value()) {
        co_return false;
    }
    auto cl = co_await cli.close();
    if (!cl.has_value() || !cl->has_value()) {
        co_return false;
    }
    for (int i = 0; i < 200 && !peer_done.load(std::memory_order_acquire); ++i) {
        co_await galay::kernel::sleep(std::chrono::milliseconds(5));
    }
    co_return peer_done.load(std::memory_order_acquire) &&
              received_close_notify.load(std::memory_order_acquire);
}

// RPC-R3-002 regression: local TLS peer that reads a heartbeat frame and holds pong until released.
galay::kernel::Task<void> run_hold_heartbeat_peer(galay::async::AsyncTcpSocket accept_sock,
                                                  galay::ssl::SslContext* ctx_ptr,
                                                  std::atomic<bool>* hb_received,
                                                  std::atomic<bool>* release_peer,
                                                  std::atomic<bool>* done_out) {
    galay::kernel::Host peer_host;
    auto acc = co_await accept_sock.accept(&peer_host);
    if (acc.has_value()) {
        galay::ssl::SslSocket ssl_peer(ctx_ptr, *acc);
        if (ssl_peer.is_valid() && ssl_peer.option().handle_non_block().has_value()) {
            if ((co_await ssl_peer.handshake()).has_value()) {
                std::vector<char> body;
                auto req = co_await galay::rpc::tls_detail::read_rpc_frame(
                    ssl_peer, body, galay::rpc::RpcMessageType::HEARTBEAT);
                if (req.has_value() && req->has_value()) {
                    hb_received->store(true, std::memory_order_release);
                }
                for (int i = 0; i < 400 && !release_peer->load(std::memory_order_acquire); ++i) {
                    co_await galay::kernel::sleep(std::chrono::milliseconds(5));
                }
            }
        }
        (void)co_await ssl_peer.close();
    }
    (void)co_await accept_sock.close();
    done_out->store(true, std::memory_order_release);
    co_return;
}

galay::kernel::Task<void> cancel_after_heartbeat_received(std::atomic<bool>* hb_received,
                                                          galay::rpc::RpcCancellationSource* cancel_src,
                                                          std::atomic<bool>* stop_flag) {
    for (int i = 0; i < 400 && !stop_flag->load(std::memory_order_acquire); ++i) {
        if (hb_received->load(std::memory_order_acquire)) {
            cancel_src->cancel();
            co_return;
        }
        co_await galay::kernel::sleep(std::chrono::milliseconds(2));
    }
    co_return;
}

galay::kernel::Task<bool> verify_tls_heartbeat_cancel_deterministic(std::string cert_path,
                                                                    std::string key_path) {
    galay::ssl::SslContext srv_ctx(galay::ssl::SslMethod::TLS_Server);
    if (!srv_ctx.is_valid() ||
        !srv_ctx.load_certificate(cert_path).has_value() ||
        !srv_ctx.load_private_key(key_path).has_value()) {
        co_return false;
    }
    srv_ctx.set_verify_mode(galay::ssl::SslVerifyMode::None);

    auto listener_res = galay::async::AsyncTcpSocket::create(galay::kernel::IPType::IPV4);
    if (!listener_res.has_value()) {
        co_return false;
    }
    auto listener = std::move(*listener_res);
    if (!listener.option().handle_reuse_addr().has_value() ||
        !listener.option().handle_non_block().has_value() ||
        !listener.bind(galay::kernel::Host(galay::kernel::IPType::IPV4, "127.0.0.1", 0)).has_value() ||
        !listener.listen(8).has_value()) {
        (void)co_await listener.close();
        co_return false;
    }
    auto bound = listener.local_addr();
    auto rt = galay::kernel::RuntimeHandle::current();
    if (!bound.has_value() || !rt.has_value()) {
        (void)co_await listener.close();
        co_return false;
    }

    std::atomic<bool> hb_received{false};
    std::atomic<bool> release_peer{false};
    std::atomic<bool> peer_done{false};
    auto peer_task = rt->spawn_io(
        run_hold_heartbeat_peer(std::move(listener), &srv_ctx, &hb_received, &release_peer, &peer_done));
    if (!peer_task.has_value()) {
        co_return false;
    }

    galay::rpc::RpcTlsConfig cli_cfg;
    cli_cfg.enabled = true;
    cli_cfg.ca_path = cert_path;
    cli_cfg.verify_peer = true;
    galay::rpc::RpcTlsClient cli(cli_cfg);

    auto conn = co_await cli.connect("127.0.0.1", bound->port());
    if (!conn.has_value() || !conn->has_value()) {
        release_peer.store(true, std::memory_order_release);
        for (int i = 0; i < 200 && !peer_done.load(std::memory_order_acquire); ++i) {
            co_await galay::kernel::sleep(std::chrono::milliseconds(5));
        }
        co_return false;
    }

    galay::rpc::RpcCancellationSource cancel_src;
    galay::rpc::RpcCallOptions opts;
    opts.cancellation_token(cancel_src.token());
    std::atomic<bool> stop_canceller{false};
    auto cancel_task = rt->spawn_io(
        cancel_after_heartbeat_received(&hb_received, &cancel_src, &stop_canceller));
    if (!cancel_task.has_value()) {
        release_peer.store(true, std::memory_order_release);
        co_await cleanup_tls_client(cli);
        for (int i = 0; i < 200 && !peer_done.load(std::memory_order_acquire); ++i) {
            co_await galay::kernel::sleep(std::chrono::milliseconds(5));
        }
        co_return false;
    }

    auto hb_res = co_await cli.send_heartbeat(opts);
    stop_canceller.store(true, std::memory_order_release);
    (void)co_await *cancel_task;
    release_peer.store(true, std::memory_order_release);

    const bool cancelled_ok =
        hb_res.has_value() &&
        !hb_res->has_value() &&
        hb_res->error().code() == galay::rpc::RpcErrorCode::kCancelled &&
        !cli.is_connected();

    auto after_hb = co_await cli.send_heartbeat();
    const bool closed_after =
        after_hb.has_value() &&
        !after_hb->has_value() &&
        after_hb->error().code() == galay::rpc::RpcErrorCode::kConnectionClosed;

    co_await cleanup_tls_client(cli);
    for (int i = 0; i < 200 && !peer_done.load(std::memory_order_acquire); ++i) {
        co_await galay::kernel::sleep(std::chrono::milliseconds(5));
    }
    co_return cancelled_ok && closed_after && peer_done.load(std::memory_order_acquire);
}

galay::kernel::Task<void> cancel_source_after_delay(galay::rpc::RpcCancellationSource* cancel_src,
                                                    std::atomic<bool>* stop_flag,
                                                    int delay_us) {
    if (delay_us > 0) {
        co_await galay::kernel::sleep(std::chrono::microseconds(delay_us));
    }
    if (!stop_flag->load(std::memory_order_acquire)) {
        cancel_src->cancel();
    }
    co_return;
}

galay::kernel::Task<bool> verify_tls_heartbeat_cancel_race(uint16_t port, std::string ca_path) {
    auto rt = galay::kernel::RuntimeHandle::current();
    if (!rt.has_value()) {
        co_return false;
    }

    galay::rpc::RpcTlsConfig cli_cfg;
    cli_cfg.enabled = true;
    cli_cfg.ca_path = std::move(ca_path);
    cli_cfg.verify_peer = true;
    galay::rpc::RpcTlsClient cli(cli_cfg);

    for (int iter = 0; iter < 20; ++iter) {
        if (!cli.is_connected()) {
            auto conn = co_await cli.connect("127.0.0.1", port);
            if (!conn.has_value() || !conn->has_value()) {
                co_await cleanup_tls_client(cli);
                co_return false;
            }
        }

        galay::rpc::RpcCancellationSource cancel_src;
        galay::rpc::RpcCallOptions opts;
        opts.cancellation_token(cancel_src.token());
        std::atomic<bool> stop_flag{false};
        const int delay_us = ((iter % 5) + 1) * 20;
        auto cancel_task = rt->spawn_io(
            cancel_source_after_delay(&cancel_src, &stop_flag, delay_us));
        if (!cancel_task.has_value()) {
            co_await cleanup_tls_client(cli);
            co_return false;
        }

        auto hb_res = co_await cli.send_heartbeat(opts);
        stop_flag.store(true, std::memory_order_release);
        (void)co_await *cancel_task;

        if (!hb_res.has_value()) {
            co_await cleanup_tls_client(cli);
            co_return false;
        }
        if (hb_res->has_value()) {
            // Invariant: send_heartbeat must NEVER return Ok if cancellation aborted the connection.
            if (!cli.is_connected()) {
                std::cerr << "TLS send_heartbeat returned Ok while client was disconnected by cancel\n";
                co_await cleanup_tls_client(cli);
                co_return false;
            }
        } else {
            if (hb_res->error().code() != galay::rpc::RpcErrorCode::kCancelled) {
                std::cerr << "TLS send_heartbeat cancel race returned unexpected error/state: code="
                          << static_cast<int>(hb_res->error().code())
                          << " connected=" << cli.is_connected() << "\n";
                co_await cleanup_tls_client(cli);
                co_return false;
            }
        }
    }

    co_await cleanup_tls_client(cli);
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
    if (!ok.has_value() || !*ok) {
        client_rt.stop();
        server.stop();
        std::cerr << "RPC TLS loopback test FAILED\n";
        return 1;
    }

    auto reg_join = client_rt.spawn_io(
        verify_tls_progressive_alloc_and_metadata_lifetime(port, files.cert_path.string()));
    assert(reg_join.has_value());
    auto reg_ok = reg_join->join();
    if (!reg_ok.has_value() || !*reg_ok) {
        client_rt.stop();
        server.stop();
        std::cerr << "RPC TLS RPC-002/RPC-005 regression check FAILED\n";
        return 1;
    }

    auto handler_fail_join = client_rt.spawn_io(
        verify_tls_handler_failure_surface(port, files.cert_path.string(), &server));
    assert(handler_fail_join.has_value());
    auto handler_fail_ok = handler_fail_join->join();
    if (!handler_fail_ok.has_value() || !*handler_fail_ok) {
        client_rt.stop();
        server.stop();
        std::cerr << "RPC TLS handler failure surface check FAILED\n";
        return 1;
    }

    auto close_notify_join = client_rt.spawn_io(
        verify_graceful_close_sends_close_notify(files.cert_path.string(), files.key_path.string()));
    assert(close_notify_join.has_value());
    auto close_notify_ok = close_notify_join->join();
    if (!close_notify_ok.has_value() || !*close_notify_ok) {
        client_rt.stop();
        server.stop();
        std::cerr << "RpcTlsClient::close() did not deliver TLS close_notify\n";
        return 1;
    }

    auto hb_cancel_det_join = client_rt.spawn_io(
        verify_tls_heartbeat_cancel_deterministic(files.cert_path.string(), files.key_path.string()));
    assert(hb_cancel_det_join.has_value());
    auto hb_cancel_det_ok = hb_cancel_det_join->join();
    if (!hb_cancel_det_ok.has_value() || !*hb_cancel_det_ok) {
        client_rt.stop();
        server.stop();
        std::cerr << "RPC TLS deterministic heartbeat cancellation regression FAILED\n";
        return 1;
    }

    auto hb_cancel_race_join = client_rt.spawn_io(
        verify_tls_heartbeat_cancel_race(port, files.cert_path.string()));
    assert(hb_cancel_race_join.has_value());
    auto hb_cancel_race_ok = hb_cancel_race_join->join();
    if (!hb_cancel_race_ok.has_value() || !*hb_cancel_race_ok) {
        client_rt.stop();
        server.stop();
        std::cerr << "RPC TLS heartbeat cancel-vs-pong race regression FAILED\n";
        return 1;
    }

    // 回归验证：存在未关闭的空闲客户端连接时 server.stop() 必须在 2s 内及时返回不挂起
    galay::rpc::RpcTlsConfig idle_tls;
    idle_tls.enabled = true;
    idle_tls.ca_path = files.cert_path.string();
    idle_tls.verify_peer = true;
    galay::rpc::RpcTlsClient idle_client(idle_tls);

    auto idle_conn = client_rt.spawn_io(connect_idle_tls_client(&idle_client, port));
    assert(idle_conn.has_value());
    auto idle_ok = idle_conn->join();
    if (!idle_ok.has_value() || !*idle_ok) {
        client_rt.stop();
        server.stop();
        std::cerr << "Failed to establish idle TLS client connection\n";
        return 1;
    }

    const auto stop_begin = std::chrono::steady_clock::now();
    server.stop();
    const auto stop_elapsed = std::chrono::steady_clock::now() - stop_begin;
    if (server.is_running() || server.bound_port() != 0) {
        std::cerr << "RpcTlsServer::stop() failed to reset running state or bound_port\n";
        client_rt.stop();
        return 1;
    }

    auto idle_close = client_rt.spawn_io(close_idle_tls_client(&idle_client));
    if (idle_close.has_value()) {
        auto closed_ok = idle_close->join();
        if (!closed_ok.has_value() || !*closed_ok) {
            std::cerr << "Idle TLS client close failed\n";
            client_rt.stop();
            return 1;
        }
    }

    if (stop_elapsed >= std::chrono::seconds(2)) {
        client_rt.stop();
        std::cerr << "RpcTlsServer::stop() hung or exceeded 2s with idle client\n";
        return 1;
    }

    // R1-05 & R1-37 regression: While an active TLS handler is draining after request_stop(),
    // start() must reject with kUnavailable instead of replacing m_ssl_ctx (SSL_CTX UAF).
    auto restarted = server.start();
    if (!restarted || server.bound_port() == 0) {
        client_rt.stop();
        std::cerr << "RpcTlsServer restart failed\n";
        return 1;
    }
    const uint16_t restarted_port = server.bound_port();
    echo_service.drain_entered.store(false, std::memory_order_release);
    echo_service.drain_release.store(false, std::memory_order_release);

    auto hold_client_join = client_rt.spawn_io(
        run_hold_drain_tls_client(restarted_port, files.cert_path.string()));
    assert(hold_client_join.has_value());

    echo_service.drain_entered.wait(false, std::memory_order_acquire);
    assert(server.request_stop());
    if (server.is_running() || server.bound_port() != 0) {
        echo_service.drain_release.store(true, std::memory_order_release);
        (void)hold_client_join->join();
        server.stop();
        client_rt.stop();
        std::cerr << "RpcTlsServer::request_stop() did not reset bound_port atomically\n";
        return 1;
    }

    auto premature_start = server.start();
    const bool rejected_during_drain =
        !premature_start.has_value() &&
        premature_start.error().code() == galay::rpc::RpcErrorCode::kUnavailable;

    echo_service.drain_release.store(true, std::memory_order_release);
    (void)hold_client_join->join();
    server.stop();
    client_rt.stop();

    if (!rejected_during_drain) {
        std::cerr << "RpcTlsServer::start() did not reject with kUnavailable while active TLS tasks were draining\n";
        return 1;
    }

    // After full drain, start() + stop() must succeed cleanly again.
    auto clean_restart = server.start();
    if (!clean_restart || server.bound_port() == 0) {
        std::cerr << "RpcTlsServer start() after full drain failed\n";
        return 1;
    }
    server.stop();
    if (server.bound_port() != 0) {
        std::cerr << "RpcTlsServer bound_port() not reset after final stop()\n";
        return 1;
    }
#endif

    std::cout << "RPC TLS smoke PASS\n";
    return 0;
}
