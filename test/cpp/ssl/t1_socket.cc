/**
 * @file test_ssl_socket.cc
 * @brief SSL Socket 单元测试 (无 GTest 依赖)
 */

#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-ssl/async/ssl_socket.h>
#include <galay/cpp/galay-ssl/ssl/ssl_context.h>
#include <galay/cpp/galay-ssl/ssl/ssl_engine.h>
#include <galay/cpp/galay-ssl/common/error.h>
#include <iostream>
#include <cassert>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>

using namespace galay::ssl;

// 简单测试框架
static int g_tests_run = 0;
static int g_tests_passed = 0;
static int g_tests_failed = 0;

#define TEST(name) \
    void test_##name(); \
    struct TestRunner_##name { \
        TestRunner_##name() { \
            std::cout << "Running: " #name << " ... "; \
            g_tests_run++; \
            try { \
                test_##name(); \
                std::cout << "PASSED" << std::endl; \
                g_tests_passed++; \
            } catch (const std::exception& e) { \
                std::cout << "FAILED: " << e.what() << std::endl; \
                g_tests_failed++; \
            } catch (...) { \
                std::cout << "FAILED: unknown exception" << std::endl; \
                g_tests_failed++; \
            } \
        } \
    } g_test_runner_##name; \
    void test_##name()

