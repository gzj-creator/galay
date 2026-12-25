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

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <filesystem>
#include <fstream>
#include <galay/cpp/galay-http2/builder/http2_frame_builder.h>
#include <galay/cpp/galay-http2/server/h2_static_file.h>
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

    // 3. P1-40: send_frame_batch_internal must enforce connection & stream send windows without dropping DATA
    {
        auto s = Http2Stream::create(1);
        std::vector<Http2OutgoingFrame> out_q;
        HpackEncoder enc;
        HpackDecoder dec;
        int32_t conn_send_win = 10;
        s->attach_io(&out_q, &enc, &dec, &conn_send_win, 16384, 65536);
        s->m_send_window = 100;
        s->set_state(Http2StreamState::Open);

        std::vector<Http2Frame::uptr> frames;
        frames.push_back(Http2FrameBuilder::data(1, "0123456789ABCDEF", true)); // 16B > 10B conn_send_win
        auto waiter = std::make_shared<Http2OutgoingFrame::Waiter>();
        s->send_frame_batch_internal(std::move(frames), waiter);

        require(conn_send_win == 0 &&
                    s->send_window() == 90 &&
                    out_q.size() == 1 &&
                    !s->m_pending_data.empty() &&
                    !s->is_end_stream_sent(),
                "P1-40: send_frame_batch_internal must respect conn_send_window and queue remaining 6B in m_pending_data");

        // Replenish conn_send_win and flush remaining 6B + END_STREAM
        conn_send_win = 20;
        require(s->flush_pending_data(), "P1-40: flush_pending_data must send remaining 6B after window update");
        require(conn_send_win == 14 &&
                    s->send_window() == 84 &&
                    out_q.size() == 2 &&
                    s->m_pending_data.empty() &&
                    s->is_end_stream_sent(),
                "P1-40: remaining DATA bytes and END_STREAM must flush cleanly without loss");
    }

    // 3b. P1-40b: Trailer HEADERS(END_STREAM) must NOT overtake flow-control-blocked DATA in batch or sequential send
    {
        auto parse_frame_type = [](const Http2OutgoingFrame& item) -> Http2FrameType {
            std::string wire;
            item.append_to(wire);
            require(wire.size() >= kHttp2FrameHeaderLength, "serialized frame too short");
            return Http2FrameParser::parse_header(reinterpret_cast<const uint8_t*>(wire.data())).type;
        };

        // Case 1: send_frame_batch_internal([DATA(16B, end_stream=false), HEADERS(trailers, end_stream=true)])
        {
            auto s = Http2Stream::create(1);
            std::vector<Http2OutgoingFrame> out_q;
            HpackEncoder enc;
            HpackDecoder dec;
            int32_t conn_send_win = 10;
            s->attach_io(&out_q, &enc, &dec, &conn_send_win, 16384, 65536);
            s->m_send_window = 100;
            s->set_state(Http2StreamState::Open);

            const std::string trailer_block = enc.encode({{"x-trailer", "done"}});
            std::vector<Http2Frame::uptr> frames;
            frames.push_back(Http2FrameBuilder::data(1, "0123456789ABCDEF", false));
            frames.push_back(Http2FrameBuilder::headers(1, trailer_block, true, true));
            auto waiter = std::make_shared<Http2OutgoingFrame::Waiter>();
            s->send_frame_batch_internal(std::move(frames), waiter);

            require(out_q.size() == 1 &&
                        parse_frame_type(out_q[0]) == Http2FrameType::Data &&
                        out_q[0].waiter == nullptr &&
                        !s->is_end_stream_sent() &&
                        s->state() == Http2StreamState::Open &&
                        !waiter->wait().await_ready(),
                    "P1-40b: trailer HEADERS(END_STREAM) in batch must wait behind window-blocked DATA");

            conn_send_win = 20;
            require(s->flush_pending_data(), "P1-40b: flush_pending_data must flush remaining DATA + trailer HEADERS");
            require(out_q.size() == 3 &&
                        parse_frame_type(out_q[1]) == Http2FrameType::Data &&
                        out_q[1].waiter == nullptr &&
                        parse_frame_type(out_q[2]) == Http2FrameType::Headers &&
                        out_q[2].waiter == waiter &&
                        s->is_end_stream_sent() &&
                        s->state() == Http2StreamState::HalfClosedLocal,
                    "P1-40b: remaining DATA must emit before trailer HEADERS(END_STREAM)");
        }

        // Case 2: sequential send_data(..., false) followed by send_headers(trailers, true) while window-blocked
        {
            auto s = Http2Stream::create(3);
            std::vector<Http2OutgoingFrame> out_q;
            HpackEncoder enc;
            HpackDecoder dec;
            int32_t conn_send_win = 10;
            s->attach_io(&out_q, &enc, &dec, &conn_send_win, 16384, 65536);
            s->m_send_window = 100;
            s->set_state(Http2StreamState::Open);

            s->send_data("0123456789ABCDEF", false);
            s->send_headers({{"x-seq-trailer", "ok"}}, true, true);
            require(out_q.size() == 1 &&
                        parse_frame_type(out_q[0]) == Http2FrameType::Data &&
                        !s->is_end_stream_sent() &&
                        s->state() == Http2StreamState::Open,
                    "P1-40b: sequential send_headers(trailers) must queue behind window-blocked DATA");

            conn_send_win = 20;
            require(s->flush_pending_data(), "P1-40b: flush_pending_data must flush sequential DATA + trailer HEADERS");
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

} // namespace

int main()
{
    test_rfc9113_frame_and_continuation_guards();
    test_h2c_upgrade_priorknowledge_and_fallback();
    test_p0_batch_waiter_static_canonical_range_cache_and_h2c_limit();
    test_p1_h2_protocol_flow_control_hpack_and_lifecycle_regressions();
    test_p2_h2_unknown_frame_trailers_and_decode_target_regressions();
    std::cout << "T95-H2ProtocolSecurityRegressions PASS\n";
    return 0;
}
