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

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <galay/cpp/galay-http2/builder/http2_frame_builder.h>
#include <galay/cpp/galay-http2/protoc/http2_hpack.h>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-http/server/http_server.h>
#include <galay/cpp/galay-http/builder/http_builder.h>
#define private public
#include <galay/cpp/galay-http2/kernel/stream_manager.h>
#undef private
#include <galay/cpp/galay-http2/client/h2c_client.h>
#include <galay/cpp/galay-http2/server/http2_server.h>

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
        H2cClient<> client(H2cClientBuilder().build());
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
        H2cClient<> client(H2cClientBuilder().build());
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

} // namespace

int main()
{
    test_rfc9113_frame_and_continuation_guards();
    test_h2c_upgrade_priorknowledge_and_fallback();
    std::cout << "T95-H2ProtocolSecurityRegressions PASS\n";
    return 0;
}