#define EXPECT_TRUE(expr) \
    do { \
        if (!(expr)) { \
            throw std::runtime_error("EXPECT_TRUE failed: " #expr); \
        } \
    } while(0)

#define EXPECT_FALSE(expr) \
    do { \
        if (expr) { \
            throw std::runtime_error("EXPECT_FALSE failed: " #expr); \
        } \
    } while(0)

#define EXPECT_EQ(a, b) \
    do { \
        if ((a) != (b)) { \
            throw std::runtime_error("EXPECT_EQ failed: " #a " != " #b); \
        } \
    } while(0)

#define EXPECT_NE(a, b) \
    do { \
        if ((a) == (b)) { \
            throw std::runtime_error("EXPECT_NE failed: " #a " == " #b); \
        } \
    } while(0)

// ==================== SslContext 测试 ====================

TEST(SslContext_CreateServerContext) {
    SslContext ctx(SslMethod::TLS_Server);
    EXPECT_TRUE(ctx.is_valid());
}

TEST(SslContext_CreateClientContext) {
    SslContext ctx(SslMethod::TLS_Client);
    EXPECT_TRUE(ctx.is_valid());
}

TEST(SslContext_CreateTLS12Server) {
    SslContext ctx(SslMethod::TLS_1_2_Server);
    EXPECT_TRUE(ctx.is_valid());
}

TEST(SslContext_CreateTLS12Client) {
    SslContext ctx(SslMethod::TLS_1_2_Client);
    EXPECT_TRUE(ctx.is_valid());
}

TEST(SslContext_CreateTLS13Server) {
    SslContext ctx(SslMethod::TLS_1_3_Server);
    EXPECT_TRUE(ctx.is_valid());
}

TEST(SslContext_CreateTLS13Client) {
    SslContext ctx(SslMethod::TLS_1_3_Client);
    EXPECT_TRUE(ctx.is_valid());
}

TEST(SslContext_LoadCertificateNotFound) {
    SslContext ctx(SslMethod::TLS_Server);
    auto result = ctx.load_certificate("nonexistent.crt");
    EXPECT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code(), SslErrorCode::kCertificateLoadFailed);
}

TEST(SslContext_LoadPrivateKeyNotFound) {
    SslContext ctx(SslMethod::TLS_Server);
    auto result = ctx.load_private_key("nonexistent.key");
    EXPECT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code(), SslErrorCode::kPrivateKeyLoadFailed);
}

TEST(SslContext_LoadCertificateSuccess) {
    SslContext ctx(SslMethod::TLS_Server);
    auto result = ctx.load_certificate("test/cpp/ssl/certs/server.crt");
    EXPECT_TRUE(result.has_value());
}

TEST(SslContext_LoadPrivateKeySuccess) {
    SslContext ctx(SslMethod::TLS_Server);
    ctx.load_certificate("test/cpp/ssl/certs/server.crt");  // 先加载证书
    auto result = ctx.load_private_key("test/cpp/ssl/certs/server.key");
    EXPECT_TRUE(result.has_value());
}

TEST(SslContext_LoadCertificateChain) {
    SslContext ctx(SslMethod::TLS_Server);
    auto result = ctx.load_certificate_chain("test/cpp/ssl/certs/server.crt");
    EXPECT_TRUE(result.has_value());
}

TEST(SslContext_LoadCACertificate) {
    SslContext ctx(SslMethod::TLS_Client);
    auto result = ctx.load_ca_certificate("test/cpp/ssl/certs/ca.crt");
    EXPECT_TRUE(result.has_value());
}

TEST(SslContext_SetVerifyModeNone) {
    SslContext ctx(SslMethod::TLS_Client);
    ctx.set_verify_mode(SslVerifyMode::None);
    EXPECT_TRUE(ctx.is_valid());
}

TEST(SslContext_SetVerifyModePeer) {
    SslContext ctx(SslMethod::TLS_Client);
    ctx.set_verify_mode(SslVerifyMode::Peer);
    EXPECT_TRUE(ctx.is_valid());
}

TEST(SslContext_SetCiphers) {
    SslContext ctx(SslMethod::TLS_Server);
    auto result = ctx.set_ciphers("HIGH:!aNULL:!MD5");
    EXPECT_TRUE(result.has_value());
}

TEST(SslContext_SetCiphersuites) {
    SslContext ctx(SslMethod::TLS_1_3_Server);
    auto result = ctx.set_ciphersuites("TLS_AES_256_GCM_SHA384:TLS_CHACHA20_POLY1305_SHA256");
    EXPECT_TRUE(result.has_value());
}

TEST(SslContext_SetVerifyDepth) {
    SslContext ctx(SslMethod::TLS_Client);
    ctx.set_verify_depth(4);
    EXPECT_TRUE(ctx.is_valid());
}

TEST(SslContext_MoveConstruct) {
    SslContext ctx1(SslMethod::TLS_Server);
    EXPECT_TRUE(ctx1.is_valid());

    SslContext ctx2(std::move(ctx1));
    EXPECT_TRUE(ctx2.is_valid());
    EXPECT_FALSE(ctx1.is_valid());
}

TEST(SslContext_MoveAssign) {
    SslContext ctx1(SslMethod::TLS_Server);
    SslContext ctx2(SslMethod::TLS_Client);
    EXPECT_TRUE(ctx1.is_valid());
    EXPECT_TRUE(ctx2.is_valid());

    ctx2 = std::move(ctx1);
    EXPECT_TRUE(ctx2.is_valid());
    EXPECT_FALSE(ctx1.is_valid());
}

// ==================== SslEngine 测试 ====================

TEST(SslEngine_CreateEngine) {
    SslContext ctx(SslMethod::TLS_Client);
    SslEngine engine(&ctx);
    EXPECT_TRUE(engine.is_valid());
}

TEST(SslEngine_SetHostname) {
    SslContext ctx(SslMethod::TLS_Client);
    SslEngine engine(&ctx);
    auto result = engine.set_hostname("example.com");
    EXPECT_TRUE(result.has_value());
}

TEST(SslEngine_SetConnectState) {
    SslContext ctx(SslMethod::TLS_Client);
    SslEngine engine(&ctx);
    engine.set_connect_state();
    EXPECT_TRUE(engine.is_valid());
}

TEST(SslEngine_SetAcceptState) {
    SslContext ctx(SslMethod::TLS_Server);
    SslEngine engine(&ctx);
    engine.set_accept_state();
    EXPECT_TRUE(engine.is_valid());
}

TEST(SslEngine_MoveConstruct) {
    SslContext ctx(SslMethod::TLS_Client);
    SslEngine engine1(&ctx);
    EXPECT_TRUE(engine1.is_valid());

    SslEngine engine2(std::move(engine1));
    EXPECT_TRUE(engine2.is_valid());
    EXPECT_FALSE(engine1.is_valid());
}

TEST(SslEngine_MoveAssign) {
    SslContext ctx(SslMethod::TLS_Client);
    SslEngine engine1(&ctx);
    SslEngine engine2(&ctx);
    EXPECT_TRUE(engine1.is_valid());
    EXPECT_TRUE(engine2.is_valid());

    engine2 = std::move(engine1);
    EXPECT_TRUE(engine2.is_valid());
    EXPECT_FALSE(engine1.is_valid());
}

TEST(SslEngine_HandshakeStateInitial) {
    SslContext ctx(SslMethod::TLS_Client);
    SslEngine engine(&ctx);
    EXPECT_EQ(engine.handshake_state(), SslHandshakeState::NotStarted);
}

// ==================== SslError 测试 ====================

TEST(SslError_SuccessError) {
    SslError err;
    EXPECT_TRUE(err.is_success());
    EXPECT_EQ(err.code(), SslErrorCode::kSuccess);
}

TEST(SslError_ErrorCode) {
    SslError err(SslErrorCode::kHandshakeFailed);
    EXPECT_FALSE(err.is_success());
    EXPECT_EQ(err.code(), SslErrorCode::kHandshakeFailed);
}

TEST(SslError_ErrorMessage) {
    SslError err(SslErrorCode::kHandshakeFailed);
    std::string msg = err.message();
    EXPECT_FALSE(msg.empty());
}

TEST(SslError_NeedsRetryWantRead) {
    SslError err(SslErrorCode::kHandshakeWantRead);
    EXPECT_TRUE(err.needs_retry());
}

TEST(SslError_NeedsRetryWantWrite) {
    SslError err(SslErrorCode::kHandshakeWantWrite);
    EXPECT_TRUE(err.needs_retry());
}

TEST(SslError_NeedsRetryFailed) {
    SslError err(SslErrorCode::kHandshakeFailed);
    EXPECT_FALSE(err.needs_retry());
}

TEST(SslError_CertificateLoadFailed) {
    SslError err(SslErrorCode::kCertificateLoadFailed);
    EXPECT_FALSE(err.is_success());
    EXPECT_FALSE(err.needs_retry());
}

TEST(SslError_PrivateKeyLoadFailed) {
    SslError err(SslErrorCode::kPrivateKeyLoadFailed);
    EXPECT_FALSE(err.is_success());
    EXPECT_FALSE(err.needs_retry());
}

TEST(SslContext_IsServerRoleAndMove) {
    SslContext tls_srv(SslMethod::TLS_Server);
    SslContext tls12_srv(SslMethod::TLS_1_2_Server);
    SslContext tls13_srv(SslMethod::TLS_1_3_Server);
    SslContext dtls_srv(SslMethod::DTLS_Server);
    EXPECT_TRUE(tls_srv.is_server());
    EXPECT_TRUE(tls12_srv.is_server());
    EXPECT_TRUE(tls13_srv.is_server());
    EXPECT_TRUE(dtls_srv.is_server());

    SslContext tls_cli(SslMethod::TLS_Client);
    SslContext tls12_cli(SslMethod::TLS_1_2_Client);
    SslContext tls13_cli(SslMethod::TLS_1_3_Client);
    SslContext dtls_cli(SslMethod::DTLS_Client);
    EXPECT_FALSE(tls_cli.is_server());
    EXPECT_FALSE(tls12_cli.is_server());
    EXPECT_FALSE(tls13_cli.is_server());
    EXPECT_FALSE(dtls_cli.is_server());

    SslContext moved_srv(std::move(tls_srv));
    EXPECT_TRUE(moved_srv.is_server());
    EXPECT_FALSE(tls_srv.is_server());

    tls_cli = std::move(moved_srv);
    EXPECT_TRUE(tls_cli.is_server());
    EXPECT_FALSE(moved_srv.is_server());
}

TEST(SslSocket_RejectsAutoIPTypeAndInvalidBindHost) {
    SslContext ctx(SslMethod::TLS_Server);
    EXPECT_TRUE(ctx.is_valid());

    SslSocket auto_sock(&ctx, galay::kernel::IPType::AUTO);
    EXPECT_EQ(auto_sock.handle(), GHandle::invalid());
    EXPECT_FALSE(auto_sock.is_valid());

    SslSocket bogus_sock(&ctx, static_cast<galay::kernel::IPType>(99));
    EXPECT_EQ(bogus_sock.handle(), GHandle::invalid());
    EXPECT_FALSE(bogus_sock.is_valid());

    SslSocket valid_sock(&ctx, galay::kernel::IPType::IPV4);
    EXPECT_TRUE(valid_sock.is_valid());
    galay::kernel::Host invalid_host(galay::kernel::IPType::IPV4, "not-an-ip", 8443);
    EXPECT_FALSE(invalid_host.valid());
    const auto bind_res = valid_sock.bind(invalid_host);
    EXPECT_FALSE(bind_res.has_value());
    EXPECT_EQ(bind_res.error().code(), galay::kernel::kParamInvalid);
}

namespace {

galay::kernel::Task<bool> adopted_server_echo_task(SslSocket srv)
{
    if (!(co_await srv.handshake()).has_value()) {
        (void)co_await srv.close();
        co_return false;
    }
    char buf[16]{};
    auto r = co_await srv.read_exact(buf, 5);
    const bool ok = r.has_value() && *r == 5 && std::string_view(buf, 5) == "hello";
    auto w = co_await srv.send("world", 5);
    (void)co_await srv.shutdown();
    auto cl = co_await srv.close();
    co_return ok && w.has_value() && *w == 5 && cl.has_value();
}

galay::kernel::Task<bool> adopted_client_echo_task(SslSocket cli)
{
    if (!(co_await cli.handshake()).has_value()) {
        (void)co_await cli.close();
        co_return false;
    }
    auto w = co_await cli.send("hello", 5);
    char buf[16]{};
    auto r = co_await cli.read_exact(buf, 5);
    const bool ok = w.has_value() && *w == 5 && r.has_value() && *r == 5 &&
                    std::string_view(buf, 5) == "world";
    (void)co_await cli.shutdown();
    auto cl = co_await cli.close();
    co_return ok && cl.has_value();
}

} // namespace

TEST(SslSocket_AdoptedHandleDerivesRoleFromContext) {
    SslContext srv_ctx(SslMethod::TLS_Server);
    SslContext cli_ctx(SslMethod::TLS_Client);
    EXPECT_TRUE(srv_ctx.load_certificate("test/cpp/ssl/certs/server.crt").has_value());
    EXPECT_TRUE(srv_ctx.load_private_key("test/cpp/ssl/certs/server.key").has_value());
    srv_ctx.set_verify_mode(SslVerifyMode::None);
    cli_ctx.set_verify_mode(SslVerifyMode::None);

    SslSocket invalid_handle_sock(&cli_ctx, GHandle::invalid());
    EXPECT_FALSE(invalid_handle_sock.is_valid());
    EXPECT_EQ(SSL_get_rbio(invalid_handle_sock.engine()->native()), nullptr);

    int fds[2]{-1, -1};
    EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);

    SslSocket adopted_client(&cli_ctx, GHandle{.fd = fds[0]});
    SslSocket adopted_server(&srv_ctx, GHandle{.fd = fds[1]});
    EXPECT_TRUE(adopted_client.is_valid());
    EXPECT_TRUE(adopted_server.is_valid());
    EXPECT_EQ(SSL_is_server(adopted_client.engine()->native()), 0);
    EXPECT_EQ(SSL_is_server(adopted_server.engine()->native()), 1);
    EXPECT_TRUE(adopted_client.option().handle_non_block().has_value());
    EXPECT_TRUE(adopted_server.option().handle_non_block().has_value());

    auto rt = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(2)
        .parallel_scheduler_count(0)
        .build();
    EXPECT_TRUE(rt.start().has_value());

    auto srv_join = rt.spawn_io(adopted_server_echo_task(std::move(adopted_server)));
    EXPECT_TRUE(srv_join.has_value());

    auto cli_res = rt.block_on_io(adopted_client_echo_task(std::move(adopted_client)));

    auto srv_res = srv_join->join();
    rt.stop();
    EXPECT_TRUE(cli_res.has_value() && *cli_res);
    EXPECT_TRUE(srv_res.has_value() && *srv_res);
}

// ==================== 主函数 ====================

int main(int /*argc*/, char** /*argv*/) {
    std::cout << "\n========================================" << std::endl;
    std::cout << "  galay-ssl Unit Tests" << std::endl;
    std::cout << "========================================\n" << std::endl;

    // 测试已在静态初始化时运行

    std::cout << "\n========================================" << std::endl;
    std::cout << "  Test Results" << std::endl;
    std::cout << "========================================" << std::endl;
    std::cout << "Total:  " << g_tests_run << std::endl;
    std::cout << "Passed: " << g_tests_passed << std::endl;
    std::cout << "Failed: " << g_tests_failed << std::endl;
    std::cout << "========================================\n" << std::endl;

    return g_tests_failed > 0 ? 1 : 0;
}
