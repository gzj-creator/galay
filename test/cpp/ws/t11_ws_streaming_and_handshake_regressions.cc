/**
 * @file t11_ws_streaming_and_handshake_regressions.cc
 * @brief Regression suite for >8KiB single-frame streaming across RingBuffer reads,
 *        fail-fast fragmented UTF-8 DFA, 1015..2999 close code & outbound control frame validation,
 *        RFC 6455 handshake/426 checks, IPv6 WsUrl, WssClient default verify_peer,
 *        0-Task DirectTimedState sends, and async_resolve_host("localhost").
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <galay/cpp/galay-http/protoc/http_request.h>
#include <galay/cpp/galay-http/server/http_server.h>
#include <galay/cpp/galay-kernel/core/runtime.h>
#define private public
#include <galay/cpp/galay-ws/client/ws_client.h>
#include <galay/cpp/galay-ws/kernel/ws_conn.h>
#include <galay/cpp/galay-ws/server/ws_upgrade.h>
#undef private

using namespace galay::websocket;
using namespace galay::http;
using namespace galay::kernel;
using galay::utils::RingBuffer;

namespace {

void check(bool cond, std::string_view msg)
{
    if (!cond) {
        std::cerr << "[T11] FAIL: " << msg << "\n";
        std::exit(1);
    }
}

std::string encode_masked(WsOpcode opcode, std::string payload, bool fin = true)
{
    WsFrame frame(opcode, std::move(payload), fin);
    std::string out;
    WsFrameParser::encode_into(out, frame, true);
    return out;
}

void test_large_single_frame_streaming_over_small_ring_buffer()
{
    // WS-BUG-1: 64 KiB single frame streamed in 2 KiB slices through an 8 KiB RingBuffer
    const std::string expected_payload(64 * 1024, 'W');
    const std::string wire = encode_masked(WsOpcode::Text, expected_payload, true);

    // 1. WsFrameReadState (get_frame)
    {
        RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> ring(8192);
        WsReaderSetting setting;
        setting.max_frame_size = 1024 * 1024;
        WsFrame out_frame;
        galay::websocket::detail::WsFrameReadState state(ring, setting, out_frame, true);

        bool done = false;
        size_t pos = 0;
        while (!done && pos < wire.size()) {
            const size_t chunk = std::min<size_t>({size_t{2048}, wire.size() - pos, ring.writable()});
            check(chunk > 0, "WsFrameReadState stalled without consuming 8KiB ring buffer");
            check(ring.try_write_batch(wire.data() + pos, chunk) == chunk, "ring write failed");
            pos += chunk;
            done = state.parse_from_buffer();
        }
        check(done, "WsFrameReadState must finish after full 64KiB frame");
        auto res = state.take_result();
        check(res.has_value() && *res && out_frame.payload == expected_payload,
              "WsFrameReadState must stream 64KiB payload intact");
    }

    // 2. WsMessageReadState (get_message)
    {
        RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> ring(8192);
        WsReaderSetting setting;
        setting.max_frame_size = 1024 * 1024;
        setting.max_message_size = 1024 * 1024;
        std::string out_msg;
        WsOpcode out_op = WsOpcode::Continuation;
        auto progress = std::make_shared<galay::websocket::detail::WsFragmentProgress>();
        galay::websocket::detail::WsMessageReadState state(
            ring, setting, out_msg, out_op, true, false, {}, true, progress);

        bool done = false;
        size_t pos = 0;
        while (!done && pos < wire.size()) {
            const size_t chunk = std::min<size_t>({size_t{2048}, wire.size() - pos, ring.writable()});
            check(chunk > 0, "WsMessageReadState stalled without consuming 8KiB ring buffer");
            check(ring.try_write_batch(wire.data() + pos, chunk) == chunk, "ring write failed");
            pos += chunk;
            done = state.parse_from_buffer();
        }
        check(done, "WsMessageReadState must finish after full 64KiB frame");
        auto res = state.take_result();
        check(res.has_value() && *res && out_op == WsOpcode::Text && out_msg == expected_payload,
              "WsMessageReadState must stream 64KiB payload intact");
    }
}

void test_incremental_utf8_close_codes_and_outbound_control_validation()
{
    // WS-BUG-2: Invalid UTF-8 in FIN=0 first fragment must fail immediately before reading FIN=1
    {
        RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> ring(8192);
        WsReaderSetting setting;
        std::string out_msg;
        WsOpcode out_op = WsOpcode::Continuation;
        auto progress = std::make_shared<galay::websocket::detail::WsFragmentProgress>();
        galay::websocket::detail::WsMessageReadState state(
            ring, setting, out_msg, out_op, true, false, {}, true, progress);

        const std::string bad_frag1 = encode_masked(WsOpcode::Text, std::string("\xFF\xFE", 2), false);
        check(ring.try_write_batch(bad_frag1.data(), bad_frag1.size()) == bad_frag1.size(), "write failed");
        check(state.parse_from_buffer(), "FIN=0 invalid UTF-8 must fail fast immediately");
        auto res = state.take_result();
        check(!res.has_value() && res.error().code() == kWsInvalidUtf8,
              "FIN=0 invalid UTF-8 must return kWsInvalidUtf8");
    }

    // Valid 4-byte UTF-8 emoji (F0 9F 9A 80) split across two fragments must succeed
    {
        RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> ring(8192);
        WsReaderSetting setting;
        std::string out_msg;
        WsOpcode out_op = WsOpcode::Continuation;
        auto progress = std::make_shared<galay::websocket::detail::WsFragmentProgress>();
        galay::websocket::detail::WsMessageReadState state(
            ring, setting, out_msg, out_op, true, false, {}, true, progress);

        const std::string f1 = encode_masked(WsOpcode::Text, std::string("\xF0\x9F", 2), false);
        const std::string f2 = encode_masked(WsOpcode::Continuation, std::string("\x9A\x80", 2), true);
        const std::string both = f1 + f2;
        check(ring.try_write_batch(both.data(), both.size()) == both.size(), "write failed");
        check(state.parse_from_buffer(), "split valid emoji must complete");
        auto res = state.take_result();
        check(res.has_value() && *res && out_msg == "\xF0\x9F\x9A\x80",
              "split 4-byte UTF-8 sequence must validate across fragments");
    }

    // WS-BUG-3: Close codes 1015, 1016, 2999 rejected and map to 1002 ProtocolError
    for (uint16_t bad_code : {uint16_t{1015}, uint16_t{1016}, uint16_t{2999}}) {
        std::string close_payload(2, '\0');
        close_payload[0] = static_cast<char>((bad_code >> 8) & 0xFF);
        close_payload[1] = static_cast<char>(bad_code & 0xFF);
        std::string raw = encode_masked(WsOpcode::Close, std::move(close_payload), true);
        iovec iov{.iov_base = raw.data(), .iov_len = raw.size()};
        WsFrame parsed_frame;
        auto res = WsFrameParser::from_io_vec(&iov, 1, parsed_frame, true);
        check(!res.has_value() && res.error().code() == kWsInvalidCloseCode,
              "reserved close code must be rejected with kWsInvalidCloseCode");
        check(res.error().to_close_code() == WsCloseCode::ProtocolError,
              "kWsInvalidCloseCode must map to 1002 ProtocolError");
    }
    check(WsError(kWsInvalidPayloadLength).to_close_code() == WsCloseCode::ProtocolError,
          "kWsInvalidPayloadLength must map to 1002 ProtocolError");
}

void test_handshake_url_wss_defaults_and_zero_task_timed_send()
{
    // WS-BUG-5: Unsupported Sec-WebSocket-Version returns 426 + Sec-WebSocket-Version: 13
    {
        std::string raw =
            "GET /ws HTTP/1.1\r\n"
            "Host: localhost\r\n"
            "Upgrade: websocket\r\n"
            "Connection: keep-alive, Upgrade\r\n"
            "Sec-WebSocket-Version: 8\r\n"
            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";
        HttpRequest req;
        iovec iov{.iov_base = raw.data(), .iov_len = raw.size()};
        check(req.from_io_vec({iov}).first == kNoError, "upgrade fixture parse failed");
        auto res = WsUpgrade::handle_upgrade(req);
        check(!res.success &&
                  res.response.header().code() == HttpStatusCode::UpgradeRequired_426 &&
                  res.response.header().header_pairs().get_value("Sec-WebSocket-Version") == "13",
              "unsupported WebSocket version must return 426 with Sec-WebSocket-Version: 13");
    }

    // Non-canonical Sec-WebSocket-Key (16-byte base64 with non-zero trailing bits) rejected
    {
        std::string raw =
            "GET /ws HTTP/1.1\r\n"
            "Host: localhost\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Version: 13\r\n"
            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZR==\r\n\r\n";
        HttpRequest req;
        iovec iov{.iov_base = raw.data(), .iov_len = raw.size()};
        check(req.from_io_vec({iov}).first == kNoError, "upgrade fixture parse failed");
        check(!WsUpgrade::handle_upgrade(req).success, "non-canonical Sec-WebSocket-Key must be rejected");
    }

    // IPv6 WsUrl + query string
    const auto ipv6_url = WsUrl::parse("ws://[::1]:9001/ws/stream?token=abc");
    check(ipv6_url.has_value() && ipv6_url->host == "::1" && ipv6_url->port == 9001 &&
              ipv6_url->path == "/ws/stream?token=abc",
          "WsUrl::parse must support bracketed IPv6 literal and query string");

#ifdef GALAY_SSL_FEATURE_ENABLED
    WssClientConfig default_wss_cfg;
    check(default_wss_cfg.verify_peer, "WssClientConfig::verify_peer must default to true");
#endif

    // End-to-end WsClient ("ws://localhost:...") + 0-Task DirectTimedState send + >125B Ping rejection
    const int probe = ::socket(AF_INET, SOCK_STREAM, 0);
    check(probe >= 0, "probe socket failed");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    (void)::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    check(::bind(probe, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "bind failed");
    socklen_t len = sizeof(addr);
    check(::getsockname(probe, reinterpret_cast<sockaddr*>(&addr), &len) == 0, "getsockname failed");
    const uint16_t port = ntohs(addr.sin_port);
    ::close(probe);

    HttpServer server(HttpServerBuilder<>()
        .host("127.0.0.1")
        .port(port)
        .io_scheduler_count(1)
        .build_config());
    server.start([](HttpConn conn) -> Task<void> {
        auto reader = conn.get_reader();
        HttpRequest req;
        auto got = co_await reader.get_request(req);
        if (!got || !*got) co_return;
        auto up = WsUpgrade::handle_upgrade(req);
        auto writer = conn.get_writer();
        (void)co_await writer.send_response(up.response);
        if (!up.success) co_return;
        auto ws_conn = WsConn::from(std::move(conn), true);
        std::string msg;
        WsOpcode op = WsOpcode::Continuation;
        auto rd = ws_conn.get_reader();
        auto r = co_await rd.get_message(msg, op);
        if (r && *r) {
            auto wr = ws_conn.get_writer(WsWriterSetting::by_server());
            (void)co_await wr.send_text("echo:" + msg);
        }
        (void)co_await ws_conn.close();
    });

    Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    check(rt.start().has_value(), "runtime start failed");

    std::atomic<bool> e2e_ok{false};
    auto join = rt.spawn_io([](uint16_t p, std::atomic<bool>* ok_flag) -> Task<void> {
        WsClient client = WsClientBuilder().build();
        auto connected = co_await client.connect("ws://localhost:" + std::to_string(p) + "/ws");
        if (!connected) co_return;
        auto session_res = client.get_session(WsWriterSetting::by_client());
        if (!session_res) co_return;
        auto& session = **session_res;
        auto up = co_await session.upgrade()();
        if (!up || !*up) co_return;

        // WS-BUG-3 & WS-PERF-1: >125B Ping and uncontended .timeout(...) send allocate 0 Task frames!
        galay::kernel::detail::set_frame_allocation_failure_for_testing(true);
        auto bad_ping = co_await session.send_ping(std::string(126, 'p')).timeout(std::chrono::milliseconds(500));
        auto good_send = co_await session.send_text("fast-timed").timeout(std::chrono::milliseconds(1000));
        galay::kernel::detail::set_frame_allocation_failure_for_testing(false);

        if (bad_ping.has_value() || bad_ping.error().code() != kWsControlFrameTooLarge ||
            !good_send.has_value() || !*good_send) {
            co_return;
        }
        std::string reply;
        WsOpcode op = WsOpcode::Continuation;
        auto recv_res = co_await session.get_message(reply, op);
        if (recv_res && *recv_res && reply == "echo:fast-timed") {
            ok_flag->store(true, std::memory_order_release);
        }
        (void)co_await client.close();
    }(port, &e2e_ok));
    if (join) (void)join->join();
    rt.stop();
    server.stop();

    check(e2e_ok.load(std::memory_order_acquire),
          "WsClient localhost upgrade + 0-Task timed send + oversized Ping rejection failed");
}

} // namespace

int main()
{
    test_large_single_frame_streaming_over_small_ring_buffer();
    test_incremental_utf8_close_codes_and_outbound_control_validation();
    test_handshake_url_wss_defaults_and_zero_task_timed_send();
    std::cout << "T11-WsStreamingAndHandshakeRegressions PASS\n";
    return 0;
}
