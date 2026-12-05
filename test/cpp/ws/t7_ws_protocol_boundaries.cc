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
#include <galay/cpp/galay-kernel/core/runtime.h>

#define private public
#include <galay/cpp/galay-ws/kernel/ws_conn.h>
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
    (void)multi_proto.header().header_pairs().add_header_pair("Sec-WebSocket-Protocol", "graphql-ws, chat, json");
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
            (void)co_await sock.close();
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
            (void)co_await conn.close();
            co_return false;
        }

        auto r2 = co_await conn.read_message_with_heartbeat(msg, op, hb);
        if (!r2 || !*r2 || !**r2 || op != WsOpcode::Text || msg != "kept-alive") {
            (void)co_await conn.close();
            co_return false;
        }

        auto r3 = co_await conn.read_message_with_heartbeat(msg, op, hb);
        const bool timed_out = r3.has_value() && !r3->has_value() && r3->error().code() == kWsTimeout;
        (void)co_await conn.close();
        co_return timed_out;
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

    std::cout << "T7-WsProtocolBoundaries PASS\n";
    return 0;
}
