#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <fcntl.h>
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

template<typename RingT>
void write_all(RingT& ring, std::string_view bytes)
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
        WsRingBuffer ring(1024);
        std::string buffered;
        buffered += encode_masked_frame(WsOpcode::Text, std::string("\xC3", 1), false);
        buffered += encode_masked_frame(WsOpcode::Continuation, std::string("\xA9", 1), true);
        write_all(ring, buffered);

        std::string message;
        WsOpcode opcode = WsOpcode::Close;
        galay::websocket::detail::WsMessageReadState state(
            ring, setting, message, opcode, true);

        check(state.parse_from_buffer(), "fragmented split UTF-8 should complete");
        const auto result = state.take_result();
        check(result.has_value(), "fragmented split UTF-8 should parse successfully");
        check(message == std::string("\xC3\xA9", 2),
              "fragmented split UTF-8 should preserve payload bytes");
        check(opcode == WsOpcode::Text, "fragmented split UTF-8 should preserve text opcode");
    }

    {
        WsRingBuffer ring(1024);
        std::string buffered;
        buffered += encode_masked_frame(WsOpcode::Text, std::string("\xC3", 1), false);
        buffered += encode_masked_frame(WsOpcode::Continuation, std::string("(", 1), true);
        write_all(ring, buffered);

        std::string message;
        WsOpcode opcode = WsOpcode::Close;
        galay::websocket::detail::WsMessageReadState state(
            ring, setting, message, opcode, true);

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
    auto ring = WsRingBuffer(1024);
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
    for (const auto* choice : {"unknown", "chat, json", "CHAT"}) {
        auto invalid = WsUpgrade::handle_upgrade(
            multi_proto, [choice](std::span<const std::string_view>) { return std::string(choice); });
        check(!invalid.success, "selector must return a single offered subprotocol");
    }
    for (const auto* offer : {"chat, chat", "bad token", "chat,", "chat,,json"}) {
        auto malformed = parse_upgrade_request("dGhlIHNhbXBsZSBub25jZQ==");
        check(malformed.header().header_pairs().add_header_pair("Sec-WebSocket-Protocol", offer) == kNoError,
              "subprotocol header setup failed");
        check(!WsUpgrade::handle_upgrade(malformed).success, "malformed subprotocol list accepted");
    }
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

galay::kernel::Task<bool> check_heartbeat_timeout(int fd)
{
    AsyncTcpSocket sock(::GHandle{.fd = fd});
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

        // Scenario C: a stale Pong must not acknowledge the current Ping.
        WsFrame ping2;
        if (!read_unmasked_frame(fds[1], pending, ping2) ||
            ping2.header.opcode != WsOpcode::Ping ||
            ping2.payload != "hb") {
            return;
        }
        send_all_fd(fds[1], encode_masked_frame(WsOpcode::Pong, "old"));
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

    auto join = runtime.spawn_io(check_heartbeat_timeout(fds[0]));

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

galay::kernel::Task<void> send_connection_frames(
    WsConn* conn_ptr,
    std::string prefix,
    int frames,
    galay::kernel::AsyncWaiter<bool>* done)
{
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
}

galay::kernel::Task<bool> check_connection_writes(
    galay::kernel::Runtime* rt_ptr,
    int client_fd,
    std::string large_prefix,
    int user_frames)
{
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
        send_connection_frames(&conn, std::move(large_prefix), user_frames, &writer_done));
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
}

galay::kernel::Task<void> send_session_frames(
    WsSession* session_ptr,
    int frames,
    galay::kernel::AsyncWaiter<bool>* done)
{
    for (int i = 0; i < frames; ++i) {
        auto res = co_await session_ptr->send_text("cli-" + std::to_string(i));
        if (!res || !*res) {
            check(done->notify(false), "session writer_done notify(false) failed");
            co_return;
        }
    }
    check(done->notify(true), "session writer_done notify(true) failed");
    co_return;
}

galay::kernel::Task<bool> check_session_writes(
    galay::kernel::Runtime* rt_ptr,
    int client_fd,
    int session_frames)
{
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
        send_session_frames(&session, session_frames, &writer_done));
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

        auto join = runtime.spawn_io(check_connection_writes(&runtime, fds[0], kLargePrefix, kUserFrames));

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

        auto join = runtime.spawn_io(check_session_writes(&runtime, fds[0], kSessionFrames));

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

galay::kernel::Task<void> send_queued_message(
    WsWriter* writer,
    galay::kernel::AsyncWaiter<void>* queued,
    galay::kernel::AsyncWaiter<bool>* done)
{
    auto b_op = writer->send_text("msg-B");
    check(queued->notify(), "b_queued notify failed");
    auto r = co_await std::move(b_op);
    check(done->notify(r.has_value() && *r), "b_done notify failed");
    co_return;
}

galay::kernel::Task<bool> check_writer_handoff(galay::kernel::Runtime* rt, int fd)
{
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
              send_queued_message(&writer, &b_queued, &b_done)),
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

    auto join = runtime.spawn_io(check_writer_handoff(&runtime, fds[0]));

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

std::string flatten_iovec_span(const struct iovec* iovecs, size_t count)
{
    std::string out;
    for (size_t i = 0; i < count; ++i) {
        out.append(static_cast<const char*>(iovecs[i].iov_base), iovecs[i].iov_len);
    }
    return out;
}

void test_echo_zero_copy_wrapped_header_and_gates()
{
    // 1. Wrapped 8-byte client frame header (7 bytes at end of RingBuffer, 1 byte at start of RingBuffer)
    //    so payload (126 bytes) is contiguous at offset 1 of buffer (contiguous_headroom == 1 < header_size == 4).
    {
        const std::string payload(126, 'W');
        const std::string encoded = encode_masked_frame(WsOpcode::Text, payload, true);
        check(encoded.size() == 8 + 126, "126-byte masked frame must have 8-byte header");

        WsRingBuffer ring(200);
        const std::string pad(200 - 7, 'P');
        write_all(ring, pad);
        ring.consume(pad.size() - 10);
        write_all(ring, encoded);
        ring.consume(10);

        auto read_iovs = galay::kernel::borrow_read_iovecs(ring);
        galay::websocket::detail::WsConsumeFastPathView view;
        check(galay::websocket::detail::bind_ws_consume_fast_path_view(
                  read_iovs.data(), read_iovs.size(), true, view),
              "wrapped-header frame should bind fast-path view");
        check(view.payload_iovecs.size() == 1 && view.contiguous_headroom == 1,
              "wrapped-header contiguous payload must report contiguous_headroom == 1");

        AsyncTcpSocket socket;
        WsConn conn(std::move(socket), std::move(ring), true);
        std::string message;
        WsOpcode opcode = WsOpcode::Close;
        galay::websocket::detail::WsEchoMachine<AsyncTcpSocket> machine(
            &conn, WsReaderSetting(), WsWriterSetting::by_server(), message, opcode, false);

        const auto action = machine.advance();
        check(action.signal == MachineSignal::kWaitWritev,
              "wrapped-header echo should enter writev without underflowing ring buffer");
        check(!machine.m_direct_send.use_contiguous() && machine.m_direct_send.use_cursor(),
              "wrapped-header with insufficient headroom must use cursor instead of payload_data - header_size");
        const std::string expected_echo = encode_unmasked_frame(WsOpcode::Text, payload, true);
        check(flatten_iovec_span(action.iovecs, action.iov_count) == expected_echo,
              "wrapped-header echo wire bytes mismatch");
    }

    // 2. Client connection (is_server == false) must NEVER emit unmasked server echo frames via zero-copy.
    {
        AsyncTcpSocket socket;
        WsRingBuffer ring(512);
        write_all(ring, encode_unmasked_frame(WsOpcode::Text, "client-side-echo", true));
        WsConn client_conn(std::move(socket), std::move(ring), false);
        std::string message;
        WsOpcode opcode = WsOpcode::Close;
        galay::websocket::detail::WsEchoMachine<AsyncTcpSocket> machine(
            &client_conn, WsReaderSetting(), WsWriterSetting::by_client(), message, opcode, false);

        const auto action = machine.advance();
        check(action.signal == MachineSignal::kWaitWritev,
              "client echo should prepare masked writev");
        check(client_conn.m_echo_counters.zero_copy_hits == 0,
              "client connection must not hit server unmasked zero-copy path");
        const std::string wire = flatten_iovec_span(action.iovecs, action.iov_count);
        check(wire.size() >= 6 && (static_cast<uint8_t>(wire[1]) & 0x80U) != 0,
              "client echo must emit a masked frame");
    }

    // 3. Mid-fragmentation FIN=1 non-continuation data frame must fail with kWsProtocolError (not zero-copy echoed).
    {
        AsyncTcpSocket socket;
        WsRingBuffer ring(512);
        write_all(ring, encode_masked_frame(WsOpcode::Text, "frag-start", false));
        write_all(ring, encode_masked_frame(WsOpcode::Ping, "p", true));
        write_all(ring, encode_masked_frame(WsOpcode::Text, "illegal-fin1", true));
        WsConn conn(std::move(socket), std::move(ring), true);
        std::string message;
        WsOpcode opcode = WsOpcode::Close;
        galay::websocket::detail::WsEchoMachine<AsyncTcpSocket> machine(
            &conn, WsReaderSetting(), WsWriterSetting::by_server(), message, opcode, false, true);

        const auto pong_action = machine.advance();
        check(pong_action.signal == MachineSignal::kWaitWritev,
              "interleaved ping should schedule pong write");
        const std::string pong_wire = flatten_iovec_span(pong_action.iovecs, pong_action.iov_count);
        machine.on_write(std::expected<size_t, galay::kernel::IOError>(pong_wire.size()));

        const auto err_action = machine.advance();
        check(err_action.signal == MachineSignal::kComplete &&
                  err_action.result.has_value() &&
                  !err_action.result->has_value() &&
                  err_action.result->error().code() == kWsProtocolError,
              "mid-fragmentation FIN=1 Text frame must fail with kWsProtocolError");
        check(conn.m_echo_counters.zero_copy_hits == 0,
              "mid-fragmentation FIN=1 frame must not bypass protocol validation via zero-copy");
    }

    // 4. Non-zero-copy consume echo must move (not deep-copy) assembled payload into writer.
    {
        AsyncTcpSocket socket;
        WsRingBuffer ring(1024);
        write_all(ring, encode_masked_frame(WsOpcode::Text, std::string(160, 'M'), false));
        write_all(ring, encode_masked_frame(WsOpcode::Continuation, std::string(160, 'N'), true));
        WsConn conn(std::move(socket), std::move(ring), true);
        std::string message;
        WsOpcode opcode = WsOpcode::Close;
        galay::websocket::detail::WsEchoMachine<AsyncTcpSocket> machine(
            &conn, WsReaderSetting(), WsWriterSetting::by_server(), message, opcode, false, false);

        const auto action = machine.advance();
        check(action.signal == MachineSignal::kWaitWritev,
              "fragmented consume echo should prepare writev");
        check(message.empty(), "consume echo should move out of caller message buffer");
        check(machine.m_writer.m_payload_buffer.size() == 320,
              "writer payload buffer should own moved 320-byte payload");
    }
}

void test_echo_interleaved_ping_during_fragmentation()
{
    // 1. echo_loop_consume preserves fragmentation across interleaved Ping
    {
        AsyncTcpSocket socket;
        WsRingBuffer ring(1024);
        write_all(ring, encode_masked_frame(WsOpcode::Text, "frag-A-", false));
        write_all(ring, encode_masked_frame(WsOpcode::Ping, "ping-mid", true));
        write_all(ring, encode_masked_frame(WsOpcode::Continuation, "frag-B", true));
        write_all(ring, encode_masked_frame(WsOpcode::Close, std::string("\x03\xE8", 2), true));
        WsConn conn(std::move(socket), std::move(ring), true);
        std::string scratch;
        WsOpcode opcode = WsOpcode::Close;
        galay::websocket::detail::WsEchoMachine<AsyncTcpSocket> machine(
            &conn, WsReaderSetting(), WsWriterSetting::by_server(), scratch, opcode, false, true);

        const auto a1 = machine.advance();
        check(a1.signal == MachineSignal::kWaitWritev, "expected Pong writev");
        const std::string w1 = flatten_iovec_span(a1.iovecs, a1.iov_count);
        check(w1 == encode_unmasked_frame(WsOpcode::Pong, "ping-mid", true), "Pong wire mismatch");
        machine.on_write(std::expected<size_t, galay::kernel::IOError>(w1.size()));

        const auto a2 = machine.advance();
        check(a2.signal == MachineSignal::kWaitWritev, "expected reassembled Text writev");
        const std::string w2 = flatten_iovec_span(a2.iovecs, a2.iov_count);
        check(w2 == encode_unmasked_frame(WsOpcode::Text, "frag-A-frag-B", true),
              "echo_loop_consume failed to reassemble fragmented message across Ping");
        machine.on_write(std::expected<size_t, galay::kernel::IOError>(w2.size()));

        const auto a3 = machine.advance();
        check(a3.signal == MachineSignal::kWaitWritev, "expected Close writev");
        const std::string w3 = flatten_iovec_span(a3.iovecs, a3.iov_count);
        machine.on_write(std::expected<size_t, galay::kernel::IOError>(w3.size()));

        const auto a4 = machine.advance();
        check(a4.signal == MachineSignal::kComplete && a4.result.has_value() &&
                  a4.result->has_value() && *a4.result.value(),
              "echo_loop_consume should complete cleanly after Close");
    }

    // 2. Consecutive echo_once operations share conn->m_fragment_progress across Ping fallback
    {
        AsyncTcpSocket socket;
        WsRingBuffer ring(1024);
        write_all(ring, encode_masked_frame(WsOpcode::Text, "once-1-", false));
        write_all(ring, encode_masked_frame(WsOpcode::Ping, "p", true));
        write_all(ring, encode_masked_frame(WsOpcode::Continuation, "once-2", true));
        WsConn conn(std::move(socket), std::move(ring), true);

        std::string msg1;
        WsOpcode op1 = WsOpcode::Close;
        {
            galay::websocket::detail::WsEchoMachine<AsyncTcpSocket> m1(
                &conn, WsReaderSetting(), WsWriterSetting::by_server(), msg1, op1, true, false);
            const auto r1 = m1.advance();
            check(r1.signal == MachineSignal::kComplete && op1 == WsOpcode::Ping && msg1 == "p",
                  "first echo_once should return interleaved Ping fallback");
        }

        std::string msg2;
        WsOpcode op2 = WsOpcode::Close;
        {
            galay::websocket::detail::WsEchoMachine<AsyncTcpSocket> m2(
                &conn, WsReaderSetting(), WsWriterSetting::by_server(), msg2, op2, true, false);
            const auto r2 = m2.advance();
            check(r2.signal == MachineSignal::kWaitWritev &&
                      op2 == WsOpcode::Text && msg2 == "once-1-once-2",
                  "second echo_once should resume stashed fragment progress from WsConn");
        }
    }
}

galay::kernel::Task<bool> read_after_reader_destruction(int fd)
{
    AsyncTcpSocket sock(::GHandle{.fd = fd});
    if (!sock.option().handle_non_block()) {
        auto closed = co_await sock.close();
        if (!closed) {
            std::cerr << "[T7] standalone close failed\n";
        }
        co_return false;
    }
    WsRingBuffer ring(1024);
    std::string message;
    WsOpcode opcode = WsOpcode::Close;
    using ReadOp = decltype(std::declval<WsReader&>().get_message(message, opcode));
    std::optional<ReadOp> op;
    {
        WsReader temp_reader(ring, WsReaderSetting(), sock, true);
        op.emplace(temp_reader.get_message(message, opcode));
    }
    auto res = co_await std::move(*op);
    auto closed = co_await sock.close();
    co_return closed.has_value() && res.has_value() && *res &&
              opcode == WsOpcode::Text && message == "temp-reader";
}

void test_multi_read_frame_limits_and_standalone_reader_lifetime()
{
    WsReaderSetting limit_setting;
    limit_setting.max_frame_size = 100;
    limit_setting.max_message_size = 100;

    const std::string exact_payload(100, 'L');
    const std::string exact_wire = encode_masked_frame(WsOpcode::Binary, exact_payload, true);
    check(exact_wire.size() == 106, "100-byte masked binary frame wire size must be 106");

    // 1. WsFrameReadState: valid 100-byte frame delivered across 2 reads (66 + 40 bytes) must succeed
    {
        WsRingBuffer ring(256);
        WsFrame frame;
        galay::websocket::detail::WsFrameReadState state(ring, limit_setting, frame, true);

        check(state.prepare_recv_window(), "prepare_recv_window chunk 1");
        const auto w1 = galay::kernel::borrow_write_iovecs(ring);
        check(!w1.empty() && w1[0].iov_len >= 66, "write iovec chunk 1");
        std::memcpy(w1[0].iov_base, exact_wire.data(), 66);
        state.on_bytes_received(66);
        check(!state.parse_from_buffer(), "partial 100-byte frame should wait for more data");

        check(state.prepare_recv_window(), "prepare_recv_window chunk 2");
        const auto write_iovs = galay::kernel::borrow_write_iovecs(ring);
        check(!write_iovs.empty() && write_iovs[0].iov_len >= 40, "write iovec space");
        std::memcpy(write_iovs[0].iov_base, exact_wire.data() + 66, 40);
        state.on_bytes_received(40);
        check(state.parse_from_buffer(), "complete 100-byte frame should parse");
        const auto res = state.take_result();
        check(res.has_value() && frame.payload == exact_payload,
              "multi-read frame == max_frame_size should succeed without double-counting");
    }

    // 2. WsMessageReadState: valid 100-byte frame across 2 reads succeeds; 101-byte partial frame fails
    {
        WsRingBuffer ring(256);
        std::string msg;
        WsOpcode op = WsOpcode::Close;
        galay::websocket::detail::WsMessageReadState state(
            ring, limit_setting, msg, op, true);

        const auto w1 = galay::kernel::borrow_write_iovecs(ring);
        check(!w1.empty() && w1[0].iov_len >= 70, "msg write iovec chunk 1");
        std::memcpy(w1[0].iov_base, exact_wire.data(), 70);
        state.on_bytes_received(70);
        check(!state.parse_from_buffer(), "partial 100-byte message should wait for more data");

        const auto write_iovs = galay::kernel::borrow_write_iovecs(ring);
        std::memcpy(write_iovs[0].iov_base, exact_wire.data() + 70, 36);
        state.on_bytes_received(36);
        check(state.parse_from_buffer(), "complete 100-byte message should finish");
        const auto res = state.take_result();
        check(res.has_value() && msg == exact_payload,
              "multi-read message == max_message_size should succeed");
    }
    {
        const std::string over_wire = encode_masked_frame(WsOpcode::Binary, std::string(101, 'X'), true);
        WsRingBuffer ring(256);
        std::string msg;
        WsOpcode op = WsOpcode::Close;
        galay::websocket::detail::WsMessageReadState state(
            ring, limit_setting, msg, op, true);

        const auto w1 = galay::kernel::borrow_write_iovecs(ring);
        check(!w1.empty() && w1[0].iov_len >= 60, "over_wire write iovec");
        std::memcpy(w1[0].iov_base, over_wire.data(), 60);
        state.on_bytes_received(60);
        check(state.parse_from_buffer(), "partial 101-byte message must fail immediately");
        const auto res = state.take_result();
        check(!res.has_value() && res.error().code() == kWsMessageTooLarge,
              "partial 101-byte message must return kWsMessageTooLarge");
    }

    // 3. Standalone temporary WsReader destroyed before its awaitable runs must keep WsFragmentProgress alive
    {
        int fds[2]{-1, -1};
        check(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair standalone reader failed");

        std::thread sender([peer_fd = fds[1]] {
            send_all_fd(peer_fd, encode_masked_frame(WsOpcode::Text, "temp-", false));
            send_all_fd(peer_fd, encode_masked_frame(WsOpcode::Continuation, "reader", true));
        });

        galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
            .io_scheduler_count(1)
            .parallel_scheduler_count(0)
            .build();
        check(runtime.start().has_value(), "standalone reader runtime start failed");

        auto join = runtime.spawn_io(read_after_reader_destruction(fds[0]));

        bool ok = false;
        if (join) {
            auto joined = join->join();
            ok = joined.has_value() && *joined;
        }
        runtime.stop();
        sender.join();
        ::close(fds[1]);
        check(ok, "standalone temporary WsReader awaitable failed");
    }
}

galay::kernel::Task<void> send_concurrent_messages(
    WsWriter* writer,
    galay::kernel::AsyncWaiter<bool>* done)
{
    for (int i = 0; i < 4; ++i) {
        auto r = co_await writer->send_text("conc-B-" + std::to_string(i));
        if (!r || !*r) {
            check(done->notify(false), "notify failed");
            co_return;
        }
    }
    check(done->notify(true), "notify failed");
    co_return;
}

galay::kernel::Task<bool> check_writer_lifecycle(
    galay::kernel::Runtime& runtime,
    int fd,
    std::atomic<bool>& allow_peer_drain)
{
    AsyncTcpSocket sock(::GHandle{.fd = fd});
    if (!sock.option().handle_non_block()) {
        allow_peer_drain.store(true, std::memory_order_release);
        auto closed = co_await sock.close();
        if (!closed) {
            std::cerr << "[T7] sock close failed\n";
        }
        co_return false;
    }
    auto parsed_url = WsUrl::parse("ws://127.0.0.1:8080/ws");
    check(parsed_url.has_value(), "WsUrl::parse failed");

    // A. Armed WsSessionUpgradeOperation move-assignment and destruction before m_flow UAF check
    {
        WsSession session(sock, *parsed_url, WsWriterSetting::by_client());
        auto upgrader1 = session.upgrade();
        auto upgrader2 = session.upgrade();
        {
            auto op1 = upgrader1();
            // Simulate armed inner operation via timeout cancel (1ms timeout when peer has not replied)
            auto r_timeout = co_await std::move(op1).timeout(std::chrono::milliseconds(5));
            check(!r_timeout.has_value(), "upgrade without peer reply must time out");

            // Also exercise move-assignment and unawaited destruction cleanly
            auto op_a = upgrader1();
            auto op_b = upgrader2();
            op_a = std::move(op_b);
        }
        check(sock.controller()->m_sequence_owner[galay::kernel::IOController::READ] == nullptr &&
                  sock.controller()->m_sequence_owner[galay::kernel::IOController::WRITE] == nullptr,
              "WsSessionUpgradeOperation teardown must release IOController sequence owners");
    }

    // B. WsWriter with nullptr write_mutex must allocate its own mutex + clean up abandoned operations
    WsWriter writer(WsWriterSetting::by_server(), sock, nullptr);
    check(writer.m_write_mutex != nullptr, "WsWriter must always allocate non-null m_write_mutex");

    {
        auto unawaited = writer.send_text("MUST-NOT-SEND-1");
    }
    check(writer.get_remaining_bytes() == 0 && !writer.m_write_mutex->is_locked(),
          "unawaited SendOperation must reset pending state and unlock mutex");

    {
        auto timed_unawaited =
            writer.send_text("MUST-NOT-SEND-2").timeout(std::chrono::milliseconds(100));
        auto awaiter = std::move(timed_unawaited).operator co_await();
        check(!awaiter.await_ready(), "timed awaiter with payload should not be trivially ready");
    }
    check(writer.get_remaining_bytes() == 0 && !writer.m_write_mutex->is_locked(),
          "abandoned initial-suspend execute_send must reset pending state and unlock mutex");

    allow_peer_drain.store(true, std::memory_order_release);

    // Concurrent sends on writer (with auto-allocated m_write_mutex)
    galay::kernel::AsyncWaiter<bool> c_done;
    auto* sched = runtime.get_io_scheduler(0);
    check(sched != nullptr, "scheduler missing");
    check(galay::kernel::schedule_task(
              sched,
              send_concurrent_messages(&writer, &c_done)),
          "schedule concurrent writer failed");

    for (int i = 0; i < 4; ++i) {
        auto r = co_await writer.send_text("conc-A-" + std::to_string(i));
        check(r.has_value() && *r, "concurrent send A failed");
    }
    auto b_ok = co_await c_done.wait();
    auto closed = co_await sock.close();
    co_return closed.has_value() && b_ok.has_value() && *b_ok;
}

galay::kernel::Task<void> unlock_writer(std::shared_ptr<galay::kernel::AsyncMutex> mutex)
{
    mutex->unlock();
    co_return;
}

galay::kernel::Task<bool> check_write_deadline(galay::kernel::Runtime& runtime, int tfd)
{
    AsyncTcpSocket tsock(::GHandle{.fd = tfd});
    if (!tsock.option().handle_non_block()) {
        auto closed = co_await tsock.close();
        if (!closed) {
            std::cerr << "[T7] tsock close failed\n";
        }
        co_return false;
    }
    auto mtx = std::make_shared<galay::kernel::AsyncMutex>();
    WsWriter twriter(WsWriterSetting::by_server(), tsock, mtx);
    auto guard_lock = co_await mtx->lock();
    check(guard_lock.has_value(), "manual mtx lock failed");

    auto* sched = runtime.get_io_scheduler(0);
    check(sched != nullptr, "timeout scheduler missing");
    std::thread releaser([sched, mtx]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(45));
        check(galay::kernel::schedule_task(
                  sched,
                  unlock_writer(mtx)),
              "schedule unlock failed");
    });

    const auto start = std::chrono::steady_clock::now();
    auto res = co_await twriter
        .send_text(std::string(256 * 1024, 'T'))
        .timeout(std::chrono::milliseconds(80));
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
    releaser.join();

    const bool single_budget =
        !res.has_value() &&
        res.error().code() == kWsTimeout &&
        elapsed_ms < 140 &&
        twriter.get_remaining_bytes() == 0 &&
        !mtx->is_locked();
    auto closed = co_await tsock.close();
    co_return closed.has_value() && single_budget;
}

