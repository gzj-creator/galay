#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/uio.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include <galay/cpp/galay-http/protoc/http_request.h>
#include <galay/cpp/galay-kernel/async/async_waiter.h>
#include <galay/cpp/galay-kernel/core/runtime.h>

#define private public
#include <galay/cpp/galay-ws/kernel/ws_conn.h>
#include <galay/cpp/galay-ws/client/ws_session.h>
#include <galay/cpp/galay-ws/server/ws_upgrade.h>
#undef private

using galay::async::AsyncTcpSocket;
using galay::kernel::MachineSignal;
using galay::utils::RingBuffer;
using namespace galay::http;
using namespace galay::websocket;

namespace {

[[noreturn]] void fail(const std::string& message)
{
    std::cerr << "[T7] " << message << "\n";
    std::abort();
}

void check(bool condition, const std::string& message)
{
    if (!condition) {
        fail(message);
    }
}

std::string make_masked_raw(WsOpcode opcode,
                          uint8_t length_code,
                          std::vector<uint8_t> extended_length,
                          std::string payload,
                          bool fin = true)
{
    const std::array<uint8_t, 4> key{0x01, 0x02, 0x03, 0x04};
    std::string out;
    out.push_back(static_cast<char>((fin ? 0x80 : 0x00) | (static_cast<uint8_t>(opcode) & 0x0F)));
    out.push_back(static_cast<char>(0x80 | length_code));
    for (uint8_t byte : extended_length) {
        out.push_back(static_cast<char>(byte));
    }
    for (uint8_t byte : key) {
        out.push_back(static_cast<char>(byte));
    }
    for (size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<char>(static_cast<uint8_t>(payload[i]) ^ key[i % key.size()]);
    }
    out += payload;
    return out;
}

std::string encode_masked_frame(WsOpcode opcode, std::string payload, bool fin = true)
{
    WsFrame frame(opcode, std::move(payload), fin);
    std::string encoded;
    WsFrameParser::encode_into(encoded, frame, true);
    return encoded;
}

void write_all(RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>& ring, std::string_view bytes)
{
    const size_t written = ring.try_write_batch(bytes.data(), bytes.size());
    check(written == bytes.size(), "ring buffer write truncated");
}

void expect_frame_error(const std::string& raw, WsErrorCode code, const std::string& label)
{
    std::string mutable_raw = raw;
    iovec iov{
        .iov_base = mutable_raw.data(),
        .iov_len = mutable_raw.size(),
    };
    WsFrame frame;
    auto parsed = WsFrameParser::from_io_vec(&iov, 1, frame, true);
    check(!parsed.has_value(), label + " should fail");
    check(parsed.error().code() == code,
          label + " expected error " + std::to_string(code) +
              " but got " + std::to_string(parsed.error().code()));
}

HttpRequest parse_upgrade_request(const std::string& key)
{
    std::string raw =
        "GET /chat HTTP/1.1\r\n"
        "Host: example.com\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "Sec-WebSocket-Key: " + key + "\r\n"
        "\r\n";
    iovec iov{
        .iov_base = raw.data(),
        .iov_len = raw.size(),
    };
    HttpRequest request;
    const auto [err, consumed] = request.from_io_vec({iov});
    check(err == kNoError && consumed == static_cast<ssize_t>(raw.size()),
          "upgrade request fixture should parse");
    return request;
}

void test_frame_length_encoding_boundaries()
{
    expect_frame_error(
        make_masked_raw(WsOpcode::Binary, 126, {0x00, 0x7D}, std::string(125, 'a')),
        kWsInvalidPayloadLength,
        "non-minimal 16-bit length");

    expect_frame_error(
        make_masked_raw(WsOpcode::Binary, 127, {0, 0, 0, 0, 0, 0, 0, 126}, std::string(126, 'b')),
        kWsInvalidPayloadLength,
        "non-minimal 64-bit length");

    expect_frame_error(
        make_masked_raw(WsOpcode::Binary, 127, {0x80, 0, 0, 0, 0, 0, 0, 0}, ""),
        kWsInvalidPayloadLength,
        "64-bit length with MSB set");
}

void test_close_frame_validation()
{
    expect_frame_error(
        make_masked_raw(WsOpcode::Close, 1, {}, std::string(1, '\0')),
        kWsInvalidPayloadLength,
        "close payload length 1");

    const std::string illegal_code = std::string("\x03\xE7", 2);
    expect_frame_error(
        make_masked_raw(WsOpcode::Close, 2, {}, illegal_code),
        kWsInvalidCloseCode,
        "illegal close code 999");

    const std::string invalid_reason = std::string("\x03\xE8", 2) + std::string("\xFF", 1);
    expect_frame_error(
        make_masked_raw(WsOpcode::Close, 3, {}, invalid_reason),
        kWsInvalidUtf8,
        "invalid UTF-8 close reason");
}

void test_fragmented_text_validates_whole_utf8()
{
    WsReaderSetting setting;
    setting.max_frame_size = 1024;
    setting.max_message_size = 1024;

    {
        RingBuffer ring(1024);
        std::string buffered;
        buffered += encode_masked_frame(WsOpcode::Text, std::string("\xC3", 1), false);
        buffered += encode_masked_frame(WsOpcode::Continuation, std::string("\xA9", 1), true);
        write_all(ring, buffered);

        std::string message;
        WsOpcode opcode = WsOpcode::Close;
        galay::websocket::detail::WsMessageReadState state(
            ring, setting, message, opcode, true, false, nullptr);

        check(state.parse_from_buffer(), "fragmented split UTF-8 should complete");
        const auto result = state.take_result();
        check(result.has_value(), "fragmented split UTF-8 should parse successfully");
        check(message == std::string("\xC3\xA9", 2),
              "fragmented split UTF-8 should preserve payload bytes");
        check(opcode == WsOpcode::Text, "fragmented split UTF-8 should preserve text opcode");
    }

    {
        RingBuffer ring(1024);
        std::string buffered;
        buffered += encode_masked_frame(WsOpcode::Text, std::string("\xC3", 1), false);
        buffered += encode_masked_frame(WsOpcode::Continuation, std::string("(", 1), true);
        write_all(ring, buffered);

        std::string message;
        WsOpcode opcode = WsOpcode::Close;
        galay::websocket::detail::WsMessageReadState state(
            ring, setting, message, opcode, true, false, nullptr);

        check(state.parse_from_buffer(), "fragmented invalid UTF-8 should complete with an error");
        const auto result = state.take_result();
        check(!result.has_value(), "fragmented invalid UTF-8 should not parse successfully");
        check(result.error().code() == kWsInvalidUtf8,
              "fragmented invalid UTF-8 should return kWsInvalidUtf8");
    }
}

void test_echo_zero_copy_honors_reader_limits()
{
    AsyncTcpSocket socket;
    auto ring = RingBuffer(1024);
    write_all(ring, encode_masked_frame(WsOpcode::Text, "12345"));
    WsConn conn(std::move(socket), std::move(ring), true);

    WsReaderSetting reader_setting;
    reader_setting.max_frame_size = 4;
    reader_setting.max_message_size = 4;

    std::string message;
    WsOpcode opcode = WsOpcode::Close;
    galay::websocket::detail::WsEchoMachine<AsyncTcpSocket> machine(
        &conn,
        reader_setting,
        WsWriterSetting::by_server(),
        message,
        opcode,
        false);

    const auto action = machine.advance();
    check(action.signal == MachineSignal::kComplete,
          "oversized zero-copy echo should complete with an error, not waitWritev");
    check(action.result.has_value(), "oversized zero-copy echo should carry a result");
    check(!action.result->has_value(), "oversized zero-copy echo should fail");
    check(action.result->error().code() == kWsMessageTooLarge,
          "oversized zero-copy echo should return kWsMessageTooLarge");
    check(conn.m_echo_counters.zero_copy_hits == 0,
          "oversized zero-copy echo should not count a zero-copy hit");
}

void test_upgrade_key_must_decode_to16_bytes()
{
    auto valid = parse_upgrade_request("dGhlIHNhbXBsZSBub25jZQ==");
    check(WsUpgrade::handle_upgrade(valid).success, "valid 16-byte upgrade key should pass");

    auto short_key = parse_upgrade_request("YWJj");
    auto short_result = WsUpgrade::handle_upgrade(short_key);
    check(!short_result.success, "upgrade key decoding to 3 bytes should fail");

    auto malformed_key = parse_upgrade_request("!!!!");
    auto malformed_result = WsUpgrade::handle_upgrade(malformed_key);
    check(!malformed_result.success, "malformed upgrade key should fail");

    auto multi_proto = parse_upgrade_request("dGhlIHNhbXBsZSBub25jZQ==");
    check(multi_proto.header().header_pairs().add_header_pair(
              "Sec-WebSocket-Protocol", "graphql-ws, chat, json") == kNoError,
          "adding Sec-WebSocket-Protocol header should succeed");
    auto default_proto_res = WsUpgrade::handle_upgrade(multi_proto);
    check(default_proto_res.success &&
              default_proto_res.response.header().header_pairs().get_value("Sec-WebSocket-Protocol") == "graphql-ws",
          "default upgrade must select a single subprotocol token rather than echoing comma list");
    auto custom_proto_res = WsUpgrade::handle_upgrade(
        multi_proto,
        [](std::span<const std::string_view> candidates) -> std::string {
            for (auto c : candidates) {
                if (c == "chat") return std::string(c);
            }
            return {};
        });
    check(custom_proto_res.success &&
              custom_proto_res.response.header().header_pairs().get_value("Sec-WebSocket-Protocol") == "chat",
          "custom subprotocol selector should pick matching candidate");
}

void test_unaligned_mask_round_trip()
{
    std::array<char, 33> storage{};
    char* unaligned = storage.data() + 1;
    const uint8_t key[4] = {0xA5, 0x5A, 0x11, 0x22};
    for (size_t i = 0; i < 19; ++i) {
        unaligned[i] = static_cast<char>(i + 1);
    }
    const std::string original(unaligned, 19);

    WsFrameParser::apply_mask_bytes(unaligned, 19, key);
    check(std::string(unaligned, 19) != original, "mask should alter unaligned payload");
    WsFrameParser::apply_mask_bytes(unaligned, 19, key);
    check(std::string(unaligned, 19) == original, "masking twice should restore unaligned payload");
}

bool read_unmasked_frame(int fd, std::string& pending, WsFrame& frame)
{
    char buf[512];
    while (true) {
        if (!pending.empty()) {
            iovec iov{pending.data(), pending.size()};
            auto parsed = WsFrameParser::from_io_vec(&iov, 1, frame, false);
            if (parsed.has_value()) {
                pending.erase(0, parsed.value());
                return true;
            }
            if (parsed.error().code() != kWsIncomplete) {
                return false;
            }
        }
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) {
            return false;
        }
        pending.append(buf, static_cast<size_t>(n));
    }
}

