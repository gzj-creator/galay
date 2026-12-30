#include "../common/test_socket.h"
/**
 * @file t95_h2_protocol_security_regressions.cc
 * @brief Regression suite for HTTP/2 RFC 9113 frame/stream validation, Continuation ordering,
 *        and H2cServer/H2cClient Upgrade: h2c (Stream 1 + Stream 3), 0-RTT Prior-Knowledge,
 *        and HTTP/1.1 fallback body restore.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <filesystem>
#include <fstream>
#include <galay/cpp/galay-http2/builder/http2_frame_builder.h>
#include <galay/cpp/galay-http2/server/h2_static_file.h>
#include <galay/cpp/galay-http2/protoc/http2_hpack.h>
#include <galay/cpp/galay-kernel/async/async_dns.h>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-http/server/http_server.h>
#include <galay/cpp/galay-http/plugin/common/defn.h>
#include <galay/cpp/galay-http/builder/http_builder.h>
#ifdef GALAY_SSL_FEATURE_ENABLED
#include <galay/cpp/galay-ssl/async/ssl_await.h>
#include <galay/cpp/galay-ssl/async/ssl_socket.h>
#include <galay/cpp/galay-ssl/ssl/ssl_context.h>
#endif
#define protected public
#define private public
#include <galay/cpp/galay-http2/kernel/stream_manager.h>
#include <galay/cpp/galay-http2/client/h2c_client.h>
#ifdef GALAY_SSL_FEATURE_ENABLED
#include <galay/cpp/galay-http2/client/h2_client.h>
#endif
#include <galay/cpp/galay-http2/server/http2_server.h>
#undef private
#undef protected

using namespace galay::http2;
using namespace galay::async;
using namespace galay::kernel;

namespace {

void require(bool cond, std::string_view msg)
{
    if (!cond) {
        std::cerr << "[T95] FAIL: " << msg << "\n";
        std::exit(1);
    }
}

std::string raw_frame(Http2FrameType type, uint8_t flags, uint32_t stream_id, std::string_view payload)
{
    std::string out(kHttp2FrameHeaderLength + payload.size(), '\0');
    Http2FrameHeader hdr;
    hdr.length = static_cast<uint32_t>(payload.size());
    hdr.type = type;
    hdr.flags = flags;
    hdr.stream_id = stream_id;
    hdr.serialize(reinterpret_cast<uint8_t*>(out.data()));
    if (!payload.empty()) {
        std::memcpy(out.data() + kHttp2FrameHeaderLength, payload.data(), payload.size());
    }
    return out;
}

template<typename Client, typename CloseTask>
void check_reconnect_during_shutdown(Runtime& runtime, Client& client, CloseTask close)
{
    auto* conn = client.m_conn.get();
    conn->init_stream_manager();
    auto* manager = conn->stream_manager();
    // The reader has stopped, but the last loop has not signalled completion yet.
    manager->m_started = true;
    auto closing = runtime.spawn_io(std::move(close));
    require(closing.has_value(), "could not schedule client shutdown");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!manager->m_shutdown_waiter.is_waiting() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    require(manager->m_shutdown_waiter.is_waiting(), "client shutdown did not suspend");
    auto reconnect = runtime.block_on_io(client.connect("127.0.0.1", 0));
    require(reconnect && !*reconnect && client.m_conn.get() == conn && client.m_host.empty(),
            "reconnect replaced transport during shutdown");
    require(manager->m_shutdown_waiter.notify(), "could not finish manager shutdown");
    auto closed = closing->join();
    require(closed && *closed && **closed && !client.m_conn, "client shutdown did not complete");

    // The caller can reuse its host string before the lazy reconnect task starts.
    std::string host = "127.0.0.1";
    auto pending = client.connect(host, 0);
    host = "127.0.0.2";
    auto refused = runtime.block_on_io(std::move(pending));
    require(refused && !*refused && client.m_host == "127.0.0.1",
            "delayed reconnect borrowed the caller's host string");
}

void test_reconnect_during_shutdown()
{
    auto runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    require(runtime.start().has_value(), "runtime start failed");
    H2cClient cleartext;
    cleartext.m_conn = std::make_unique<Http2Conn>(AsyncTcpSocket(IPType::IPV4));
    cleartext.m_upgraded = true;
    check_reconnect_during_shutdown(runtime, cleartext, cleartext.shutdown());
#ifdef GALAY_SSL_FEATURE_ENABLED
    H2Client tls(H2ClientBuilder().verify_peer(false).build());
    tls.m_conn = std::make_unique<Http2ConnImpl<galay::ssl::SslSocket>>(
        galay::ssl::SslSocket(&tls.m_ssl_ctx));
    tls.m_connected = true;
    check_reconnect_during_shutdown(runtime, tls, tls.close());
#endif
    runtime.stop();
}

template<typename SocketType>
Task<void> check_idle_send_release(Http2StreamManagerImpl<SocketType>& manager)
{
    // A PING ACK keeps the connection open without provoking another write.
    std::array<char, kHttp2FrameHeaderLength> header{};
    Http2FrameHeader{.length = 8, .type = Http2FrameType::Ping, .flags = Http2FrameFlags::kAck}
        .serialize(reinterpret_cast<uint8_t*>(header.data()));
    auto payload = std::make_shared<const std::string>("idleping");
    auto waiter = std::make_shared<Http2OutgoingFrame::Waiter>();
    std::weak_ptr<const std::string> payload_ref = payload;
    std::weak_ptr<Http2OutgoingFrame::Waiter> waiter_ref = waiter;
    manager.enqueue_outgoing_item(
        Http2OutgoingFrame::segmented_shared(header, std::move(payload), waiter));
    auto sent = co_await waiter->wait().timeout(std::chrono::seconds(2));
    require(sent.has_value(), "PING ACK write failed");
    waiter.reset();
    require(payload_ref.expired(), "idle writer retained the completed batch payload");
    require(waiter_ref.expired(), "idle writer retained the completed batch waiter");
}

bool has_goaway_with_code(Http2StreamManager& mgr, Http2ErrorCode expected)
{
    for (const auto& act : mgr.m_pending_actions) {
        if (act.type == PendingAction::Type::SendGoaway && act.error_code == expected) {
            return true;
        }
    }
    while (auto item = mgr.m_send_channel.try_recv()) {
        const std::string bytes = item->flatten();
        if (bytes.size() >= kHttp2FrameHeaderLength) {
            auto hdr = Http2FrameHeader::deserialize(reinterpret_cast<const uint8_t*>(bytes.data()));
            if (hdr.type == Http2FrameType::GoAway) {
                auto parsed = Http2FrameParser::parse_frame(
                    reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
                if (parsed && *parsed && (*parsed)->as_go_away()->error_code() == expected) {
                    return true;
                }
            }
        }
    }
    return false;
}

uint16_t pick_port()
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    (void)::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return 0;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        ::close(fd);
        return 0;
    }
    const uint16_t p = ntohs(addr.sin_port);
    ::close(fd);
    return p;
}

void test_rfc9113_frame_and_continuation_guards()
{
    // 1. Inbound frame exceeding local max_frame_size -> kFrameSizeError
    {
        AsyncTcpSocket sock(GHandle{-1});
        Http2Conn conn(std::move(sock));
        std::string oversized_payload(conn.local_settings().max_frame_size + 1, 'x');
        const std::string bytes = raw_frame(Http2FrameType::Data, 0, 1, oversized_payload);
        conn.feed_data(bytes.data(), bytes.size());
        auto parsed = conn.parse_buffered_frames(4);
        require(!parsed.has_value() && parsed.error() == Http2ErrorCode::kFrameSizeError,
                "oversized inbound frame must fail with kFrameSizeError");
    }

    // 2. Unexpected CONTINUATION when not expecting continuation -> ProtocolError GOAWAY
    {
        AsyncTcpSocket sock(GHandle{-1});
        Http2Conn conn(std::move(sock));
        Http2StreamManager mgr(conn);

        const std::string cont = raw_frame(Http2FrameType::Continuation, Http2FrameFlags::kEndHeaders, 1, "x");
        conn.feed_data(cont.data(), cont.size());
        auto parsed = conn.parse_buffered_frames(4);
        if (!parsed.has_value()) {
            require(parsed.error() == Http2ErrorCode::kProtocolError,
                    "unexpected CONTINUATION must fail with kProtocolError");
        } else {
            const bool ok = mgr.process_parsed_frame_batch(*parsed);
            require(!ok || has_goaway_with_code(mgr, Http2ErrorCode::kProtocolError),
                    "unexpected CONTINUATION must trigger ProtocolError GOAWAY");
        }
    }

    // 3. Unknown frame type interleaved during CONTINUATION sequence -> ProtocolError
    {
        AsyncTcpSocket sock(GHandle{-1});
        Http2Conn conn(std::move(sock));
        Http2StreamManager mgr(conn);

        HpackEncoder enc;
        std::vector<Http2HeaderField> req_hdrs{
            {":method", "GET"}, {":scheme", "http"}, {":authority", "localhost"}, {":path", "/"}};
        const std::string block = enc.encode(req_hdrs);
        std::string seq = raw_frame(Http2FrameType::Headers, 0 /* no END_HEADERS */, 1, block);
        seq += raw_frame(static_cast<Http2FrameType>(0xFE), 0, 1, "ext");

        conn.feed_data(seq.data(), seq.size());
        auto parsed = conn.parse_buffered_frames(4);
        if (!parsed.has_value()) {
            require(parsed.error() == Http2ErrorCode::kProtocolError,
                    "unknown frame during CONTINUATION sequence must fail with kProtocolError");
        } else {
            const bool ok = mgr.process_parsed_frame_batch(*parsed);
            require(!ok || has_goaway_with_code(mgr, Http2ErrorCode::kProtocolError),
                    "unknown frame during CONTINUATION sequence must trigger ProtocolError GOAWAY");
        }
    }

    // 4. Client even stream ID (2) & WINDOW_UPDATE on idle stream -> ProtocolError GOAWAY
    {
        AsyncTcpSocket sock(GHandle{-1});
        Http2Conn conn(std::move(sock));
        Http2StreamManager mgr(conn);

        HpackEncoder enc;
        const std::string block = enc.encode({
            {":method", "GET"}, {":scheme", "http"}, {":authority", "localhost"}, {":path", "/"}});
        const std::string even_hdr = raw_frame(
            Http2FrameType::Headers, Http2FrameFlags::kEndHeaders | Http2FrameFlags::kEndStream, 2, block);
        conn.feed_data(even_hdr.data(), even_hdr.size());
        auto parsed = conn.parse_buffered_frames(4);
        require(parsed.has_value(), "even stream headers frame syntax is valid");
        (void)mgr.process_parsed_frame_batch(*parsed);
        require(has_goaway_with_code(mgr, Http2ErrorCode::kProtocolError),
                "client even stream ID must trigger ProtocolError GOAWAY");
    }
    {
        AsyncTcpSocket sock(GHandle{-1});
        Http2Conn conn(std::move(sock));
        Http2StreamManager mgr(conn);

        Http2WindowUpdateFrame wu;
        wu.header().stream_id = 99; // idle stream (> last_peer_stream_id == 0)
        wu.set_window_size_increment(1024);
        const std::string bytes = wu.serialize();
        conn.feed_data(bytes.data(), bytes.size());
        auto parsed = conn.parse_buffered_frames(4);
        require(parsed.has_value(), "WINDOW_UPDATE frame syntax is valid");
        (void)mgr.process_parsed_frame_batch(*parsed);
        require(has_goaway_with_code(mgr, Http2ErrorCode::kProtocolError),
                "WINDOW_UPDATE on idle stream must trigger ProtocolError GOAWAY");
    }

    // 5. R1-27: Wire-parsed stream-level WINDOW_UPDATE(stream_id > 0, increment == 0) must emit RST_STREAM
    //    without killing multiplexed streams, while stream_id == 0 with increment == 0 remains connection GOAWAY
    {
        AsyncTcpSocket sock(GHandle{-1});
        Http2Conn conn(std::move(sock));
        Http2StreamManager mgr(conn);

        HpackEncoder enc;
        const std::string hdr1 = enc.encode({
            {":method", "POST"}, {":scheme", "http"}, {":authority", "localhost"}, {":path", "/s1"}});
        const std::string hdr3 = enc.encode({
            {":method", "POST"}, {":scheme", "http"}, {":authority", "localhost"}, {":path", "/s3"}});
        const std::string zero_inc_payload("\0\0\0\0", 4);

        const std::string wire =
            raw_frame(Http2FrameType::Headers, Http2FrameFlags::kEndHeaders, 1, hdr1) +
            raw_frame(Http2FrameType::Headers, Http2FrameFlags::kEndHeaders, 3, hdr3) +
            raw_frame(Http2FrameType::WindowUpdate, 0, 1, zero_inc_payload);
        conn.feed_data(wire.data(), wire.size());

        auto parsed = conn.parse_buffered_frames(8);
        require(parsed.has_value() && parsed->size() == 3,
                "R1-27: raw parser must allow stream-level WINDOW_UPDATE(increment=0) through to StreamManager");
        const bool keep_running = mgr.process_parsed_frame_batch(*parsed);
        mgr.process_pending_actions();
        mgr.drain_retired_streams();

        require(keep_running && !mgr.m_fatal_connection_error,
                "R1-27: stream-level WINDOW_UPDATE(increment=0) must NOT kill connection");
        require(conn.get_stream(1) == nullptr && conn.get_stream(3) != nullptr &&
                    conn.get_stream(3)->state() == Http2StreamState::Open,
                "R1-27: stream 1 must be retired while multiplexed stream 3 stays Open");

        bool saw_rst_s1 = false;
        bool saw_goaway = false;
        while (auto item = mgr.m_send_channel.try_recv()) {
            const std::string out = item->flatten();
            const auto fh = Http2FrameHeader::deserialize(reinterpret_cast<const uint8_t*>(out.data()));
            if (fh.type == Http2FrameType::RstStream && fh.stream_id == 1) {
                auto f = Http2FrameParser::parse_frame(reinterpret_cast<const uint8_t*>(out.data()), out.size());
                if (f && *f && (*f)->as_rst_stream()->error_code() == Http2ErrorCode::kProtocolError) {
                    saw_rst_s1 = true;
                }
            } else if (fh.type == Http2FrameType::GoAway) {
                saw_goaway = true;
            }
        }
        require(saw_rst_s1 && !saw_goaway,
                "R1-27: stream-level WINDOW_UPDATE(increment=0) must emit RST_STREAM(PROTOCOL_ERROR) and no GOAWAY");

        // Closed stream 1 receiving another zero WINDOW_UPDATE must also emit RST_STREAM(PROTOCOL_ERROR), not GOAWAY
        const std::string closed_wu = raw_frame(Http2FrameType::WindowUpdate, 0, 1, zero_inc_payload);
        conn.feed_data(closed_wu.data(), closed_wu.size());
        auto parsed_closed = conn.parse_buffered_frame_views(4);
        require(parsed_closed.has_value() && parsed_closed->size() == 1,
                "R1-27: frame view batch must parse closed-stream zero WINDOW_UPDATE");
        require(mgr.process_server_frame_view_batch(*parsed_closed) && !mgr.m_fatal_connection_error,
                "R1-27: frame view dispatch of stream-level zero WINDOW_UPDATE must not trigger GOAWAY");
        mgr.process_pending_actions();

        // Connection-level WINDOW_UPDATE(stream_id == 0, increment == 0) must still fail raw parsing with kProtocolError
        const std::string conn_zero_wu = raw_frame(Http2FrameType::WindowUpdate, 0, 0, zero_inc_payload);
        auto conn_parsed = Http2FrameParser::parse_frame(
            reinterpret_cast<const uint8_t*>(conn_zero_wu.data()), conn_zero_wu.size());
        require(!conn_parsed.has_value() && conn_parsed.error() == Http2ErrorCode::kProtocolError,
                "R1-27: connection-level WINDOW_UPDATE(stream_id=0, increment=0) must fail with kProtocolError");
    }

    // 6. R1-30: Valid HEADERS(Stream 1) followed by trailing malformed frame in same buffer must update
    //    last_peer_stream_id to 1 before GOAWAY is emitted on the trailing error
    {
        AsyncTcpSocket sock(GHandle{-1});
        Http2Conn conn(std::move(sock));
        Http2StreamManager mgr(conn);

        HpackEncoder enc;
        const std::string hdr1 = enc.encode({
            {":method", "GET"}, {":scheme", "http"}, {":authority", "localhost"}, {":path", "/ok"}});
        const std::string wire =
            raw_frame(Http2FrameType::Headers,
                      Http2FrameFlags::kEndHeaders | Http2FrameFlags::kEndStream,
                      1,
                      hdr1) +
            raw_frame(Http2FrameType::Continuation, Http2FrameFlags::kEndHeaders, 1, "x");
        conn.feed_data(wire.data(), wire.size());

        auto batch1 = conn.parse_buffered_frames(8);
        require(batch1.has_value() && batch1->size() == 1,
                "R1-30: first batch parse must return valid Stream 1 HEADERS before stray CONTINUATION");
        require(mgr.process_parsed_frame_batch(*batch1) && conn.last_peer_stream_id() == 1,
                "R1-30: Stream 1 must be processed and advance last_peer_stream_id to 1");

        auto batch2 = conn.parse_buffered_frames(8);
        require(!batch2.has_value() && batch2.error() == Http2ErrorCode::kProtocolError,
                "R1-30: second batch parse must surface trailing stray CONTINUATION error");
        require(!mgr.should_continue_after_parse_error(batch2.error()) &&
                    conn.goaway_last_stream_id() == 1,
                "R1-30: GOAWAY must advertise last_stream_id == 1 rather than 0");
    }
}

