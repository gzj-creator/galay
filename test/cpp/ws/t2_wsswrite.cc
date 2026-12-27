#include <iostream>
#include <string>
#include <string_view>
#include <type_traits>

#ifdef GALAY_SSL_FEATURE_ENABLED
#include <atomic>
#include <chrono>
#include <sstream>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

#include <galay/cpp/galay-kernel/core/runtime.h>
#define private public
#include <galay/cpp/galay-ws/client/ws_session.h>
#include <galay/cpp/galay-ws/kernel/ws_conn.h>
#include <galay/cpp/galay-ws/kernel/ws_writer.h>
#undef private
#include <galay/cpp/galay-ws/protoc/ws_frame.h>
#include <galay/cpp/galay-ssl/async/ssl_socket.h>
#endif

int main() {
#ifdef GALAY_SSL_FEATURE_ENABLED
    using namespace galay::websocket;
    static_assert(std::is_constructible_v<WsError, const galay::ssl::SslError&>);

    galay::ssl::SslSocket socket(nullptr);
    WsWriterImpl<galay::ssl::SslSocket> writer(WsWriterSetting::by_server(), socket);

    constexpr std::string_view first_payload = "first-frame";
    {
        auto first_op = writer.send_text(std::string(first_payload));
        const auto first_expected =
            WsFrameParser::to_bytes(WsFrameParser::create_text_frame(std::string(first_payload)), false);
        galay::websocket::detail::WsSslSendMachine<galay::ssl::SslSocket> machine(&writer);
        auto first = machine.advance();
        if (writer.sent_bytes() != 0 || writer.get_remaining_bytes() != first_expected.size() ||
            std::string_view(writer.buffer_data(), writer.get_remaining_bytes()) != first_expected ||
            first.signal != galay::ssl::SslMachineSignal::kSend ||
            std::string_view(first.write_buffer, first.write_length) != first_expected) {
            std::cerr << "[T55] incorrect SSL text frame\n";
            return 1;
        }

        machine.on_send(std::expected<size_t, galay::ssl::SslError>(first.write_length - 2));
        auto resumed = machine.advance();
        if (writer.sent_bytes() != first_expected.size() - 2 || writer.get_remaining_bytes() != 2 ||
            resumed.signal != galay::ssl::SslMachineSignal::kSend ||
            std::string_view(resumed.write_buffer, resumed.write_length) != first_payload.substr(first_payload.size() - 2)) {
            std::cerr << "[T55] incorrect SSL text frame after partial send\n";
            return 1;
        }

        machine.on_send(std::expected<size_t, galay::ssl::SslError>(0));
        auto failed = machine.advance();
        if (failed.signal != galay::ssl::SslMachineSignal::kComplete ||
            !failed.result.has_value() ||
            failed.result->has_value()) {
            std::cerr << "[T55] zero-byte SSL send after partial progress should complete with send error\n";
            return 1;
        }

        if (failed.result->error().code() != kWsSendError) {
            std::cerr << "[T55] zero-byte SSL send should surface WsSendError\n";
            return 1;
        }

        if (writer.get_remaining_bytes() != 0 || writer.sent_bytes() != 0) {
            std::cerr << "[T55] failed SSL send should clear buffered steady-state before next frame\n";
            return 1;
        }
    }

    constexpr std::string_view second_payload = "second-frame";
    {
        // R1-33: partial-frame SSL failure (m_sent_bytes > 0 && remaining > 0) must poison writer!
        auto poisoned_op = writer.send_text(std::string(second_payload));
        if (!writer.is_write_poisoned() || !poisoned_op.m_immediate_error.has_value() ||
            poisoned_op.m_immediate_error->code() != kWsSendError) {
            std::cerr << "[T55] partial-frame SSL failure must poison subsequent sends with kWsSendError\n";
            return 1;
        }
    }

    // R1-33: zero-progress SSL failure (m_sent_bytes == 0) must NOT poison writer
    WsWriterImpl<galay::ssl::SslSocket> unpoisoned_writer(WsWriterSetting::by_server(), socket);
    {
        auto op0 = unpoisoned_writer.send_text(std::string(first_payload));
        galay::websocket::detail::WsSslSendMachine<galay::ssl::SslSocket> machine(&unpoisoned_writer);
        auto first = machine.advance();
        if (first.signal != galay::ssl::SslMachineSignal::kSend) return 1;
        machine.on_send(std::expected<size_t, galay::ssl::SslError>(0));
        auto failed0 = machine.advance();
        if (!failed0.result.has_value() || failed0.result->has_value() ||
            unpoisoned_writer.is_write_poisoned()) {
            std::cerr << "[T55] zero-progress SSL failure must not poison writer\n";
            return 1;
        }
    }
    {
        auto second_op = unpoisoned_writer.send_text(std::string(second_payload));
        const auto second_expected =
            WsFrameParser::to_bytes(WsFrameParser::create_text_frame(std::string(second_payload)), false);
        galay::websocket::detail::WsSslSendMachine<galay::ssl::SslSocket> machine(&unpoisoned_writer);
        auto next = machine.advance();
        if (next.signal != galay::ssl::SslMachineSignal::kSend ||
            std::string_view(next.write_buffer, next.write_length) != second_expected) {
            std::cerr << "[T55] incorrect SSL frame after 0-byte failed send\n";
            return 1;
        }
    }

    WsWriterImpl<galay::ssl::SslSocket> client_writer(WsWriterSetting::by_client(), socket);
    constexpr std::string_view masked_payload = "masked-client-frame";
    {
        auto masked_op = client_writer.send_text(std::string(masked_payload));
        galay::websocket::detail::WsSslSendMachine<galay::ssl::SslSocket> machine(&client_writer);
        auto masked = machine.advance();
        if (client_writer.sent_bytes() != 0 || masked.signal != galay::ssl::SslMachineSignal::kSend) return 1;
        iovec masked_iov{const_cast<char*>(masked.write_buffer), masked.write_length};
        WsFrame masked_frame;
        auto masked_result = WsFrameParser::from_io_vec(&masked_iov, 1, masked_frame, true);
        if (!masked_result.has_value()) {
            std::cerr << "[T55] masked ssl text send should remain decodable as a client frame\n";
            return 1;
        }
        if (masked_frame.header.opcode != WsOpcode::Text || masked_frame.payload != masked_payload) {
            std::cerr << "[T55] masked ssl text send payload/opcode mismatch\n";
            return 1;
        }
    }

    WsWriterImpl<galay::ssl::SslSocket> moved_writer(WsWriterSetting::by_server(), socket);
    std::string moved_payload(512, 'x');
    moved_payload.reserve(moved_payload.size() + 32);
    const char* moved_data = moved_payload.data();
    {
        auto moved_op = moved_writer.send_text(std::move(moved_payload));
        if (moved_writer.buffer_data() != moved_data || moved_writer.sent_bytes() != 0 ||
            moved_writer.get_remaining_bytes() != 516) {
            std::cerr << "[T55] ssl rvalue text send should reuse caller payload storage when capacity allows\n";
            return 1;
        }
    }
    {
        auto view_op = unpoisoned_writer.send_text(first_payload);
        if (unpoisoned_writer.sent_bytes() != 0 || unpoisoned_writer.get_iovecs_count() != 2) return 1;
        unpoisoned_writer.update_remaining_writev(3);
        if (unpoisoned_writer.sent_bytes() != 3 ||
            unpoisoned_writer.get_remaining_bytes() != first_payload.size() - 1) return 1;
    }

    // R1-04: Live full-duplex WSS concurrent reader + writer preemption on WssSession & WssConn
    {
        int fds[2]{-1, -1};
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
            std::cerr << "[T55] socketpair failed for WSS full-duplex test\n";
            return 1;
        }

        galay::ssl::SslContext srv_ctx(galay::ssl::SslMethod::TLS_Server);
        galay::ssl::SslContext cli_ctx(galay::ssl::SslMethod::TLS_Client);
        if (!srv_ctx.is_valid() || !cli_ctx.is_valid() ||
            !srv_ctx.load_certificate("test/cpp/ws/test.crt") ||
            !srv_ctx.load_private_key("test/cpp/ws/test.key")) {
            ::close(fds[0]);
            ::close(fds[1]);
            std::cerr << "[T55] failed to load test TLS cert/key\n";
            return 1;
        }
        cli_ctx.set_verify_mode(galay::ssl::SslVerifyMode::None);

        galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
            .io_scheduler_count(1)
            .parallel_scheduler_count(0)
            .build();
        if (!rt.start().has_value()) {
            ::close(fds[0]);
            ::close(fds[1]);
            std::cerr << "[T55] runtime start failed\n";
            return 1;
        }

        std::atomic<bool> srv_ok{false};
        std::atomic<bool> cli_ok{false};
        auto* sched = rt.get_io_scheduler(0);

        auto srv_join = rt.spawn_io(
            [](galay::ssl::SslContext* ctx,
               galay::kernel::Scheduler* io_sched,
               int fd,
               std::atomic<bool>* ok_out) -> galay::kernel::Task<void> {
                galay::ssl::SslSocket srv_sock(ctx, ::GHandle{.fd = fd});
                if (!srv_sock.option().handle_non_block() || !(co_await srv_sock.handshake())) {
                    (void)co_await srv_sock.close();
                    co_return;
                }
                WssConn srv_conn(std::move(srv_sock), true);
                auto srv_reader = srv_conn.get_reader();
                auto srv_writer = srv_conn.get_writer(WsWriterSetting::by_server());

                std::atomic<bool> srv_push_ok{false};
                galay::kernel::AsyncWaiter<void> srv_push_done;
                bool spawned = galay::kernel::schedule_task(
                    io_sched,
                    [](WssWriter* writer,
                       std::atomic<bool>* push_ok,
                       galay::kernel::AsyncWaiter<void>* done) -> galay::kernel::Task<void> {
                        bool all_ok = true;
                        for (int i = 0; i < 4; ++i) {
                            auto s = co_await writer->send_text("srv-push-" + std::to_string(i))
                                .timeout(std::chrono::milliseconds(1500));
                            if (!s || !*s) {
                                all_ok = false;
                                break;
                            }
                        }
                        push_ok->store(all_ok, std::memory_order_release);
                        done->notify();
                    }(&srv_writer, &srv_push_ok, &srv_push_done));
                if (!spawned) {
                    (void)co_await srv_conn.close();
                    co_return;
                }

                int got_cli = 0;
                bool read_ok = true;
                while (got_cli < 4) {
                    std::string msg;
                    WsOpcode op = WsOpcode::Close;
                    auto r = co_await srv_reader.get_message(msg, op)
                        .timeout(std::chrono::milliseconds(1500));
                    if (!r || !*r || op != WsOpcode::Text ||
                        msg != "cli-push-" + std::to_string(got_cli)) {
                        read_ok = false;
                        break;
                    }
                    ++got_cli;
                }
                (void)co_await srv_push_done.wait();
                bool close_ok = false;
                if (read_ok && srv_push_ok.load(std::memory_order_acquire)) {
                    auto close_sent = co_await srv_writer.send_close(WsCloseCode::Normal, "done")
                        .timeout(std::chrono::milliseconds(1500));
                    close_ok = close_sent.has_value() && *close_sent;
                }
                (void)co_await srv_conn.close();
                if (read_ok && close_ok && srv_push_ok.load(std::memory_order_acquire)) {
                    ok_out->store(true, std::memory_order_release);
                }
            }(&srv_ctx, sched, fds[0], &srv_ok));

        auto cli_join = rt.spawn_io(
            [](galay::ssl::SslContext* ctx,
               galay::kernel::Scheduler* io_sched,
               int fd,
               std::atomic<bool>* ok_out) -> galay::kernel::Task<void> {
                galay::ssl::SslSocket cli_sock(ctx, ::GHandle{.fd = fd});
                if (!cli_sock.option().handle_non_block() || !(co_await cli_sock.handshake())) {
                    (void)co_await cli_sock.close();
                    co_return;
                }
                WssSession session(cli_sock, *WsUrl::parse("wss://localhost/ws"), WsWriterSetting::by_client());

                std::atomic<bool> cli_push_ok{false};
                galay::kernel::AsyncWaiter<void> cli_push_done;
                bool spawned = galay::kernel::schedule_task(
                    io_sched,
                    [](WssSession* sess,
                       std::atomic<bool>* push_ok,
                       galay::kernel::AsyncWaiter<void>* done) -> galay::kernel::Task<void> {
                        bool all_ok = true;
                        for (int i = 0; i < 4; ++i) {
                            // Construct SendOperation + Awaiter under frame-allocation failure at i == 0
                            // to prove 0-Task preemption, then re-enable before suspending on io_uring SQE!
                            if (i == 0) {
                                galay::kernel::detail::set_frame_allocation_failure_for_testing(true);
                            }
                            auto send_op = sess->send_text("cli-push-" + std::to_string(i))
                                .timeout(std::chrono::milliseconds(1500));
                            auto send_awaiter = std::move(send_op).operator co_await();
                            if (i == 0) {
                                galay::kernel::detail::set_frame_allocation_failure_for_testing(false);
                                if (!std::holds_alternative<
                                        typename decltype(send_op)::Awaiter::DirectTimedState>(
                                        send_awaiter.m_state)) {
                                    all_ok = false;
                                    break;
                                }
                            }
                            auto s = co_await send_awaiter;
                            if (!s || !*s) {
                                all_ok = false;
                                break;
                            }
                        }
                        push_ok->store(all_ok, std::memory_order_release);
                        done->notify();
                    }(&session, &cli_push_ok, &cli_push_done));
                if (!spawned) {
                    (void)co_await cli_sock.close();
                    co_return;
                }

                WsHeartbeatConfig hb;
                hb.ping_interval = std::chrono::milliseconds(80);
                hb.pong_timeout = std::chrono::milliseconds(500);
                int got_srv = 0;
                bool saw_close = false;
                while (!saw_close) {
                    std::string msg;
                    WsOpcode op = WsOpcode::Continuation;
                    auto r = co_await session.read_message_with_heartbeat(msg, op, hb);
                    if (!r || !*r || !**r) {
                        break;
                    }
                    if (op == WsOpcode::Close) {
                        saw_close = true;
                        break;
                    }
                    if (op != WsOpcode::Text || msg != "srv-push-" + std::to_string(got_srv)) {
                        break;
                    }
                    ++got_srv;
                }
                (void)co_await cli_push_done.wait();
                (void)co_await cli_sock.close();
                if (saw_close && got_srv == 4 && cli_push_ok.load(std::memory_order_acquire)) {
                    ok_out->store(true, std::memory_order_release);
                }
            }(&cli_ctx, sched, fds[1], &cli_ok));

        if (srv_join) (void)srv_join->join();
        if (cli_join) (void)cli_join->join();
        rt.stop();

        if (!srv_ok.load(std::memory_order_acquire) || !cli_ok.load(std::memory_order_acquire)) {
            std::cerr << "[T55] WSS full-duplex concurrent read + write regression failed\n";
            return 1;
        }
    }
#endif

    std::cout << "T55-WssWriterSteadyState PASS\n";
    return 0;
}