void test_session_upgrade_teardown_and_writer_slot_lifecycle()
{
    int fds[2]{-1, -1};
    check(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair lifecycle failed");

    std::vector<std::string> peer_frames;
    galay::kernel::AsyncWaiter<void> start_reading_peer;
    std::atomic<bool> allow_peer_drain{false};

    std::thread peer_thread([peer_fd = fds[1], &peer_frames, &allow_peer_drain] {
        while (!allow_peer_drain.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        // Drain HTTP upgrade request bytes sent during armed upgrade teardown test, then read WS frames
        char scratch[4096];
        std::string raw;
        while (true) {
            const ssize_t n = ::recv(peer_fd, scratch, sizeof(scratch), 0);
            if (n <= 0) {
                break;
            }
            raw.append(scratch, static_cast<size_t>(n));
        }
        // Strip any HTTP "GET /..." upgrade headers at the front before decoding WS frames
        while (raw.starts_with("GET ")) {
            const auto end = raw.find("\r\n\r\n");
            if (end == std::string::npos) {
                return;
            }
            raw.erase(0, end + 4);
        }
        while (!raw.empty()) {
            iovec iov{raw.data(), raw.size()};
            WsFrame f;
            auto parsed = WsFrameParser::from_io_vec(&iov, 1, f, false);
            if (!parsed.has_value()) {
                return;
            }
            raw.erase(0, *parsed);
            peer_frames.push_back(std::move(f.payload));
        }
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    check(runtime.start().has_value(), "lifecycle runtime start failed");

    auto join = runtime.spawn_io(check_writer_lifecycle(runtime, fds[0], allow_peer_drain));

    bool main_ok = false;
    if (join) {
        auto joined = join->join();
        main_ok = joined.has_value() && *joined;
    }

    // D. Dedicated socketpair for single-deadline .timeout(ms) budget across lock wait + blocked writev
    bool deadline_ok = false;
    {
        int tfds[2]{-1, -1};
        check(::socketpair(AF_UNIX, SOCK_STREAM, 0, tfds) == 0, "timeout socketpair failed");
        const int flags = ::fcntl(tfds[0], F_GETFL);
        check(flags >= 0 && ::fcntl(tfds[0], F_SETFL, flags | O_NONBLOCK) == 0,
              "timeout socket nonblocking setup failed");
        int sndbuf = 4096;
        if (::setsockopt(tfds[0], SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf)) != 0) {
            std::cerr << "[T7] setsockopt SO_SNDBUF warning\n";
        }
        const std::string fill(65536, 'F');
        while (::send(tfds[0], fill.data(), fill.size(), MSG_DONTWAIT) > 0) {
        }

        auto tjoin = runtime.spawn_io(check_write_deadline(runtime, tfds[0]));

        if (tjoin) {
            auto tjoined = tjoin->join();
            deadline_ok = tjoined.has_value() && *tjoined;
        }
        ::close(tfds[1]);
    }

    runtime.stop();
    peer_thread.join();
    ::close(fds[1]);

    check(main_ok, "session upgrade teardown / abandoned send / concurrent writer test failed");
    check(deadline_ok, "writer .timeout(ms) did not enforce single deadline budget or leaked state");
    check(peer_frames.size() == 8, "peer must receive exactly the 8 awaited concurrent frames");
    for (const auto& frame_payload : peer_frames) {
        check(frame_payload.starts_with("conc-A-") || frame_payload.starts_with("conc-B-"),
              "abandoned or corrupted payload leaked onto wire: " + frame_payload);
    }
}

galay::kernel::Task<bool> check_poisoned_writer(int fd)
{
    AsyncTcpSocket psock(::GHandle{.fd = fd});
    if (!psock.option().handle_non_block()) {
        check((co_await psock.close()).has_value(), "psock cleanup failed");
        co_return false;
    }
    WsConn conn(std::move(psock), true);
    auto w1 = conn.get_writer(WsWriterSetting::by_server());
    // Socket starts empty so writev writes >0 bytes before filling send buffer and timing out!
    auto r1 = co_await w1.send_binary(std::string(4 * 1024 * 1024, 'P'))
        .timeout(std::chrono::milliseconds(40));
    auto w2 = conn.get_writer(WsWriterSetting::by_server());
    auto r2 = co_await w2.send_text("must-fail-poisoned");
    auto closed = co_await conn.close();
    co_return closed.has_value() &&
              !r1.has_value() && r1.error().code() == kWsTimeout &&
              !r2.has_value() && r2.error().code() == kWsSendError;
}

galay::kernel::Task<bool> check_pong_deadline(int fd)
{
    AsyncTcpSocket hsock(::GHandle{.fd = fd});
    if (!hsock.option().handle_non_block()) {
        check((co_await hsock.close()).has_value(), "hsock cleanup failed");
        co_return false;
    }
    WsConn conn(std::move(hsock), true);
    WsHeartbeatConfig hb;
    hb.ping_interval = std::chrono::milliseconds(30);
    hb.pong_timeout = std::chrono::milliseconds(60);
    hb.auto_reply_pong = true;
    hb.close_on_timeout = false;

    std::string msg;
    WsOpcode op = WsOpcode::Close;
    const auto t0 = std::chrono::steady_clock::now();
    auto res = co_await conn.read_message_with_heartbeat(msg, op, hb);
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    auto closed = co_await conn.close();
    co_return closed.has_value() &&
              res.has_value() && !res->has_value() &&
              res->error().code() == kWsTimeout &&
              elapsed_ms < 220;
}

galay::kernel::Task<bool> check_session_writer_reuse(int fd)
{
    AsyncTcpSocket ssock(::GHandle{.fd = fd});
    if (!ssock.option().handle_non_block()) {
        check((co_await ssock.close()).has_value(), "ssock cleanup failed");
        co_return false;
    }
    WsSession session(ssock, *WsUrl::parse("ws://127.0.0.1:8080/ws"), WsWriterSetting::by_client());
    session.m_upgraded = true;
    std::string msg;
    WsOpcode op = WsOpcode::Close;
    WsHeartbeatConfig hb;
    hb.ping_interval = std::chrono::milliseconds(500);
    hb.pong_timeout = std::chrono::milliseconds(500);
    hb.auto_reply_pong = true;
    auto res = co_await session.read_message_with_heartbeat(msg, op, hb);
    const uint64_t sends_on_member_writer =
        session.get_writer().m_operation_counters.send_awaitables_started;
    auto closed = co_await ssock.close();
    co_return closed.has_value() &&
              res.has_value() && *res &&
              op == WsOpcode::Text && msg == "hb-done" &&
              sends_on_member_writer == 1;
}

galay::kernel::Task<void> suspend_direct_tcp_send(WsWriter* writer, std::string payload)
{
    (void)co_await writer->send_binary(std::move(payload));
}

galay::kernel::Task<void> suspend_direct_timed_tcp_send(WsWriter* writer, std::string payload)
{
    (void)co_await writer->send_binary(std::move(payload))
        .timeout(std::chrono::milliseconds(5000));
}

// Note: execute_send returns Task<std::expected<bool, WsError>> directly so we can destroy its frame mid-flight.

bool start_and_suspend_task_inline(galay::kernel::Task<void>& task)
{
    auto* state = galay::kernel::detail::TaskAccess::task_ref(task).state();
    if (state == nullptr || !state->m_handle) {
        return false;
    }
    state->m_scheduler = galay::kernel::detail::current_scheduler();
    state->m_handle.resume();
    return state->m_handle != nullptr;
}

void destroy_suspended_task_inline(galay::kernel::Task<void>& task)
{
    auto* state = galay::kernel::detail::TaskAccess::task_ref(task).state();
    if (state != nullptr && state->m_handle) {
        auto h = state->m_handle;
        state->m_handle = nullptr;
        h.destroy();
    }
}

galay::kernel::Task<bool> check_cancelled_tcp_send_deregistration(int fd)
{
    AsyncTcpSocket sock(::GHandle{.fd = fd});
    if (!sock.option().handle_non_block()) {
        (void)co_await sock.close();
        co_return false;
    }

    std::string filler(1024, 'F');
    for (int i = 0; i < 4096; ++i) {
        const ssize_t n = ::send(fd, filler.data(), filler.size(), MSG_DONTWAIT);
        if (n <= 0) {
            break;
        }
    }

    WsWriter writer(WsWriterSetting::by_server(), sock);
    auto* ctrl = sock.controller();
    auto write_slot_active = [ctrl]() noexcept {
        return ctrl->m_sequence_owner[galay::kernel::IOController::WRITE] != nullptr ||
               ctrl->m_awaitable[galay::kernel::IOController::WRITE] != nullptr;
    };
    bool ok = true;

    // 1. DirectState mid-flight cancel
    {
        auto task = suspend_direct_tcp_send(&writer, std::string(65536, 'A'));
        if (!start_and_suspend_task_inline(task) || !write_slot_active()) {
            std::cerr << "[T7] DirectState did not suspend on WRITE\n";
            ok = false;
        }
        destroy_suspended_task_inline(task);
    }
    if (write_slot_active()) {
        std::cerr << "[T7] DirectState cancel left WRITE slot set\n";
        ok = false;
    }

    // 2. DirectTimedState mid-flight cancel
    if (ok) {
        WsWriter writer2(WsWriterSetting::by_server(), sock);
        auto task = suspend_direct_timed_tcp_send(&writer2, std::string(65536, 'B'));
        if (!start_and_suspend_task_inline(task) || !write_slot_active()) {
            std::cerr << "[T7] DirectTimedState did not suspend on WRITE\n";
            ok = false;
        }
        destroy_suspended_task_inline(task);
    }
    if (write_slot_active()) {
        std::cerr << "[T7] DirectTimedState cancel left WRITE slot set\n";
        ok = false;
    }

    // 3. execute_send (contended Task) mid-flight cancel
    if (ok) {
        auto shared_mutex = std::make_shared<galay::kernel::AsyncMutex>();
        WsWriter writer3(WsWriterSetting::by_server(), sock, shared_mutex);
        auto exec_task = writer3.execute_send(
            WsWriter::ClaimedSlotLease{},
            WsWriter::DeferredSendPayload(WsFrame(WsOpcode::Binary, std::string(65536, 'C'), true)),
            std::nullopt);
        auto* state = galay::kernel::detail::TaskAccess::task_ref(exec_task).state();
        if (state == nullptr || !state->m_handle) {
            std::cerr << "[T7] execute_send invalid state\n";
            ok = false;
        } else {
            state->m_scheduler = galay::kernel::detail::current_scheduler();
            state->m_handle.resume();
            if (state->m_handle == nullptr || !write_slot_active()) {
                std::cerr << "[T7] execute_send did not park on WRITE\n";
                ok = false;
            }
            if (state->m_handle) {
                auto h = state->m_handle;
                state->m_handle = nullptr;
                h.destroy();
            }
        }
    }
    if (write_slot_active()) {
        std::cerr << "[T7] execute_send cancel left WRITE slot set\n";
        ok = false;
    }

    auto closed = co_await sock.close();
    co_return ok && closed.has_value();
}

} // namespace

int main()
{
#ifdef GALAY_SSL_FEATURE_ENABLED
    {
        galay::ssl::SslSocket socket(nullptr);
        auto url = WsUrl::parse("wss://localhost/ws");
        check(url.has_value(), "invalid WSS test URL");
        WssSession session(socket, *url, WsWriterSetting::by_client(), 256);
        auto upgrader = session.upgrade();
        galay::websocket::detail::WsSessionSslUpgradeMachine<
            galay::ssl::SslSocket, galay::utils::RingBufferBackendStrategy::Vector> machine(&upgrader);
        auto send_act = machine.advance();
        check(send_act.signal == galay::ssl::SslMachineSignal::kSend && send_act.write_length > 0,
              "initial TLS upgrade send");
        machine.on_send(send_act.write_length);
        auto recv1 = machine.advance();
        check(recv1.signal == galay::ssl::SslMachineSignal::kRecv && recv1.read_length > 16,
              "initial TLS window");
        std::memcpy(recv1.read_buffer, "HTTP/1.1 101 ", 13);
        machine.on_recv(13);
        auto recv2 = machine.advance();
        const auto writable_iovs = galay::kernel::borrow_write_iovecs(session.m_ring_buffer);
        check(recv2.signal == galay::ssl::SslMachineSignal::kRecv &&
                  !writable_iovs.empty() &&
                  recv2.read_buffer == static_cast<char*>(writable_iovs[0].iov_base) &&
                  recv2.read_length == writable_iovs[0].iov_len,
              "a second TLS read must fit the writable part of the ring");
    }
#endif
    test_frame_length_encoding_boundaries();
    test_close_frame_validation();
    test_fragmented_text_validates_whole_utf8();
    test_echo_zero_copy_honors_reader_limits();
    test_upgrade_key_must_decode_to16_bytes();
    test_unaligned_mask_round_trip();
    test_heartbeat_ping_pong_and_timeout();
    test_heartbeat_fragmented_message_and_concurrent_writes();
    test_writer_lock_handoff_no_message_drop();
    test_echo_zero_copy_wrapped_header_and_gates();
    test_echo_interleaved_ping_during_fragmentation();
    test_multi_read_frame_limits_and_standalone_reader_lifetime();
    test_session_upgrade_teardown_and_writer_slot_lifecycle();

    // R1-34: get_frame() RFC 6455 fragmentation across Text & Binary + outbound Close validation
    {
        WsRingBuffer ring(1024);
        WsReaderSetting setting;
        auto progress = std::make_shared<galay::websocket::detail::WsFragmentProgress>();

        // 1) Stray Continuation without active fragmented message -> kWsProtocolError
        const std::string stray_cont = encode_masked_frame(WsOpcode::Continuation, "stray", true);
        check(ring.try_write_batch(stray_cont.data(), stray_cont.size()) == stray_cont.size(),
              "seed stray continuation failed");
        WsFrame f_out;
        {
            galay::websocket::detail::WsFrameReadState st(ring, setting, f_out, true, progress);
            check(st.parse_from_buffer(), "stray continuation must fail immediately");
            auto res = st.take_result();
            check(!res.has_value() && res.error().code() == kWsProtocolError,
                  "stray continuation in get_frame() must report kWsProtocolError");
        }

        // 2) Binary(fin=0) followed by interleaved Text(fin=1) -> kWsProtocolError
        const std::string bin_frag = encode_masked_frame(WsOpcode::Binary, "bin-part1", false) +
                                     encode_masked_frame(WsOpcode::Text, "interleaved-text", true);
        check(ring.try_write_batch(bin_frag.data(), bin_frag.size()) == bin_frag.size(),
              "seed binary fragmentation failed");
        {
            galay::websocket::detail::WsFrameReadState st1(ring, setting, f_out, true, progress);
            check(st1.parse_from_buffer() && st1.take_result().value_or(false),
                  "first Binary(fin=0) frame must parse");
            galay::websocket::detail::WsFrameReadState st2(ring, setting, f_out, true, progress);
            check(st2.parse_from_buffer(), "interleaved Text during Binary(fin=0) must fail");
            auto res2 = st2.take_result();
            check(!res2.has_value() && res2.error().code() == kWsProtocolError,
                  "interleaved Text during Binary(fin=0) must report kWsProtocolError");
        }

        // 3) Text(fin=0) -> interleaved Close(fin=1) -> interleaved Text(fin=1) must NOT reset fragmentation state
        progress->reset();
        const std::string close_interleaved =
            encode_masked_frame(WsOpcode::Text, "txt-part1", false) +
            encode_masked_frame(WsOpcode::Close, "", true) +
            encode_masked_frame(WsOpcode::Text, "bad-after-close", true);
        check(ring.try_write_batch(close_interleaved.data(), close_interleaved.size()) ==
                  close_interleaved.size(),
              "seed close-interleaved sequence failed");
        {
            galay::websocket::detail::WsFrameReadState s1(ring, setting, f_out, true, progress);
            check(s1.parse_from_buffer() && s1.take_result().value_or(false), "txt-part1 ok");
            galay::websocket::detail::WsFrameReadState s2(ring, setting, f_out, true, progress);
            check(s2.parse_from_buffer() && s2.take_result().value_or(false) &&
                      f_out.header.opcode == WsOpcode::Close,
                  "interleaved Close control frame ok");
            galay::websocket::detail::WsFrameReadState s3(ring, setting, f_out, true, progress);
            check(s3.parse_from_buffer(), "Text after interleaved Close must still fail");
            auto r3 = s3.take_result();
            check(!r3.has_value() && r3.error().code() == kWsProtocolError,
                  "interleaved Close must not reset active get_frame() fragmentation");
        }

        // 4) Outbound send_close / send_frame(Close) rejects 1005/1006/1015 and invalid UTF-8 reason
        AsyncTcpSocket dummy_sock;
        WsWriter out_writer(WsWriterSetting::by_server(), dummy_sock);
        for (WsCloseCode bad : {WsCloseCode::NoStatusReceived, WsCloseCode::AbnormalClosure, WsCloseCode::TlsHandshake}) {
            auto op_a = out_writer.send_close(bad, "bad");
            auto op_b = out_writer.send_close(bad, std::string_view("bad"));
            check(op_a.await_ready() && op_b.await_ready(),
                  "forbidden outbound close code must fail immediately");
        }
        auto bad_utf8_close = out_writer.send_close(WsCloseCode::Normal, std::string("\xFF\xFE", 2));
        WsFrame one_byte_close(WsOpcode::Close, std::string("X"), true);
        auto bad_len_close = out_writer.send_frame(one_byte_close);
        check(bad_utf8_close.await_ready() && bad_len_close.await_ready(),
              "invalid UTF-8 reason and 1-byte outbound close must fail immediately");
    }

    // R1-33: Live mid-frame TCP send timeout (m_sent_bytes > 0) must poison write stream
    {
        int pfds[2]{-1, -1};
        check(::socketpair(AF_UNIX, SOCK_STREAM, 0, pfds) == 0, "poison socketpair failed");
        int sndbuf = 4096;
        (void)::setsockopt(pfds[0], SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
        int rcvbuf = 4096;
        (void)::setsockopt(pfds[1], SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

        galay::kernel::Runtime prt = galay::kernel::RuntimeBuilder()
            .io_scheduler_count(1)
            .parallel_scheduler_count(0)
            .build();
        check(prt.start().has_value(), "poison runtime start failed");

        bool poison_ok = false;
        auto pjoin = prt.spawn_io(check_poisoned_writer(pfds[0]));
        if (pjoin) {
            auto j = pjoin->join();
            poison_ok = j.has_value() && *j;
        }
        prt.stop();
        ::close(pfds[1]);
        check(poison_ok, "mid-frame write timeout must poison WsConn write stream");
    }

    // R1-53: Monotonic pong_deadline in read_message_with_heartbeat when peer trickles incoming Ping frames
    {
        int hfds[2]{-1, -1};
        check(::socketpair(AF_UNIX, SOCK_STREAM, 0, hfds) == 0, "heartbeat trickle socketpair failed");
#ifdef SO_NOSIGPIPE
        int one = 1;
        (void)::setsockopt(hfds[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        std::atomic<bool> stop_peer{false};
        std::thread peer([&] {
            std::string pending;
            WsFrame ping_from_srv;
            if (!read_unmasked_frame(hfds[1], pending, ping_from_srv) ||
                ping_from_srv.header.opcode != WsOpcode::Ping) {
                return;
            }
            int send_flags = 0;
#ifdef MSG_NOSIGNAL
            send_flags |= MSG_NOSIGNAL;
#endif
            // Trickle incoming Ping frames every 15ms without ever replying Pong!
            for (int i = 0; i < 10 && !stop_peer.load(std::memory_order_acquire); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
                if (stop_peer.load(std::memory_order_acquire)) {
                    break;
                }
                const std::string p = encode_masked_frame(WsOpcode::Ping, "trickle");
                if (::send(hfds[1], p.data(), p.size(), send_flags) <= 0) {
                    break;
                }
            }
        });

        galay::kernel::Runtime hrt = galay::kernel::RuntimeBuilder()
            .io_scheduler_count(1)
            .parallel_scheduler_count(0)
            .build();
        check(hrt.start().has_value(), "heartbeat trickle runtime start failed");

        bool deadline_fired = false;
        auto hjoin = hrt.spawn_io(check_pong_deadline(hfds[0]));
        if (hjoin) {
            auto j = hjoin->join();
            deadline_fired = j.has_value() && *j;
        }
        stop_peer.store(true, std::memory_order_release);
        hrt.stop();
        peer.join();
        ::close(hfds[1]);
        check(deadline_fired, "incoming Ping trickle must not reset monotonic pong_deadline");
    }

    // R1-68 & R1-103: Dead WsWriterSetting knobs deleted, string_view generate_accept_key, and WsSession heartbeat writer reuse
    static_assert(![]<typename T = WsWriterSetting> {
        return requires(T s) { s.max_frame_size; } || requires(T s) { s.auto_fragment; };
    }());
    {
        const std::string_view padded_key = "prefix:dGhlIHNhbXBsZSBub25jZQ==:suffix";
        const std::string_view sliced_key = padded_key.substr(7, 24);
        check(WsUpgrade::generate_accept_key(sliced_key) == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=",
              "WsUpgrade::generate_accept_key must accept non-null-terminated string_view slice");
    }
    {
        int sfds[2]{-1, -1};
        check(::socketpair(AF_UNIX, SOCK_STREAM, 0, sfds) == 0, "socketpair session heartbeat failed");
        std::thread srv_peer([peer_fd = sfds[1]] {
            const std::string ping_wire = WsFrameParser::to_bytes(WsFrameParser::create_ping_frame("hb-ping"), false);
            const std::string text_wire = WsFrameParser::to_bytes(WsFrameParser::create_text_frame("hb-done"), false);
            send_all_fd(peer_fd, ping_wire + text_wire);
            char drain[256];
            (void)::recv(peer_fd, drain, sizeof(drain), 0);
        });

        galay::kernel::Runtime srt = galay::kernel::RuntimeBuilder()
            .io_scheduler_count(1)
            .parallel_scheduler_count(0)
            .build();
        check(srt.start().has_value(), "session heartbeat runtime start failed");

        bool reused_writer_ok = false;
        auto sjoin = srt.spawn_io(check_session_writer_reuse(sfds[0]));
        if (sjoin) {
            auto j = sjoin->join();
            reused_writer_ok = j.has_value() && *j;
        }
        srt.stop();
        srv_peer.join();
        ::close(sfds[1]);
        check(reused_writer_ok, "WsSession::read_message_with_heartbeat must reuse member m_writer");
    }

    // WS-BUG-08: WsFrameBuilder::build_move() resets internal frame & fill_ws_random_bytes non-constant
    {
        WsFrameBuilder builder;
        builder.binary("payload-to-move", false);
        WsFrame moved = builder.build_move();
        check(moved.header.opcode == WsOpcode::Binary && !moved.header.fin &&
                  moved.payload == "payload-to-move" &&
                  moved.header.payload_length == moved.payload.size(),
              "build_move() returned frame mismatch");

        WsFrame reset_frame = builder.build();
        check(reset_frame.payload.empty() &&
                  reset_frame.header.payload_length == 0 &&
                  reset_frame.header.fin &&
                  reset_frame.header.opcode == WsOpcode::Text &&
                  !reset_frame.header.mask,
              "WsFrameBuilder::build_move() must reset internal frame to clean default state");

        std::array<uint8_t, 32> r1{};
        std::array<uint8_t, 32> r2{};
        fill_ws_random_bytes(r1.data(), r1.size());
        fill_ws_random_bytes(r2.data(), r2.size());
        bool all_a5 = true;
        for (uint8_t b : r1) {
            if (b != 0xA5) {
                all_a5 = false;
                break;
            }
        }
        check(!all_a5 && r1 != r2, "fill_ws_random_bytes must produce non-constant, non-repeating bytes");
    }

    // WS-BUG-03: Mid-flight TCP send cancellation deregisters Poller/io_uring write slot
    {
        int cfds[2]{-1, -1};
        check(::socketpair(AF_UNIX, SOCK_STREAM, 0, cfds) == 0, "cancel socketpair failed");
        int buf_sz = 4096;
        (void)::setsockopt(cfds[0], SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
        (void)::setsockopt(cfds[1], SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));

        galay::kernel::Runtime crt = galay::kernel::RuntimeBuilder()
            .io_scheduler_count(1)
            .parallel_scheduler_count(0)
            .build();
        check(crt.start().has_value(), "cancel runtime start failed");

        bool cancel_ok = false;
        auto cjoin = crt.spawn_io(check_cancelled_tcp_send_deregistration(cfds[0]));
        if (cjoin) {
            auto j = cjoin->join();
            cancel_ok = j.has_value() && *j;
        }
        crt.stop();
        ::close(cfds[1]);
        check(cancel_ok, "WS-BUG-03: mid-flight TCP send cancellation failed to clear write registration");
    }

    std::cout << "T7-WsProtocolBoundaries PASS\n";
    return 0;
}