void test_h2c_upgrade_priorknowledge_and_fallback()
{
    const uint16_t port = pick_port();
    require(port != 0, "pick_port failed");

    std::atomic<int> fallback_seen{0};
    std::string fallback_body_captured;

    H2cServer server(H2cServerBuilder<>()
        .host("127.0.0.1")
        .port(port)
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .stream_handler([](Http2Stream::ptr stream) -> Task<void> {
            auto done = co_await stream->wait_request_complete();
            if (!done) co_return;
            const std::string reply = "sid=" + std::to_string(stream->stream_id()) +
                                      ":path=" + std::string(stream->request().path);
            (void)stream->send_headers(
                Http2Headers().status(200).content_type("text/plain").content_length(reply.size()),
                false, true);
            (void)stream->send_data(reply, true);
        })
        .build_config());

    server.set_http1_fallback([&](galay::http::HttpConnImpl<AsyncTcpSocket> conn,
                                  galay::http::HttpRequestHeader) -> Task<void> {
        auto reader = conn.get_reader();
        galay::http::HttpRequest req;
        auto r = co_await reader.get_request(req);
        if (r && *r) {
            fallback_body_captured = req.body_str();
            fallback_seen.fetch_add(1, std::memory_order_release);
            auto resp = galay::http::Http1_1ResponseBuilder::ok()
                .text("fallback:" + fallback_body_captured)
                .build();
            auto writer = conn.get_writer();
            (void)co_await writer.send_response(resp);
        }
        (void)co_await conn.close();
    });

    require(server.start().has_value(), "H2cServer start failed");
    const auto ready_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!server.is_ready() && std::chrono::steady_clock::now() < ready_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    require(server.is_ready(), "H2cServer not ready");

    Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    require(rt.start().has_value(), "Runtime start failed");

    // A. Upgrade: h2c -> Stream 1 upgraded + subsequent request uses Stream 3 cleanly
    std::atomic<bool> upgrade_ok{false};
    auto j1 = rt.spawn_io([](uint16_t p, std::atomic<bool>* ok_flag) -> Task<void> {
        H2cClient client(H2cClientBuilder().build());
        auto c = co_await client.connect("localhost", p);
        if (!c || !*c) co_return;
        auto up = co_await client.upgrade("/up");
        if (!up) co_return;
        auto s3 = client.get("/after-upgrade");
        if (!s3 || s3->stream_id() != 3) co_return;
        auto done = co_await s3->wait_response_complete();
        if (done && s3->response().status == 200 &&
            s3->response().body == "sid=3:path=/after-upgrade") {
            ok_flag->store(true, std::memory_order_release);
        }
        (void)co_await client.shutdown();
    }(port, &upgrade_ok));
    if (j1) (void)j1->join();
    require(upgrade_ok.load(std::memory_order_acquire),
            "H2cClient::upgrade() must reserve Stream 1 and succeed on Stream 3");

    // B. 0-RTT Prior-Knowledge via connect("localhost", port, true) + get() on Stream 1
    std::atomic<bool> pk_ok{false};
    auto j2 = rt.spawn_io([](uint16_t p, std::atomic<bool>* ok_flag) -> Task<void> {
        H2cClient client(H2cClientBuilder().build());
        auto c = co_await client.connect("localhost", p, true);
        if (!c || !*c) co_return;
        auto s1 = client.get("/pk");
        if (!s1 || s1->stream_id() != 1) co_return;
        auto done = co_await s1->wait_response_complete();
        if (done && s1->response().status == 200 &&
            s1->response().body == "sid=1:path=/pk") {
            ok_flag->store(true, std::memory_order_release);
        }
        (void)co_await client.shutdown();
    }(port, &pk_ok));
    if (j2) (void)j2->join();
    require(pk_ok.load(std::memory_order_acquire),
            "H2cClient 0-RTT Prior-Knowledge on localhost must succeed on Stream 1");

    // C. Plain HTTP/1.1 POST with body after \r\n\r\n must restore full header+body to fallback
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(fd >= 0, "fallback client socket failed");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    (void)::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    require(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "fallback connect failed");
    const std::string h1_post =
        "POST /h1 HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Connection: close\r\n"
        "Content-Length: 11\r\n\r\n"
        "hello-world";
    require(::send(fd, h1_post.data(), h1_post.size(), 0) == static_cast<ssize_t>(h1_post.size()), "send failed");
    std::string h1_resp;
    char buf[1024];
    while (true) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        h1_resp.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);

    rt.stop();
    server.stop();

    require(fallback_seen.load(std::memory_order_acquire) == 1 &&
                fallback_body_captured == "hello-world" &&
                h1_resp.find("fallback:hello-world") != std::string::npos,
            "H2cServer HTTP/1.1 fallback must preserve body bytes received in initial read");
}

void test_p0_batch_waiter_static_canonical_range_cache_and_h2c_limit()
{
    // 1. P0-28 & P0-32: reply_data_batch(chunks, /*end_stream=*/false) must attach waiter to last chunk,
    //    and fragmented HEADERS + CONTINUATION must enqueue atomically without error.
    {
        Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        require(rt.start().has_value(), "Runtime start failed");
        auto ok = rt.block_on_io([]() -> Task<bool> {
            AsyncTcpSocket sock(GHandle{-1});
            Http2Conn conn(std::move(sock));
            conn.peer_settings().max_header_list_size = 128 * 1024;
            Http2StreamManager mgr(conn);
            auto stream = mgr.allocate_stream();
            if (!stream) {
                co_return false;
            }
            // Large header block (> 16384 max_frame_size) fragments into HEADERS + CONTINUATION
            std::vector<Http2HeaderField> big_headers{
                {":status", "200"},
                {"x-big-a", std::string(30000, 'a')},
                {"x-big-b", std::string(30000, 'b')},
            };
            stream->send_headers(big_headers, false, true);

            // Drain outbound channel: HEADERS must be immediately followed by CONTINUATION
            std::vector<Http2FrameType> frame_types;
            while (auto item = mgr.m_send_channel.try_recv()) {
                const std::string raw = item->flatten();
                size_t off = 0;
                while (off + kHttp2FrameHeaderLength <= raw.size()) {
                    auto hdr = Http2FrameHeader::deserialize(
                        reinterpret_cast<const uint8_t*>(raw.data() + off));
                    frame_types.push_back(hdr.type);
                    off += kHttp2FrameHeaderLength + hdr.length;
                }
            }
            if (frame_types.size() < 2 ||
                frame_types[0] != Http2FrameType::Headers ||
                frame_types[1] != Http2FrameType::Continuation) {
                co_return false;
            }

            // reply_data_batch with end_stream=false: draining frames notifies waiter instead of hanging!
            std::vector<std::string> chunks{"part-1", "part-2"};
            auto wait_aw = stream->reply_data_batch(chunks, false);
            while (auto item = mgr.m_send_channel.try_recv()) {
                if (item->waiter) {
                    (void)item->waiter->notify();
                }
            }
            auto waited = co_await std::move(wait_aw).timeout(std::chrono::milliseconds(200));
            co_return waited.has_value();
        }());
        rt.stop();
        require(ok.has_value() && *ok,
                "reply_data_batch(end_stream=false) waiter or HEADERS+CONTINUATION batching failed");
    }

    // 2. P0-29 & P0-30: H2StaticFileCache canonical symlink escape rejection & 206 partial-range cache bypass
    {
        const auto base_dir = std::filesystem::temp_directory_path() /
                              ("galay_h2_p0_" + std::to_string(::getpid()));
        const auto root_dir = base_dir / "www";
        const auto outside_file = base_dir / "secret.txt";
        std::error_code ec;
        std::filesystem::remove_all(base_dir, ec);
        std::filesystem::create_directories(root_dir, ec);
        {
            std::ofstream out_secret(outside_file);
            out_secret << "TOP_SECRET_OUTSIDE_ROOT";
        }
        {
            std::ofstream out_hello(root_dir / "hello.txt");
            out_hello << "0123456789ABCDEF";
        }
        std::filesystem::create_symlink(outside_file, root_dir / "escape.txt", ec);

        H2StaticFileConfig cfg;
        cfg.root = root_dir;
        cfg.small_file_threshold = 64 * 1024;
        H2StaticFileCache cache(cfg);

        // Symlink escaping root MUST return 404/403, never 200!
        H2StaticFileRequest sym_req;
        sym_req.path = "/escape.txt";
        const auto sym_lookup = cache.lookup(sym_req);
        require(sym_lookup.status != 200 && !sym_lookup.body,
                "H2StaticFileCache must reject symlink escaping static root");

        // 206 Range request must NOT mark body_cacheable or expose body_cache_slot!
        H2StaticFileRequest range_req;
        range_req.path = "/hello.txt";
        range_req.range = "bytes=0-3";
        const auto range_lookup = cache.lookup(range_req);
        require(range_lookup.status == 206 &&
                    !range_lookup.body_cacheable &&
                    range_lookup.body_cache_slot == nullptr,
                "206 Partial Content lookup must never enable body_cacheable or body_cache_slot");

        // Subsequent full 200 request on same file must still be cacheable with full 16-byte size
        H2StaticFileRequest full_req;
        full_req.path = "/hello.txt";
        const auto full_lookup = cache.lookup(full_req);
        require(full_lookup.status == 200 &&
                    full_lookup.file_size == 16 &&
                    full_lookup.body_cacheable &&
                    full_lookup.body_cache_slot != nullptr,
                "full 200 lookup after 206 range lookup must remain cacheable with full file size");

        std::filesystem::remove_all(base_dir, ec);
    }

    // 3. P0-33: H2cServer must reject Upgrade: h2c with Content-Length > 1 MiB with 413 Payload Too Large
    {
        const uint16_t port = pick_port();
        require(port != 0, "pick_port failed");
        H2cServer server(H2cServerBuilder<>()
            .host("127.0.0.1")
            .port(port)
            .io_scheduler_count(1)
            .parallel_scheduler_count(0)
            .stream_handler([](Http2Stream::ptr) -> Task<void> { co_return; })
            .build_config());
        require(server.start().has_value(), "H2cServer start failed");
        const auto ready_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!server.is_ready() && std::chrono::steady_clock::now() < ready_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        require(fd >= 0, "socket failed");
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        (void)::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        require(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "connect failed");
        const std::string huge_upgrade =
            "POST /big HTTP/1.1\r\n"
            "Host: localhost\r\n"
            "Connection: Upgrade, HTTP2-Settings\r\n"
            "Upgrade: h2c\r\n"
            "HTTP2-Settings: AAMAAABkAAQCAAAAAAIAAAAA\r\n"
            "Content-Length: 2097152\r\n\r\n";
        require(::send(fd, huge_upgrade.data(), huge_upgrade.size(), 0) ==
                    static_cast<ssize_t>(huge_upgrade.size()),
                "send huge upgrade header failed");
        char resp_buf[512]{};
        const ssize_t n = ::recv(fd, resp_buf, sizeof(resp_buf) - 1, 0);
        ::close(fd);
        server.stop();
        require(n > 0 && std::string_view(resp_buf, static_cast<size_t>(n)).find("413") != std::string_view::npos,
                "H2cServer must reject >1MiB h2c Upgrade body with 413 Payload Too Large");
    }
}