void send_all_fd(int fd, const std::string& data)
{
    size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, 0);
        check(n > 0, "socketpair send failed");
        sent += static_cast<size_t>(n);
    }
}

void test_heartbeat_ping_pong_and_timeout()
{
    int fds[2]{-1, -1};
    check(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair failed");

    bool peer_ok = false;
    std::thread peer_thread([&] {
        std::string pending;
        // Scenario A: peer sends Ping("hello-ping") + Text("after-ping"), expects server Pong("hello-ping").
        send_all_fd(fds[1], encode_masked_frame(WsOpcode::Ping, "hello-ping"));
        WsFrame pong_frame;
        if (!read_unmasked_frame(fds[1], pending, pong_frame) ||
            pong_frame.header.opcode != WsOpcode::Pong ||
            pong_frame.payload != "hello-ping") {
            return;
        }
        send_all_fd(fds[1], encode_masked_frame(WsOpcode::Text, "after-ping"));

        // Scenario B: stay idle so server emits Ping("hb"), reply Pong("hb") + Text("kept-alive").
        WsFrame ping1;
        if (!read_unmasked_frame(fds[1], pending, ping1) ||
            ping1.header.opcode != WsOpcode::Ping ||
            ping1.payload != "hb") {
            return;
        }
        send_all_fd(fds[1], encode_masked_frame(WsOpcode::Pong, "hb"));
        send_all_fd(fds[1], encode_masked_frame(WsOpcode::Text, "kept-alive"));

        // Scenario C: stay silent so server emits Ping("hb") and then Close(GoingAway) on pong timeout.
        WsFrame ping2;
        if (!read_unmasked_frame(fds[1], pending, ping2) ||
            ping2.header.opcode != WsOpcode::Ping ||
            ping2.payload != "hb") {
            return;
        }
        WsFrame close_frame;
        if (!read_unmasked_frame(fds[1], pending, close_frame) ||
            close_frame.header.opcode != WsOpcode::Close) {
            return;
        }
        peer_ok = true;
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    check(runtime.start().has_value(), "ws heartbeat runtime start failed");

    auto join = runtime.spawn_io([&]() -> galay::kernel::Task<bool> {
        AsyncTcpSocket sock(::GHandle{.fd = fds[0]});
        if (!sock.option().handle_non_block()) {
            auto closed = co_await sock.close();
            if (!closed) {
                std::cerr << "[T7] sock close failed: " << closed.error().message() << "\n";
            }
            co_return false;
        }
        WsConn conn(std::move(sock), true);
        WsHeartbeatConfig hb;
        hb.ping_interval = std::chrono::milliseconds(40);
        hb.pong_timeout = std::chrono::milliseconds(60);
        hb.auto_reply_pong = true;
        hb.close_on_timeout = true;
        hb.ping_payload = "hb";

        std::string msg;
        WsOpcode op = WsOpcode::Close;

        auto r1 = co_await conn.read_message_with_heartbeat(msg, op, hb);
        if (!r1 || !*r1 || !**r1 || op != WsOpcode::Text || msg != "after-ping") {
            auto closed = co_await conn.close();
            if (!closed) {
                std::cerr << "[T7] conn close failed: " << closed.error().message() << "\n";
            }
            co_return false;
        }

        auto r2 = co_await conn.read_message_with_heartbeat(msg, op, hb);
        if (!r2 || !*r2 || !**r2 || op != WsOpcode::Text || msg != "kept-alive") {
            auto closed = co_await conn.close();
            if (!closed) {
                std::cerr << "[T7] conn close failed: " << closed.error().message() << "\n";
            }
            co_return false;
        }

        auto r3 = co_await conn.read_message_with_heartbeat(msg, op, hb);
        const bool timed_out = r3.has_value() && !r3->has_value() && r3->error().code() == kWsTimeout;
        auto closed = co_await conn.close();
        co_return timed_out && closed.has_value();
    }());

    bool server_ok = false;
    if (join) {
        auto joined = join->join();
        server_ok = joined.has_value() && *joined;
    }
    runtime.stop();
    peer_thread.join();
    ::close(fds[1]);

    check(server_ok, "server heartbeat Ping/Pong & timeout flow failed");
    check(peer_ok, "peer did not observe expected Pong, Ping, and Close frames");
}

bool read_frame_with_mask_mode(int fd, std::string& pending, WsFrame& frame, bool expect_masked)
{
    char buf[1024];
    while (true) {
        if (!pending.empty()) {
            iovec iov{pending.data(), pending.size()};
            auto parsed = WsFrameParser::from_io_vec(&iov, 1, frame, expect_masked);
            if (parsed.has_value()) {
                pending.erase(0, parsed.value());
                return true;
            }
            if (parsed.error().code() != kWsIncomplete) {
                return false;
            }
        }
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) {
            return false;
        }
        pending.append(buf, static_cast<size_t>(n));
    }
}

std::string encode_unmasked_frame(WsOpcode opcode, std::string payload, bool fin = true)
{
    WsFrame frame(opcode, std::move(payload), fin);
    std::string encoded;
    WsFrameParser::encode_into(encoded, frame, false);
    return encoded;
}

void test_heartbeat_fragmented_message_and_concurrent_writes()
{
    // 1. Fragmented message across interleaved Ping AND idle heartbeat wakeup + concurrent WsConn user writes
    {
        int fds[2]{-1, -1};
        check(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair frag+concurrent failed");

        constexpr int kConcurrentPings = 6;
        constexpr int kUserFrames = 12;
        const std::string kLargePrefix(512, 'U');

        bool peer_ok = false;
        std::thread peer_thread([&] {
            std::string pending;
            // Send first text fragment (fin=false) + interleaved Ping("mid-frag")
            send_all_fd(fds[1], encode_masked_frame(WsOpcode::Text, "frag-", false));
            send_all_fd(fds[1], encode_masked_frame(WsOpcode::Ping, "mid-frag", true));

            WsFrame mid_pong;
            if (!read_unmasked_frame(fds[1], pending, mid_pong) ||
                mid_pong.header.opcode != WsOpcode::Pong ||
                mid_pong.payload != "mid-frag") {
                return;
            }

            // Wait for server's idle heartbeat Ping("hb-frag") while fragmented message is still in progress
            WsFrame idle_ping;
            if (!read_unmasked_frame(fds[1], pending, idle_ping) ||
                idle_ping.header.opcode != WsOpcode::Ping ||
                idle_ping.payload != "hb-frag") {
                return;
            }
            send_all_fd(fds[1], encode_masked_frame(WsOpcode::Pong, "hb-frag", true));

            // Finish fragmented message across two Continuation frames
            send_all_fd(fds[1], encode_masked_frame(WsOpcode::Continuation, "middle-", false));
            send_all_fd(fds[1], encode_masked_frame(WsOpcode::Continuation, "end", true));

            // Now fire rapid Pings while server concurrently writes kUserFrames text frames
            for (int i = 0; i < kConcurrentPings; ++i) {
                send_all_fd(fds[1], encode_masked_frame(WsOpcode::Ping, "p" + std::to_string(i), true));
            }
            send_all_fd(fds[1], encode_masked_frame(WsOpcode::Text, "all-pings-sent", true));

            int seen_pongs = 0;
            int seen_texts = 0;
            while (seen_pongs < kConcurrentPings || seen_texts < kUserFrames) {
                WsFrame frame;
                if (!read_unmasked_frame(fds[1], pending, frame)) {
                    return;
                }
                if (frame.header.opcode == WsOpcode::Pong) {
                    if (frame.payload == ("p" + std::to_string(seen_pongs))) {
                        ++seen_pongs;
                    } else {
                        return;
                    }
                } else if (frame.header.opcode == WsOpcode::Text) {
                    if (frame.payload == (kLargePrefix + std::to_string(seen_texts))) {
                        ++seen_texts;
                    } else {
                        return;
                    }
                } else if (frame.header.opcode == WsOpcode::Ping) {
                    send_all_fd(fds[1], encode_masked_frame(WsOpcode::Pong, frame.payload, true));
                } else {
                    return;
                }
            }
            peer_ok = true;
        });

        galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
            .io_scheduler_count(1)
            .parallel_scheduler_count(0)
            .build();
        check(runtime.start().has_value(), "ws frag+concurrent runtime start failed");

        auto join = runtime.spawn_io([](galay::kernel::Runtime* rt_ptr,
                                        int client_fd,
                                        std::string large_prefix,
                                        int user_frames) -> galay::kernel::Task<bool> {
            AsyncTcpSocket sock(::GHandle{.fd = client_fd});
            if (!sock.option().handle_non_block()) {
                auto closed = co_await sock.close();
                if (!closed) {
                    std::cerr << "[T7] sock close failed: " << closed.error().message() << "\n";
                }
                co_return false;
            }
            WsConn conn(std::move(sock), true);
            WsHeartbeatConfig hb;
            hb.ping_interval = std::chrono::milliseconds(35);
            hb.pong_timeout = std::chrono::milliseconds(200);
            hb.auto_reply_pong = true;
            hb.close_on_timeout = true;
            hb.ping_payload = "hb-frag";

            std::string msg1;
            WsOpcode op1 = WsOpcode::Close;
            auto r1 = co_await conn.read_message_with_heartbeat(msg1, op1, hb);
            if (!r1 || !*r1 || !**r1 || op1 != WsOpcode::Text || msg1 != "frag-middle-end") {
                auto closed = co_await conn.close();
                if (!closed) {
                    std::cerr << "[T7] conn close failed: " << closed.error().message() << "\n";
                }
                co_return false;
            }

            // Spawn concurrent user writer on the same connection while read_message_with_heartbeat auto-replies Pong
            galay::kernel::AsyncWaiter<bool> writer_done;
            auto* sched = rt_ptr->get_io_scheduler(0);
            if (sched == nullptr) {
                auto closed = co_await conn.close();
                if (!closed) {
                    std::cerr << "[T7] conn close failed: " << closed.error().message() << "\n";
                }
                co_return false;
            }
            const bool scheduled = galay::kernel::schedule_task(
                sched,
                [](WsConn* conn_ptr,
                   std::string prefix,
                   int frames,
                   galay::kernel::AsyncWaiter<bool>* done) -> galay::kernel::Task<void> {
                    auto writer = conn_ptr->get_writer(WsWriterSetting::by_server());
                    for (int i = 0; i < frames; ++i) {
                        auto sent = co_await writer.send_text(prefix + std::to_string(i));
                        if (!sent || !*sent) {
                            check(done->notify(false), "writer_done notify(false) failed");
                            co_return;
                        }
                    }
                    check(done->notify(true), "writer_done notify(true) failed");
                    co_return;
                }(&conn, large_prefix, user_frames, &writer_done));
            if (!scheduled) {
                auto closed = co_await conn.close();
                if (!closed) {
                    std::cerr << "[T7] conn close failed: " << closed.error().message() << "\n";
                }
                co_return false;
            }

            std::string msg2;
            WsOpcode op2 = WsOpcode::Close;
            auto r2 = co_await conn.read_message_with_heartbeat(msg2, op2, hb);
            auto joined_writer = co_await writer_done.wait();
            const bool writer_ok = joined_writer.has_value() && *joined_writer;
            auto closed = co_await conn.close();
            co_return closed.has_value() && writer_ok &&
                      r2.has_value() && r2->has_value() && **r2 &&
                      op2 == WsOpcode::Text && msg2 == "all-pings-sent";
        }(&runtime, fds[0], kLargePrefix, kUserFrames));

        bool server_ok = false;
        if (join) {
            auto joined = join->join();
            server_ok = joined.has_value() && *joined;
        }
        runtime.stop();
        peer_thread.join();
        ::close(fds[1]);

        check(server_ok, "WsConn fragmented message + concurrent heartbeat/user writes failed");
        check(peer_ok, "peer did not receive intact interleaved Pongs and concurrent user Text frames");
    }

    // 2. WsSession dedicated control writer + shared write AsyncMutex under concurrent client writes
    {
        int fds[2]{-1, -1};
        check(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair session concurrent failed");

        constexpr int kSessionFrames = 8;
        bool server_peer_ok = false;
        std::thread peer_thread([&] {
            std::string pending;
            // Server peer sends unmasked fragmented binary message with interleaved Ping
            send_all_fd(fds[1], encode_unmasked_frame(WsOpcode::Binary, "bin-", false));
            for (int i = 0; i < 4; ++i) {
                send_all_fd(fds[1], encode_unmasked_frame(WsOpcode::Ping, "sp" + std::to_string(i), true));
            }
            send_all_fd(fds[1], encode_unmasked_frame(WsOpcode::Continuation, "tail", true));

            int pongs = 0;
            int client_texts = 0;
            while (pongs < 4 || client_texts < kSessionFrames) {
                WsFrame frame;
                if (!read_frame_with_mask_mode(fds[1], pending, frame, true)) {
                    return;
                }
                if (frame.header.opcode == WsOpcode::Pong) {
                    if (frame.payload == ("sp" + std::to_string(pongs))) {
                        ++pongs;
                    } else {
                        return;
                    }
                } else if (frame.header.opcode == WsOpcode::Text) {
                    if (frame.payload == ("cli-" + std::to_string(client_texts))) {
                        ++client_texts;
                    } else {
                        return;
                    }
                } else if (frame.header.opcode == WsOpcode::Ping) {
                    send_all_fd(fds[1], encode_unmasked_frame(WsOpcode::Pong, frame.payload, true));
                } else {
                    return;
                }
            }
            server_peer_ok = true;
        });

        galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
            .io_scheduler_count(1)
            .parallel_scheduler_count(0)
            .build();
        check(runtime.start().has_value(), "ws session runtime start failed");

        auto join = runtime.spawn_io([](galay::kernel::Runtime* rt_ptr,
                                        int client_fd,
                                        int session_frames) -> galay::kernel::Task<bool> {
            AsyncTcpSocket sock(::GHandle{.fd = client_fd});
            if (!sock.option().handle_non_block()) {
                auto closed = co_await sock.close();
                if (!closed) {
                    std::cerr << "[T7] sock close failed: " << closed.error().message() << "\n";
                }
                co_return false;
            }
            auto parsed_url = WsUrl::parse("ws://127.0.0.1/chat");
            if (!parsed_url.has_value()) {
                auto closed = co_await sock.close();
                if (!closed) {
                    std::cerr << "[T7] sock close failed: " << closed.error().message() << "\n";
                }
                co_return false;
            }
            WsSession session(sock, *parsed_url, WsWriterSetting::by_client());
            WsHeartbeatConfig hb;
            hb.ping_interval = std::chrono::milliseconds(80);
            hb.pong_timeout = std::chrono::milliseconds(200);
            hb.auto_reply_pong = true;

            galay::kernel::AsyncWaiter<bool> writer_done;
            auto* sched = rt_ptr->get_io_scheduler(0);
            if (sched == nullptr) {
                auto closed = co_await sock.close();
                if (!closed) {
                    std::cerr << "[T7] sock close failed: " << closed.error().message() << "\n";
                }
                co_return false;
            }
            const bool scheduled = galay::kernel::schedule_task(
                sched,
                [](WsSession* session_ptr,
                   int frames,
                   galay::kernel::AsyncWaiter<bool>* done) -> galay::kernel::Task<void> {
                    for (int i = 0; i < frames; ++i) {
                        auto res = co_await session_ptr->send_text("cli-" + std::to_string(i));
                        if (!res || !*res) {
                            check(done->notify(false), "session writer_done notify(false) failed");
                            co_return;
                        }
                    }
                    check(done->notify(true), "session writer_done notify(true) failed");
                    co_return;
                }(&session, session_frames, &writer_done));
            if (!scheduled) {
                auto closed = co_await sock.close();
                if (!closed) {
                    std::cerr << "[T7] sock close failed: " << closed.error().message() << "\n";
                }
                co_return false;
            }

            std::string msg;
            WsOpcode op = WsOpcode::Close;
            auto r = co_await session.read_message_with_heartbeat(msg, op, hb);
            auto joined_send = co_await writer_done.wait();
            const bool writer_ok = joined_send.has_value() && *joined_send;
            auto closed = co_await sock.close();
            co_return closed.has_value() && writer_ok &&
                      r.has_value() && *r && op == WsOpcode::Binary && msg == "bin-tail";
        }(&runtime, fds[0], kSessionFrames));

        bool client_ok = false;
        if (join) {
            auto joined = join->join();
            client_ok = joined.has_value() && *joined;
        }
        runtime.stop();
        peer_thread.join();
        ::close(fds[1]);

        check(client_ok, "WsSession concurrent send_text + read_message_with_heartbeat failed");
        check(server_peer_ok, "server peer did not observe intact masked Pongs and client Text frames");
    }
}

void test_writer_lock_handoff_no_message_drop()
{
    int fds[2]{-1, -1};
    check(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair for lock handoff failed");

    std::vector<std::string> received;
    std::thread reader_thread([peer_fd = fds[1], &received]() {
        std::string pending;
        for (int i = 0; i < 3; ++i) {
            WsFrame f;
            if (!read_unmasked_frame(peer_fd, pending, f)) {
                return;
            }
            received.push_back(std::move(f.payload));
        }
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    check(runtime.start().has_value(), "lock handoff runtime start failed");

    auto join = runtime.spawn_io([](galay::kernel::Runtime* rt, int fd) -> galay::kernel::Task<bool> {
        AsyncTcpSocket sock(::GHandle{.fd = fd});
        if (!sock.option().handle_non_block()) {
            auto closed = co_await sock.close();
            if (!closed) {
                std::cerr << "[T7] handoff close failed: " << closed.error().message() << "\n";
            }
            co_return false;
        }
        auto write_mutex = std::make_shared<galay::kernel::AsyncMutex>();
        WsWriter writer(WsWriterSetting::by_server(), sock, write_mutex);

        // Hold write_mutex manually as A, queue B (deferred), then unlock A (handing lock to B before B runs)
        // and immediately call writer.send_text("msg-C") BEFORE B resumes on the scheduler!
        auto lock_a = co_await write_mutex->lock();
        check(lock_a.has_value(), "manual lock_a failed");

        galay::kernel::AsyncWaiter<void> b_queued;
        galay::kernel::AsyncWaiter<bool> b_done;
        auto* sched = rt->get_io_scheduler(0);
        check(sched != nullptr, "handoff scheduler missing");
        check(galay::kernel::schedule_task(
                  sched,
                  [](WsWriter* w,
                     galay::kernel::AsyncWaiter<void>* queued,
                     galay::kernel::AsyncWaiter<bool>* done) -> galay::kernel::Task<void> {
                      auto b_op = w->send_text("msg-B");
                      check(queued->notify(), "b_queued notify failed");
                      auto r = co_await std::move(b_op);
                      check(done->notify(r.has_value() && *r), "b_done notify failed");
                      co_return;
                  }(&writer, &b_queued, &b_done)),
              "schedule B failed");

        auto waited_b = co_await b_queued.wait();
        check(waited_b.has_value(), "b_queued wait failed");

        // Unlock A: ownership transfers atomically to queued B (which has not resumed yet!),
        // then C calls writer.send_text("msg-C") synchronously in the exact handoff window!
        write_mutex->unlock();
        auto c_op = writer.send_text("msg-C");
        auto c_res = co_await std::move(c_op);
        auto b_res = co_await b_done.wait();
        auto a_tail = co_await writer.send_text("msg-tail");
        auto closed = co_await sock.close();
        co_return closed.has_value() &&
                  b_res.has_value() && *b_res &&
                  c_res.has_value() && *c_res &&
                  a_tail.has_value() && *a_tail;
    }(&runtime, fds[0]));

    bool ok = false;
    if (join) {
        auto joined = join->join();
        ok = joined.has_value() && *joined;
    }
    runtime.stop();
    reader_thread.join();
    ::close(fds[1]);

    check(ok, "writer lock handoff coroutines failed");
    check(received.size() == 3 &&
              received[0] == "msg-B" &&
              received[1] == "msg-C" &&
              received[2] == "msg-tail",
          "writer lock handoff dropped or reordered frames");
}

} // namespace

int main()
{
    test_frame_length_encoding_boundaries();
    test_close_frame_validation();
    test_fragmented_text_validates_whole_utf8();
    test_echo_zero_copy_honors_reader_limits();
    test_upgrade_key_must_decode_to16_bytes();
    test_unaligned_mask_round_trip();
    test_heartbeat_ping_pong_and_timeout();
    test_heartbeat_fragmented_message_and_concurrent_writes();
    test_writer_lock_handoff_no_message_drop();

    std::cout << "T7-WsProtocolBoundaries PASS\n";
    return 0;
}
