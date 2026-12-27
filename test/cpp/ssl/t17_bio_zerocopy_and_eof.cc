/**
 * @file t17_bio_zerocopy_and_eof.cc
 * @brief 覆盖 galay-ssl OpenSSL 错误栈隔离、set_fd 释放 BIO 防悬垂、wbio 零拷贝分段消费、
 *        截断 EOF 检测以及状态机 >64 帧 kContinue 循环推进。
 */

#include <galay/cpp/galay-ssl/async/ssl_socket.h>
#include <galay/cpp/galay-ssl/common/error.h>
#include <galay/cpp/galay-ssl/ssl/ssl_bio_codec.h>
#include <galay/cpp/galay-ssl/ssl/ssl_context.h>
#include <galay/cpp/galay-ssl/ssl/ssl_engine.h>
#include <galay/cpp/galay-utils/buffer/byte_queue_view.hpp>
#include <galay/cpp/galay-kernel/core/task.h>

#include <arpa/inet.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#ifdef USE_KQUEUE
#include <galay/cpp/galay-kernel/core/kqueue_scheduler.h>
using TestScheduler = galay::kernel::KqueueScheduler;
#elif defined(USE_EPOLL)
#include <galay/cpp/galay-kernel/core/epoll_scheduler.h>
using TestScheduler = galay::kernel::EpollScheduler;
#elif defined(USE_IOURING)
#include <galay/cpp/galay-kernel/core/uring_scheduler.h>
using TestScheduler = galay::kernel::IOUringScheduler;
#endif

using namespace galay::ssl;
using namespace galay::kernel;
using ::galay::utils::ByteQueueView;