void test_p1_h2_protocol_flow_control_hpack_and_lifecycle_regressions()
{
    // 1. P1-38 & P1-39 & P1-43: Large max_frame_size RingBuffer growth, 64-bit watermark math, and move rebind
    {
        Http2Conn conn{AsyncTcpSocket(GHandle::invalid())};
        conn.init_stream_manager();
        auto s1 = conn.stream_manager()->create_stream_internal(1);
        require(s1 != nullptr, "P1-43: create_stream_internal failed");

        Http2SettingsFrame large_frame_settings;
        large_frame_settings.add_setting(Http2SettingsId::MaxFrameSize, 131072);
        require(conn.apply_local_settings(large_frame_settings) == Http2ErrorCode::kNoError,
                "P1-38: apply_local_settings(131072) failed");
        require(conn.ring_buffer().capacity() >= 131072 + kHttp2FrameHeaderLength,
                "P1-38: RingBuffer must grow to accommodate local max_frame_size > 64KB");

        // Feed a 90KB DATA frame headers+payload into the grown RingBuffer and verify buffered inspection succeeds
        const std::string big_payload(90000, 'Z');
        const std::string big_frame = raw_frame(Http2FrameType::Data, Http2FrameFlags::kEndStream, 1, big_payload);
        conn.feed_data(big_frame.data(), big_frame.size());
        auto parsed_frames = conn.parse_buffered_frames();
        require(parsed_frames.has_value() && parsed_frames->size() == 1 &&
                    (*parsed_frames)[0]->as_data()->data().size() == 90000,
                "P1-38: 90KB frame must parse cleanly when local max_frame_size=131072");

        // P1-39: target = 1431655766 previously overflowed (target * 3) in uint32_t to 2 -> watermark 0!
        conn.runtime_config().flow_control_target_window = 1431655766u;
        const auto fc_upd = conn.evaluate_recv_window_update(65535, 1024);
        require(fc_upd.conn_increment > 1000000000u,
                "P1-39: evaluate_recv_window_update must use 64-bit watermark math without uint32_t overflow");

        // P1-43: Move Http2Conn after init_stream_manager() and verify m_conn_ptr & stream pointers rebind
        Http2Conn moved_conn(std::move(conn));
        require(moved_conn.stream_manager() != nullptr &&
                    &moved_conn.stream_manager()->conn() == &moved_conn &&
                    s1->m_encoder == &moved_conn.encoder() &&
                    s1->m_decoder == &moved_conn.decoder() &&
                    s1->m_conn_send_window == &moved_conn.m_conn_send_window,
                "P1-43: moving Http2Conn must rebind StreamManager and attached stream pointers");
    }

    // 2. P1-34, P1-35, P1-36, P1-37, P1-42, P1-44: Direct StreamManager state machine regressions
    {
        Http2Conn conn{AsyncTcpSocket(GHandle::invalid())};
        conn.set_is_client(false);
        Http2SettingsFrame local_set;
        local_set.add_setting(Http2SettingsId::MaxConcurrentStreams, 1);
        require(conn.apply_local_settings(local_set) == Http2ErrorCode::kNoError, "local settings failed");
        conn.runtime_config().static_routes.push_back(H2StaticRoute{
            .path = "/static-fast",
            .response = H2StaticResponse{
                .status = 200,
                .content_type = "text/plain",
                .body = "ok",
            },
        });
        conn.init_stream_manager();
        auto* mgr = conn.stream_manager();
        mgr->prepare_for_start(false);

        // P1-42: Peer updates HEADER_TABLE_SIZE -> static response must prepend dynamic table size update!
        Http2SettingsFrame peer_set;
        peer_set.add_setting(Http2SettingsId::HeaderTableSize, 1024);
        require(conn.apply_peer_settings(peer_set) == Http2ErrorCode::kNoError, "peer settings failed");
        require(conn.encoder().has_pending_table_size_update(),
                "P1-42: encoder must have pending table size update after peer SETTINGS");

        HpackEncoder client_enc;
        // Stream 1 hits /static-fast via full stream path (Http2StreamHandler mode: m_active_conn_mode == false)
        const std::string s1_hdr_block = client_enc.encode(Http2Headers()
            .method("GET")
            .scheme("http")
            .authority("localhost")
            .path("/static-fast")
            .fields());
        auto s1_frame = Http2FrameBuilder::headers(1, s1_hdr_block, true, true);
        mgr->dispatch_stream_frame(std::move(s1_frame));
        mgr->flush_static_response_batch();
        mgr->process_pending_actions();
        mgr->drain_retired_streams();

        require(!conn.encoder().has_pending_table_size_update(),
                "P1-42: static response fast path must emit pending HPACK dynamic table size update");
        require(conn.stream_count() == 0,
                "P1-35: static response handled on full stream path must retire stream immediately");

        // Decode outbound static response headers with a strict HpackDecoder expecting the 1024 table size update
        HpackDecoder client_dec(1024);
        bool saw_static_headers = false;
        while (auto out_item = mgr->m_send_channel.try_recv()) {
            std::string raw;
            out_item->append_to(raw);
            size_t off = 0;
            while (off + kHttp2FrameHeaderLength <= raw.size()) {
                auto fh = Http2FrameParser::parse_header(reinterpret_cast<const uint8_t*>(raw.data() + off));
                if (fh.type == Http2FrameType::Headers) {
                    const uint8_t* pl = reinterpret_cast<const uint8_t*>(raw.data() + off + kHttp2FrameHeaderLength);
                    require((pl[0] & 0xE0) == 0x20,
                            "P1-42: first byte of static response HEADERS after SETTINGS must be HPACK dynamic table size update (001xxxxx)");
                    auto dec_res = client_dec.decode(pl, fh.length);
                    require(dec_res.has_value(), "P1-42: client HpackDecoder failed to decode static response headers");
                    saw_static_headers = true;
                }
                off += kHttp2FrameHeaderLength + fh.length;
            }
        }
        require(saw_static_headers, "P1-42: expected outbound static response HEADERS frame");

        // P1-34: Open Stream 3 (without END_STREAM so stream_count() == 1 == max_concurrent_streams).
        // Then send Stream 5 (refused due to max_concurrent_streams=1!) which inserts custom header
        // ("x-dyn-sync", "secret-val") into HPACK dynamic table via HEADERS(END_HEADERS=0) + CONTINUATION(END_HEADERS=1)!
        const std::string s3_hdr = client_enc.encode(Http2Headers()
            .method("POST").scheme("http").authority("localhost").path("/active").fields());
        mgr->dispatch_stream_frame(Http2FrameBuilder::headers(3, s3_hdr, false, true));
        require(conn.stream_count() == 1, "Stream 3 must occupy the single concurrent slot");

        const std::string s5_hdr = client_enc.encode(Http2Headers()
            .method("GET").scheme("http").authority("localhost").path("/refused")
            .add("x-dyn-sync", "secret-val").fields());
        const size_t split = s5_hdr.size() / 2;
        mgr->dispatch_stream_frame(Http2FrameBuilder::headers(5, s5_hdr.substr(0, split), true, false));
        auto cont5 = std::make_unique<Http2ContinuationFrame>();
        cont5->header().stream_id = 5;
        cont5->set_header_block(s5_hdr.substr(split));
        cont5->set_end_headers(true);
        mgr->dispatch_stream_frame(std::move(cont5));
        mgr->process_pending_actions();

        // P1-44: Now trigger stream-level flow-control / zero WINDOW_UPDATE error on Stream 3 -> must close queue & retire Stream 3!
        auto s3_ptr = conn.get_stream(3);
        require(s3_ptr != nullptr, "Stream 3 must exist before stream-level error");
        auto bad_wu = std::make_unique<Http2WindowUpdateFrame>();
        bad_wu->header().stream_id = 3;
        bad_wu->set_window_size_increment(0);
        mgr->dispatch_stream_frame(std::move(bad_wu));
        mgr->process_pending_actions();
        require(s3_ptr->is_frame_queue_closed() && conn.stream_count() == 0,
                "P1-44: stream-level RST_STREAM must close stream frame queue and retire stream from table");

        // Now send Stream 7 referencing ("x-dyn-sync", "secret-val") from HPACK dynamic table!
        const std::string s7_hdr = client_enc.encode(Http2Headers()
            .method("GET").scheme("http").authority("localhost").path("/after-refused")
            .add("x-dyn-sync", "secret-val").fields());
        mgr->dispatch_stream_frame(Http2FrameBuilder::headers(7, s7_hdr, true, true));
        auto s7_ptr = conn.get_stream(7);
        require(s7_ptr != nullptr && s7_ptr->request().get_header("x-dyn-sync") == "secret-val",
                "P1-34: HPACK dynamic table must remain synchronized across refused HEADERS+CONTINUATION");

        // P1-37: DATA arriving on already-retired Stream 3 (non-idle) must still deduct conn_recv_window & trigger conn WINDOW_UPDATE!
        const int32_t win_before = conn.conn_recv_window();
        auto late_data = Http2FrameBuilder::data(3, std::string(20000, 'D'), true);
        mgr->dispatch_stream_frame(std::move(late_data));
        // Because 65535 - 20000 = 45535 < (65535 * 3 / 4 = 49151), connection WINDOW_UPDATE(0, 20000) is queued and replenished!
        bool saw_conn_wu = false;
        for (const auto& act : mgr->m_pending_actions) {
            if (act.type == PendingAction::Type::SendWindowUpdate && act.stream_id == 0 && act.increment == 20000) {
                saw_conn_wu = true;
            }
        }
        require(saw_conn_wu && conn.conn_recv_window() == win_before,
                "P1-37: DATA on closed stream must account against connection window and emit connection WINDOW_UPDATE");
        mgr->process_pending_actions();

        // P1-36: Connection-level error on frame 1 in a batch must abort frame 2 immediately and return false!
        std::vector<Http2Frame::uptr> batch;
        auto invalid_ping = std::make_unique<Http2PingFrame>();
        invalid_ping->header().stream_id = 9; // Illegal stream_id != 0 on PING -> connection error!
        batch.push_back(std::move(invalid_ping));
        const std::string s9_hdr = client_enc.encode(Http2Headers()
            .method("GET").scheme("http").authority("localhost").path("/must-not-run").fields());
        batch.push_back(Http2FrameBuilder::headers(9, s9_hdr, true, true));
        const bool keep_going = mgr->process_parsed_frame_batch(batch);
        require(!keep_going && conn.get_stream(9) == nullptr,
                "P1-36: connection-level GOAWAY error must immediately abort remaining frames in batch");
    }

    // 3. P1-40: outbound DATA must enforce connection & stream send windows without dropping DATA
    {
        auto s = Http2Stream::create(1);
        auto out_ch = std::make_shared<galay::mpsc::UnboundedChannel<Http2OutgoingFrame>>();
        HpackEncoder enc;
        HpackDecoder dec;
        int32_t conn_send_win = 10;
        s->attach_io(out_ch, &enc, &dec, &conn_send_win, 16384, 65536);
        s->m_send_window = 100;
        s->set_state(Http2StreamState::Open);

        auto wait = s->reply_data(std::string("0123456789ABCDEF"), true); // 16B > 10B conn_send_win
        std::vector<Http2OutgoingFrame> out_q;
        while (auto item = out_ch->try_recv()) {
            out_q.push_back(std::move(*item));
        }

        require(conn_send_win == 0 &&
                    s->send_window() == 90 &&
                    out_q.size() == 1 &&
                    !s->m_pending_data.empty() &&
                    !s->is_end_stream_sent() &&
                    !wait.m_waiter->is_ready(),
                "P1-40: reply_data must respect conn_send_window and queue remaining 6B in m_pending_data");

        // Replenish conn_send_win and flush remaining 6B + END_STREAM
        conn_send_win = 20;
        require(s->flush_pending_data(), "P1-40: flush_pending_data must send remaining 6B after window update");
        while (auto item = out_ch->try_recv()) {
            out_q.push_back(std::move(*item));
        }
        require(conn_send_win == 14 &&
                    s->send_window() == 84 &&
                    out_q.size() == 2 &&
                    out_q[1].waiter == wait.m_waiter &&
                    s->m_pending_data.empty() &&
                    s->is_end_stream_sent(),
                "P1-40: remaining DATA bytes and END_STREAM must flush cleanly without loss");
    }

    // 3b. P1-40b: Trailer HEADERS(END_STREAM) must NOT overtake flow-control-blocked DATA
    {
        auto parse_frame_type = [](const Http2OutgoingFrame& item) -> Http2FrameType {
            std::string wire;
            item.append_to(wire);
            require(wire.size() >= kHttp2FrameHeaderLength, "serialized frame too short");
            return Http2FrameParser::parse_header(reinterpret_cast<const uint8_t*>(wire.data())).type;
        };

        // Case 1: send_data(16B, false) followed by reply_header(trailers, true) while window-blocked
        {
            auto s = Http2Stream::create(1);
            auto out_ch = std::make_shared<galay::mpsc::UnboundedChannel<Http2OutgoingFrame>>();
            HpackEncoder enc;
            HpackDecoder dec;
            int32_t conn_send_win = 10;
            s->attach_io(out_ch, &enc, &dec, &conn_send_win, 16384, 65536);
            s->m_send_window = 100;
            s->set_state(Http2StreamState::Open);

            s->send_data("0123456789ABCDEF", false);
            auto wait = s->reply_header({{"x-trailer", "done"}}, true, true);
            std::vector<Http2OutgoingFrame> out_q;
            while (auto item = out_ch->try_recv()) {
                out_q.push_back(std::move(*item));
            }

            require(out_q.size() == 1 &&
                        parse_frame_type(out_q[0]) == Http2FrameType::Data &&
                        out_q[0].waiter == nullptr &&
                        !s->is_end_stream_sent() &&
                        s->state() == Http2StreamState::Open &&
                        !wait.m_waiter->wait().await_ready(),
                    "P1-40b: trailer reply_header(END_STREAM) must wait behind window-blocked DATA");

            conn_send_win = 20;
            require(s->flush_pending_data(), "P1-40b: flush_pending_data must flush remaining DATA + trailer HEADERS");
            while (auto item = out_ch->try_recv()) {
                out_q.push_back(std::move(*item));
            }
            require(out_q.size() == 3 &&
                        parse_frame_type(out_q[1]) == Http2FrameType::Data &&
                        out_q[1].waiter == nullptr &&
                        parse_frame_type(out_q[2]) == Http2FrameType::Headers &&
                        out_q[2].waiter == wait.m_waiter &&
                        s->is_end_stream_sent() &&
                        s->state() == Http2StreamState::HalfClosedLocal,
                    "P1-40b: remaining DATA must emit before trailer HEADERS(END_STREAM)");
        }

        // Case 2: sequential send_data(..., false) followed by send_encoded_headers(trailers, true) while window-blocked
        {
            auto s = Http2Stream::create(3);
            auto out_ch = std::make_shared<galay::mpsc::UnboundedChannel<Http2OutgoingFrame>>();
            HpackEncoder enc;
            HpackDecoder dec;
            int32_t conn_send_win = 10;
            s->attach_io(out_ch, &enc, &dec, &conn_send_win, 16384, 65536);
            s->m_send_window = 100;
            s->set_state(Http2StreamState::Open);

            s->send_data("0123456789ABCDEF", false);
            s->send_encoded_headers(enc.encode({{"x-seq-trailer", "ok"}}), true, true);
            std::vector<Http2OutgoingFrame> out_q;
            while (auto item = out_ch->try_recv()) {
                out_q.push_back(std::move(*item));
            }
            require(out_q.size() == 1 &&
                        parse_frame_type(out_q[0]) == Http2FrameType::Data &&
                        !s->is_end_stream_sent() &&
                        s->state() == Http2StreamState::Open,
                    "P1-40b: sequential send_encoded_headers(trailers) must queue behind window-blocked DATA");

            conn_send_win = 20;
            require(s->flush_pending_data(), "P1-40b: flush_pending_data must flush sequential DATA + trailer HEADERS");
            while (auto item = out_ch->try_recv()) {
                out_q.push_back(std::move(*item));
            }
            require(out_q.size() == 3 &&
                        parse_frame_type(out_q[1]) == Http2FrameType::Data &&
                        parse_frame_type(out_q[2]) == Http2FrameType::Headers &&
                        s->is_end_stream_sent() &&
                        s->state() == Http2StreamState::HalfClosedLocal,
                    "P1-40b: sequential DATA and trailer HEADERS must arrive in strict wire order");
        }
    }

    // 4. P1-41 & P1-33: Oversized send_headers / send_push_promise CONTINUATION fragmentation & writer_loop failure wakeup
    {
        Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        require(rt.start().has_value(), "P1-41/P1-33 runtime start failed");

        auto ok = rt.block_on_io([]() -> Task<bool> {
            // 4a. P1-41: Verify send_headers & send_push_promise fragment >16KB header blocks into CONTINUATION frames
            {
                int fds[2]{-1, -1};
                if (test_socket_pair(fds) != 0) {
                    co_return false;
                }
                int sndbuf = 256 * 1024;
                if (::setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf)) != 0) {
                    ::close(fds[0]);
                    ::close(fds[1]);
                    co_return false;
                }
                Http2Conn conn((AsyncTcpSocket(GHandle{fds[0]})));
                conn.encoder().set_use_huffman(false);
                std::vector<Http2HeaderField> big_headers = {
                    {":method", "GET"},
                    {":scheme", "http"},
                    {":authority", "localhost"},
                    {":path", "/big"},
                    {"x-huge-a", std::string(10000, 'a')},
                    {"x-huge-b", std::string(10000, 'b')},
                };

                auto h_res = co_await conn.send_headers(1, big_headers, true, true);
                auto pp_res = co_await conn.send_push_promise(1, 2, big_headers);
                if (!h_res || !pp_res) {
                    ::close(fds[1]);
                    (void)co_await conn.close();
                    co_return false;
                }

                std::string wire;
                char buf[8192];
                while (true) {
                    const ssize_t n = ::recv(fds[1], buf, sizeof(buf), MSG_DONTWAIT);
                    if (n <= 0) {
                        break;
                    }
                    wire.append(buf, static_cast<size_t>(n));
                }
                ::close(fds[1]);
                (void)co_await conn.close();

                size_t off = 0;
                int headers_cnt = 0;
                int pp_cnt = 0;
                int cont_cnt = 0;
                while (off + kHttp2FrameHeaderLength <= wire.size()) {
                    const auto fh = Http2FrameParser::parse_header(
                        reinterpret_cast<const uint8_t*>(wire.data() + off));
                    if (fh.length > kDefaultMaxFrameSize) {
                        co_return false; // Every frame MUST be <= 16384!
                    }
                    if (fh.type == Http2FrameType::Headers) ++headers_cnt;
                    else if (fh.type == Http2FrameType::PushPromise) ++pp_cnt;
                    else if (fh.type == Http2FrameType::Continuation) ++cont_cnt;
                    off += kHttp2FrameHeaderLength + fh.length;
                }
                if (off != wire.size() || headers_cnt != 1 || pp_cnt != 1 || cont_cnt < 2) {
                    co_return false;
                }
            }

            // 4b. P1-33: writer_loop encountering broken pipe marks send channel failed, initiates close,
            // and subsequent stream->reply_header(...) / send_goaway() wakes immediately instead of hanging!
            {
                int fds[2]{-1, -1};
                if (test_socket_pair(fds) != 0) {
                    co_return false;
                }
                // Shut down fds[0]'s write direction so reader_loop stays parked on fds[0]
                // while writer_loop writev fails immediately with EPIPE on both Linux and macOS.
                (void)::shutdown(fds[0], SHUT_WR);

                Http2Conn conn((AsyncTcpSocket(GHandle{fds[0]})));
                conn.init_stream_manager();
                auto* mgr = conn.stream_manager();
                auto s1 = mgr->create_stream_internal(1);
                s1->set_state(Http2StreamState::HalfClosedRemote);

                auto mgr_done = std::make_shared<AsyncWaiter<void>>();
                const bool started = co_await start_detached_task([](Http2StreamManager* m,
                                                                     std::shared_ptr<AsyncWaiter<void>> done) -> Task<void> {
                    co_await m->start([](Http2Stream::ptr) -> Task<void> { co_return; });
                    done->notify();
                }(mgr, mgr_done));
                if (!started) {
                    ::close(fds[1]);
                    (void)co_await conn.close();
                    co_return false;
                }

                // Trigger write failure in writer_loop, then verify subsequent reply & manager shutdown do not hang
                bool r1_ok = true;
                auto w1 = mgr->send_goaway(Http2ErrorCode::kNoError);
                if (w1) {
                    auto r1 = co_await w1->wait().timeout(std::chrono::milliseconds(500));
                    r1_ok = !r1 && r1.error().code() == galay::kernel::kSendFailed;
                }
                bool r2_ok = false;
                bool r3_ok = false;
                if (r1_ok) {
                    auto r2 = co_await s1->reply_header(Http2Headers().status(200), true)
                        .timeout(std::chrono::milliseconds(500));
                    auto r3 = co_await mgr_done->wait().timeout(std::chrono::milliseconds(500));
                    r2_ok = !r2 && r2.error().code() == galay::kernel::kClosed;
                    r3_ok = r3.has_value();
                }
                ::close(fds[1]);
                (void)co_await conn.close();
                // Ensure detached m->start() exits before destroying stack-local conn/mgr.
                co_await mgr_done->wait();
                if (!r1_ok || !r2_ok || !r3_ok) {
                    co_return false;
                }
            }

            co_return true;
        }());
        rt.stop();
        require(ok.has_value() && *ok,
                "P1-41 CONTINUATION fragmentation or P1-33 writer_loop failure wakeup regression failed");
    }
}

