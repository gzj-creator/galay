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
using galay::async::AsyncTcpSocket;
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
        WsRingBuffer ring(8192);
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
        WsRingBuffer ring(8192);
        WsReaderSetting setting;
        setting.max_frame_size = 1024 * 1024;
        setting.max_message_size = 1024 * 1024;
        std::string out_msg;
        WsOpcode out_op = WsOpcode::Continuation;
        auto progress = std::make_shared<galay::websocket::detail::WsFragmentProgress>();
        galay::websocket::detail::WsMessageReadState state(
            ring, setting, out_msg, out_op, true, true, progress);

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

    // 3. P0-35 regression: A frame header claiming 16 MiB with only 64 bytes buffered must cap initial reserve (<= 128 KiB)
    {
        std::string hdr_and_partial;
        hdr_and_partial.push_back(static_cast<char>(0x82)); // FIN=1, Binary
        hdr_and_partial.push_back(static_cast<char>(0x80 | 127)); // Masked, 64-bit length
        const uint64_t claimed_len = 16ULL * 1024ULL * 1024ULL;
        for (int shift = 56; shift >= 0; shift -= 8) {
            hdr_and_partial.push_back(static_cast<char>((claimed_len >> shift) & 0xFF));
        }
        hdr_and_partial.append("\x01\x02\x03\x04", 4); // masking key
        hdr_and_partial.append(64, 'A');

        WsRingBuffer ring(8192);
        WsReaderSetting setting;
        setting.max_frame_size = 32 * 1024 * 1024;
        WsFrame out_frame;
        galay::websocket::detail::WsFrameReadState state(ring, setting, out_frame, true);
        check(ring.try_write_batch(hdr_and_partial.data(), hdr_and_partial.size()) == hdr_and_partial.size(),
              "ring write failed");
        check(!state.parse_from_buffer(), "partial 16MiB frame must remain incomplete");
        check(state.m_streaming_payload.size() == 64 &&
                  state.m_streaming_payload.capacity() <= 128 * 1024 &&
                  out_frame.payload.capacity() <= 128 * 1024,
              "WsFrameReadState must cap initial reserve instead of pre-allocating 16MiB");
    }
}