namespace {

bool require_cond(bool cond, const char* msg)
{
    if (!cond) {
        std::cerr << "[FAIL] " << msg << '\n';
        return false;
    }
    return true;
}

bool pump_memory_handshake(SslEngine& client, SslEngine& server)
{
    for (int round = 0; round < 32; ++round) {
        if (!client.is_handshake_completed()) {
            const auto cr = client.do_handshake();
            if (cr == SslIOResult::Error) {
                return false;
            }
        }
        while (client.pending_encrypted_output() > 0) {
            const auto view = client.peek_encrypted_output();
            if (view.empty()) {
                return false;
            }
            auto fed = server.feed_encrypted_input(view.data(), view.size());
            if (!fed.has_value()) {
                return false;
            }
            client.consume_encrypted_output(*fed);
        }

        if (!server.is_handshake_completed()) {
            const auto sr = server.do_handshake();
            if (sr == SslIOResult::Error) {
                return false;
            }
        }
        while (server.pending_encrypted_output() > 0) {
            const auto view = server.peek_encrypted_output();
            if (view.empty()) {
                return false;
            }
            auto fed = client.feed_encrypted_input(view.data(), view.size());
            if (!fed.has_value()) {
                return false;
            }
            server.consume_encrypted_output(*fed);
        }

        if (client.is_handshake_completed() && server.is_handshake_completed() &&
            client.pending_encrypted_output() == 0 && server.pending_encrypted_output() == 0) {
            return true;
        }
    }
    return false;
}

bool test_error_queue_and_set_fd_safety()
{
    ERR_clear_error();
    ERR_put_error(ERR_LIB_SSL, 0, SSL_R_PROTOCOL_IS_SHUTDOWN, __FILE__, __LINE__);
    ERR_put_error(ERR_LIB_SSL, 0, SSL_R_BAD_PACKET_LENGTH, __FILE__, __LINE__);

    // SslError(code, 0) 不得偷看线程局部残留错误栈。
    SslError explicit_zero(SslErrorCode::kPeerClosed, 0);
    if (!require_cond(explicit_zero.ssl_error() == 0,
                      "SslError(code, 0) leaked thread-local OpenSSL error")) {
        return false;
    }

    // from_open_ssl() 弹出首条错误并清空剩余队列。
    SslError popped = SslError::from_open_ssl(SslErrorCode::kHandshakeFailed);
    if (!require_cond(popped.ssl_error() != 0,
                      "from_open_ssl did not capture primary error")) {
        return false;
    }
    if (!require_cond(ERR_peek_error() == 0,
                      "from_open_ssl did not drain trailing OpenSSL error queue")) {
        return false;
    }

    // set_fd 切换到 fd BIO 前必须清空 m_rbio/m_wbio，杜绝悬垂指针。
    SslContext ctx(SslMethod::TLS_Client);
    if (!require_cond(ctx.is_valid(), "client SslContext invalid")) {
        return false;
    }
    SslEngine engine(&ctx);
    if (!require_cond(engine.init_memory_bio().has_value(), "init_memory_bio failed")) {
        return false;
    }

    int sv[2] = {-1, -1};
    if (!require_cond(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair failed")) {
        return false;
    }
    auto set_ok = engine.set_fd(sv[0]);
    if (!require_cond(set_ok.has_value(), "SslEngine::set_fd failed")) {
        (void)::close(sv[0]); // 测试失败清理
        (void)::close(sv[1]); // 测试失败清理
        return false;
    }
    char out = '\0';
    const auto feed_after_fd = engine.feed_encrypted_input("x", 1);
    const auto extract_after_fd = engine.extract_encrypted_output(&out, 1);
    const auto peek_after_fd = engine.peek_encrypted_output();
    (void)::close(sv[0]); // 关闭测试 socketpair
    (void)::close(sv[1]); // 关闭测试 socketpair

    return require_cond(!feed_after_fd.has_value() && !extract_after_fd.has_value(),
                        "set_fd left dangling rbio/wbio pointers") &&
           require_cond(peek_after_fd.empty(), "peek_encrypted_output non-empty without memory wbio");
}

bool test_zerocopy_partial_wbio_and_truncated_bio()
{
    SslContext server_ctx(SslMethod::TLS_Server);
    SslContext client_ctx(SslMethod::TLS_Client);
    if (!require_cond(server_ctx.is_valid() && client_ctx.is_valid(), "SSL contexts invalid")) {
        return false;
    }
    if (!require_cond(server_ctx.load_certificate("test/cpp/ssl/certs/server.crt").has_value(), "load cert failed") ||
        !require_cond(server_ctx.load_private_key("test/cpp/ssl/certs/server.key").has_value(), "load key failed") ||
        !require_cond(client_ctx.load_ca_certificate("test/cpp/ssl/certs/ca.crt").has_value(), "load CA failed")) {
        return false;
    }
    client_ctx.set_verify_mode(SslVerifyMode::Peer);
    server_ctx.flush_sessions(0);

    SslEngine server_engine(&server_ctx);
    SslEngine client_engine(&client_ctx);
    if (!require_cond(server_engine.init_memory_bio().has_value() &&
                          client_engine.init_memory_bio().has_value(),
                      "memory BIO init failed")) {
        return false;
    }
    if (!require_cond(client_engine.set_hostname("localhost").has_value(), "set_hostname failed")) {
        return false;
    }
    server_engine.set_accept_state();
    client_engine.set_connect_state();

    if (!require_cond(pump_memory_handshake(client_engine, server_engine),
                      "in-memory TLS handshake failed")) {
        return false;
    }

    std::string payload(2048, '\0');
    for (size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<char>('A' + (i % 26));
    }

    size_t written = 0;
    const auto wr = client_engine.write(payload.data(), payload.size(), written);
    if (!require_cond(wr == SslIOResult::Success && written == payload.size(),
                      "client_engine.write failed")) {
        return false;
    }

    const auto first_peek = client_engine.peek_encrypted_output();
    if (!require_cond(first_peek.size() > 16,
                      "peek_encrypted_output returned empty ciphertext")) {
        return false;
    }
    const size_t total_cipher = first_peek.size();

    // 模拟发送超时前的半包写出（仅消费 7 字节），剩余密文必须完整保留在 wbio 中。
    auto fed_head = server_engine.feed_encrypted_input(first_peek.data(), 7);
    if (!require_cond(fed_head.has_value() && *fed_head == 7, "feed head failed")) {
        return false;
    }
    client_engine.consume_encrypted_output(7);

    const auto second_peek = client_engine.peek_encrypted_output();
    if (!require_cond(second_peek.size() == total_cipher - 7,
                      "remaining ciphertext size mismatch after partial consume")) {
        return false;
    }
    auto fed_tail = server_engine.feed_encrypted_input(second_peek.data(), second_peek.size());
    if (!require_cond(fed_tail.has_value() && *fed_tail == second_peek.size(), "feed tail failed")) {
        return false;
    }
    client_engine.consume_encrypted_output(second_peek.size());
    if (!require_cond(client_engine.pending_encrypted_output() == 0,
                      "full drain did not reset wbio to zero pending bytes")) {
        return false;
    }

    std::string decrypted(payload.size(), '\0');
    size_t total_read = 0;
    while (total_read < decrypted.size()) {
        size_t chunk = 0;
        const auto rr = server_engine.read(decrypted.data() + total_read,
                                           decrypted.size() - total_read,
                                           chunk);
        if (rr != SslIOResult::Success || chunk == 0) {
            break;
        }
        total_read += chunk;
    }
    if (!require_cond(total_read == payload.size() && decrypted == payload,
                      "decrypted payload mismatch after zero-copy partial consume")) {
        return false;
    }

    // 再写一条记录但只喂入 5 字节即标记输入 EOF，验证半包残留状态可被检测。
    size_t tail_written = 0;
    if (!require_cond(client_engine.write("trunc", 5, tail_written) == SslIOResult::Success,
                      "second write failed")) {
        return false;
    }
    const auto trunc_peek = client_engine.peek_encrypted_output();
    if (!require_cond(trunc_peek.size() > 5, "trunc peek failed")) {
        return false;
    }
    auto trunc_fed = server_engine.feed_encrypted_input(trunc_peek.data(), 5);
    if (!require_cond(trunc_fed.has_value() && *trunc_fed == 5, "trunc feed failed")) {
        return false;
    }
    server_engine.mark_input_eof();
    return require_cond(server_engine.is_input_eof(), "mark_input_eof flag not set") &&
           require_cond(server_engine.pending_encrypted_input() == 5,
                        "truncated TLS record bytes not tracked in rbio") &&
           require_cond(!server_engine.has_received_close_notify(),
                        "unexpected close_notify flag on truncated stream");
}

using MultiFrameResult = std::expected<size_t, SslError>;
constexpr size_t kFrameCount = 80; // > 64，验证 pump() 不会在 64 帧后误中断

struct MultiFrameFlow {
    char scratch[128]{};
    ByteQueueView inbox;
    size_t parsed_frames = 0;

    void on_handshake(SslBuilderOps<MultiFrameResult, 8>& ops, SslHandshakeContext& ctx)
    {
        if (!ctx.m_result) {
            ops.complete(std::unexpected(ctx.m_result.error()));
        }
    }

    void on_recv(SslBuilderOps<MultiFrameResult, 8>& ops, SslRecvContext& ctx)
    {
        if (!ctx.m_result) {
            ops.complete(std::unexpected(ctx.m_result.error()));
            return;
        }
        inbox.append(ctx.m_buffer, ctx.m_result.value());
    }

    ParseStatus on_parse(SslBuilderOps<MultiFrameResult, 8>& ops)
    {
        if (!inbox.has(1)) {
            return ParseStatus::kNeedMore;
        }
        inbox.consume(1);
        ++parsed_frames;
        if (parsed_frames >= kFrameCount) {
            ops.complete(parsed_frames);
            return ParseStatus::kCompleted;
        }
        return ParseStatus::kContinue;
    }

    void on_finish(SslBuilderOps<MultiFrameResult, 8>& ops)
    {
        ops.complete(parsed_frames);
    }
};

struct LoopbackState {
    std::atomic<uint16_t> port{0};
    std::atomic<bool> server_ready{false};
    std::atomic<bool> server_done{false};
    std::atomic<bool> client_done{false};
    bool ok = true;
    std::string error;
    size_t parsed_count = 0;
    bool truncated_eof_detected = false;
};

void record_failure(LoopbackState* state, std::string msg)
{
    if (state->ok) {
        state->ok = false;
        state->error = std::move(msg);
    }
}

Task<void> run_ssl_server(SslContext* ctx, LoopbackState* state)
{
    SslSocket listener(ctx);
    (void)listener.option().handle_reuse_addr();
    (void)listener.option().handle_non_block();
    if (!listener.bind(Host(IPType::IPV4, "127.0.0.1", 0)) || !listener.listen(8)) {
        record_failure(state, "listener bind/listen failed");
        state->server_ready.store(true, std::memory_order_release);
        state->server_done.store(true, std::memory_order_release);
        co_return;
    }

    sockaddr_in addr{};
    socklen_t len = sizeof(addr);
    if (::getsockname(listener.handle().fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        record_failure(state, "getsockname failed");
        state->server_ready.store(true, std::memory_order_release);
        state->server_done.store(true, std::memory_order_release);
        co_return;
    }
    state->port.store(ntohs(addr.sin_port), std::memory_order_release);
    state->server_ready.store(true, std::memory_order_release);

    Host peer;
    auto acc = co_await listener.accept(&peer);
    if (!acc) {
        record_failure(state, "server accept failed");
        (void)co_await listener.close();
        state->server_done.store(true, std::memory_order_release);
        co_return;
    }
    SslSocket accepted(ctx, acc.value());
    (void)accepted.option().handle_non_block();

    MultiFrameFlow flow;
    auto awaitable = SslAwaitableBuilder<MultiFrameResult, 8, MultiFrameFlow>(
                         accepted.controller(), &accepted, flow)
                         .handshake<&MultiFrameFlow::on_handshake>()
                         .recv<&MultiFrameFlow::on_recv>(flow.scratch, sizeof(flow.scratch))
                         .parse<&MultiFrameFlow::on_parse>()
                         .finish<&MultiFrameFlow::on_finish>()
                         .build();
    auto res = co_await awaitable;
    if (!res.has_value()) {
        record_failure(state, "multi-frame builder failed: " + res.error().message());
    } else {
        state->parsed_count = *res;
    }

    // 紧接着读取客户端故意未发 close_notify 即关闭底层的截断流。
    char tail_buf[16]{};
    auto eof_read = co_await accepted.recv(tail_buf, sizeof(tail_buf));
    if (!eof_read.has_value()) {
        state->truncated_eof_detected = true;
    } else {
        record_failure(state, "expected truncated TLS EOF error, got clean bytes=" +
                                  std::to_string(*eof_read));
    }

    (void)co_await accepted.close();
    (void)co_await listener.close();
    state->server_done.store(true, std::memory_order_release);
}

Task<void> run_ssl_client(SslContext* ctx, LoopbackState* state)
{
    SslSocket client(ctx);
    (void)client.option().handle_non_block();
    if (!client.set_hostname("localhost").has_value()) {
        record_failure(state, "client set_hostname failed");
        state->client_done.store(true, std::memory_order_release);
        co_return;
    }

    const uint16_t port = state->port.load(std::memory_order_acquire);
    auto conn = co_await client.connect(Host(IPType::IPV4, "127.0.0.1", port));
    if (!conn) {
        record_failure(state, "client connect failed");
        (void)co_await client.close();
        state->client_done.store(true, std::memory_order_release);
        co_return;
    }
    auto hs = co_await client.handshake();
    if (!hs) {
        record_failure(state, "client handshake failed");
        (void)co_await client.close();
        state->client_done.store(true, std::memory_order_release);
        co_return;
    }

    std::string frames(kFrameCount, 'x');
    auto sent = co_await client.send(frames.data(), frames.size());
    if (!sent || *sent != frames.size()) {
        record_failure(state, "client send 80 frames failed");
        (void)co_await client.close();
        state->client_done.store(true, std::memory_order_release);
        co_return;
    }

    // 故意跳过 TLS close_notify，直接关闭底层连接制造截断 EOF。
    (void)co_await client.close();
    state->client_done.store(true, std::memory_order_release);
}

bool test_loopback_multiframe_and_truncated_eof()
{
    SslContext server_ctx(SslMethod::TLS_Server);
    SslContext client_ctx(SslMethod::TLS_Client);
    if (!require_cond(server_ctx.load_certificate("test/cpp/ssl/certs/server.crt").has_value() &&
                          server_ctx.load_private_key("test/cpp/ssl/certs/server.key").has_value() &&
                          client_ctx.load_ca_certificate("test/cpp/ssl/certs/ca.crt").has_value(),
                      "loopback cert load failed")) {
        return false;
    }
    client_ctx.set_verify_mode(SslVerifyMode::Peer);

    LoopbackState state;
    TestScheduler scheduler;
    scheduler.start();

    if (!require_cond(schedule_task(scheduler, run_ssl_server(&server_ctx, &state)),
                      "schedule server failed")) {
        scheduler.stop();
        return false;
    }
    for (int i = 0; i < 300 && !state.server_ready.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!require_cond(state.port.load(std::memory_order_acquire) != 0, "server port not bound")) {
        scheduler.stop();
        return false;
    }
    if (!require_cond(schedule_task(scheduler, run_ssl_client(&client_ctx, &state)),
                      "schedule client failed")) {
        scheduler.stop();
        return false;
    }
    for (int i = 0; i < 500 &&
                    (!state.client_done.load(std::memory_order_acquire) ||
                     !state.server_done.load(std::memory_order_acquire));
         ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    scheduler.stop();

    if (!require_cond(state.ok, state.error.c_str())) {
        return false;
    }
    return require_cond(state.parsed_count == kFrameCount, "parsed frame count != 80") &&
           require_cond(state.truncated_eof_detected, "truncated TLS EOF was not detected");
}

bool test_p2_ssl_context_alpn_bio_error_and_deferred_read_error()
{
    // P2-13: Role-specific TLS_1_2/1_3_Client/Server, protocol version return values, and empty ALPN rejection
    SslContext tls13_cli(SslMethod::TLS_1_3_Client);
    SslContext tls13_srv(SslMethod::TLS_1_3_Server);
    if (!require_cond(tls13_cli.is_valid() && tls13_srv.is_valid(), "P2-13 TLS_1_3 contexts invalid")) {
        return false;
    }
    if (!require_cond(tls13_cli.set_min_protocol_version(TLS1_3_VERSION).has_value() &&
                      tls13_cli.set_max_protocol_version(TLS1_3_VERSION).has_value(),
                      "P2-13 valid protocol version setters failed")) {
        return false;
    }
    if (!require_cond(!tls13_cli.set_alpn_protocols({}).has_value() &&
                      !tls13_cli.set_alpn_protocols({""}).has_value() &&
                      tls13_cli.set_alpn_protocols({"h2"}).has_value(),
                      "P2-13 empty ALPN vector or empty protocol name not rejected")) {
        return false;
    }

    // P2-11: SslMemoryBioSession::advance_handshake preserves OpenSSL error code on corrupt ServerHello
    SslMemoryBioSession cli_bio;
    if (!require_cond(cli_bio.configure_client_tls("", "", "", "", false, false).has_value(),
                      "P2-11 cli_bio.configure_client_tls failed")) {
        return false;
    }
    std::string hello_out;
    auto step1 = cli_bio.advance_handshake(hello_out);
    if (!require_cond(step1.has_value() && *step1 == SslHandshakeStep::kNeedFlushOrRead && !hello_out.empty(),
                      "P2-11 initial ClientHello step failed")) {
        return false;
    }
    static constexpr char kGarbageCipher[] = "\x16\x03\x03\x00\x05hello";
    std::memcpy(cli_bio.rx_cipher.data(), kGarbageCipher, sizeof(kGarbageCipher) - 1);
    if (!require_cond(cli_bio.feed_ciphertext(sizeof(kGarbageCipher) - 1).has_value(), "P2-11 feed garbage failed")) {
        return false;
    }
    std::string alert_out;
    auto hs_res = cli_bio.advance_handshake(alert_out);
    if (!require_cond(!hs_res.has_value() && hs_res.error().ssl_error() != 0,
                      "P2-11 advance_handshake lost OpenSSL error code during drain_wbio")) {
        return false;
    }

    // P2-14: Deferred read error storage on SslEngine round-trips cleanly across take_deferred_read_error
    cli_bio.engine.set_deferred_read_error(hs_res.error());
    auto taken = cli_bio.engine.take_deferred_read_error();
    if (!require_cond(taken.has_value() && taken->ssl_error() == hs_res.error().ssl_error() &&
                      !cli_bio.engine.take_deferred_read_error().has_value(),
                      "P2-14 deferred read error round-trip failed")) {
        return false;
    }

    // PERF-H07 & PERF-07: SslSpanSendMachine stays compact (<256B, no inline 16KB array)
    // and coalesces {200B header, 40000B body} into [16384B record, 23816B zero-copy remainder].
    static_assert(sizeof(galay::ssl::detail::SslSpanSendMachine) < 256,
                  "PERF-H07: SslSpanSendMachine must not embed inline 16KB array");
    const std::string small_hdr(200, 'H');
    const std::string big_body(40000, 'B');
    std::array<std::string_view, 2> segs{small_hdr, big_body};
    galay::ssl::detail::SslSpanSendMachine machine(segs);
    const auto a1 = machine.advance();
    if (!require_cond(a1.signal == SslMachineSignal::kSend &&
                          a1.write_length == galay::ssl::detail::kSslBatchCoalesceCap &&
                          std::memcmp(a1.write_buffer, small_hdr.data(), 200) == 0 &&
                          std::memcmp(a1.write_buffer + 200, big_body.data(), galay::ssl::detail::kSslBatchCoalesceCap - 200) == 0,
                      "PERF-07: first record did not coalesce header + body prefix to 16384B")) {
        return false;
    }
    machine.on_send(a1.write_length);
    const auto a2 = machine.advance();
    if (!require_cond(a2.signal == SslMachineSignal::kSend &&
                          a2.write_buffer == big_body.data() + (galay::ssl::detail::kSslBatchCoalesceCap - 200) &&
                          a2.write_length == 40000 - (galay::ssl::detail::kSslBatchCoalesceCap - 200),
                      "PERF-07: remainder of large body was not sent zero-copy")) {
        return false;
    }
    machine.on_send(a2.write_length);
    const auto a3 = machine.advance();
    return require_cond(a3.signal == SslMachineSignal::kComplete &&
                            a3.result.has_value() && **a3.result == 40200,
                        "PERF-07: total sent bytes mismatch");
}

struct MockDecryptRingBuf {
    std::array<char, 256> storage{};
    size_t written = 0;

    size_t get_write_iovecs(struct iovec* out, size_t max_iovecs) noexcept
    {
        if (max_iovecs == 0 || written >= storage.size()) {
            return 0;
        }
        out[0].iov_base = storage.data() + written;
        out[0].iov_len = storage.size() - written;
        return 1;
    }

    void produce(size_t n) noexcept
    {
        written += n;
    }

    std::string_view view() const noexcept
    {
        return std::string_view(storage.data(), written);
    }
};

long retry_bio_write_cb(BIO* bio, int operation, const char*, size_t, int, long, int result, size_t*)
{
    if (operation == BIO_CB_WRITE) {
        BIO_set_retry_write(bio);
        return -1;
    }
    return result;
}

long clear_err_on_ctrl_cb(BIO*, int operation, const char*, size_t, int, long, int result, size_t*)
{
    if (operation == BIO_CB_CTRL) {
        ERR_clear_error();
    }
    return result;
}

bool pump_bio_session_handshake(SslMemoryBioSession& cli, SslEngine& srv)
{
    for (int round = 0; round < 32; ++round) {
        std::string cli_tx;
        if (!cli.active) {
            auto step = cli.advance_handshake(cli_tx);
            if (!step.has_value()) {
                return false;
            }
        } else {
            if (!cli.drain_wbio(cli_tx).has_value()) {
                return false;
            }
        }
        if (!cli_tx.empty()) {
            if (!srv.feed_encrypted_input(cli_tx.data(), cli_tx.size()).has_value()) {
                return false;
            }
        }

        if (!srv.is_handshake_completed()) {
            const auto sr = srv.do_handshake();
            if (sr == SslIOResult::Error || sr == SslIOResult::Syscall) {
                return false;
            }
        }
        while (srv.pending_encrypted_output() > 0) {
            const auto view = srv.peek_encrypted_output();
            if (view.empty() || view.size() > cli.rx_cipher.size()) {
                return false;
            }
            std::memcpy(cli.rx_cipher.data(), view.data(), view.size());
            if (!cli.feed_ciphertext(view.size()).has_value()) {
                return false;
            }
            srv.consume_encrypted_output(view.size());
        }

        if (cli.active && srv.is_handshake_completed() &&
            !cli.has_pending_encrypted_output() && srv.pending_encrypted_output() == 0 &&
            cli.engine.pending_encrypted_input() == 0) {
            return true;
        }
    }
    return false;
}

bool test_r1_batch6_deferred_decrypt_key_update_flush_and_ctx_lifetime()
{
    // R1-89: SslEngine outliving destroyed SslContext holds no dangling m_ctx field.
    {
        SslEngine survivor(nullptr);
        {
            SslContext ephemeral_ctx(SslMethod::TLS_Client);
            if (!require_cond(ephemeral_ctx.is_valid(), "R1-89 ephemeral_ctx invalid")) {
                return false;
            }
            survivor = SslEngine(&ephemeral_ctx);
        }
        if (!require_cond(survivor.is_valid() && survivor.init_memory_bio().has_value(),
                          "R1-89 SslEngine failed after SslContext destruction")) {
            return false;
        }
    }

    // R1-12: SslMemoryBioSession::decrypt_into preserves decrypted plaintext when a trailing
    // TLS record in the same recv batch fails, deferring the read error to the next decrypt_into.
    {
        SslContext srv_ctx(SslMethod::TLS_1_3_Server);
        if (!require_cond(srv_ctx.is_valid() &&
                              srv_ctx.load_certificate("test/cpp/ssl/certs/server.crt").has_value() &&
                              srv_ctx.load_private_key("test/cpp/ssl/certs/server.key").has_value(),
                          "R1-12 server context setup failed")) {
            return false;
        }
        SslEngine srv(&srv_ctx);
        if (!require_cond(srv.init_memory_bio().has_value(), "R1-12 server memory BIO failed")) {
            return false;
        }
        srv.set_accept_state();

        SslMemoryBioSession cli;
        if (!require_cond(cli.configure_client_tls(
                              "test/cpp/ssl/certs/ca.crt", "", "", "localhost", true, true).has_value(),
                          "R1-12 client configure_client_tls failed")) {
            return false;
        }
        if (!require_cond(pump_bio_session_handshake(cli, srv), "R1-12 handshake failed")) {
            return false;
        }

        static constexpr std::string_view kErrPacket = "ERR_1045_ACCESS_DENIED";
        size_t srv_written = 0;
        if (!require_cond(srv.write(kErrPacket.data(), kErrPacket.size(), srv_written) == SslIOResult::Success &&
                              srv_written == kErrPacket.size(),
                          "R1-12 server write failed")) {
            return false;
        }
        const auto valid_record = srv.peek_encrypted_output();
        static constexpr std::string_view kCorruptRecord("\x17\x03\x03\x00\x05" "zzzzz", 10);
        if (!require_cond(!valid_record.empty() &&
                              valid_record.size() + kCorruptRecord.size() <= cli.rx_cipher.size(),
                          "R1-12 combined ciphertext size invalid")) {
            return false;
        }
        std::memcpy(cli.rx_cipher.data(), valid_record.data(), valid_record.size());
        std::memcpy(cli.rx_cipher.data() + valid_record.size(),
                    kCorruptRecord.data(), kCorruptRecord.size());
        const size_t burst_len = valid_record.size() + kCorruptRecord.size();
        srv.consume_encrypted_output(valid_record.size());

        if (!require_cond(cli.feed_ciphertext(burst_len).has_value(), "R1-12 feed_ciphertext failed")) {
            return false;
        }

        MockDecryptRingBuf ring;
        const auto first_dec = cli.decrypt_into(ring);
        if (!require_cond(first_dec.has_value() && *first_dec &&
                              ring.view() == kErrPacket &&
                              cli.has_pending_plaintext,
                          "R1-12 decrypt_into did not preserve plaintext or set has_pending_plaintext")) {
            return false;
        }

        const auto second_dec = cli.decrypt_into(ring);
        if (!require_cond(!second_dec.has_value() &&
                              second_dec.error().code() == SslErrorCode::kReadFailed &&
                              second_dec.error().ssl_error() != 0 &&
                              !cli.has_pending_plaintext,
                          "R1-12 second decrypt_into did not surface deferred read error")) {
            return false;
        }
    }

    // R1-74: Unified SslEngine::flush_post_handshake_control clears error stack on WANT_WRITE
    // and respects is_write_corrupted().
    {
        SslContext srv_ctx(SslMethod::TLS_1_3_Server);
        if (!require_cond(srv_ctx.is_valid() &&
                              srv_ctx.load_certificate("test/cpp/ssl/certs/server.crt").has_value() &&
                              srv_ctx.load_private_key("test/cpp/ssl/certs/server.key").has_value(),
                          "R1-74 server context setup failed")) {
            return false;
        }
        SslEngine srv(&srv_ctx);
        if (!require_cond(srv.init_memory_bio().has_value(), "R1-74 server memory BIO failed")) {
            return false;
        }
        srv.set_accept_state();

        SslMemoryBioSession cli;
        if (!require_cond(cli.configure_client_tls(
                              "test/cpp/ssl/certs/ca.crt", "", "", "localhost", true, true).has_value() &&
                              pump_bio_session_handshake(cli, srv),
                          "R1-74 handshake failed")) {
            return false;
        }

        if (!require_cond(SSL_key_update(srv.native(), SSL_KEY_UPDATE_REQUESTED) == 1 &&
                              srv.do_handshake() == SslIOResult::Success,
                          "R1-74 server SSL_key_update failed")) {
            return false;
        }
        size_t ku_written = 0;
        if (!require_cond(srv.write("ku", 2, ku_written) == SslIOResult::Success && ku_written == 2,
                          "R1-74 server post-KeyUpdate write failed")) {
            return false;
        }
        const auto ku_cipher = srv.peek_encrypted_output();
        std::memcpy(cli.rx_cipher.data(), ku_cipher.data(), ku_cipher.size());
        if (!require_cond(cli.feed_ciphertext(ku_cipher.size()).has_value(), "R1-74 feed KeyUpdate failed")) {
            return false;
        }
        srv.consume_encrypted_output(ku_cipher.size());

        char plain[8]{};
        size_t plain_read = 0;
        if (!require_cond(cli.engine.read(plain, sizeof(plain), plain_read) == SslIOResult::Success &&
                              plain_read == 2 &&
                              SSL_get_key_update_type(cli.engine.native()) != SSL_KEY_UPDATE_NONE,
                          "R1-74 client did not queue KeyUpdate response")) {
            return false;
        }

        BIO* cli_wbio = SSL_get_wbio(cli.engine.native());
        BIO_set_callback_ex(cli_wbio, retry_bio_write_cb);
        const auto want_write_flush = cli.engine.flush_post_handshake_control(SslErrorCode::kReadFailed);
        BIO_set_callback_ex(cli_wbio, nullptr);
        if (!require_cond(want_write_flush.has_value() &&
                              ERR_peek_error() == 0 &&
                              cli.engine.pending_encrypted_output() == 0,
                          "R1-74 flush_post_handshake_control failed on WANT_WRITE or leaked OpenSSL error")) {
            return false;
        }

        cli.engine.mark_write_corrupted();
        const auto corrupted_flush = cli.flush_post_handshake_control();
        if (!require_cond(corrupted_flush.has_value() &&
                              ERR_peek_error() == 0 &&
                              cli.engine.pending_encrypted_output() == 0,
                          "R1-74 flush_post_handshake_control wrote to wbio despite is_write_corrupted()")) {
            return false;
        }
    }

    return true;
}

bool test_r2_encrypt_with_scratch_error_ordering()
{
    SslContext srv_ctx(SslMethod::TLS_1_3_Server);
    if (!require_cond(srv_ctx.is_valid() &&
                          srv_ctx.load_certificate("test/cpp/ssl/certs/server.crt").has_value() &&
                          srv_ctx.load_private_key("test/cpp/ssl/certs/server.key").has_value(),
                      "R2-06 server context setup failed")) {
        return false;
    }
    SslEngine srv(&srv_ctx);
    if (!require_cond(srv.init_memory_bio().has_value(), "R2-06 server memory BIO failed")) {
        return false;
    }
    srv.set_accept_state();

    SslMemoryBioSession cli;
    if (!require_cond(cli.configure_client_tls(
                          "test/cpp/ssl/certs/ca.crt", "", "", "localhost", true, true).has_value() &&
                          pump_bio_session_handshake(cli, srv),
                      "R2-06 handshake failed")) {
        return false;
    }

    // Force SSL_write to fail with SSL_R_PROTOCOL_IS_SHUTDOWN while a wbio callback clears
    // the OpenSSL error queue on BIO_ctrl: encrypt_with_scratch must capture from_open_ssl()
    // BEFORE calling drain_wbio().
    SSL_set_shutdown(cli.engine.native(), SSL_SENT_SHUTDOWN);
    BIO* cli_wbio = SSL_get_wbio(cli.engine.native());
    BIO_set_callback_ex(cli_wbio, clear_err_on_ctrl_cb);
    std::string payload = "r2-06-write-failure-ordering";
    const auto enc = cli.encrypt_with_scratch(payload);
    BIO_set_callback_ex(cli_wbio, nullptr);

    return require_cond(!enc.has_value(), "R2-06 encrypt_with_scratch unexpectedly succeeded") &&
           require_cond(enc.error().code() == SslErrorCode::kWriteFailed,
                        "R2-06 expected kWriteFailed error code") &&
           require_cond(enc.error().ssl_error() != 0 &&
                            ERR_GET_REASON(enc.error().ssl_error()) == SSL_R_PROTOCOL_IS_SHUTDOWN,
                        "R2-06 OpenSSL error queue was cleared before from_open_ssl()") &&
           require_cond(ERR_peek_error() == 0,
                        "R2-06 trailing OpenSSL error left in queue");
}

} // namespace

int main()
{
    if (!test_error_queue_and_set_fd_safety()) {
        return 1;
    }
    if (!test_zerocopy_partial_wbio_and_truncated_bio()) {
        return 1;
    }
    if (!test_loopback_multiframe_and_truncated_eof()) {
        return 1;
    }
    if (!test_p2_ssl_context_alpn_bio_error_and_deferred_read_error()) {
        return 1;
    }
    if (!test_r1_batch6_deferred_decrypt_key_update_flush_and_ctx_lifetime()) {
        return 1;
    }
    if (!test_r2_encrypt_with_scratch_error_ordering()) {
        return 1;
    }
    std::cout << "t17_bio_zerocopy_and_eof PASS\n";
    return 0;
}