void test_p2_h2_unknown_frame_trailers_and_decode_target_regressions()
{
    // P2-22: Http2FrameParser::parse_frame must safely ignore unknown extension frames (e.g. ALTSVC 0x0a)
    {
        std::string raw;
        raw.resize(kHttp2FrameHeaderLength + 4);
        Http2FrameHeader hdr;
        hdr.length = 4;
        hdr.type = static_cast<Http2FrameType>(0x0a);
        hdr.flags = 0;
        hdr.stream_id = 0;
        hdr.serialize(reinterpret_cast<uint8_t*>(raw.data()));
        std::memcpy(raw.data() + kHttp2FrameHeaderLength, "ext!", 4);
        auto parsed = Http2FrameParser::parse_frame(
            reinterpret_cast<const uint8_t*>(raw.data()), raw.size());
        require(parsed.has_value() && *parsed == nullptr,
                "P2-22: unknown extension frame must return empty frame without kProtocolError");
    }

    // P2-26: HpackDecoder::decode_request_target must reject missing :method / :scheme / :path,
    // and server trailer HEADERS without END_STREAM must emit RST_STREAM(kProtocolError) on wire.
    {
        HpackEncoder enc;
        HpackDecoder dec;
        std::vector<Http2HeaderField> missing_path{
            {":method", "GET"},
            {":scheme", "https"},
        };
        const std::string block = enc.encode(missing_path);
        auto target = dec.decode_request_target(block);
        require(!target.has_value() && target.error() == Http2ErrorCode::kProtocolError,
                "P2-26: decode_request_target must reject request missing :path");

        Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        require(rt.start().has_value(), "P2-26 runtime start failed");
        auto ok = rt.block_on_io([]() -> Task<bool> {
            int fds[2]{-1, -1};
            if (test_socket_pair(fds) != 0) {
                co_return false;
            }
            Http2Conn conn((AsyncTcpSocket(GHandle{fds[0]})));
            conn.set_is_client(false);
            conn.init_stream_manager();
            auto* mgr = conn.stream_manager();

            auto mgr_done = std::make_shared<AsyncWaiter<void>>();
            const bool started = co_await start_detached_task([](Http2StreamManager* m,
                                                                 std::shared_ptr<AsyncWaiter<void>> done) -> Task<void> {
                co_await m->start([](Http2Stream::ptr) -> Task<void> { co_return; });
                done->notify();
            }(mgr, mgr_done));
            if (!started) {
                ::close(fds[1]);
                (void)co_await conn.close();
                co_return false;
            }

            HpackEncoder wire_enc;
            const std::string init_hdr_block = wire_enc.encode({
                {":method", "POST"},
                {":scheme", "http"},
                {":authority", "localhost"},
                {":path", "/upload"},
            });
            const std::string bad_trailer_block = wire_enc.encode({
                {"x-trailer", "no-end-stream"},
            });
            const std::string wire_in =
                Http2FrameBuilder::headers_bytes(1, init_hdr_block, /*end_stream=*/false, /*end_headers=*/true) +
                Http2FrameBuilder::headers_bytes(1, bad_trailer_block, /*end_stream=*/false, /*end_headers=*/true);
            (void)::send(fds[1], wire_in.data(), wire_in.size(), 0);

            bool saw_rst_protocol_error = false;
            std::string wire_out;
            for (int iter = 0; iter < 50 && !saw_rst_protocol_error; ++iter) {
                co_await galay::kernel::sleep(std::chrono::milliseconds(5));
                char buf[4096];
                while (true) {
                    const ssize_t n = ::recv(fds[1], buf, sizeof(buf), MSG_DONTWAIT);
                    if (n <= 0) {
                        break;
                    }
                    wire_out.append(buf, static_cast<size_t>(n));
                }
                size_t off = 0;
                while (off + kHttp2FrameHeaderLength <= wire_out.size()) {
                    const auto fh = Http2FrameParser::parse_header(
                        reinterpret_cast<const uint8_t*>(wire_out.data() + off));
                    if (off + kHttp2FrameHeaderLength + fh.length > wire_out.size()) {
                        break;
                    }
                    if (fh.type == Http2FrameType::RstStream && fh.stream_id == 1 && fh.length == 4) {
                        const uint8_t* p = reinterpret_cast<const uint8_t*>(
                            wire_out.data() + off + kHttp2FrameHeaderLength);
                        const uint32_t err = (static_cast<uint32_t>(p[0]) << 24) |
                                             (static_cast<uint32_t>(p[1]) << 16) |
                                             (static_cast<uint32_t>(p[2]) << 8) |
                                             static_cast<uint32_t>(p[3]);
                        if (err == static_cast<uint32_t>(Http2ErrorCode::kProtocolError)) {
                            saw_rst_protocol_error = true;
                        }
                    }
                    off += kHttp2FrameHeaderLength + fh.length;
                }
            }

            ::close(fds[1]);
            (void)co_await conn.close();
            co_await mgr_done->wait();
            co_return saw_rst_protocol_error;
        }());
        rt.stop();
        require(ok.has_value() && *ok,
                "P2-26: trailer HEADERS without END_STREAM must emit RST_STREAM(PROTOCOL_ERROR)");
    }

    // 5. PERF-H11, PERF-15, PERF-16: Http2StreamPool buffer shrinking, get_header_view,
    {
        Http2StreamPool pool(8);
        {
            auto s = pool.acquire(1);
            s->append_request_data(std::string(128 * 1024, 'R'));
            s->response().set_body(std::string(128 * 1024, 'S'));
            s->append_header_block(std::string(64 * 1024, 'H'));
            s->close_frame_queue();
            s->request().headers.push_back({"x-trace", "abc-123"});
            require(s->request().get_header_view("x-trace") == "abc-123",
                    "PERF-15: get_header_view failed");
        } // s released back to pool -> must immediately shrink >16KB buffers!
        {
            auto s2 = pool.acquire(3);
            require(!s2->is_frame_queue_closed() && !s2->get_frame().await_ready(),
                    "reused stream still contains a previous frame or close marker");
            require(s2->response().body.capacity() <= 16384 &&
                        s2->header_block().capacity() <= 16384,
                    "PERF-H11: Http2StreamPool retained oversized response/header capacity");
        }

        // PERF-16: Oversized header (> 3/4 of 4096B dynamic table) must NOT evict existing dynamic entries
        HpackEncoder enc;
        HpackDecoder dec;
        const auto b1 = enc.encode({{"x-small-cached", "keep-me"}});
        require(dec.decode(b1).has_value() && enc.dynamic_table().count() == 1,
                "PERF-16: initial small header should enter dynamic table");
        const std::string huge_val(3500, 'J');
        const auto b2 = enc.encode({{"x-giant-jwt", huge_val}, {"x-small-cached", "keep-me"}});
        const auto d2 = dec.decode(b2);
        require(d2.has_value() && d2->size() == 2 &&
                    (*d2)[0].value == huge_val &&
                    (*d2)[1].value == "keep-me" &&
                    enc.dynamic_table().count() == 1 &&
                    enc.dynamic_table().get(0)->name == "x-small-cached",
                "PERF-16: oversized header evicted existing HPACK dynamic table entries");

        struct DummyCfg {
            std::vector<H2StaticRoute> static_routes;
        } cfg;
        cfg.static_routes.push_back(make_h2_static_route("/healthz", H2StaticResponse{.status = 200, .body = "ok"}));
        cfg.static_routes.push_back(make_h2_static_route("/readyz", H2StaticResponse{.status = 204, .body = ""}));
        Http2RuntimeConfig rt_cfg;
        rt_cfg.from(cfg);
        require(rt_cfg.find_static_route("/healthz") != nullptr &&
                    rt_cfg.find_static_route("/healthz")->response.body == "ok" &&
                    rt_cfg.find_static_route("/missing") == nullptr,
                "PERF-16: Http2RuntimeConfig::find_static_route failed");
        rt_cfg.static_routes[0].path = "/livez";
        require(!rt_cfg.find_static_route("/healthz") && rt_cfg.find_static_route("/livez"),
                "same-size route replacement left stale entries");
        rt_cfg.static_routes[0].path = "/readyz";
        require(rt_cfg.find_static_route("/readyz") == &rt_cfg.static_routes.front(),
                "duplicate routes must preserve first-match ordering");
    }
}