void test_incremental_utf8_close_codes_and_outbound_control_validation()
{
    // WS-BUG-2: Invalid UTF-8 in FIN=0 first fragment must fail immediately before reading FIN=1
    {
        WsRingBuffer ring(8192);
        WsReaderSetting setting;
        std::string out_msg;
        WsOpcode out_op = WsOpcode::Continuation;
        auto progress = std::make_shared<galay::websocket::detail::WsFragmentProgress>();
        galay::websocket::detail::WsMessageReadState state(
            ring, setting, out_msg, out_op, true, true, progress);

        const std::string bad_frag1 = encode_masked(WsOpcode::Text, std::string("\xFF\xFE", 2), false);
        check(ring.try_write_batch(bad_frag1.data(), bad_frag1.size()) == bad_frag1.size(), "write failed");
        check(state.parse_from_buffer(), "FIN=0 invalid UTF-8 must fail fast immediately");
        auto res = state.take_result();
        check(!res.has_value() && res.error().code() == kWsInvalidUtf8,
              "FIN=0 invalid UTF-8 must return kWsInvalidUtf8");
    }

    // Valid 4-byte UTF-8 emoji (F0 9F 9A 80) split across two fragments must succeed
    {
        WsRingBuffer ring(8192);
        WsReaderSetting setting;
        std::string out_msg;
        WsOpcode out_op = WsOpcode::Continuation;
        auto progress = std::make_shared<galay::websocket::detail::WsFragmentProgress>();
        galay::websocket::detail::WsMessageReadState state(
            ring, setting, out_msg, out_op, true, true, progress);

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

    // R1-93: Unified WsUtf8Validator delegation in WsFrameParser::is_valid_utf8_bytes / is_valid_utf8_masked_bytes
    {
        check(WsFrameParser::is_valid_utf8_bytes(nullptr, 0), "empty nullptr UTF-8 must be valid");
        check(!WsFrameParser::is_valid_utf8_bytes(nullptr, 1), "non-empty nullptr UTF-8 must be invalid");
        const uint8_t mask_key[4] = {0x37, 0xFA, 0x21, 0x3D};
        check(WsFrameParser::is_valid_utf8_masked_bytes(nullptr, 0, mask_key),
              "empty nullptr masked UTF-8 must be valid");
        check(!WsFrameParser::is_valid_utf8_masked_bytes(nullptr, 1, mask_key),
              "non-empty nullptr masked UTF-8 must be invalid");

        const auto verify_utf8_both = [&](std::string_view plain, bool expected, std::string_view label) {
            check(WsFrameParser::is_valid_utf8_bytes(plain.data(), plain.size()) == expected,
                  label);
            for (size_t offset = 0; offset < 4; ++offset) {
                const uint8_t rotated_key[4] = {
                    mask_key[offset & 3U],
                    mask_key[(offset + 1U) & 3U],
                    mask_key[(offset + 2U) & 3U],
                    mask_key[(offset + 3U) & 3U],
                };
                std::string padded(offset + plain.size(), '\0');
                for (size_t i = 0; i < plain.size(); ++i) {
                    padded[offset + i] = static_cast<char>(
                        static_cast<uint8_t>(plain[i]) ^ rotated_key[i & 3U]);
                }
                check(WsFrameParser::is_valid_utf8_masked_bytes(
                          padded.data() + offset,
                          plain.size(),
                          rotated_key) == expected,
                      label);
            }
        };

        verify_utf8_both(
            "0123456789abcdef0123456789abcdef-\xC3\xA9-\xE4\xB8\xAD-\xF0\x9F\x9A\x80-ascii-tail-0123456789",
            true,
            "SIMD ASCII + 2/3/4-byte valid UTF-8 failed");
        verify_utf8_both(std::string("0123456789abcdef\xC0\xAF", 18), false, "overlong 2-byte UTF-8 accepted");
        verify_utf8_both(std::string("0123456789abcdef\xE0\x80\xAF", 19), false, "overlong 3-byte UTF-8 accepted");
        verify_utf8_both(std::string("0123456789abcdef\xF0\x80\x80\xAF", 20), false, "overlong 4-byte UTF-8 accepted");
        verify_utf8_both(std::string("\xED\xA0\x80", 3), false, "UTF-16 high surrogate accepted");
        verify_utf8_both(std::string("\xED\xBF\xBF", 3), false, "UTF-16 low surrogate accepted");
        verify_utf8_both(std::string("\xF4\x90\x80\x80", 4), false, "> U+10FFFF UTF-8 accepted");
        verify_utf8_both(std::string("valid-prefix-\xF0\x9F\x9A", 16), false, "truncated 4-byte UTF-8 tail accepted");
    }
}

Task<void> serve_echo(HttpConn conn)
{
    auto reader = conn.get_reader();
    HttpRequest req;
    auto got = co_await reader.get_request(req);
    if (!got || !*got) co_return;
    auto up = WsUpgrade::handle_upgrade(req);
    auto writer = conn.get_writer();
    auto response = co_await writer.send_response(up.response);
    if (!response || !*response || !up.success) co_return;
    auto ws_conn = WsConn::from(std::move(conn), true);
    std::string msg;
    WsOpcode op = WsOpcode::Continuation;
    auto rd = ws_conn.get_reader();
    auto r = co_await rd.get_message(msg, op);
    if (r && *r) {
        auto wr = ws_conn.get_writer(WsWriterSetting::by_server());
        auto sent = co_await wr.send_text("echo:" + msg);
        check(sent && *sent, "echo send failed");
    }
    check((co_await ws_conn.close()).has_value(), "echo close failed");
}

Task<bool> run_echo_client(uint16_t port)
{
    WsClient client = WsClientBuilder().build();
    auto connected = co_await client.connect("ws://localhost:" + std::to_string(port) + "/ws");
    if (!connected || !*connected) co_return false;
    auto session_res = client.get_session(WsWriterSetting::by_client());
    if (!session_res) co_return false;
    auto& session = **session_res;
    // P0-34 regression: destroy temporary WsSessionUpgrader before co_awaiting the returned flow!
    std::optional<decltype(session.upgrade()())> upgrade_flow;
    {
        auto temp_upgrader = session.upgrade();
        upgrade_flow.emplace(temp_upgrader());
    }
    auto up = co_await std::move(*upgrade_flow);
    if (!up || !*up) co_return false;

    // WS-BUG-3 & WS-PERF-1: >125B Ping and uncontended .timeout(...) send allocate 0 Task frames!
    galay::kernel::detail::set_frame_allocation_failure_for_testing(true);
    auto bad_ping = co_await session.send_ping(std::string(126, 'p')).timeout(std::chrono::milliseconds(500));
    auto good_send = co_await session.send_text("fast-timed").timeout(std::chrono::milliseconds(1000));
    galay::kernel::detail::set_frame_allocation_failure_for_testing(false);

    if (bad_ping.has_value() || bad_ping.error().code() != kWsControlFrameTooLarge ||
        !good_send.has_value() || !*good_send) {
        co_return false;
    }
    std::string reply;
    WsOpcode op = WsOpcode::Continuation;
    auto recv_res = co_await session.get_message(reply, op);
    auto closed = co_await client.close();
    co_return recv_res && *recv_res && reply == "echo:fast-timed" && closed && *closed;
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
    {
        // R1-35: Invalid CA path in WssClient must propagate SslError details as WsError on connect()
        Runtime ssl_err_rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        WssClient bad_ca_client = WssClientBuilder()
            .ca_path("/nonexistent/galay_missing_ca_bundle.pem")
            .verify_peer(true)
            .build();
        auto err_res = ssl_err_rt.block_on_io(bad_ca_client.connect("wss://127.0.0.1:8443/ws"));
        ssl_err_rt.stop();
        check(err_res.has_value() && !err_res->has_value() &&
                  err_res->error().code() == kWsConnectionError &&
                  err_res->error().message().find("CA") != std::string::npos,
              "WssClient::connect must propagate CA load SslError details in WsError");
    }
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
    server.start(serve_echo);

    Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    check(rt.start().has_value(), "runtime start failed");

    auto join = rt.spawn_io(run_echo_client(port));
    check(join.has_value(), "spawn echo client failed");
    auto e2e_ok = join->join();
    rt.stop();
    server.stop();

    check(e2e_ok && *e2e_ok,
          "WsClient localhost upgrade + 0-Task timed send + oversized Ping rejection failed");
}

void test_p1_ws_streaming_timeout_resume_manual_fragments_and_short_write_upgrade()
{
    // 1. P1-47: WsFrameReadState & WsFramesReadState preserve large-frame (>8KB) streaming progress across timeout!
    {
        std::string large_payload(18000, '\0');
        for (size_t i = 0; i < large_payload.size(); ++i) {
            large_payload[i] = static_cast<char>('a' + (i % 26));
        }
        const std::string wire = encode_masked(WsOpcode::Text, large_payload, true);

        // (a) WsFrameReadState timeout mid-frame then resume
        {
            WsRingBuffer ring(4096);
            WsReaderSetting setting;
            auto progress = std::make_shared<galay::websocket::detail::WsFragmentProgress>();

            // Feed first 2000 bytes (header + partial payload) -> starts streaming_frame, then timeout & destroy state!
            check(ring.try_write_batch(wire.data(), 2000) == 2000, "initial ring write failed");
            {
                WsFrame partial_frame;
                galay::websocket::detail::WsFrameReadState state1(ring, setting, partial_frame, true, progress);
                check(!state1.parse_from_buffer(), "2000B of 18KB frame must not complete yet");
                state1.set_recv_error(IOError(kTimeout, 0));
            } // state1 destroyed here -> must stash partial streaming frame into progress!

            WsFrame resumed_frame;
            galay::websocket::detail::WsFrameReadState state2(ring, setting, resumed_frame, true, progress);
            size_t pos = 2000;
            bool done = false;
            while (pos < wire.size()) {
                const size_t chunk = std::min<size_t>(3000, wire.size() - pos);
                check(ring.try_write_batch(wire.data() + pos, chunk) == chunk, "chunk write failed");
                pos += chunk;
                if (state2.parse_from_buffer()) {
                    done = true;
                    break;
                }
            }
            check(done && pos == wire.size(), "resumed WsFrameReadState must finish exact wire bytes");
            auto res = state2.take_result();
            check(res.has_value() && *res && resumed_frame.payload == large_payload,
                  "WsFrameReadState corrupted large frame across timeout cancellation");
        }

        // (b) WsFramesReadState timeout mid-frame then resume
        {
            WsRingBuffer ring(4096);
            WsReaderSetting setting;
            auto progress = std::make_shared<galay::websocket::detail::WsFragmentProgress>();

            check(ring.try_write_batch(wire.data(), 2000) == 2000, "initial ring write failed");
            {
                auto state1 = galay::websocket::detail::WsFramesReadState(
                    ring, setting, true, [](const WsFrameView&) {}, progress);
                check(!state1.parse_from_buffer(), "2000B of 18KB frame must not complete yet");
                state1.set_recv_error(IOError(kTimeout, 0));
            }

            std::string delivered_payload;
            WsOpcode delivered_op = WsOpcode::Close;
            auto state2 = galay::websocket::detail::WsFramesReadState(
                ring,
                setting,
                true,
                [&](const WsFrameView& view) {
                    delivered_op = view.opcode;
                    delivered_payload.assign(view.payload.data(), view.payload.size());
                },
                progress);
            size_t pos = 2000;
            bool done = false;
            while (pos < wire.size()) {
                const size_t chunk = std::min<size_t>(3000, wire.size() - pos);
                check(ring.try_write_batch(wire.data() + pos, chunk) == chunk, "chunk write failed");
                pos += chunk;
                if (state2.parse_from_buffer()) {
                    done = true;
                    break;
                }
            }
            check(done && pos == wire.size(), "resumed WsFramesReadState must finish exact wire bytes");
            auto res = state2.take_result();
            check(res.has_value() && *res == 1 && delivered_op == WsOpcode::Text &&
                      delivered_payload == large_payload,
                  "WsFramesReadState corrupted large frame across timeout cancellation");
        }
    }

    // 2. P1-48: auto_fragment = false must deliver each fragment without resetting m_first_frame
    {
        WsRingBuffer ring(8192);
        WsReaderSetting setting;
        setting.auto_fragment = false;
        auto progress = std::make_shared<galay::websocket::detail::WsFragmentProgress>();

        // Split "hi-" + 4-byte emoji (\xF0\x9F | \x9A\x80) + "-end" across 3 fragments
        const std::string f1 = encode_masked(WsOpcode::Text, std::string("hi-\xF0\x9F", 5), false);
        const std::string f2 = encode_masked(WsOpcode::Continuation, std::string("\x9A\x80", 2), false);
        const std::string f3 = encode_masked(WsOpcode::Continuation, "-end", true);
        const std::string all = f1 + f2 + f3;
        check(ring.try_write_batch(all.data(), all.size()) == all.size(), "write fragments failed");

        std::string m1, m2, m3;
        WsOpcode op1 = WsOpcode::Close, op2 = WsOpcode::Close, op3 = WsOpcode::Close;
        {
            galay::websocket::detail::WsMessageReadState s1(
                ring, setting, m1, op1, true, true, progress);
            check(s1.parse_from_buffer() && s1.take_result().value_or(false), "f1 parse failed");
        }
        check(op1 == WsOpcode::Text && m1 == std::string("hi-\xF0\x9F", 5), "f1 mismatch or stolen on destroy");

        {
            galay::websocket::detail::WsMessageReadState s2(
                ring, setting, m2, op2, true, true, progress);
            check(s2.parse_from_buffer() && s2.take_result().value_or(false), "f2 continuation parse failed");
        }
        check(op2 == WsOpcode::Continuation && m2 == std::string("\x9A\x80", 2), "f2 continuation mismatch");

        {
            galay::websocket::detail::WsMessageReadState s3(
                ring, setting, m3, op3, true, true, progress);
            check(s3.parse_from_buffer() && s3.take_result().value_or(false), "f3 final continuation parse failed");
        }
        check(op3 == WsOpcode::Continuation && m3 == "-end", "f3 final continuation mismatch");

        setting.max_message_size = 5;
        const auto oversized = encode_masked(WsOpcode::Text, "abc", false) +
                               encode_masked(WsOpcode::Continuation, "def", true);
        check(ring.try_write_batch(oversized) == oversized.size(), "write oversized fragments failed");
        {
            galay::websocket::detail::WsMessageReadState first(ring, setting, m1, op1, true, true, progress);
            check(first.parse_from_buffer() && first.take_result().value_or(false), "first fragment failed");
        }
        galay::websocket::detail::WsMessageReadState last(ring, setting, m2, op2, true, true, progress);
        check(last.parse_from_buffer(), "oversized continuation should finish with error");
        auto result = last.take_result();
        check(!result && result.error().code() == kWsMessageTooLarge,
              "manual fragments must obey the whole message limit");
    }

    // 3. P1-46: WsSessionTcpUpgradeFlow handles multiple TCP short writes before reading 101 response
    {
        AsyncTcpSocket dummy_sock(GHandle::invalid());
        WsSession session(
            dummy_sock,
            *WsUrl::parse("ws://127.0.0.1:8080/chat"),
            WsWriterSetting::by_client(),
            8192,
            WsReaderSetting{});
        auto upgrader = session.upgrade();
        galay::websocket::detail::WsSessionTcpUpgradeFlow<AsyncTcpSocket> flow(&upgrader);

        const size_t total_req_bytes = flow.m_send_buffer.size();
        check(total_req_bytes > 30, "unexpectedly short upgrade request");

        auto act1 = flow.advance();
        check(act1.iov_count == 1 && act1.iovecs[0].iov_len == total_req_bytes, "act1 must write full buffer");
        flow.on_write(size_t{7}); // Short write 1 (7 bytes)

        auto act2 = flow.advance();
        check(act2.iov_count == 1 && act2.iovecs[0].iov_len == total_req_bytes - 7,
              "act2 must write remaining bytes after short write");
        flow.on_write(size_t{13}); // Short write 2 (13 bytes)

        auto act3 = flow.advance();
        check(act3.iov_count == 1 && act3.iovecs[0].iov_len == total_req_bytes - 20,
              "act3 must write remaining bytes after second short write");
        flow.on_write(total_req_bytes - 20); // Remaining bytes written!

        // Now advance() must transition to reading the upgrade response into ring buffer!
        auto act_read = flow.advance();
        check(act_read.iov_count >= 1, "flow must transition to readv after completing short writes");
        const std::string resp =
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: " + WsUpgrade::generate_accept_key(flow.m_ws_key) + "\r\n\r\n";
        check(act_read.iovecs[0].iov_len >= resp.size(), "ring write window too small");
        std::memcpy(act_read.iovecs[0].iov_base, resp.data(), resp.size());
        flow.on_read(resp.size());

        auto act_done = flow.advance();
        check(act_done.result.has_value() && act_done.result->has_value() && **act_done.result,
              "WsSessionTcpUpgradeFlow failed to complete after short writes + 101 response");
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    // 3b. R1-68 & R1-104: WsSessionSslUpgradeMachine writes SSL recv bytes directly into session ring buffer
    {
        galay::ssl::SslSocket dummy_ssl(nullptr);
        WssSession ssl_session(
            dummy_ssl,
            *WsUrl::parse("wss://127.0.0.1:8443/chat"),
            WsWriterSetting::by_client(),
            8192,
            WsReaderSetting{});
        auto ssl_upgrader = ssl_session.upgrade();
        galay::websocket::detail::WsSessionSslUpgradeMachine<galay::ssl::SslSocket>
            ssl_machine(&ssl_upgrader);
        galay::websocket::detail::WsSessionSslUpgradeMachine<galay::ssl::SslSocket>
            moved_ssl_machine(std::move(ssl_machine));

        auto send_act = moved_ssl_machine.advance();
        check(send_act.signal == galay::ssl::SslMachineSignal::kSend && send_act.write_length > 30,
              "WsSessionSslUpgradeMachine must send upgrade request first");
        moved_ssl_machine.on_send(send_act.write_length);

        auto recv_act = moved_ssl_machine.advance();
        const auto ring_write_iovs = borrow_write_iovecs(ssl_session.m_ring_buffer);
        check(recv_act.signal == galay::ssl::SslMachineSignal::kRecv &&
                  !ring_write_iovs.empty() &&
                  recv_act.read_buffer == static_cast<char*>(ring_write_iovs[0].iov_base),
              "WsSessionSslUpgradeMachine must recv directly into session ring buffer without 8KiB scratch");

        const std::string ssl_resp =
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: " + WsUpgrade::generate_accept_key(moved_ssl_machine.m_ws_key) +
            "\r\n\r\n";
        check(recv_act.read_length >= ssl_resp.size(), "SSL session ring write window too small");
        std::memcpy(recv_act.read_buffer, ssl_resp.data(), ssl_resp.size());
        moved_ssl_machine.on_recv(ssl_resp.size());

        auto done_act = moved_ssl_machine.advance();
        check(done_act.signal == galay::ssl::SslMachineSignal::kComplete &&
                  done_act.result.has_value() && done_act.result->has_value() &&
                  **done_act.result && ssl_session.is_upgraded(),
              "WsSessionSslUpgradeMachine failed to upgrade directly from ring buffer");
    }
#endif

    // 4. WsFrameReadState streaming stash must NOT dereference caller WsFrame in ~WsFrameReadState()
    {
        RingBuffer<RingBufferBackendStrategy::Vector, std::dynamic_extent> ring(64);
        WsReaderSetting setting;
        setting.max_frame_size = 1024;
        auto progress = std::make_shared<galay::websocket::detail::WsFragmentProgress>();
        const std::string big_text(128, 'Z');
        const std::string wire = encode_masked(WsOpcode::Text, big_text, true);
        check(ring.try_write_batch(wire.data(), 40) == 40, "partial write failed");

        std::optional<galay::websocket::detail::WsFrameReadState<RingBufferBackendStrategy::Vector>> stored_state;
        {
            WsFrame transient_frame;
            stored_state.emplace(ring, setting, transient_frame, true, progress);
            check(!stored_state->parse_from_buffer(), "partial large frame should stay streaming");
        } // transient_frame destroyed BEFORE stored_state!
        stored_state.reset(); // Must stash from internal streaming buffer without touching dead transient_frame!

        WsFrame resumed_frame;
        size_t pos = 40;
        bool done = false;
        while (!done && pos <= wire.size()) {
            const size_t space = ring.writable();
            if (space > 0 && pos < wire.size()) {
                const size_t n = std::min(space, wire.size() - pos);
                check(ring.try_write_batch(wire.data() + pos, n) == n, "resume write failed");
                pos += n;
            }
            galay::websocket::detail::WsFrameReadState<RingBufferBackendStrategy::Vector> resume_state(
                ring, setting, resumed_frame, true, progress);
            done = resume_state.parse_from_buffer();
        }
        check(done && resumed_frame.payload == big_text, "resumed streaming frame payload mismatch");
    }

    // 5. PERF-H13: WsFrameParser::encode_message_into(std::string&&) single-pass / capacity-reuse correctness
    {
        std::string payload(1024, 'W');
        std::string out;
        WsFrameParser::encode_message_into(out, WsOpcode::Binary, std::move(payload), true, false);
        check(out.size() == 4 + 1024, "PERF-H13 unmasked 1024B frame size mismatch");
        WsFrame parsed;
        std::vector<iovec> iovs{{out.data(), out.size()}};
        const auto parsed_res = WsFrameParser::from_io_vec(iovs, parsed, false);
        check(parsed_res.has_value() && parsed.payload.size() == 1024 &&
                  parsed.payload == std::string(1024, 'W'),
              "PERF-H13 encoded rvalue frame round-trip failed");
    }
}

WsHeartbeatConfig make_heartbeat(std::string ping_payload)
{
    WsHeartbeatConfig hb;
    hb.ping_interval = std::chrono::milliseconds(500);
    hb.pong_timeout = std::chrono::milliseconds(500);
    hb.auto_reply_pong = true;
    hb.ping_payload = std::move(ping_payload);
    return hb;
}

Task<bool> check_deferred_connect(uint16_t port)
{
    WsClient client;
    // Temporary std::string dies at semicolon before Task is awaited.
    auto connect_task = client.connect(
        std::string("ws://127.0.0.1:") + std::to_string(port) + "/deferred-r4-02");
    auto res = co_await connect_task;
    const bool ok = res.has_value() && res->has_value() &&
                    client.url().port == port &&
                    client.url().path == "/deferred-r4-02";
    if (res.has_value() && res->has_value()) {
        auto closed = co_await client.close();
        check(closed && *closed, "deferred client close failed");
    }
    co_return ok;
}

#ifdef GALAY_SSL_FEATURE_ENABLED
Task<bool> check_deferred_secure_connect()
{
    WssClient client;
    auto connect_task = client.connect(std::string("ws://127.0.0.1:1/bad-scheme-r4-02"));
    auto res = co_await connect_task;
    co_return res.has_value() && !res->has_value() &&
              res->error().code() == kWsConnectionError;
}
#endif

Task<bool> check_deferred_connection_heartbeat(int fd)
{
    AsyncTcpSocket sock(GHandle{fd});
    check(sock.option().handle_non_block().has_value(), "heartbeat nonblocking setup failed");
    WsConn conn(std::move(sock), true);
    std::string msg;
    WsOpcode op = WsOpcode::Close;
    // Both WsHeartbeatConfig and default WsReaderSetting() temporaries die before co_await.
    auto hb_task = conn.read_message_with_heartbeat(msg, op, make_heartbeat("r4-02-ping"));
    auto res = co_await hb_task;
    check((co_await conn.close()).has_value(), "heartbeat close failed");
    co_return res.has_value() && res->has_value() && **res &&
              op == WsOpcode::Text && msg == "r4-02-conn-hb";
}

Task<bool> check_deferred_session_heartbeat(int fd)
{
    auto sock = std::make_shared<AsyncTcpSocket>(GHandle{fd});
    check(sock->option().handle_non_block().has_value(), "heartbeat nonblocking setup failed");
    WsUrl url{};
    url.host = "127.0.0.1";
    url.port = 80;
    url.path = "/";
    WsSession session(sock, url, WsWriterSetting::by_client(), 4096, WsReaderSetting());
    std::string msg;
    WsOpcode op = WsOpcode::Close;
    auto hb_task = session.read_message_with_heartbeat(msg, op, make_heartbeat("r4-02-session-ping"));
    auto res = co_await hb_task;
    check((co_await sock->close()).has_value(), "heartbeat close failed");
    co_return res.has_value() && res->has_value() && **res &&
              op == WsOpcode::Text && msg == "r4-02-session-hb";
}

void test_round4_batch2_ws_regressions()
{
    // 1. R4-02: Deferred Task resume with temporary URL / heartbeat / default reader_setting arguments
    {
        const int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        check(listen_fd >= 0, "R4-02 socket() failed");
        int reuse = 1;
        (void)::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        check(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0,
              "R4-02 bind() failed");
        check(::listen(listen_fd, 4) == 0, "R4-02 listen() failed");
        socklen_t addr_len = sizeof(addr);
        check(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0,
              "R4-02 getsockname() failed");
        const uint16_t port = ntohs(addr.sin_port);

        std::thread acceptor([listen_fd]() {
            const int cfd = ::accept(listen_fd, nullptr, nullptr);
            if (cfd >= 0) {
                ::close(cfd);
            }
            ::close(listen_fd);
        });

        Runtime rt = RuntimeBuilder().io_scheduler_count(1).build();
        rt.start();

        bool connect_ok = false;
        auto connect_join = rt.spawn_io(check_deferred_connect(port));
        if (connect_join) {
            auto j = connect_join->join();
            connect_ok = j.has_value() && *j;
        }
        check(connect_ok, "R4-02 deferred WsClient::connect with temporary URL failed");

#ifdef GALAY_SSL_FEATURE_ENABLED
        bool wss_deferred_ok = false;
        auto wss_join = rt.spawn_io(check_deferred_secure_connect());
        if (wss_join) {
            auto j = wss_join->join();
            wss_deferred_ok = j.has_value() && *j;
        }
        check(wss_deferred_ok, "R4-02 deferred WssClient::connect with temporary URL failed");
#endif

        // Deferred WsConn::read_message_with_heartbeat with temporary WsHeartbeatConfig & default WsReaderSetting
        {
            int fds[2]{-1, -1};
            check(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "R4-02 conn socketpair failed");
            std::thread peer([fd = fds[1]]() {
                const std::string wire = encode_masked(WsOpcode::Text, "r4-02-conn-hb", true);
                size_t sent = 0;
                while (sent < wire.size()) {
                    const ssize_t n = ::send(fd, wire.data() + sent, wire.size() - sent, 0);
                    if (n <= 0) {
                        break;
                    }
                    sent += static_cast<size_t>(n);
                }
            });

            bool conn_hb_ok = false;
            auto hb_join = rt.spawn_io(check_deferred_connection_heartbeat(fds[0]));
            if (hb_join) {
                auto j = hb_join->join();
                conn_hb_ok = j.has_value() && *j;
            }
            peer.join();
            ::close(fds[1]);
            check(conn_hb_ok, "R4-02 deferred WsConn::read_message_with_heartbeat failed");
        }

        // Deferred WsSession::read_message_with_heartbeat with temporary WsHeartbeatConfig
        {
            int fds[2]{-1, -1};
            check(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "R4-02 session socketpair failed");
            std::thread peer([fd = fds[1]]() {
                WsFrame frame(WsOpcode::Text, "r4-02-session-hb", true);
                std::string wire;
                WsFrameParser::encode_into(wire, frame, false);
                size_t sent = 0;
                while (sent < wire.size()) {
                    const ssize_t n = ::send(fd, wire.data() + sent, wire.size() - sent, 0);
                    if (n <= 0) {
                        break;
                    }
                    sent += static_cast<size_t>(n);
                }
            });

            bool session_hb_ok = false;
            auto hb_join = rt.spawn_io(check_deferred_session_heartbeat(fds[0]));
            if (hb_join) {
                auto j = hb_join->join();
                session_hb_ok = j.has_value() && *j;
            }
            peer.join();
            ::close(fds[1]);
            check(session_hb_ok, "R4-02 deferred WsSession::read_message_with_heartbeat failed");
        }

        rt.stop();
        acceptor.join();
    }

    // 2. R4-06: WsTcpWritevMachine::on_write(0) must terminate with kWsSendError and poison after partial write
    {
        AsyncTcpSocket dummy_sock(GHandle{-1});
        // Case A: zero bytes written with no prior progress -> kWsSendError, not poisoned, pending state cleared
        {
            WsWriterImpl<AsyncTcpSocket> writer(WsWriterSetting::by_server(), dummy_sock);
            writer.prepare_writev_buffers(WsFrame(WsOpcode::Text, "r4-06-zero-write", true));
            check(writer.get_remaining_bytes() > 0, "R4-06 expected pending bytes");
            galay::websocket::detail::WsTcpWritevMachine<AsyncTcpSocket> machine(&writer);
            auto act0 = machine.advance();
            check(act0.signal == galay::kernel::MachineSignal::kWaitWritev,
                  "R4-06 expected initial kWaitWritev");
            machine.on_write(size_t{0});
            auto act1 = machine.advance();
            check(act1.signal == galay::kernel::MachineSignal::kComplete &&
                      act1.result.has_value() && !act1.result->has_value() &&
                      act1.result->error().code() == kWsSendError,
                  "R4-06 on_write(0) must complete with kWsSendError");
            check(!writer.is_write_poisoned(),
                  "R4-06 on_write(0) with zero prior bytes must not poison writer");
            check(writer.get_remaining_bytes() == 0,
                  "R4-06 on_write(0) must reset pending state");
        }

        // Case B: partial write followed by zero bytes written -> kWsSendError + poisoned + pending state cleared
        {
            WsWriterImpl<AsyncTcpSocket> writer(WsWriterSetting::by_server(), dummy_sock);
            writer.prepare_writev_buffers(WsFrame(WsOpcode::Text, "r4-06-partial-then-zero", true));
            const size_t total = writer.get_remaining_bytes();
            check(total > 4, "R4-06 expected >4 pending bytes");
            galay::websocket::detail::WsTcpWritevMachine<AsyncTcpSocket> machine(&writer);
            (void)machine.advance();
            machine.on_write(size_t{3});
            check(writer.sent_bytes() == 3 && writer.get_remaining_bytes() == total - 3,
                  "R4-06 partial write tracking mismatch");
            auto mid = machine.advance();
            check(mid.signal == galay::kernel::MachineSignal::kWaitWritev,
                  "R4-06 expected kWaitWritev after partial write");
            machine.on_write(size_t{0});
            auto done = machine.advance();
            check(done.signal == galay::kernel::MachineSignal::kComplete &&
                      done.result.has_value() && !done.result->has_value() &&
                      done.result->error().code() == kWsSendError,
                  "R4-06 partial+zero must complete with kWsSendError");
            check(writer.is_write_poisoned(),
                  "R4-06 partial+zero must mark writer poisoned");
            check(writer.get_remaining_bytes() == 0,
                  "R4-06 partial+zero must reset pending state");
        }
    }

    // 3. R4-08: Streaming Close frame over small RingBuffer must validate close code and UTF-8 reason
    {
        auto run_streaming_close = [](std::string close_payload) -> std::optional<WsError> {
            RingBuffer<RingBufferBackendStrategy::Vector, std::dynamic_extent> ring(16);
            WsReaderSetting setting;
            setting.max_frame_size = 1024;
            WsFrame out_frame;
            galay::websocket::detail::WsFrameReadState<RingBufferBackendStrategy::Vector> state(
                ring, setting, out_frame, true, nullptr);

            const std::string wire = encode_masked(WsOpcode::Close, std::move(close_payload), true);
            check(wire.size() > ring.capacity(),
                  "R4-08 test frame must exceed ring capacity to exercise streaming path");

            size_t pos = 0;
            bool done = false;
            while (!done) {
                const size_t space = ring.writable();
                if (space > 0 && pos < wire.size()) {
                    const size_t n = std::min(space, wire.size() - pos);
                    check(ring.try_write_batch(wire.data() + pos, n) == n,
                          "R4-08 ring write failed");
                    pos += n;
                }
                done = state.parse_from_buffer();
                check(done || pos < wire.size(), "R4-08 streaming close parser stalled");
            }
            return state.m_ws_error;
        };

        // Invalid close code 1005 (0x03ED) + 20-byte ASCII reason
        {
            std::string bad_code_payload;
            bad_code_payload.push_back(static_cast<char>(0x03));
            bad_code_payload.push_back(static_cast<char>(0xED));
            bad_code_payload.append(20, 'x');
            const auto err = run_streaming_close(std::move(bad_code_payload));
            check(err.has_value() && err->code() == kWsInvalidCloseCode,
                  "R4-08 streaming Close with invalid code 1005 must fail with kWsInvalidCloseCode");
        }

        // Valid close code 1000 (0x03E8) + invalid UTF-8 reason
        {
            std::string bad_utf8_payload;
            bad_utf8_payload.push_back(static_cast<char>(0x03));
            bad_utf8_payload.push_back(static_cast<char>(0xE8));
            bad_utf8_payload.append(18, 'a');
            bad_utf8_payload.push_back(static_cast<char>(0xFF));
            bad_utf8_payload.push_back(static_cast<char>(0xFE));
            const auto err = run_streaming_close(std::move(bad_utf8_payload));
            check(err.has_value() && err->code() == kWsInvalidUtf8,
                  "R4-08 streaming Close with invalid UTF-8 reason must fail with kWsInvalidUtf8");
        }

        // Valid close code 1000 (0x03E8) + valid UTF-8 reason
        {
            std::string ok_payload;
            ok_payload.push_back(static_cast<char>(0x03));
            ok_payload.push_back(static_cast<char>(0xE8));
            ok_payload.append("normal-shutdown-reason-ok");
            const auto err = run_streaming_close(std::move(ok_payload));
            check(!err.has_value(),
                  "R4-08 streaming Close with valid code and UTF-8 reason must succeed");
        }
    }

    // 4. R4-10: Non-streaming FIN=1 single-pass Text UTF-8 & FIN=0 fragmented UTF-8 DFA
    {
        RingBuffer<RingBufferBackendStrategy::Vector, std::dynamic_extent> ring(256);
        WsReaderSetting setting;
        auto progress = std::make_shared<galay::websocket::detail::WsFragmentProgress>();

        // Valid FIN=1 Text frame
        {
            const std::string wire = encode_masked(WsOpcode::Text, "hello-\xE4\xB8\xAD\xE6\x96\x87", true);
            check(ring.try_write_batch(wire.data(), wire.size()) == wire.size(), "R4-10 write failed");
            WsFrame frame;
            galay::websocket::detail::WsFrameReadState<RingBufferBackendStrategy::Vector> state(
                ring, setting, frame, true, progress);
            check(state.parse_from_buffer() && !state.m_ws_error.has_value() &&
                      frame.payload == "hello-\xE4\xB8\xAD\xE6\x96\x87",
                  "R4-10 valid FIN=1 Text frame failed");
            check(!progress->frame_fragmenting, "R4-10 FIN=1 must not leave frame_fragmenting set");
        }

        // Invalid FIN=1 Text frame (rejected in single pass by from_io_vec)
        {
            const std::string wire = encode_masked(WsOpcode::Text, std::string("bad-\xC3\x28", 6), true);
            check(ring.try_write_batch(wire.data(), wire.size()) == wire.size(), "R4-10 write failed");
            WsFrame frame;
            galay::websocket::detail::WsFrameReadState<RingBufferBackendStrategy::Vector> state(
                ring, setting, frame, true, progress);
            check(state.parse_from_buffer() && state.m_ws_error.has_value() &&
                      state.m_ws_error->code() == kWsInvalidUtf8,
                  "R4-10 invalid FIN=1 Text frame must fail with kWsInvalidUtf8");
            ring.clear();
        }

        // Fragmented Text (FIN=0 split mid-UTF-8) + Continuation (FIN=1 completes codepoint)
        {
            const std::string frag1 = encode_masked(WsOpcode::Text, std::string("\xE4\xB8", 2), false);
            const std::string frag2 = encode_masked(WsOpcode::Continuation, std::string("\xAD", 1), true);
            check(ring.try_write_batch(frag1.data(), frag1.size()) == frag1.size(), "R4-10 frag1 write failed");
            WsFrame f1;
            galay::websocket::detail::WsFrameReadState<RingBufferBackendStrategy::Vector> s1(
                ring, setting, f1, true, progress);
            check(s1.parse_from_buffer() && !s1.m_ws_error.has_value() && progress->frame_fragmenting,
                  "R4-10 FIN=0 split UTF-8 Text fragment must succeed and save DFA state");

            check(ring.try_write_batch(frag2.data(), frag2.size()) == frag2.size(), "R4-10 frag2 write failed");
            WsFrame f2;
            galay::websocket::detail::WsFrameReadState<RingBufferBackendStrategy::Vector> s2(
                ring, setting, f2, true, progress);
            check(s2.parse_from_buffer() && !s2.m_ws_error.has_value() && !progress->frame_fragmenting,
                  "R4-10 FIN=1 UTF-8 Continuation must succeed and clear fragment state");
        }
    }
}

void test_ws_upgrade_boundaries_url_validation_and_exception_safety()
{
    // 1. WS-BUG-02: Oversized upgrade response header without \r\n\r\n exceeds ring_buffer.capacity()
    {
        AsyncTcpSocket dummy_sock(GHandle::invalid());
        WsSession session(
            dummy_sock,
            *WsUrl::parse("ws://127.0.0.1:8080/chat"),
            WsWriterSetting::by_client(),
            256,
            WsReaderSetting{});
        auto upgrader = session.upgrade();
        galay::websocket::detail::WsSessionTcpUpgradeFlow<AsyncTcpSocket> flow(&upgrader);
        auto send_act = flow.advance();
        flow.on_write(send_act.iovecs[0].iov_len);

        bool got_too_large = false;
        for (int round = 0; round < 16; ++round) {
            auto act = flow.advance();
            if (act.signal == MachineSignal::kComplete) {
                check(act.result.has_value() && !act.result->has_value() &&
                          act.result->error().code() == kWsProtocolError &&
                          act.result->error().message().find("Upgrade response too large") != std::string::npos,
                      "WS-BUG-02 oversized header must fail with kWsProtocolError");
                got_too_large = true;
                break;
            }
            check(act.signal == MachineSignal::kWaitReadv && act.iov_count >= 1,
                  "WS-BUG-02 expected readv while feeding oversized header");
            const std::string chunk = (round == 0)
                ? "HTTP/1.1 101 Switching Protocols\r\nX-Pad: " + std::string(64, 'a') + "\r\n"
                : "X-More: " + std::string(64, 'b') + "\r\n";
            const size_t n = std::min(chunk.size(), act.iovecs[0].iov_len);
            std::memcpy(act.iovecs[0].iov_base, chunk.data(), n);
            flow.on_read(n);
        }
        check(got_too_large, "WS-BUG-02 oversized upgrade header failed to trigger size cap");
    }

    // 2. WS-BUG-02: Non-101 response fails immediately after \r\n\r\n
    for (std::string_view resp : {
             std::string_view("HTTP/1.1 401 Unauthorized\r\nConnection: close\r\n\r\n"),
             std::string_view("HTTP/1.1 403 Forbidden\r\nContent-Length: 104857600\r\n\r\n")}) {
        AsyncTcpSocket dummy_sock(GHandle::invalid());
        WsSession session(
            dummy_sock,
            *WsUrl::parse("ws://127.0.0.1:8080/chat"),
            WsWriterSetting::by_client(),
            1024,
            WsReaderSetting{});
        auto upgrader = session.upgrade();
        galay::websocket::detail::WsSessionTcpUpgradeFlow<AsyncTcpSocket> flow(&upgrader);
        auto send_act = flow.advance();
        flow.on_write(send_act.iovecs[0].iov_len);

        auto read_act = flow.advance();
        check(read_act.signal == MachineSignal::kWaitReadv && read_act.iovecs[0].iov_len >= resp.size(),
              "WS-BUG-02 expected readv for non-101 test");
        std::memcpy(read_act.iovecs[0].iov_base, resp.data(), resp.size());
        flow.on_read(resp.size());

        auto done_act = flow.advance();
        check(done_act.signal == MachineSignal::kComplete &&
                  done_act.result.has_value() && !done_act.result->has_value() &&
                  done_act.result->error().code() == kWsUpgradeFailed &&
                  (done_act.result->error().message().find("401") != std::string::npos ||
                   done_act.result->error().message().find("403") != std::string::npos),
              "WS-BUG-02 non-101 response must fail immediately with kWsUpgradeFailed + status code");
    }

    // 3. WS-BUG-02: 101 response with Content-Length or Transfer-Encoding must be rejected
    for (std::string_view bad_hdr : {
             std::string_view("Content-Length: 0\r\n"),
             std::string_view("Transfer-Encoding: chunked\r\n")}) {
        AsyncTcpSocket dummy_sock(GHandle::invalid());
        WsSession session(
            dummy_sock,
            *WsUrl::parse("ws://127.0.0.1:8080/chat"),
            WsWriterSetting::by_client(),
            1024,
            WsReaderSetting{});
        auto upgrader = session.upgrade();
        galay::websocket::detail::WsSessionTcpUpgradeFlow<AsyncTcpSocket> flow(&upgrader);
        auto send_act = flow.advance();
        flow.on_write(send_act.iovecs[0].iov_len);

        const std::string resp =
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: " + WsUpgrade::generate_accept_key(flow.m_ws_key) + "\r\n" +
            std::string(bad_hdr) + "\r\n";
        auto read_act = flow.advance();
        std::memcpy(read_act.iovecs[0].iov_base, resp.data(), resp.size());
        flow.on_read(resp.size());

        auto done_act = flow.advance();
        check(done_act.signal == MachineSignal::kComplete &&
                  done_act.result.has_value() && !done_act.result->has_value() &&
                  done_act.result->error().code() == kWsUpgradeFailed,
              "WS-BUG-02 101 with Content-Length/Transfer-Encoding must fail with kWsUpgradeFailed");
    }

    // 4. WS-BUG-02: Valid 101 + piggybacked server WebSocket frame preserved in ring buffer
    {
        AsyncTcpSocket dummy_sock(GHandle::invalid());
        WsSession session(
            dummy_sock,
            *WsUrl::parse("ws://127.0.0.1:8080/chat"),
            WsWriterSetting::by_client(),
            1024,
            WsReaderSetting{});
        auto upgrader = session.upgrade();
        galay::websocket::detail::WsSessionTcpUpgradeFlow<AsyncTcpSocket> flow(&upgrader);
        auto send_act = flow.advance();
        flow.on_write(send_act.iovecs[0].iov_len);

        const std::string ws_wire =
            WsFrameParser::to_bytes(WsFrameParser::create_text_frame("piggybacked-hello"), false);
        const std::string resp =
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: " + WsUpgrade::generate_accept_key(flow.m_ws_key) + "\r\n\r\n" +
            ws_wire;
        auto read_act = flow.advance();
        std::memcpy(read_act.iovecs[0].iov_base, resp.data(), resp.size());
        flow.on_read(resp.size());

        auto done_act = flow.advance();
        check(done_act.signal == MachineSignal::kComplete &&
                  done_act.result.has_value() && done_act.result->has_value() &&
                  **done_act.result && session.is_upgraded(),
              "WS-BUG-02 valid 101 + piggybacked frame must complete upgrade");

        std::string msg;
        WsOpcode op = WsOpcode::Close;
        auto progress = std::make_shared<galay::websocket::detail::WsFragmentProgress>();
        galay::websocket::detail::WsMessageReadState msg_state(
            session.m_ring_buffer, WsReaderSetting{}, msg, op, false, true, progress);
        check(msg_state.parse_from_buffer(), "WS-BUG-02 piggybacked frame must be readable from ring");
        auto msg_res = msg_state.take_result();
        check(msg_res.has_value() && *msg_res && op == WsOpcode::Text && msg == "piggybacked-hello",
              "WS-BUG-02 piggybacked frame payload mismatch");
    }

    // 5. WS-BUG-02: TCP & SSL upgrade 0-byte send -> kWsSendError, 0-byte recv -> kWsConnectionClosed
    {
        AsyncTcpSocket dummy_sock(GHandle::invalid());
        WsSession session(dummy_sock, *WsUrl::parse("ws://127.0.0.1:8080/ws"), WsWriterSetting::by_client());
        auto upgrader = session.upgrade();
        {
            galay::websocket::detail::WsSessionTcpUpgradeFlow<AsyncTcpSocket> flow(&upgrader);
            (void)flow.advance();
            flow.on_write(size_t{0});
            auto done = flow.advance();
            check(done.signal == MachineSignal::kComplete && !done.result->has_value() &&
                      done.result->error().code() == kWsSendError,
                  "TCP upgrade 0-byte write must return kWsSendError");
        }
        {
            galay::websocket::detail::WsSessionTcpUpgradeFlow<AsyncTcpSocket> flow(&upgrader);
            auto send_act = flow.advance();
            flow.on_write(send_act.iovecs[0].iov_len);
            (void)flow.advance();
            flow.on_read(size_t{0});
            auto done = flow.advance();
            check(done.signal == MachineSignal::kComplete && !done.result->has_value() &&
                      done.result->error().code() == kWsConnectionClosed,
                  "TCP upgrade 0-byte read must return kWsConnectionClosed");
        }
    }
#ifdef GALAY_SSL_FEATURE_ENABLED
    {
        galay::ssl::SslSocket dummy_ssl(nullptr);
        WssSession session(dummy_ssl, *WsUrl::parse("wss://127.0.0.1:8443/ws"), WsWriterSetting::by_client());
        auto upgrader = session.upgrade();
        {
            galay::websocket::detail::WsSessionSslUpgradeMachine<galay::ssl::SslSocket> flow(&upgrader);
            (void)flow.advance();
            flow.on_send(size_t{0});
            auto done = flow.advance();
            check(done.signal == galay::ssl::SslMachineSignal::kComplete && !done.result->has_value() &&
                      done.result->error().code() == kWsSendError,
                  "SSL upgrade 0-byte send must return kWsSendError");
        }
        {
            galay::websocket::detail::WsSessionSslUpgradeMachine<galay::ssl::SslSocket> flow(&upgrader);
            auto send_act = flow.advance();
            flow.on_send(send_act.write_length);
            (void)flow.advance();
            flow.on_recv(size_t{0});
            auto done = flow.advance();
            check(done.signal == galay::ssl::SslMachineSignal::kComplete && !done.result->has_value() &&
                      done.result->error().code() == kWsConnectionClosed,
                  "SSL upgrade 0-byte recv must return kWsConnectionClosed");
        }
    }
#endif

    // 6. WS-BUG-07: Strict WsUrl::parse RFC 6455 §3 validation
    {
        check(!WsUrl::parse(std::string("ws://example.com/\x80", 18)).has_value(),
              "WsUrl::parse must reject >=0x80 non-ASCII bytes");
        check(!WsUrl::parse("ws://user@example.com/ws").has_value(),
              "WsUrl::parse must reject userinfo@");
        check(!WsUrl::parse("ws://user@[::1]:8080/ws").has_value(),
              "WsUrl::parse must reject userinfo@[::1]");
        check(!WsUrl::parse("ws://[deadbeef]/ws").has_value(),
              "WsUrl::parse must reject invalid IPv6 [deadbeef]");
        check(!WsUrl::parse("ws://[:::::::]/ws").has_value(),
              "WsUrl::parse must reject invalid IPv6 [:::::::]");
        check(!WsUrl::parse("ws://[1:2:3]/ws").has_value(),
              "WsUrl::parse must reject invalid IPv6 [1:2:3]");
        check(!WsUrl::parse("ws://bad[host/ws").has_value(),
              "WsUrl::parse must reject stray '[' in host");
        check(!WsUrl::parse("ws://bad]host/ws").has_value(),
              "WsUrl::parse must reject stray ']' in host");

        check(WsUrl::parse("ws://127.0.0.1:8080/ws").has_value(),
              "WsUrl::parse must accept valid IPv4");
        check(WsUrl::parse("wss://sub.example-host.com/path").has_value(),
              "WsUrl::parse must accept valid domain");
        auto v6_loop = WsUrl::parse("ws://[::1]/ws");
        check(v6_loop.has_value() && v6_loop->host == "::1" && v6_loop->port == 80,
              "WsUrl::parse must accept [::1]");
        auto v6_doc = WsUrl::parse("wss://[2001:db8::1]:9443/stream");
        check(v6_doc.has_value() && v6_doc->host == "2001:db8::1" && v6_doc->port == 9443,
              "WsUrl::parse must accept [2001:db8::1]");
    }

    // 7. WS-BUG-06: Module boundary try/catch digests visitor exceptions without escaping
    {
        WsRingBuffer ring(1024);
        const std::string wire = encode_masked(WsOpcode::Text, "boom", true);
        check(ring.try_write_batch(wire.data(), wire.size()) == wire.size(), "write failed");
        WsReaderSetting setting;
        auto throwing_visitor = [](const WsFrameView&) {
            throw std::runtime_error("visitor-exploded");
        };
        using StateT = galay::websocket::detail::WsFramesReadState<
            decltype(throwing_visitor), RingBufferBackendStrategy::Vector>;
        galay::websocket::detail::WsRingBufferTcpReadMachine<StateT> machine(
            StateT(ring, setting, true, throwing_visitor, nullptr));
        auto act = machine.advance();
        check(act.signal == MachineSignal::kComplete &&
                  act.result.has_value() && !act.result->has_value() &&
                  act.result->error().code() == kWsUnknownError,
              "WS-BUG-06 throwing get_frames visitor must be caught and converted to WsError");
    }
}

} // namespace

int main()
{
    test_large_single_frame_streaming_over_small_ring_buffer();
    test_incremental_utf8_close_codes_and_outbound_control_validation();
    test_handshake_url_wss_defaults_and_zero_task_timed_send();
    test_p1_ws_streaming_timeout_resume_manual_fragments_and_short_write_upgrade();
    test_round4_batch2_ws_regressions();
    test_ws_upgrade_boundaries_url_validation_and_exception_safety();
    std::cout << "T11-WsStreamingAndHandshakeRegressions PASS\n";
    return 0;
}