bool has_rst_with_code(Http2StreamManager& mgr, uint32_t stream_id, Http2ErrorCode expected)
{
    for (const auto& act : mgr.m_pending_actions) {
        if (act.type == PendingAction::Type::SendRstStream &&
            act.stream_id == stream_id &&
            act.error_code == expected) {
            return true;
        }
    }
    while (auto item = mgr.m_send_channel.try_recv()) {
        const std::string bytes = item->flatten();
        size_t off = 0;
        while (off + kHttp2FrameHeaderLength <= bytes.size()) {
            const auto hdr = Http2FrameHeader::deserialize(
                reinterpret_cast<const uint8_t*>(bytes.data() + off));
            if (off + kHttp2FrameHeaderLength + hdr.length > bytes.size()) {
                break;
            }
            if (hdr.type == Http2FrameType::RstStream && hdr.stream_id == stream_id) {
                auto parsed = Http2FrameParser::parse_frame(
                    reinterpret_cast<const uint8_t*>(bytes.data() + off),
                    kHttp2FrameHeaderLength + hdr.length);
                if (parsed && *parsed && (*parsed)->as_rst_stream()->error_code() == expected) {
                    return true;
                }
            }
            off += kHttp2FrameHeaderLength + hdr.length;
        }
    }
    return false;
}

std::string send_raw_http1_and_read(uint16_t port, std::string_view raw_req)
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(fd >= 0, "raw http1 socket failed");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    (void)::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    require(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0,
            "raw http1 connect failed");
    require(::send(fd, raw_req.data(), raw_req.size(), 0) == static_cast<ssize_t>(raw_req.size()),
            "raw http1 send failed");
    std::string resp;
    char buf[1024];
    while (true) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) {
            break;
        }
        resp.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);
    return resp;
}

uint16_t listener_bound_port(int fd)
{
    sockaddr_in addr{};
    socklen_t len = sizeof(addr);
    require(::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0,
            "getsockname on server listener failed");
    return ntohs(addr.sin_port);
}

class GreetingIoAcceptPlugin final : public galay::http::plugin::AcceptPlugin<AsyncTcpSocket> {
public:
    explicit GreetingIoAcceptPlugin(std::atomic<Scheduler*>* plugin_scheduler)
        : m_plugin_scheduler(plugin_scheduler) {}

    Task<bool> handle(Runtime&, AsyncTcpSocket& socket, const Host&) override {
        m_plugin_scheduler->store(galay::kernel::detail::current_scheduler(), std::memory_order_release);
        char token = '\0';
        auto r = co_await socket.recv(&token, 1);
        if (!r || *r != 1 || token != 'G') {
            co_return false;
        }
        co_return true;
    }

private:
    std::atomic<Scheduler*>* m_plugin_scheduler;
};

class NoIoAcceptPlugin final : public galay::http::plugin::AcceptPlugin<AsyncTcpSocket> {
public:
    Task<bool> handle(Runtime&, AsyncTcpSocket&, const Host&) override {
        co_return true;
    }
};

void test_r1_32_header_content_length_host_upgrade_and_plugin_regressions()
{
    // 1. Server RFC 9113 §8.1.1 / §8.3.1: content-length & host/:authority validation
    {
        auto check_server_rst_on_wire = [](const std::string& wire, uint32_t sid, bool use_view_batch) {
            AsyncTcpSocket sock(GHandle{-1});
            Http2Conn conn(std::move(sock));
            conn.set_is_client(false);
            Http2StreamManager mgr(conn);
            conn.feed_data(wire.data(), wire.size());
            if (use_view_batch) {
                auto views = conn.parse_buffered_frame_views(16);
                require(views.has_value(), "R1-32: frame views must parse");
                require(mgr.process_server_frame_view_batch(*views),
                        "R1-32: stream-level header/data error must not abort connection");
            } else {
                auto frames = conn.parse_buffered_frames(16);
                require(frames.has_value(), "R1-32: frames must parse");
                require(mgr.process_parsed_frame_batch(*frames),
                        "R1-32: stream-level header/data error must not abort connection");
            }
            require(has_rst_with_code(mgr, sid, Http2ErrorCode::kProtocolError),
                    "R1-32: expected RST_STREAM(PROTOCOL_ERROR)");
        };

        for (bool use_views : {true, false}) {
            // a) Invalid content-length syntax ("abc")
            {
                HpackEncoder enc;
                const std::string blk = enc.encode({
                    {":method", "POST"}, {":scheme", "http"}, {":authority", "localhost"},
                    {":path", "/bad-cl"}, {"content-length", "abc"}});
                check_server_rst_on_wire(
                    raw_frame(Http2FrameType::Headers, Http2FrameFlags::kEndHeaders, 1, blk),
                    1, use_views);
            }
            // b) Conflicting duplicate content-length ("5" and "6")
            {
                HpackEncoder enc;
                const std::string blk = enc.encode({
                    {":method", "POST"}, {":scheme", "http"}, {":authority", "localhost"},
                    {":path", "/dup-cl"}, {"content-length", "5"}, {"content-length", "6"}});
                check_server_rst_on_wire(
                    raw_frame(Http2FrameType::Headers, Http2FrameFlags::kEndHeaders, 1, blk),
                    1, use_views);
            }
            // c) Non-zero content-length on HEADERS(END_STREAM=1)
            {
                HpackEncoder enc;
                const std::string blk = enc.encode({
                    {":method", "POST"}, {":scheme", "http"}, {":authority", "localhost"},
                    {":path", "/cl-es"}, {"content-length", "5"}});
                check_server_rst_on_wire(
                    raw_frame(Http2FrameType::Headers,
                              Http2FrameFlags::kEndHeaders | Http2FrameFlags::kEndStream,
                              1, blk),
                    1, use_views);
            }
            // d) DATA underflow on END_STREAM (content-length: 5, DATA: 3B + END_STREAM)
            {
                HpackEncoder enc;
                const std::string blk = enc.encode({
                    {":method", "POST"}, {":scheme", "http"}, {":authority", "localhost"},
                    {":path", "/short"}, {"content-length", "5"}});
                const std::string wire =
                    raw_frame(Http2FrameType::Headers, Http2FrameFlags::kEndHeaders, 1, blk) +
                    raw_frame(Http2FrameType::Data, Http2FrameFlags::kEndStream, 1, "abc");
                check_server_rst_on_wire(wire, 1, use_views);
            }
            // e) DATA overflow mid-stream (content-length: 3, DATA: 5B without END_STREAM)
            {
                HpackEncoder enc;
                const std::string blk = enc.encode({
                    {":method", "POST"}, {":scheme", "http"}, {":authority", "localhost"},
                    {":path", "/long"}, {"content-length", "3"}});
                const std::string wire =
                    raw_frame(Http2FrameType::Headers, Http2FrameFlags::kEndHeaders, 1, blk) +
                    raw_frame(Http2FrameType::Data, 0, 1, "abcde");
                check_server_rst_on_wire(wire, 1, use_views);
            }
            // f) DATA underflow completed by trailer HEADERS(END_STREAM=1)
            {
                HpackEncoder enc;
                const std::string blk = enc.encode({
                    {":method", "POST"}, {":scheme", "http"}, {":authority", "localhost"},
                    {":path", "/trl"}, {"content-length", "5"}});
                const std::string trl = enc.encode({{"x-checksum", "deadbeef"}});
                const std::string wire =
                    raw_frame(Http2FrameType::Headers, Http2FrameFlags::kEndHeaders, 1, blk) +
                    raw_frame(Http2FrameType::Data, 0, 1, "abc") +
                    raw_frame(Http2FrameType::Headers,
                              Http2FrameFlags::kEndHeaders | Http2FrameFlags::kEndStream,
                              1, trl);
                check_server_rst_on_wire(wire, 1, use_views);
            }
            // g) Mismatched host vs :authority
            {
                HpackEncoder enc;
                const std::string blk = enc.encode({
                    {":method", "GET"}, {":scheme", "http"}, {":authority", "a.example"},
                    {":path", "/smuggle"}, {"host", "b.example"}});
                check_server_rst_on_wire(
                    raw_frame(Http2FrameType::Headers,
                              Http2FrameFlags::kEndHeaders | Http2FrameFlags::kEndStream,
                              1, blk),
                    1, use_views);
            }
            // h) Forbidden host or content-length in trailers
            {
                HpackEncoder enc;
                const std::string blk = enc.encode({
                    {":method", "POST"}, {":scheme", "http"}, {":authority", "localhost"},
                    {":path", "/trl-host"}});
                const std::string trl = enc.encode({{"host", "localhost"}});
                const std::string wire =
                    raw_frame(Http2FrameType::Headers, Http2FrameFlags::kEndHeaders, 1, blk) +
                    raw_frame(Http2FrameType::Headers,
                              Http2FrameFlags::kEndHeaders | Http2FrameFlags::kEndStream,
                              1, trl);
                check_server_rst_on_wire(wire, 1, use_views);
            }
        }
    }

    // 2. Client RFC 9113 §8.1 / §8.3.2: DATA before final response headers, 1xx with END_STREAM,
    //    response trailers without END_STREAM, and response content-length mismatch
    {
        auto check_client_rst = [](auto setup_and_feed) {
            AsyncTcpSocket sock(GHandle{-1});
            Http2Conn conn(std::move(sock));
            conn.set_is_client(true);
            conn.init_stream_manager();
            auto* mgr = conn.stream_manager();
            auto s1 = mgr->allocate_stream();
            require(s1 != nullptr && s1->stream_id() == 1, "R1-32: client stream 1 allocation failed");
            s1->send_headers({{":method", "GET"}, {":scheme", "https"},
                              {":authority", "localhost"}, {":path", "/"}},
                             true, true);
            while (mgr->m_send_channel.try_recv().has_value()) {}

            const std::string wire = setup_and_feed();
            conn.feed_data(wire.data(), wire.size());
            auto frames = conn.parse_buffered_frames(16);
            require(frames.has_value(), "R1-32: client inbound frames must parse");
            require(mgr->process_parsed_frame_batch(*frames),
                    "R1-32: client stream error must not kill connection");
            require(has_rst_with_code(*mgr, 1, Http2ErrorCode::kProtocolError) &&
                        s1->has_go_away_error() &&
                        s1->go_away_error()->error_code == Http2ErrorCode::kProtocolError,
                    "R1-32: client must emit RST_STREAM(PROTOCOL_ERROR) and record kProtocolError");
        };

        // a) DATA before any response HEADERS
        check_client_rst([] {
            return raw_frame(Http2FrameType::Data, Http2FrameFlags::kEndStream, 1, "early");
        });
        // b) DATA after 100 Continue (before final >=200 HEADERS)
        check_client_rst([] {
            HpackEncoder enc;
            const std::string h100 = enc.encode({{":status", "100"}});
            return raw_frame(Http2FrameType::Headers, Http2FrameFlags::kEndHeaders, 1, h100) +
                   raw_frame(Http2FrameType::Data, 0, 1, "before-200");
        });
        // c) 100 Continue with END_STREAM=1
        check_client_rst([] {
            HpackEncoder enc;
            const std::string h100 = enc.encode({{":status", "100"}});
            return raw_frame(Http2FrameType::Headers,
                             Http2FrameFlags::kEndHeaders | Http2FrameFlags::kEndStream, 1, h100);
        });
        // d) Response trailers without END_STREAM
        check_client_rst([] {
            HpackEncoder enc;
            const std::string h200 = enc.encode({{":status", "200"}});
            const std::string trl = enc.encode({{"x-trl", "1"}});
            return raw_frame(Http2FrameType::Headers, Http2FrameFlags::kEndHeaders, 1, h200) +
                   raw_frame(Http2FrameType::Headers, Http2FrameFlags::kEndHeaders, 1, trl);
        });
        // e) Response content-length mismatch on DATA(END_STREAM=1)
        check_client_rst([] {
            HpackEncoder enc;
            const std::string h200 = enc.encode({{":status", "200"}, {"content-length", "10"}});
            return raw_frame(Http2FrameType::Headers, Http2FrameFlags::kEndHeaders, 1, h200) +
                   raw_frame(Http2FrameType::Data, Http2FrameFlags::kEndStream, 1, "short");
        });

        // f) Valid 304 Not Modified with non-zero content-length and END_STREAM=1 must succeed!
        {
            AsyncTcpSocket sock(GHandle{-1});
            Http2Conn conn(std::move(sock));
            conn.set_is_client(true);
            conn.init_stream_manager();
            auto* mgr = conn.stream_manager();
            auto s1 = mgr->allocate_stream();
            s1->send_headers({{":method", "GET"}, {":scheme", "https"},
                              {":authority", "localhost"}, {":path", "/cached"}},
                             true, true);
            while (mgr->m_send_channel.try_recv().has_value()) {}
            HpackEncoder enc;
            const std::string h304 = enc.encode({{":status", "304"}, {"content-length", "42"}});
            const std::string wire = raw_frame(
                Http2FrameType::Headers,
                Http2FrameFlags::kEndHeaders | Http2FrameFlags::kEndStream,
                1, h304);
            conn.feed_data(wire.data(), wire.size());
            auto frames = conn.parse_buffered_frames(4);
            require(frames.has_value() && mgr->process_parsed_frame_batch(*frames),
                    "R1-32: 304 response frames must succeed");
            require(!s1->has_invalid_response_headers() &&
                        !s1->has_go_away_error() &&
                        s1->is_response_completed() &&
                        s1->response().status == 304,
                    "R1-32: 304 Not Modified with content-length and END_STREAM=1 must succeed");
        }
    }

    // 3. Router Host deduplication + H2cServer::detect_protocol HTTP/1.1 smuggling/chunked guards
    {
        const uint16_t port = pick_port();
        require(port != 0, "pick_port failed");

        galay::http::HttpRouter router;
        router.add_request_handler<galay::http::HttpMethod::GET>(
            "/host-check",
            [](galay::http::HttpRequest req) -> Task<galay::http::HttpResponseResult> {
                size_t host_count = 0;
                std::string host_val;
                req.header().header_pairs().for_each_header(
                    [&](std::string_view k, std::string_view v) {
                        if (galay::http2::detail::equals_lower_ascii(k, "host")) {
                            ++host_count;
                            host_val.assign(v.data(), v.size());
                        }
                    });
                const std::string payload =
                    std::to_string(host_count) + ":" + host_val;
                co_return galay::http::Http1_1ResponseBuilder::ok().text(payload).build();
            });

        std::atomic<int> fallback_hits{0};
        H2cServer server(
            H2cServerBuilder<>()
                .host("127.0.0.1")
                .port(port)
                .io_scheduler_count(1)
                .parallel_scheduler_count(0)
                .build_config(),
            std::move(router));
        require(server.m_router_mode, "R1-58: H2cServer(config, router) must enable m_router_mode");
        server.set_http1_fallback([&](galay::http::HttpConnImpl<AsyncTcpSocket> conn,
                                      galay::http::HttpRequestHeader) -> Task<void> {
            fallback_hits.fetch_add(1, std::memory_order_release);
            auto resp = galay::http::Http1_1ResponseBuilder::ok().text("http1-fallback").build();
            auto writer = conn.get_writer();
            (void)co_await writer.send_response(resp);
            (void)co_await conn.close();
        });

        require(server.start().has_value(), "R1-32 router H2cServer start failed");

        // a) Matching :authority + host must deduplicate Host in HttpRouter!
        Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        require(rt.start().has_value(), "Runtime start failed");
        auto host_dedup_ok = rt.block_on_io([](uint16_t p) -> Task<bool> {
            H2cClient client(H2cClientBuilder().build());
            auto c = co_await client.connect("127.0.0.1", p, true);
            if (!c || !*c) {
                co_return false;
            }
            auto* mgr = client.get_conn()->stream_manager();
            auto s1 = mgr->allocate_stream();
            if (!s1) {
                (void)co_await client.shutdown();
                co_return false;
            }
            const std::string auth = "localhost:" + std::to_string(p);
            s1->send_headers({
                {":method", "GET"},
                {":scheme", "http"},
                {":authority", auth},
                {":path", "/host-check"},
                {"host", "LOCALHOST:" + std::to_string(p)},
            }, true, true);
            auto done = co_await s1->wait_response_complete();
            const bool ok = done.has_value() &&
                            s1->response().status == 200 &&
                            s1->response().body == ("1:" + auth);
            require((co_await check_idle_send_release(*mgr)).has_value(), "h2c idle write check failed");
            (void)co_await client.shutdown();
            co_return ok;
        }(port));
        rt.stop();
        require(host_dedup_ok.has_value() && *host_dedup_ok,
                "R1-32: matching :authority and host must produce single deduplicated Host header in HttpRouter");

        // b) Conflicting Transfer-Encoding + Content-Length -> 400 Bad Request
        const std::string te_cl_resp = send_raw_http1_and_read(
            port,
            "POST /smuggle HTTP/1.1\r\n"
            "Host: localhost\r\n"
            "Transfer-Encoding: chunked\r\n"
            "Content-Length: 4\r\n\r\n"
            "0\r\n\r\n");
        require(te_cl_resp.find("400 Bad Request") != std::string::npos,
                "R1-32: H2cServer must reject Transfer-Encoding + Content-Length with 400 Bad Request");

        // c) Conflicting duplicate Content-Length -> 400 Bad Request
        const std::string dup_cl_resp = send_raw_http1_and_read(
            port,
            "POST /smuggle HTTP/1.1\r\n"
            "Host: localhost\r\n"
            "Content-Length: 4\r\n"
            "Content-Length: 5\r\n\r\n"
            "abcd");
        require(dup_cl_resp.find("400 Bad Request") != std::string::npos,
                "R1-32: H2cServer must reject duplicate Content-Length with 400 Bad Request");

        // d) Chunked Upgrade: h2c -> must decline 101 Switching Protocols and fall back to HTTP/1.1
        const std::string chunked_upg_resp = send_raw_http1_and_read(
            port,
            "POST /chunked-up HTTP/1.1\r\n"
            "Host: localhost\r\n"
            "Connection: Upgrade, HTTP2-Settings, close\r\n"
            "Upgrade: h2c\r\n"
            "HTTP2-Settings: AAMAAABkAAQCAAAAAAIAAAAA\r\n"
            "Transfer-Encoding: chunked\r\n\r\n"
            "0\r\n\r\n");
        server.stop();
        require(chunked_upg_resp.find("101 Switching Protocols") == std::string::npos &&
                    chunked_upg_resp.find("http1-fallback") != std::string::npos &&
                    fallback_hits.load(std::memory_order_acquire) == 1,
                "R1-32: H2cServer must decline Upgrade: h2c on chunked requests and fall back to HTTP/1.1");
    }

    // 4. Post-plugin socket migration guard across 2 IO schedulers with single listener (port 0)
    {
        std::atomic<Scheduler*> plugin_sched{nullptr};
        std::atomic<int> wrong_sched_count{0};
        std::atomic<int> handled_streams{0};

        H2cServer io_plugin_server(H2cServerBuilder<>()
            .host("127.0.0.1")
            .port(0)
            .io_scheduler_count(2)
            .parallel_scheduler_count(0)
            .stream_handler([&](Http2Stream::ptr stream) -> Task<void> {
                if (galay::kernel::detail::current_scheduler() !=
                    plugin_sched.load(std::memory_order_acquire)) {
                    wrong_sched_count.fetch_add(1, std::memory_order_relaxed);
                }
                auto done = co_await stream->wait_request_complete();
                if (!done) {
                    co_return;
                }
                handled_streams.fetch_add(1, std::memory_order_release);
                (void)co_await stream->reply_headers_and_data(
                    Http2Headers().status(200).content_type("text/plain").content_length(2),
                    "ok");
            })
            .build_config());
        require(io_plugin_server.add_accept_plugin(
                    std::make_unique<GreetingIoAcceptPlugin>(&plugin_sched)),
                "R1-32: GreetingIoAcceptPlugin registration failed");
        require(io_plugin_server.start().has_value(), "R1-32: io_plugin_server start failed");
        require(io_plugin_server.m_listeners.size() == 1,
                "R1-32: port(0) server must create a single listener");
        const uint16_t bound_p = listener_bound_port(io_plugin_server.m_listeners[0].handle().fd);

        for (int i = 0; i < 4; ++i) {
            const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
            require(fd >= 0, "R1-32: plugin client socket failed");
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(bound_p);
            (void)::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
            require(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0,
                    "R1-32: plugin client connect failed");
            // Let GreetingIoAcceptPlugin suspend on socket.recv(&token, 1) and register on reactor!
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            HpackEncoder enc;
            const std::string hdr = enc.encode({
                {":method", "GET"},
                {":scheme", "http"},
                {":authority", "localhost"},
                {":path", "/sched"},
            });
            std::string wire = "G";
            wire.append(kHttp2ConnectionPreface);
            wire += Http2SettingsFrame{}.serialize();
            wire += raw_frame(Http2FrameType::Headers,
                              Http2FrameFlags::kEndHeaders | Http2FrameFlags::kEndStream,
                              1, hdr);
            require(::send(fd, wire.data(), wire.size(), 0) == static_cast<ssize_t>(wire.size()),
                    "R1-32: plugin client send failed");
            bool saw_data = false;
            std::string rx;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (!saw_data && std::chrono::steady_clock::now() < deadline) {
                char buf[1024];
                const ssize_t n = ::recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
                if (n > 0) {
                    rx.append(buf, static_cast<size_t>(n));
                    size_t off = 0;
                    while (off + kHttp2FrameHeaderLength <= rx.size()) {
                        const auto fh = Http2FrameParser::parse_header(
                            reinterpret_cast<const uint8_t*>(rx.data() + off));
                        if (off + kHttp2FrameHeaderLength + fh.length > rx.size()) {
                            break;
                        }
                        if (fh.type == Http2FrameType::Data && fh.stream_id == 1) {
                            saw_data = true;
                        }
                        off += kHttp2FrameHeaderLength + fh.length;
                    }
                } else {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
            }
            ::close(fd);
            require(saw_data, "R1-32: connection after async-I/O AcceptPlugin must complete HTTP/2 response");
        }
        io_plugin_server.stop();
        require(handled_streams.load(std::memory_order_acquire) == 4 &&
                    wrong_sched_count.load(std::memory_order_acquire) == 0,
                "R1-32: socket registered on listener reactor by AcceptPlugin must NOT migrate to another IO scheduler");

        // Conversely, a non-I/O AcceptPlugin with 1 listener and 2 IO schedulers MUST still round-robin across both!
        std::atomic<Scheduler*> first_sched{nullptr};
        std::atomic<bool> saw_second_sched{false};
        H2cServer non_io_plugin_server(H2cServerBuilder<>()
            .host("127.0.0.1")
            .port(0)
            .io_scheduler_count(2)
            .parallel_scheduler_count(0)
            .stream_handler([&](Http2Stream::ptr stream) -> Task<void> {
                auto* cur = galay::kernel::detail::current_scheduler();
                Scheduler* expected = nullptr;
                if (!first_sched.compare_exchange_strong(expected, cur)) {
                    if (expected != cur) {
                        saw_second_sched.store(true, std::memory_order_release);
                    }
                }
                auto done = co_await stream->wait_request_complete();
                if (!done) co_return;
                (void)co_await stream->reply_header(
                    Http2Headers().status(200).content_length(0), true);
            })
            .build_config());
        require(non_io_plugin_server.add_accept_plugin(std::make_unique<NoIoAcceptPlugin>()),
                "NoIoAcceptPlugin registration failed");
        require(non_io_plugin_server.start().has_value(), "non_io_plugin_server start failed");
        const uint16_t non_io_port =
            listener_bound_port(non_io_plugin_server.m_listeners[0].handle().fd);

        Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        require(rt.start().has_value(), "rt start failed");
        for (int i = 0; i < 4; ++i) {
            auto ok = rt.block_on_io([](uint16_t p) -> Task<bool> {
                H2cClient client(H2cClientBuilder().build());
                auto c = co_await client.connect("127.0.0.1", p, true);
                if (!c || !*c) co_return false;
                auto s = client.get("/rr");
                if (!s) {
                    (void)co_await client.shutdown();
                    co_return false;
                }
                auto done = co_await s->wait_response_complete();
                (void)co_await client.shutdown();
                co_return done.has_value() && s->response().status == 200;
            }(non_io_port));
            require(ok.has_value() && *ok, "non-IO plugin h2c request failed");
        }
        rt.stop();
        non_io_plugin_server.stop();
        require(saw_second_sched.load(std::memory_order_acquire),
                "R1-32: non-I/O AcceptPlugin must still balance unregistered sockets across IO schedulers");
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    // 5. H2Client::request(Http2Request) must serialize m_common_headers without duplication
    {
        const uint16_t port = pick_port();
        require(port != 0, "pick_port failed");
        H2Server server(H2ServerBuilder<>()
            .host("127.0.0.1")
            .port(port)
            .cert_path("test/cpp/http2/test.crt")
            .key_path("test/cpp/http2/test.key")
            .io_scheduler_count(1)
            .parallel_scheduler_count(0)
            .stream_handler([](Http2Stream::ptr stream) -> Task<void> {
                auto done = co_await stream->wait_request_complete();
                if (!done) co_return;
                auto& req = stream->request();
                const std::string summary =
                    "ct=" + req.get_header("content-type") +
                    "|ua=" + req.get_header("user-agent") +
                    "|ae=" + req.get_header("accept-encoding") +
                    "|cl=" + req.get_header("content-length") +
                    "|body=" + req.coalesced_body();
                (void)co_await stream->reply_headers_and_data(
                    Http2Headers().status(200).content_type("text/plain").content_length(summary.size()),
                    summary);
            })
            .build_config());
        require(server.start().has_value(), "R1-32 H2Server start failed");

        Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        auto ok = rt.block_on_io([port]() -> Task<bool> {
            H2Client client(H2ClientBuilder().verify_peer(false).build());
            auto c = co_await client.connect("127.0.0.1", port);
            if (!c || !*c) co_return false;

            Http2Request req;
            req.method = "POST";
            req.scheme = "https";
            req.authority = "127.0.0.1";
            req.path = "/common-hdrs";
            req.body.append(std::string_view("payload7"));
            req.set_common_header(galay::http2::detail::Http2RequestCommonHeaderIndex::ContentType, "application/json");
            req.set_common_header(galay::http2::detail::Http2RequestCommonHeaderIndex::UserAgent, "galay-r1-32/1.0");
            req.set_common_header(galay::http2::detail::Http2RequestCommonHeaderIndex::AcceptEncoding, "gzip");
            req.set_common_header(galay::http2::detail::Http2RequestCommonHeaderIndex::ContentLength, "8");

            auto aw = client.request(std::move(req));
            if (!aw.m_stream || aw.m_stream->is_frame_queue_enabled()) {
                (void)co_await client.close();
                co_return false;
            }
            auto resp = co_await std::move(aw);
            require((co_await check_idle_send_release(*client.m_conn->stream_manager())).has_value(),
                    "TLS idle write check failed");
            (void)co_await client.close();
            co_return resp.has_value() && resp->has_value() &&
                      (*resp)->status == 200 &&
                      (*resp)->body == "ct=application/json|ua=galay-r1-32/1.0|ae=gzip|cl=8|body=payload7";
        }());
        rt.stop();
        server.stop();
        require(ok.has_value() && *ok,
                "R1-32/R1-58: H2Client::request must serialize common headers and disable stream frame queue");
    }
#endif
}

void test_r1_52_server_start_error_propagation_and_auto_affinity()
{
    // 1. Occupied port: start(stream_handler) and start(active_conn_handler) must return ApiResult error
    const int blocker_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(blocker_fd >= 0, "blocker socket failed");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    (void)::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    require(::bind(blocker_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0,
            "blocker bind failed");
    require(::listen(blocker_fd, 4) == 0, "blocker listen failed");
    const uint16_t occupied_port = listener_bound_port(blocker_fd);

    {
        H2cServer server(H2cServerBuilder<>()
            .host("127.0.0.1")
            .port(occupied_port)
            .io_scheduler_count(1)
            .parallel_scheduler_count(0)
            .active_conn_handler([](Http2ConnContext&) -> Task<void> { co_return; })
            .build_config());
        const auto res = server.start([](Http2Stream::ptr) -> Task<void> { co_return; });
        require(!res.has_value() &&
                    res.error().code == galay::api::ApiErrorCode::kTransportError &&
                    !server.m_active_conn_handler &&
                    !server.m_config.active_conn_handler,
                "R1-52: start(stream_handler) on occupied port must return kTransportError and clear active_conn_handler");
    }
    {
        H2cServer server(H2cServerBuilder<>()
            .host("127.0.0.1")
            .port(occupied_port)
            .io_scheduler_count(1)
            .parallel_scheduler_count(0)
            .stream_handler([](Http2Stream::ptr) -> Task<void> { co_return; })
            .build_config());
        const auto res = server.start([](Http2ConnContext&) -> Task<void> { co_return; });
        require(!res.has_value() &&
                    res.error().code == galay::api::ApiErrorCode::kTransportError &&
                    !server.m_stream_handler &&
                    !server.m_config.stream_handler,
                "R1-52: start(active_conn_handler) on occupied port must return kTransportError and clear stream_handler");
    }
    ::close(blocker_fd);

    // 2. custom_affinity with GALAY_RUNTIME_SCHEDULER_COUNT_AUTO
    const size_t hw = std::thread::hardware_concurrency();
    const size_t resolved = hw > 0 ? hw : 4;
    std::vector<uint32_t> auto_cpus(resolved, 0);
    std::vector<uint32_t> wrong_cpus(resolved + 1, 0);

    H2cServerBuilder<> h2c_auto_builder;
    require(!h2c_auto_builder.custom_affinity(wrong_cpus, auto_cpus),
            "R1-52: H2cServerBuilder::custom_affinity must reject wrong CPU vector length under AUTO");
    require(h2c_auto_builder.custom_affinity(auto_cpus, auto_cpus),
            "R1-52: H2cServerBuilder::custom_affinity must resolve GALAY_RUNTIME_SCHEDULER_COUNT_AUTO");

#ifdef GALAY_SSL_FEATURE_ENABLED
    H2ServerBuilder<> h2_auto_builder;
    require(!h2_auto_builder.custom_affinity(auto_cpus, wrong_cpus),
            "R1-52: H2ServerBuilder::custom_affinity must reject wrong CPU vector length under AUTO");
    require(h2_auto_builder.custom_affinity(auto_cpus, auto_cpus),
            "R1-52: H2ServerBuilder::custom_affinity must resolve GALAY_RUNTIME_SCHEDULER_COUNT_AUTO");
#endif
}

void test_r1_58_max_body_size_and_single_copy_frame_queue_disable()
{
    // 1. Server max_body_size = 64 resets oversized stream with RST_STREAM(kRefusedStream)
    //    before buffering past 64B, while sibling stream on the same connection succeeds!
    {
        const uint16_t port = pick_port();
        require(port != 0, "pick_port failed");
        std::atomic<size_t> max_observed_handler_body{0};

        H2cServer server(H2cServerBuilder<>()
            .host("127.0.0.1")
            .port(port)
            .io_scheduler_count(1)
            .parallel_scheduler_count(0)
            .max_body_size(64)
            .stream_handler([&](Http2Stream::ptr stream) -> Task<void> {
                require(stream->is_frame_queue_enabled(),
                        "R1-58: stream_handler mode must retain stream frame queue");
                auto done = co_await stream->wait_request_complete();
                if (!done || stream->is_frame_queue_closed() || !stream->is_end_stream_received()) {
                    co_return;
                }
                const size_t sz = stream->request().body.size();
                size_t prev = max_observed_handler_body.load(std::memory_order_relaxed);
                while (sz > prev &&
                       !max_observed_handler_body.compare_exchange_weak(prev, sz)) {}
                const std::string reply = "len=" + std::to_string(sz);
                (void)co_await stream->reply_headers_and_data(
                    Http2Headers().status(200).content_type("text/plain").content_length(reply.size()),
                    reply);
            })
            .build_config());
        require(server.start().has_value(), "R1-58 H2cServer start failed");

        Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        require(rt.start().has_value(), "rt start failed");
        auto ok = rt.block_on_io([port]() -> Task<bool> {
            H2cClient client(H2cClientBuilder().build());
            auto c = co_await client.connect("127.0.0.1", port, true);
            if (!c || !*c) co_return false;

            // Stream 1 exceeds 64B (40B + 40B = 80B) -> must receive RST_STREAM(kRefusedStream)
            auto* mgr = client.get_conn()->stream_manager();
            auto s1 = mgr->allocate_stream();
            if (!s1) {
                (void)co_await client.shutdown();
                co_return false;
            }
            s1->send_headers({
                {":method", "POST"},
                {":scheme", "http"},
                {":authority", "localhost"},
                {":path", "/too-big"},
            }, false, true);
            s1->send_data(std::string(40, 'A'), false);
            s1->send_data(std::string(40, 'B'), true);
            (void)co_await s1->wait_response_complete();
            const bool s1_refused =
                s1->has_go_away_error() &&
                s1->go_away_error()->error_code == Http2ErrorCode::kRefusedStream;

            // Stream 3 on the SAME connection with 32B body must succeed!
            auto s3 = client.post("/fits", std::string(32, 'C'), "text/plain");
            if (!s3) {
                (void)co_await client.shutdown();
                co_return false;
            }
            auto done3 = co_await s3->wait_response_complete();
            const bool s3_ok = done3.has_value() &&
                               s3->response().status == 200 &&
                               s3->response().body == "len=32";
            (void)co_await client.shutdown();
            co_return s1_refused && s3_ok;
        }());
        rt.stop();
        server.stop();
        require(ok.has_value() && *ok && max_observed_handler_body.load() <= 64,
                "R1-58: server max_body_size must reset oversized stream with REFUSED_STREAM without killing sibling streams");
    }

    // 2. max_body_size = 0 (unlimited) allows bodies > 64B, and router connection disables stream frame queue
    {
        AsyncTcpSocket sock(GHandle{-1});
        Http2Conn conn(std::move(sock));
        conn.set_is_client(false);
        conn.runtime_config().max_body_size = 0;
        conn.runtime_config().stream_frame_queue_enabled = false;
        Http2StreamManager mgr(conn);

        HpackEncoder enc;
        const std::string hdr = enc.encode({
            {":method", "POST"},
            {":scheme", "http"},
            {":authority", "localhost"},
            {":path", "/unlimited"},
        });
        const std::string body(1024, 'U');
        const std::string wire =
            raw_frame(Http2FrameType::Headers, Http2FrameFlags::kEndHeaders, 1, hdr) +
            raw_frame(Http2FrameType::Data, Http2FrameFlags::kEndStream, 1, body);
        conn.feed_data(wire.data(), wire.size());
        auto frames = conn.parse_buffered_frames(8);
        require(frames.has_value() && mgr.process_parsed_frame_batch(*frames),
                "R1-58: unlimited max_body_size=0 frame processing failed");
        auto s1 = conn.get_stream(1);
        require(s1 != nullptr &&
                    !s1->is_frame_queue_enabled() &&
                    !s1->m_frame_channel.try_recv().has_value() &&
                    s1->request().body.size() == 1024,
                "R1-58: router stream must disable m_frame_channel double-buffering while assembling body");
    }

    // 3. Client max_body_size = 64 resets oversized response DATA with RST_STREAM(kRefusedStream)
    {
        AsyncTcpSocket sock(GHandle{-1});
        Http2Conn conn(std::move(sock));
        conn.set_is_client(true);
        conn.runtime_config().max_body_size = 64;
        conn.init_stream_manager();
        auto* mgr = conn.stream_manager();
        auto s1 = mgr->allocate_stream();
        s1->set_frame_queue_enabled(false);
        s1->send_headers({
            {":method", "GET"},
            {":scheme", "https"},
            {":authority", "localhost"},
            {":path", "/big-resp"},
        }, true, true);
        while (mgr->m_send_channel.try_recv().has_value()) {}

        HpackEncoder enc;
        const std::string h200 = enc.encode({{":status", "200"}});
        const std::string wire =
            raw_frame(Http2FrameType::Headers, Http2FrameFlags::kEndHeaders, 1, h200) +
            raw_frame(Http2FrameType::Data, Http2FrameFlags::kEndStream, 1, std::string(65, 'R'));
        conn.feed_data(wire.data(), wire.size());
        auto frames = conn.parse_buffered_frames(8);
        require(frames.has_value() && mgr->process_parsed_frame_batch(*frames),
                "R1-58: client max_body_size frame batch must not kill connection");
        require(s1->response().body.empty() &&
                    has_rst_with_code(*mgr, 1, Http2ErrorCode::kRefusedStream) &&
                    s1->has_go_away_error() &&
                    s1->go_away_error()->error_code == Http2ErrorCode::kRefusedStream,
                "R1-58: client max_body_size must reject oversized response before buffering with RST_STREAM(REFUSED_STREAM)");
    }

    // 4. R1-92: Unified Http2ClientConfigBase / Http2ClientBuilderBase parity across H2cClientBuilder & H2ClientBuilder
    {
        static_assert(std::is_base_of_v<Http2ClientConfigBase, H2cClientConfig>);
        const auto h2c_cfg = H2cClientBuilder()
            .ping_enabled(false)
            .ping_interval(std::chrono::milliseconds(1500))
            .ping_timeout(std::chrono::milliseconds(500))
            .settings_ack_timeout(std::chrono::milliseconds(2000))
            .graceful_shutdown_rtt(std::chrono::milliseconds(50))
            .graceful_shutdown_timeout(std::chrono::milliseconds(2500))
            .flow_control_target_window(131072)
            .prior_knowledge(true)
            .build_config();
        require(!h2c_cfg.ping_enabled &&
                    h2c_cfg.ping_interval == std::chrono::milliseconds(1500) &&
                    h2c_cfg.flow_control_target_window == 131072 &&
                    h2c_cfg.prior_knowledge,
                "R1-92: H2cClientBuilder must populate shared Http2ClientConfigBase fields");
#ifdef GALAY_SSL_FEATURE_ENABLED
        static_assert(std::is_base_of_v<Http2ClientConfigBase, H2ClientConfig>);
        const auto h2_cfg = H2ClientBuilder()
            .ping_enabled(false)
            .ping_interval(std::chrono::milliseconds(1500))
            .ping_timeout(std::chrono::milliseconds(500))
            .settings_ack_timeout(std::chrono::milliseconds(2000))
            .graceful_shutdown_rtt(std::chrono::milliseconds(50))
            .graceful_shutdown_timeout(std::chrono::milliseconds(2500))
            .flow_control_target_window(131072)
            .verify_peer(true)
            .ca_path("/tmp/ca.pem")
            .build_config();
        require(!h2_cfg.ping_enabled &&
                    h2_cfg.ping_interval == std::chrono::milliseconds(1500) &&
                    h2_cfg.ping_timeout == std::chrono::milliseconds(500) &&
                    h2_cfg.settings_ack_timeout == std::chrono::milliseconds(2000) &&
                    h2_cfg.graceful_shutdown_rtt == std::chrono::milliseconds(50) &&
                    h2_cfg.graceful_shutdown_timeout == std::chrono::milliseconds(2500) &&
                    h2_cfg.flow_control_target_window == 131072 &&
                    h2_cfg.verify_peer &&
                    h2_cfg.ca_path == "/tmp/ca.pem",
                "R1-92: H2ClientBuilder must expose all shared runtime/flow-control settings from Http2ClientBuilderBase");
#endif
    }
}

void test_r4_batch1_timeout_ownership_wake_gate_and_hotpath()
{
    // 1. R4-01: H2cUpgradeAwaitable & BufferedFastPathOperation timeout ownership delegation
    {
        static_assert(requires(H2cUpgradeAwaitable& op, InlineIoTimeoutTimer* timer) {
            { op.owns_io_registration() } -> std::convertible_to<bool>;
            { op.owned_io_slot_mask() } -> std::convertible_to<uint8_t>;
            { op.io_registration_controller() } -> std::convertible_to<IOController*>;
            op.bind_inline_timeout_timer(timer);
            op.cancel_bound_timeout_timer();
            op.mark_timeout();
        });

        using TcpReadOp = decltype(std::declval<Http2Conn&>().read_frames_batch(4));
        static_assert(requires(TcpReadOp& op, InlineIoTimeoutTimer* timer) {
            { op.owns_io_registration() } -> std::convertible_to<bool>;
            { op.owned_io_slot_mask() } -> std::convertible_to<uint8_t>;
            { op.io_registration_controller() } -> std::convertible_to<IOController*>;
            op.bind_inline_timeout_timer(timer);
            op.cancel_bound_timeout_timer();
            op.mark_timeout();
        });

        // 1a. H2cUpgradeAwaitable::timeout() against a silent TCP peer
        const int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        require(listen_fd >= 0, "R4-01: failed to create silent TCP listener");
        int reuse = 1;
        (void)::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        require(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0,
                "R4-01: failed to bind silent TCP listener");
        require(::listen(listen_fd, 4) == 0, "R4-01: failed to listen");
        socklen_t addr_len = sizeof(addr);
        require(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0,
                "R4-01: getsockname failed");
        const uint16_t port = ntohs(addr.sin_port);

        std::atomic<bool> release_peer{false};
        std::thread peer_thread([listen_fd, &release_peer]() {
            const int accepted = ::accept(listen_fd, nullptr, nullptr);
            if (accepted >= 0) {
                while (!release_peer.load(std::memory_order_acquire)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                (void)::close(accepted);
            }
            (void)::close(listen_fd);
        });

        Runtime runtime = RuntimeBuilder()
            .io_scheduler_count(1)
            .parallel_scheduler_count(0)
            .build();
        auto rt_start = runtime.start();
        require(rt_start.has_value(), "R4-01: runtime start failed");
        auto* scheduler = runtime.get_next_io_scheduler();
        require(scheduler != nullptr, "R4-01: missing IO scheduler");

        std::atomic<bool> upgrade_done{false};
        std::atomic<bool> upgrade_timed_out_ok{false};
        auto upgrade_task = [port, &upgrade_done, &upgrade_timed_out_ok]() -> Task<void> {
            H2cClient client(H2cClientBuilder().build());
            auto connected = co_await client.connect("127.0.0.1", port);
            if (!connected || !*connected) {
                upgrade_done.store(true, std::memory_order_release);
                co_return;
            }
            auto upgraded = co_await client.upgrade("/timeout-test")
                                .timeout(std::chrono::milliseconds(60));
            if (!upgraded &&
                upgraded.error().code() == Http2ErrorCode::kConnectError &&
                upgraded.error().message() == "upgrade timeout") {
                upgrade_timed_out_ok.store(true, std::memory_order_release);
            }
            upgrade_done.store(true, std::memory_order_release);
            co_return;
        };
        require(schedule_task(scheduler, upgrade_task()),
                "R4-01: failed to schedule H2cUpgradeAwaitable timeout task");

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!upgrade_done.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        // 1b. BufferedFastPathOperation::timeout() on Http2Conn::read_frame()
        int pair_fds[2] = {-1, -1};
        require(::socketpair(AF_UNIX, SOCK_STREAM, 0, pair_fds) == 0,
                "R4-01: socketpair failed");

        std::atomic<bool> read_done{false};
        std::atomic<bool> read_timed_out_ok{false};
        auto read_task = [fd = pair_fds[0], &read_done, &read_timed_out_ok]() -> Task<void> {
            AsyncTcpSocket sock(GHandle{fd});
            auto nb = sock.option().handle_non_block();
            if (!nb) {
                read_done.store(true, std::memory_order_release);
                co_return;
            }
            Http2Conn conn(std::move(sock));
            auto frame_res = co_await conn.read_frames_batch(4).timeout(std::chrono::milliseconds(60));
            const bool owner_cleared =
                conn.socket().controller() != nullptr &&
                conn.socket().controller()->m_sequence_owner[IOController::READ] == nullptr;
            if (!frame_res && owner_cleared) {
                read_timed_out_ok.store(true, std::memory_order_release);
            }
            read_done.store(true, std::memory_order_release);
            co_return;
        };
        require(schedule_task(scheduler, read_task()),
                "R4-01: failed to schedule BufferedFastPathOperation timeout task");

        const auto read_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!read_done.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < read_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        release_peer.store(true, std::memory_order_release);
        (void)::close(pair_fds[1]);
        runtime.stop();
        peer_thread.join();

        require(upgrade_done.load(std::memory_order_acquire) &&
                    upgrade_timed_out_ok.load(std::memory_order_acquire),
                "R4-01: H2cUpgradeAwaitable::timeout() must time out cleanly with kConnectError('upgrade timeout')");
        require(read_done.load(std::memory_order_acquire) &&
                    read_timed_out_ok.load(std::memory_order_acquire),
                "R4-01: BufferedFastPathOperation::timeout() must time out cleanly and clear READ sequence owner");
    }

    // 2. R4-05: Wait-free detail::SslLoopWakeGate semantics & concurrent stress
    {
        galay::http2::detail::SslLoopWakeGate gate;
        auto t1 = TimeoutTimer::create(std::chrono::hours(1));
        gate.arm(t1);
        gate.trigger();
        require(t1->timeouted(), "R4-05: SslLoopWakeGate::trigger() must wake armed timer");
        gate.trigger(); // idempotent when empty

        auto t2 = TimeoutTimer::create(std::chrono::hours(1));
        gate.arm(t2);
        gate.disarm(t2);
        gate.trigger();
        require(!t2->timeouted(), "R4-05: SslLoopWakeGate::disarm() must prevent subsequent trigger()");

        std::atomic<bool> stop{false};
        std::vector<std::thread> trigger_threads;
        for (int i = 0; i < 3; ++i) {
            trigger_threads.emplace_back([&gate, &stop]() {
                while (!stop.load(std::memory_order_acquire)) {
                    gate.trigger();
                }
            });
        }

        for (int iter = 0; iter < 5000; ++iter) {
            auto timer = TimeoutTimer::create(std::chrono::hours(1));
            gate.arm(timer);
            if ((iter & 1) == 0) {
                gate.disarm(timer);
            } else {
                gate.trigger();
            }
        }

        stop.store(true, std::memory_order_release);
        for (auto& th : trigger_threads) {
            th.join();
        }
    }
}

} // namespace

int main()
{
    test_reconnect_during_shutdown();
    test_rfc9113_frame_and_continuation_guards();
    test_h2c_upgrade_priorknowledge_and_fallback();
    test_p0_batch_waiter_static_canonical_range_cache_and_h2c_limit();
    test_p1_h2_protocol_flow_control_hpack_and_lifecycle_regressions();
    test_p2_h2_unknown_frame_trailers_and_decode_target_regressions();
    test_r1_32_header_content_length_host_upgrade_and_plugin_regressions();
    test_r1_52_server_start_error_propagation_and_auto_affinity();
    test_r1_58_max_body_size_and_single_copy_frame_queue_disable();
    test_r4_batch1_timeout_ownership_wake_gate_and_hotpath();
    std::cout << "T95-H2ProtocolSecurityRegressions PASS\n";
    return 0;
}
