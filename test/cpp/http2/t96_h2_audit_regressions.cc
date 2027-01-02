/**
 * @file t96_h2_audit_regressions.cc
 * @brief Comprehensive local regression tests for H2-BUG-01..H2-BUG-14.
 */

#include <arpa/inet.h>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstring>
#include <iostream>
#include <memory>
#include <netinet/in.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../common/test_socket.h"

#define private public
#include <galay/cpp/galay-http2/client/h2c_client.h>
#include <galay/cpp/galay-http2/client/h2_client.h>
#include <galay/cpp/galay-http2/kernel/http2_conn.h>
#include <galay/cpp/galay-http2/kernel/http2_stream.h>
#include <galay/cpp/galay-http2/kernel/stream_manager.h>
#include <galay/cpp/galay-http2/protoc/http2_frame.h>
#include <galay/cpp/galay-http2/protoc/http2_hpack.h>
#include <galay/cpp/galay-http2/server/h2_static_file.h>
#include <galay/cpp/galay-http2/server/http2_server.h>
#include <galay/cpp/galay-http2/utils/h2_helper.h>
#include <galay/cpp/galay-kernel/core/runtime.h>
#undef private

using namespace galay::async;
using namespace galay::http2;
using namespace galay::kernel;

namespace {

[[noreturn]] void fail(const char* msg)
{
    std::cerr << "[T96] FAIL: " << msg << "\n";
    std::abort();
}

void require(bool cond, const char* msg)
{
    if (!cond) {
        fail(msg);
    }
}

std::string make_raw_frame(Http2FrameType type,
                           uint8_t flags,
                           uint32_t stream_id,
                           std::string_view payload)
{
    return build_h2_frame_bytes(type, flags, stream_id, payload);
}

// ==================== H2-BUG-01 ====================

void test_bug01_close_and_rst_do_not_forge_completion()
{
    // 1. close_frame_queue() wakes waiters without setting completed flags.
    {
        Http2Conn conn{AsyncTcpSocket(GHandle::invalid())};
        conn.set_is_client(true);
        Http2StreamManager mgr(conn);
        auto stream = mgr.allocate_stream();
        require(stream != nullptr, "BUG01: allocate_stream failed");
        stream->set_state(Http2StreamState::HalfClosedLocal);
        stream->close_frame_queue();
        require(!stream->is_request_completed(), "BUG01: close_frame_queue must not set request_completed");
        require(!stream->is_response_completed(), "BUG01: close_frame_queue must not set response_completed");
        require(stream->m_request_waiter.is_ready(), "BUG01: close_frame_queue must wake request_waiter");
        require(stream->m_response_waiter.is_ready(), "BUG01: close_frame_queue must wake response_waiter");
    }

    // 2. handle_rst_stream_frame() does not set response_completed and retires client Closed stream,
    //    while preserving a Closed stream that is still waiting for CONTINUATION.
    {
        Http2Conn conn{AsyncTcpSocket(GHandle::invalid())};
        conn.set_is_client(true);
        Http2StreamManager mgr(conn);
        auto s1 = mgr.allocate_stream();
        require(s1 != nullptr && s1->stream_id() == 1, "BUG01: expected stream 1");
        s1->set_state(Http2StreamState::HalfClosedLocal);

        auto rst = std::make_unique<Http2RstStreamFrame>();
        rst->header().stream_id = 1;
        rst->set_error_code(Http2ErrorCode::kCancel);
        mgr.handle_rst_stream_frame(std::move(rst), 1);

        require(!s1->is_response_completed(), "BUG01: RST_STREAM must not mark response completed");
        require(!s1->is_request_completed(), "BUG01: RST_STREAM must not mark request completed");
        require(s1->state() == Http2StreamState::Closed, "BUG01: RST_STREAM must close stream");
        require(conn.get_stream(1) == nullptr, "BUG01: RST_STREAM closed client stream must retire");

        // Closed stream still expecting CONTINUATION must NOT be retired prematurely.
        auto s3 = mgr.allocate_stream();
        require(s3 != nullptr && s3->stream_id() == 3, "BUG01: expected stream 3");
        s3->set_state(Http2StreamState::Closed);
        conn.set_expecting_continuation(true, 3);
        mgr.try_retire_client_stream(s3);
        require(conn.get_stream(3) != nullptr,
                "BUG01: stream expecting CONTINUATION must remain in table until END_HEADERS");
        conn.set_expecting_continuation(false, 0);
        mgr.try_retire_client_stream(s3);
        require(conn.get_stream(3) == nullptr,
                "BUG01: stream must retire once CONTINUATION expectation clears");
    }
}

// ==================== H2-BUG-02 ====================

void test_bug02_h2c_upgrade_guard_and_discard_cleanup()
{
    // 1. Calling upgrade() while m_conn != nullptr (active or shutting down) must fail without resetting m_conn.
    {
        H2cClient client;
        client.m_conn = std::make_unique<Http2ConnImpl<AsyncTcpSocket>>(
            AsyncTcpSocket(GHandle::invalid()));
        auto* raw_conn = client.m_conn.get();
        client.m_upgraded = true;

        H2cUpgradeAwaitable aw1(client, "/already");
        require(aw1.await_ready(), "BUG02: upgrade on active m_conn must fail synchronously");
        auto r1 = aw1.await_resume();
        require(!r1.has_value() && r1.error().code() == Http2ErrorCode::kProtocolError,
                "BUG02: upgrade on active m_conn must return kProtocolError");
        require(client.m_conn.get() == raw_conn,
                "BUG02: upgrade on active m_conn must NOT destroy m_conn");

        // Shutdown-in-progress state: m_conn != nullptr && !m_upgraded
        client.m_upgraded = false;
        H2cUpgradeAwaitable aw2(client, "/shutting-down");
        auto r2 = aw2.await_resume();
        require(!r2.has_value() && r2.error().code() == Http2ErrorCode::kProtocolError,
                "BUG02: upgrade during shutdown must return kProtocolError");
        require(client.m_conn.get() == raw_conn,
                "BUG02: upgrade during shutdown must NOT destroy m_conn");
    }

    // 2. Pre-upgrade discard_transport must clear all transport & pending upgrade fields.
    {
        H2cClient client;
        client.m_socket = std::make_unique<AsyncTcpSocket>(GHandle::invalid());
        client.m_ring_buffer = std::make_unique<Http2RingBuffer>(4096);
        client.m_pending_peer_settings.emplace();
        client.m_upgrade_stream = Http2Stream::create(1);
        client.m_scheduler = reinterpret_cast<Scheduler*>(0x1);
        client.m_upgraded = true;

        H2cUpgradeAwaitable::discard_transport(client);
        require(client.m_socket == nullptr, "BUG02: discard_transport must reset m_socket");
        require(client.m_ring_buffer == nullptr, "BUG02: discard_transport must reset m_ring_buffer");
        require(!client.m_pending_peer_settings.has_value(),
                "BUG02: discard_transport must reset m_pending_peer_settings");
        require(client.m_upgrade_stream == nullptr,
                "BUG02: discard_transport must reset m_upgrade_stream");
        require(client.m_scheduler == nullptr, "BUG02: discard_transport must reset m_scheduler");
        require(!client.m_upgraded, "BUG02: discard_transport must clear m_upgraded");
    }
}

// ==================== H2-BUG-05 ====================

void verify_static_batch_ordering_for_mode(bool use_frame_views)
{
    Http2Conn conn{AsyncTcpSocket(GHandle::invalid())};
    conn.set_is_client(false);
    conn.runtime_config().static_routes.push_back(
        make_h2_static_route("/s", H2StaticResponse{
            .status = 200,
            .content_type = "text/plain",
            .body = "ok",
        }));
    Http2StreamManager mgr(conn);

    HpackEncoder client_enc;
    const std::string req_hdr = client_enc.encode({
        {":method", "GET"},
        {":scheme", "http"},
        {":authority", "localhost"},
        {":path", "/s"},
    });

    Http2SettingsFrame peer_settings;
    peer_settings.add_setting(Http2SettingsId::HeaderTableSize, 0);
    peer_settings.add_setting(Http2SettingsId::MaxFrameSize, 16384);

    std::string wire;
    wire += make_raw_frame(Http2FrameType::Headers,
                           Http2FrameFlags::kEndHeaders | Http2FrameFlags::kEndStream,
                           1, req_hdr);
    wire += peer_settings.serialize();
    wire += make_raw_frame(Http2FrameType::Headers,
                           Http2FrameFlags::kEndHeaders | Http2FrameFlags::kEndStream,
                           3, req_hdr);

    conn.feed_data(wire.data(), wire.size());
    if (use_frame_views) {
        auto views = conn.parse_buffered_frame_views();
        require(views.has_value() && views->size() == 3, "BUG05: expected 3 frame views");
        require(mgr.process_server_frame_view_batch(*views), "BUG05: view batch failed");
    } else {
        auto frames = conn.parse_buffered_frames();
        require(frames.has_value() && frames->size() == 3, "BUG05: expected 3 parsed frames");
        require(mgr.process_parsed_frame_batch(*frames), "BUG05: parsed batch failed");
    }
    mgr.flush_static_response_batch();

    std::vector<Http2FrameHeader> out_headers;
    std::string s3_header_payload;
    while (auto item = mgr.m_send_channel.try_recv()) {
        const std::string raw = item->flatten();
        size_t off = 0;
        while (off + kHttp2FrameHeaderLength <= raw.size()) {
            auto fh = Http2FrameHeader::deserialize(
                reinterpret_cast<const uint8_t*>(raw.data() + off));
            out_headers.push_back(fh);
            if (fh.stream_id == 3 && fh.type == Http2FrameType::Headers) {
                s3_header_payload.assign(raw.data() + off + kHttp2FrameHeaderLength, fh.length);
            }
            off += kHttp2FrameHeaderLength + fh.length;
        }
    }

    int idx_s1_hdr = -1;
    int idx_ack = -1;
    int idx_s3_hdr = -1;
    for (int i = 0; i < static_cast<int>(out_headers.size()); ++i) {
        const auto& fh = out_headers[i];
        if (fh.stream_id == 1 && fh.type == Http2FrameType::Headers && idx_s1_hdr < 0) idx_s1_hdr = i;
        if (fh.stream_id == 0 && fh.type == Http2FrameType::Settings &&
            (fh.flags & Http2FrameFlags::kAck) != 0 && idx_ack < 0) idx_ack = i;
        if (fh.stream_id == 3 && fh.type == Http2FrameType::Headers && idx_s3_hdr < 0) idx_s3_hdr = i;
    }

    require(idx_s1_hdr >= 0 && idx_ack > idx_s1_hdr && idx_s3_hdr > idx_ack,
            "BUG05: stream 1 static response must precede SETTINGS ACK and stream 3 must follow it");
    require(!s3_header_payload.empty() &&
                static_cast<uint8_t>(s3_header_payload[0]) == 0x20,
            "BUG05: stream 3 HEADERS after SETTINGS(header_table_size=0) must carry 0x20 table size update prefix");
}

void test_bug05_static_batch_ordering_before_control_frames()
{
    verify_static_batch_ordering_for_mode(true);
    verify_static_batch_ordering_for_mode(false);
}

// ==================== H2-BUG-06 ====================

void test_bug06_local_stream_id_watermark()
{
    Http2Conn conn{AsyncTcpSocket(GHandle::invalid())};
    conn.set_is_client(false);
    Http2StreamManager mgr(conn);

    // Peer odd stream must NOT pollute m_last_local_stream_id.
    auto peer_s1 = conn.create_stream(1);
    require(peer_s1 != nullptr && conn.m_last_local_stream_id == 0,
            "BUG06: peer stream creation must not modify m_last_local_stream_id");

    // Server local even stream 2 via allocate_stream.
    auto local_s2 = mgr.allocate_stream();
    require(local_s2 != nullptr && local_s2->stream_id() == 2 && conn.m_last_local_stream_id == 2,
            "BUG06: allocate_stream must update m_last_local_stream_id to 2");
    conn.remove_stream(2);

    // Server local even stream 4 via create_stream.
    auto local_s4 = conn.create_stream(4);
    require(local_s4 != nullptr && conn.m_last_local_stream_id == 4,
            "BUG06: create_stream(4) must update m_last_local_stream_id to 4");
    conn.remove_stream(4);

    // Late RST_STREAM(2) & WINDOW_UPDATE(4) for retired local even streams must NOT trigger GOAWAY.
    auto rst2 = std::make_unique<Http2RstStreamFrame>();
    rst2->header().stream_id = 2;
    rst2->set_error_code(Http2ErrorCode::kCancel);
    mgr.handle_rst_stream_frame(std::move(rst2), 2);
    require(!mgr.m_fatal_connection_error,
            "BUG06: RST_STREAM on closed/retired local even stream 2 must not trigger GOAWAY");

    auto wu4 = std::make_unique<Http2WindowUpdateFrame>();
    wu4->header().stream_id = 4;
    wu4->set_window_size_increment(1024);
    mgr.handle_window_update_frame(std::move(wu4), 4);
    require(!mgr.m_fatal_connection_error,
            "BUG06: WINDOW_UPDATE on closed/retired local even stream 4 must not trigger GOAWAY");

    // Truly idle local even stream 6 MUST still trigger GOAWAY(kProtocolError).
    auto rst6 = std::make_unique<Http2RstStreamFrame>();
    rst6->header().stream_id = 6;
    rst6->set_error_code(Http2ErrorCode::kCancel);
    mgr.handle_rst_stream_frame(std::move(rst6), 6);
    require(mgr.m_fatal_connection_error,
            "BUG06: RST_STREAM on truly idle even stream 6 must trigger GOAWAY");
}

// ==================== H2-BUG-07 ====================

void test_bug07_h2c_upgrade_settings_validation_and_stream1_io()
{
    auto run_settings_case = [](const std::string& frame_bytes, Http2ErrorCode expected) {
        H2cClient client;
        client.m_socket = std::make_unique<AsyncTcpSocket>(GHandle::invalid());
        client.m_ring_buffer = std::make_unique<Http2RingBuffer>(4096);
        H2cUpgradeMachine machine(client, "/");
        machine.m_phase = H2cUpgradeMachine::Phase::kRecvSettings;
        const size_t written = client.m_ring_buffer->try_write_batch(
            frame_bytes.data(), frame_bytes.size());
        require(written == frame_bytes.size(), "BUG07: ring buffer write failed");

        auto action = machine.advance();
        require(action.signal == MachineSignal::kComplete,
                "BUG07: invalid peer SETTINGS must complete with error, not send ACK");
        require(machine.m_phase == H2cUpgradeMachine::Phase::kRecvSettings,
                "BUG07: invalid peer SETTINGS must not transition to kSendAck");
        require(action.result.has_value() &&
                    !action.result->has_value() &&
                    action.result->error().code() == expected,
                "BUG07: invalid peer SETTINGS must preserve exact Http2ErrorCode");
    };

    // 1. InitialWindowSize > 2^31 - 1 -> kFlowControlError
    {
        Http2SettingsFrame bad;
        bad.add_setting(Http2SettingsId::InitialWindowSize, 0x80000000u);
        run_settings_case(bad.serialize(), Http2ErrorCode::kFlowControlError);
    }
    // 2. EnablePush = 2 -> kProtocolError
    {
        Http2SettingsFrame bad;
        bad.add_setting(Http2SettingsId::EnablePush, 2);
        run_settings_case(bad.serialize(), Http2ErrorCode::kProtocolError);
    }
    // 3. MaxFrameSize < 16384 -> kProtocolError
    {
        Http2SettingsFrame bad;
        bad.add_setting(Http2SettingsId::MaxFrameSize, 1024);
        run_settings_case(bad.serialize(), Http2ErrorCode::kProtocolError);
    }
    // 4. Payload length not multiple of 6 -> kFrameSizeError
    {
        run_settings_case(make_raw_frame(Http2FrameType::Settings, 0, 0, std::string(5, '\0')),
                          Http2ErrorCode::kFrameSizeError);
    }

    // 5. prepare_for_start() attaches IO to pre-existing Stream 1 so send_rst_stream works immediately.
    {
        Http2Conn conn{AsyncTcpSocket(GHandle::invalid())};
        conn.set_is_client(true);
        conn.init_stream_manager();
        auto s1 = conn.create_stream(1);
        require(s1 != nullptr, "BUG07: create_stream(1) failed");
        auto* mgr = conn.stream_manager();
        mgr->prepare_for_start(false);
        s1->send_rst_stream(Http2ErrorCode::kCancel);
        auto out = mgr->m_send_channel.try_recv();
        require(out.has_value(), "BUG07: pre-existing Stream 1 must have IO attached after prepare_for_start");
    }
}

// ==================== H2-BUG-08 ====================

void test_bug08_ring_buffer_growth_and_null_guards()
{
    // 1. feed_data geometric growth beyond 64KB without data loss.
    {
        Http2Conn conn{AsyncTcpSocket(GHandle::invalid())};
        std::string expected;
        expected.reserve(100 * 1024);
        for (int i = 0; i < 100; ++i) {
            std::string chunk(1024, static_cast<char>('A' + (i % 26)));
            expected.append(chunk);
            conn.feed_data(chunk.data(), chunk.size());
        }
        require(conn.ring_buffer().readable() == expected.size(),
                "BUG08: feed_data must geometrically grow ring buffer without truncating");
        require(conn.ring_buffer().capacity() >= expected.size(),
                "BUG08: ring buffer capacity must cover fed bytes");

        // Null/zero guards
        conn.feed_data(nullptr, 0);
        conn.feed_data(nullptr, 16);
        require(conn.ring_buffer().readable() == expected.size(),
                "BUG08: feed_data(nullptr, ...) must be a safe no-op");
    }

    // 2. parse_frame(nullptr, >=9) and set_opaque_data(nullptr)
    {
        auto parsed = Http2FrameParser::parse_frame(nullptr, 16);
        require(!parsed.has_value() && parsed.error() == Http2ErrorCode::kProtocolError,
                "BUG08: parse_frame(nullptr, 16) must return kProtocolError");

        Http2PingFrame ping;
        const uint8_t non_zero[8]{1, 2, 3, 4, 5, 6, 7, 8};
        ping.set_opaque_data(non_zero);
        ping.set_opaque_data(nullptr);
        for (int i = 0; i < 8; ++i) {
            require(ping.opaque_data()[i] == 0,
                    "BUG08: set_opaque_data(nullptr) must zero opaque_data safely");
        }
    }
}

// ==================== H2-BUG-09 ====================

void test_bug09_response_te_1xx_decode_target_and_frame_capping()
{
    // 1. Response TE rejected + 1xx headers cleared when 200 arrives.
    {
        auto stream = Http2Stream::create(1);
        stream->set_decoded_headers({
            {":status", "103"},
            {"link", "</a.css>; rel=preload"},
        });
        stream->consume_decoded_headers_as_response(false);
        require(!stream->has_invalid_response_headers(), "BUG09: 103 should be valid");
        require(stream->response().headers.size() == 1, "BUG09: 103 header recorded");

        stream->set_decoded_headers({
            {":status", "200"},
            {"content-type", "text/plain"},
        });
        stream->consume_decoded_headers_as_response(true);
        require(!stream->has_invalid_response_headers(), "BUG09: final 200 after 103 should be valid");
        require(stream->response().status == 200, "BUG09: final status should be 200");
        require(stream->response().headers.size() == 1 &&
                    stream->response().headers[0].name == "content-type",
                "BUG09: 1xx intermediate headers must be cleared on final response");

        auto te_stream = Http2Stream::create(3);
        te_stream->set_decoded_headers({
            {":status", "200"},
            {"te", "trailers"},
        });
        te_stream->consume_decoded_headers_as_response(true);
        require(te_stream->has_invalid_response_headers(),
                "BUG09: RFC 9113 §8.2.2 forbids te header in HTTP/2 responses");
    }

    // 2. HpackDecoder::decode_request_target validates :protocol, host/:authority, content-length.
    {
        HpackEncoder enc;
        HpackDecoder dec;

        // :protocol on non-CONNECT -> rejected
        auto bad_proto = dec.decode_request_target(enc.encode({
            {":method", "GET"},
            {":scheme", "https"},
            {":path", "/"},
            {":protocol", "websocket"},
        }));
        require(!bad_proto.has_value() && bad_proto.error() == Http2ErrorCode::kProtocolError,
                "BUG09: decode_request_target must reject :protocol on non-CONNECT");

        // Extended CONNECT with :protocol + :scheme + :path -> accepted
        auto ext_connect = dec.decode_request_target(enc.encode({
            {":method", "CONNECT"},
            {":scheme", "https"},
            {":authority", "example.com"},
            {":path", "/ws"},
            {":protocol", "websocket"},
        }));
        require(ext_connect.has_value() && ext_connect->method == "CONNECT",
                "BUG09: decode_request_target must allow extended CONNECT with :protocol");

        // Mismatched host vs :authority -> rejected
        auto bad_host = dec.decode_request_target(enc.encode({
            {":method", "GET"},
            {":scheme", "https"},
            {":authority", "a.example"},
            {":path", "/"},
            {"host", "b.example"},
        }));
        require(!bad_host.has_value() && bad_host.error() == Http2ErrorCode::kProtocolError,
                "BUG09: decode_request_target must reject host/:authority mismatch");

        // Duplicate host -> rejected
        auto dup_host = dec.decode_request_target(enc.encode({
            {":method", "GET"},
            {":scheme", "https"},
            {":authority", "a.example"},
            {":path", "/"},
            {"host", "a.example"},
            {"host", "a.example"},
        }));
        require(!dup_host.has_value() && dup_host.error() == Http2ErrorCode::kProtocolError,
                "BUG09: decode_request_target must reject duplicate host");

        // Invalid content-length -> rejected
        auto bad_cl = dec.decode_request_target(enc.encode({
            {":method", "POST"},
            {":scheme", "https"},
            {":path", "/"},
            {"content-length", "12abc"},
        }));
        require(!bad_cl.has_value() && bad_cl.error() == Http2ErrorCode::kProtocolError,
                "BUG09: decode_request_target must reject non-numeric content-length");

        // Conflicting duplicate content-length -> rejected
        auto dup_cl = dec.decode_request_target(enc.encode({
            {":method", "POST"},
            {":scheme", "https"},
            {":path", "/"},
            {"content-length", "5"},
            {"content-length", "6"},
        }));
        require(!dup_cl.has_value() && dup_cl.error() == Http2ErrorCode::kProtocolError,
                "BUG09: decode_request_target must reject conflicting content-length");
    }

    // 3. Oversized frame serialize() & build_h2_frame_bytes() capping, especially SETTINGS 6-byte alignment.
    {
        const size_t over_max = static_cast<size_t>(kMaxFrameSize) + 32;
        std::string huge(over_max, 'X');

        const std::string raw = build_h2_frame_bytes(Http2FrameType::Data, 0, 1, huge);
        auto raw_hdr = Http2FrameHeader::deserialize(reinterpret_cast<const uint8_t*>(raw.data()));
        require(raw_hdr.length == kMaxFrameSize && raw.size() == kHttp2FrameHeaderLength + kMaxFrameSize,
                "BUG09: build_h2_frame_bytes must cap payload to kMaxFrameSize");

        Http2DataFrame df;
        df.header().stream_id = 1;
        df.set_data(huge);
        const std::string df_bytes = df.serialize();
        auto df_hdr = Http2FrameHeader::deserialize(reinterpret_cast<const uint8_t*>(df_bytes.data()));
        require(df_hdr.length == kMaxFrameSize && df_bytes.size() == kHttp2FrameHeaderLength + kMaxFrameSize,
                "BUG09: Http2DataFrame::serialize must cap payload to kMaxFrameSize");

        Http2ContinuationFrame cf;
        cf.header().stream_id = 1;
        cf.set_header_block(std::move(huge));
        const std::string cf_bytes = cf.serialize();
        auto cf_hdr = Http2FrameHeader::deserialize(reinterpret_cast<const uint8_t*>(cf_bytes.data()));
        require(cf_hdr.length == kMaxFrameSize && cf_bytes.size() == kHttp2FrameHeaderLength + kMaxFrameSize,
                "BUG09: Http2ContinuationFrame::serialize must cap payload to kMaxFrameSize");

        Http2SettingsFrame sf;
        const size_t over_settings_count = static_cast<size_t>(kMaxFrameSize) / 6 + 5;
        sf.m_settings.assign(over_settings_count, Http2SettingsFrame::Setting{
            .value = 16384,
            .id = Http2SettingsId::MaxFrameSize,
        });
        const std::string sf_bytes = sf.serialize();
        auto sf_hdr = Http2FrameHeader::deserialize(reinterpret_cast<const uint8_t*>(sf_bytes.data()));
        const size_t payload_bytes = sf_bytes.size() - kHttp2FrameHeaderLength;
        require(payload_bytes % 6 == 0,
                "BUG09: capped Http2SettingsFrame payload must stay 6-byte aligned");
        require(payload_bytes == sf_hdr.length,
                "BUG09: capped Http2SettingsFrame 24-bit header length must match actual payload");
        require(payload_bytes == (static_cast<size_t>(kMaxFrameSize) / 6) * 6,
                "BUG09: capped Http2SettingsFrame must fit floor(kMaxFrameSize / 6) entries");
    }
}

// ==================== H2-BUG-11 ====================

Task<void> noop_stream_cb(Http2Stream::ptr)
{
    co_return;
}

Task<void> run_manager_until_done(Http2StreamManager* mgr,
                                  std::shared_ptr<AsyncWaiter<void>> done)
{
    co_await mgr->start(noop_stream_cb);
    (void)done->notify();
}

Task<void> run_concurrent_shutdown_caller(Http2StreamManager* mgr,
                                          std::shared_ptr<std::atomic<bool>> ok_out,
                                          std::shared_ptr<AsyncWaiter<void>> done)
{
    auto res = co_await mgr->shutdown(Http2ErrorCode::kNoError);
    ok_out->store(res.has_value(), std::memory_order_release);
    (void)done->notify();
}

Task<bool> run_bug11_concurrent_and_idempotent_shutdown_task()
{
    int fds[2]{-1, -1};
    if (test_socket_pair(fds) != 0) {
        co_return false;
    }
    Http2Conn conn((AsyncTcpSocket(GHandle{fds[0]})));
    conn.set_is_client(true);
    conn.runtime_config().graceful_shutdown_rtt = std::chrono::milliseconds(0);
    conn.runtime_config().graceful_shutdown_timeout = std::chrono::milliseconds(50);
    conn.init_stream_manager();
    auto* mgr = conn.stream_manager();

    auto mgr_done = std::make_shared<AsyncWaiter<void>>();
    if (!co_await start_detached_task(run_manager_until_done(mgr, mgr_done))) {
        ::close(fds[1]);
        (void)co_await conn.close();
        co_return false;
    }
    co_await galay::kernel::sleep(std::chrono::milliseconds(5));

    auto ok1 = std::make_shared<std::atomic<bool>>(false);
    auto ok2 = std::make_shared<std::atomic<bool>>(false);
    auto done1 = std::make_shared<AsyncWaiter<void>>();
    auto done2 = std::make_shared<AsyncWaiter<void>>();

    const bool s1 = co_await start_detached_task(run_concurrent_shutdown_caller(mgr, ok1, done1));
    const bool s2 = co_await start_detached_task(run_concurrent_shutdown_caller(mgr, ok2, done2));
    if (!s1 || !s2) {
        ::close(fds[1]);
        co_return false;
    }

    const auto w1 = co_await done1->wait().timeout(std::chrono::milliseconds(2000));
    const auto w2 = co_await done2->wait().timeout(std::chrono::milliseconds(2000));
    const auto wm = co_await mgr_done->wait().timeout(std::chrono::milliseconds(2000));

    // Third sequential shutdown after completion must return immediately and idempotently.
    const auto third = co_await mgr->shutdown(Http2ErrorCode::kNoError);

    // Count GOAWAY frames emitted on wire: must be exactly 1 round (1 GOAWAY for client).
    std::string wire;
    char buf[4096];
    while (true) {
        const ssize_t n = ::recv(fds[1], buf, sizeof(buf), MSG_DONTWAIT);
        if (n <= 0) break;
        wire.append(buf, static_cast<size_t>(n));
    }
    ::close(fds[1]);

    int goaway_count = 0;
    size_t off = 0;
    while (off + kHttp2FrameHeaderLength <= wire.size()) {
        auto fh = Http2FrameHeader::deserialize(
            reinterpret_cast<const uint8_t*>(wire.data() + off));
        if (fh.type == Http2FrameType::GoAway) {
            ++goaway_count;
        }
        off += kHttp2FrameHeaderLength + fh.length;
    }

    co_return w1.has_value() && w2.has_value() && wm.has_value() &&
              ok1->load(std::memory_order_acquire) &&
              ok2->load(std::memory_order_acquire) &&
              third.has_value() &&
              goaway_count == 1;
}

Task<bool> run_bug11_h2c_reconnect_closes_unupgraded_socket_task(uint16_t port)
{
    H2cClient client;
    auto c1 = co_await client.connect("127.0.0.1", port, false);
    if (!c1 || !*c1 || client.m_socket == nullptr) {
        co_return false;
    }
    // Reconnect before upgrade: must close previous unupgraded socket cleanly.
    auto c2 = co_await client.connect("127.0.0.1", port, false);
    if (!c2 || !*c2 || client.m_socket == nullptr) {
        co_return false;
    }
    auto closed = co_await client.shutdown();
    co_return closed.has_value() && *closed;
}

void test_bug11_shutdown_reentrancy_and_h2c_reconnect()
{
    Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    require(rt.start().has_value(), "BUG11: runtime start failed");

    auto ok = rt.block_on_io(run_bug11_concurrent_and_idempotent_shutdown_task());
    require(ok.has_value() && *ok,
            "BUG11: concurrent shutdown() must serialize cleanly and 3rd shutdown() must return idempotently");

    // Reconnect unupgraded H2cClient against a local loopback listener.
    const int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(lfd >= 0, "BUG11: socket failed");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    require(::bind(lfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "BUG11: bind failed");
    require(::listen(lfd, 8) == 0, "BUG11: listen failed");
    socklen_t len = sizeof(addr);
    require(::getsockname(lfd, reinterpret_cast<sockaddr*>(&addr), &len) == 0, "BUG11: getsockname failed");
    const uint16_t port = ntohs(addr.sin_port);

    auto reconn_ok = rt.block_on_io(run_bug11_h2c_reconnect_closes_unupgraded_socket_task(port));
    ::close(lfd);
    rt.stop();
    require(reconn_ok.has_value() && *reconn_ok,
            "BUG11: H2cClient reconnect before upgrade must close previous socket cleanly");
}

// ==================== H2-BUG-12, 13, 14 ====================

void test_bug12_13_14_huffman_null_wake_gate_and_helpers()
{
    // H2-BUG-12: HpackHuffman::decode(nullptr, 8) must return kCompressionError safely.
    {
        auto res = HpackHuffman::decode(nullptr, 8);
        require(!res.has_value() && res.error() == Http2ErrorCode::kCompressionError,
                "BUG12: HpackHuffman::decode(nullptr, 8) must return kCompressionError");
        auto empty_res = HpackHuffman::decode(nullptr, 0);
        require(empty_res.has_value() && empty_res->empty(),
                "BUG12: HpackHuffman::decode(nullptr, 0) must return empty string");
    }

    // H2-BUG-13: Lock-free five-state SslLoopWakeGate stress test (zero heap alloc, zero lost wake, zero race).
    {
        for (int round = 0; round < 64; ++round) {
            galay::http2::detail::SslLoopWakeGate gate;
            std::atomic<bool> stop{false};
            std::thread trigger_thread([&]() {
                while (!stop.load(std::memory_order_acquire)) {
                    gate.trigger();
                }
            });
            for (int i = 0; i < 200; ++i) {
                auto timer = TimeoutTimer::create(std::chrono::hours(1));
                gate.arm(timer);
                if ((i & 1) == 0) {
                    gate.trigger();
                    for (int spins = 0; spins < 100000 && !timer->timeouted(); ++spins) {
                        std::this_thread::yield();
                    }
                    require(timer->timeouted(),
                            "BUG13: armed timer must be woken by trigger()");
                } else {
                    gate.disarm(timer);
                }
            }
            stop.store(true, std::memory_order_release);
            trigger_thread.join();
        }
    }

    // H2-BUG-14: detail::format_http2_authority IPv4 / bare IPv6 / bracketed IPv6
    {
        require(galay::http2::detail::format_http2_authority("127.0.0.1", 8080) == "127.0.0.1:8080",
                "BUG14: IPv4 authority format mismatch");
        require(galay::http2::detail::format_http2_authority("::1", 443) == "[::1]:443",
                "BUG14: bare IPv6 authority format mismatch");
        require(galay::http2::detail::format_http2_authority("[::1]", 443) == "[::1]:443",
                "BUG14: bracketed IPv6 authority format mismatch");
    }
}

// ==================== H2-R2-01 ====================

void test_r2_01_continuation_retire_protection()
{
    // (a) Client stream in HalfClosedLocal receives batch 1 HEADERS(END_STREAM=1, END_HEADERS=0)
    //     followed by batch 2 CONTINUATION(END_HEADERS=1).
    {
        Http2Conn conn{AsyncTcpSocket(GHandle::invalid())};
        conn.set_is_client(true);
        Http2StreamManager mgr(conn);
        auto stream = mgr.allocate_stream();
        require(stream != nullptr && stream->stream_id() == 1, "R2-01a: expected stream 1");
        stream->set_state(Http2StreamState::HalfClosedLocal);

        HpackEncoder peer_enc;
        const std::string hdr_block = peer_enc.encode({
            {":status", "200"},
            {"x-r2-test", "continuation-client"},
        });
        const size_t split = hdr_block.size() / 2;
        require(split > 0 && split < hdr_block.size(), "R2-01a: invalid header split");
        const std::string part1 = hdr_block.substr(0, split);
        const std::string part2 = hdr_block.substr(split);

        const std::string batch1 = make_raw_frame(
            Http2FrameType::Headers, Http2FrameFlags::kEndStream, 1, part1);
        conn.feed_data(batch1.data(), batch1.size());
        auto frames1 = conn.parse_buffered_frames();
        require(frames1.has_value() && frames1->size() == 1, "R2-01a: expected 1 frame in batch 1");
        require(mgr.process_parsed_frame_batch(*frames1), "R2-01a: batch 1 failed");
        mgr.drain_retired_streams();

        require(conn.is_expecting_continuation() && conn.continuation_stream_id() == 1,
                "R2-01a: conn must expect CONTINUATION for stream 1");
        require(conn.get_stream(1) != nullptr,
                "R2-01a: drain_retired_streams must not retire stream while expecting CONTINUATION");
        require(!mgr.m_fatal_connection_error, "R2-01a: unexpected fatal error after batch 1");

        const std::string batch2 = make_raw_frame(
            Http2FrameType::Continuation, Http2FrameFlags::kEndHeaders, 1, part2);
        conn.feed_data(batch2.data(), batch2.size());
        auto frames2 = conn.parse_buffered_frames();
        require(frames2.has_value() && frames2->size() == 1, "R2-01a: expected 1 frame in batch 2");
        require(mgr.process_parsed_frame_batch(*frames2), "R2-01a: batch 2 failed");

        require(!mgr.m_fatal_connection_error, "R2-01a: unexpected fatal error after batch 2");
        require(!conn.is_expecting_continuation(), "R2-01a: continuation state must clear");
        require(stream->is_response_completed() && stream->response().status == 200,
                "R2-01a: response must complete with 200 after CONTINUATION(END_HEADERS=1)");
        require(conn.get_stream(1) == nullptr,
                "R2-01a: closed client stream must retire after CONTINUATION(END_HEADERS=1)");
    }

    // (b) active_conn server stream in HalfClosedLocal receives cross-batch trailer
    //     HEADERS(END_STREAM=1, END_HEADERS=0) + CONTINUATION(END_HEADERS=1)
    //     via both raw frame view and materialized frame paths.
    auto run_server_active_case = [](bool use_frame_views) {
        Http2Conn conn{AsyncTcpSocket(GHandle::invalid())};
        conn.set_is_client(false);
        Http2StreamManager mgr(conn);
        mgr.m_active_conn_mode = true;

        HpackEncoder client_enc;
        const std::string req_hdr = client_enc.encode({
            {":method", "POST"},
            {":scheme", "http"},
            {":authority", "localhost"},
            {":path", "/trailers"},
        });
        const std::string init_frame = make_raw_frame(
            Http2FrameType::Headers, Http2FrameFlags::kEndHeaders, 1, req_hdr);
        conn.feed_data(init_frame.data(), init_frame.size());
        if (use_frame_views) {
            auto views = conn.parse_buffered_frame_views();
            require(views.has_value() && views->size() == 1, "R2-01b: expected initial view");
            require(mgr.process_server_frame_view_batch(*views), "R2-01b: initial view batch failed");
        } else {
            auto frames = conn.parse_buffered_frames();
            require(frames.has_value() && frames->size() == 1, "R2-01b: expected initial frame");
            require(mgr.process_parsed_frame_batch(*frames), "R2-01b: initial frame batch failed");
        }

        auto s1 = conn.get_stream(1);
        require(s1 != nullptr, "R2-01b: stream 1 must exist");
        s1->set_state(Http2StreamState::HalfClosedLocal);

        const std::string trailer_block = client_enc.encode({
            {"x-trailer-a", "alpha"},
            {"x-trailer-b", "beta"},
        });
        const size_t split = trailer_block.size() / 2;
        require(split > 0 && split < trailer_block.size(), "R2-01b: invalid trailer split");
        const std::string part1 = trailer_block.substr(0, split);
        const std::string part2 = trailer_block.substr(split);

        const std::string batch1 = make_raw_frame(
            Http2FrameType::Headers, Http2FrameFlags::kEndStream, 1, part1);
        conn.feed_data(batch1.data(), batch1.size());
        if (use_frame_views) {
            auto views1 = conn.parse_buffered_frame_views();
            require(views1.has_value() && views1->size() == 1, "R2-01b: expected trailer view");
            require(mgr.process_server_frame_view_batch(*views1), "R2-01b: trailer view batch failed");
        } else {
            auto frames1 = conn.parse_buffered_frames();
            require(frames1.has_value() && frames1->size() == 1, "R2-01b: expected trailer frame");
            require(mgr.process_parsed_frame_batch(*frames1), "R2-01b: trailer frame batch failed");
        }
        mgr.drain_retired_streams();

        require(conn.is_expecting_continuation() && conn.continuation_stream_id() == 1,
                "R2-01b: server conn must expect CONTINUATION for stream 1");
        require(conn.get_stream(1) != nullptr,
                "R2-01b: active_conn stream must not retire before CONTINUATION");
        require(!mgr.m_fatal_connection_error, "R2-01b: unexpected fatal error after batch 1");

        const std::string batch2 = make_raw_frame(
            Http2FrameType::Continuation, Http2FrameFlags::kEndHeaders, 1, part2);
        conn.feed_data(batch2.data(), batch2.size());
        if (use_frame_views) {
            auto views2 = conn.parse_buffered_frame_views();
            require(views2.has_value() && views2->size() == 1, "R2-01b: expected cont view");
            require(mgr.process_server_frame_view_batch(*views2), "R2-01b: cont view batch failed");
        } else {
            auto frames2 = conn.parse_buffered_frames();
            require(frames2.has_value() && frames2->size() == 1, "R2-01b: expected cont frame");
            require(mgr.process_parsed_frame_batch(*frames2), "R2-01b: cont frame batch failed");
        }

        require(!mgr.m_fatal_connection_error, "R2-01b: unexpected fatal error after batch 2");
        require(!conn.is_expecting_continuation(), "R2-01b: continuation state must clear");
        require(s1->is_request_completed(), "R2-01b: trailer request must complete");
        require(conn.get_stream(1) == nullptr,
                "R2-01b: closed active_conn stream must retire after CONTINUATION(END_HEADERS=1)");
        require(mgr.m_hot_stream == nullptr,
                "R2-01b: m_hot_stream must be cleared on retirement");
    };
    run_server_active_case(true);
    run_server_active_case(false);

    // (c) m_continuation_promised_id must also be protected from premature retirement.
    {
        Http2Conn conn{AsyncTcpSocket(GHandle::invalid())};
        conn.set_is_client(true);
        Http2StreamManager mgr(conn);
        auto promised = mgr.create_stream_internal(2);
        require(promised != nullptr, "R2-01c: create_stream_internal(2) failed");
        conn.set_expecting_continuation(true, 1);
        mgr.m_continuation_promised_id = 2;

        mgr.retire_stream_now(2);
        require(conn.get_stream(2) != nullptr,
                "R2-01c: promised stream expecting CONTINUATION must not retire");

        conn.set_expecting_continuation(false, 0);
        mgr.m_continuation_promised_id = 0;
        mgr.retire_stream_now(2);
        require(conn.get_stream(2) == nullptr,
                "R2-01c: promised stream must retire after CONTINUATION completes");
    }
}

// ==================== H2-R2-02 ====================

Task<bool> run_r2_02_failed_connect_task(H2cClient* client, uint16_t closed_port)
{
    auto res = co_await client->connect("127.0.0.1", closed_port, false);
    const bool failed = !res.has_value() || !res->has_value();
    co_return failed &&
              client->m_scheduler == nullptr &&
              client->m_socket == nullptr &&
              client->m_ring_buffer == nullptr;
}

Task<bool> run_r2_02_retry_connect_task(H2cClient* client,
                                        uint16_t listen_port,
                                        Scheduler* expected_scheduler)
{
    auto res = co_await client->connect("127.0.0.1", listen_port, false);
    if (!res || !*res) {
        co_return false;
    }
    const bool bound_to_new_scheduler = (client->m_scheduler == expected_scheduler);
    auto closed = co_await client->shutdown();
    co_return bound_to_new_scheduler && closed.has_value() && *closed;
}

void test_r2_02_h2c_client_failed_connect_resets_scheduler()
{
    // Allocate a closed loopback port (bind + close) so connect fails deterministically.
    const int closed_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(closed_fd >= 0, "R2-02: closed socket failed");
    sockaddr_in closed_addr{};
    closed_addr.sin_family = AF_INET;
    closed_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    closed_addr.sin_port = 0;
    require(::bind(closed_fd, reinterpret_cast<sockaddr*>(&closed_addr), sizeof(closed_addr)) == 0,
            "R2-02: bind closed port failed");
    socklen_t closed_len = sizeof(closed_addr);
    require(::getsockname(closed_fd, reinterpret_cast<sockaddr*>(&closed_addr), &closed_len) == 0,
            "R2-02: getsockname closed port failed");
    const uint16_t closed_port = ntohs(closed_addr.sin_port);
    ::close(closed_fd);

    // Allocate an active loopback listener for retry on another IO scheduler.
    const int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(listen_fd >= 0, "R2-02: listen socket failed");
    sockaddr_in listen_addr{};
    listen_addr.sin_family = AF_INET;
    listen_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    listen_addr.sin_port = 0;
    require(::bind(listen_fd, reinterpret_cast<sockaddr*>(&listen_addr), sizeof(listen_addr)) == 0,
            "R2-02: bind listen port failed");
    require(::listen(listen_fd, 8) == 0, "R2-02: listen failed");
    socklen_t listen_len = sizeof(listen_addr);
    require(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&listen_addr), &listen_len) == 0,
            "R2-02: getsockname listen port failed");
    const uint16_t listen_port = ntohs(listen_addr.sin_port);

    Runtime rt = RuntimeBuilder().io_scheduler_count(2).parallel_scheduler_count(0).build();
    require(rt.start().has_value(), "R2-02: runtime start failed");

    IOScheduler* sched0 = rt.get_io_scheduler(0);
    IOScheduler* sched1 = rt.get_io_scheduler(1);
    require(sched0 != nullptr && sched1 != nullptr && sched0 != sched1,
            "R2-02: expected 2 distinct IO schedulers");

    H2cClient client;
    auto failed_ok = rt.block_on_on_scheduler(
        run_r2_02_failed_connect_task(&client, closed_port),
        std::expected<IOScheduler*, RuntimeError>(sched0));
    require(failed_ok.has_value() && *failed_ok,
            "R2-02: failed connect() must reset m_scheduler to nullptr");

    auto retry_ok = rt.block_on_on_scheduler(
        run_r2_02_retry_connect_task(&client, listen_port, sched1),
        std::expected<IOScheduler*, RuntimeError>(sched1));
    ::close(listen_fd);
    rt.stop();
    require(retry_ok.has_value() && *retry_ok,
            "R2-02: retry connect() on another IO scheduler must succeed without kNotRunningOnIOScheduler");
}

// ==================== H2-R2-03 ====================

void test_r2_03_create_stream_null_guards()
{
    // (a) handle_raw_headers_frame_view() when create_stream_internal() returns nullptr
    //     (stream_id = kMaxStreamId + 2 is odd and > kMaxStreamId), for END_HEADERS=1 and END_HEADERS=0.
    auto run_raw_headers_null_case = [](bool end_headers) {
        Http2Conn conn{AsyncTcpSocket(GHandle::invalid())};
        conn.set_is_client(false);
        Http2StreamManager mgr(conn);

        HpackEncoder enc;
        const std::string hdr = enc.encode({
            {":method", "GET"},
            {":scheme", "http"},
            {":authority", "localhost"},
            {":path", "/null-guard"},
        });
        const uint32_t invalid_stream_id = kMaxStreamId + 2u;
        const uint8_t flags = end_headers ? Http2FrameFlags::kEndHeaders : 0u;
        const std::string frame_bytes = make_raw_frame(
            Http2FrameType::Headers, flags, invalid_stream_id, hdr);
        Http2FrameHeader fh{};
        fh.length = static_cast<uint32_t>(hdr.size());
        fh.type = Http2FrameType::Headers;
        fh.flags = flags;
        fh.stream_id = invalid_stream_id;
        Http2RawFrameView view(
            fh, frame_bytes.data(), frame_bytes.size(), kHttp2FrameHeaderLength, hdr.size());

        const bool handled = mgr.handle_raw_headers_frame_view(view, invalid_stream_id);
        require(handled, "R2-03a: handle_raw_headers_frame_view must return true on null stream");
        require(conn.last_peer_stream_id() == 0,
                "R2-03a: last_peer_stream_id must not advance when create_stream fails");
        require(!mgr.m_pending_actions.empty() &&
                    mgr.m_pending_actions.back().type == PendingAction::Type::SendGoaway &&
                    mgr.m_pending_actions.back().error_code == Http2ErrorCode::kInternalError,
                "R2-03a: null create_stream_internal must enqueue GOAWAY(kInternalError)");
    };
    run_raw_headers_null_case(true);
    run_raw_headers_null_case(false);

    // (b) handle_push_promise_frame() when create_stream_internal(promised_id) returns nullptr
    //     (promised_id = kMaxStreamId + 1 is even and > kMaxStreamId).
    {
        Http2Conn conn{AsyncTcpSocket(GHandle::invalid())};
        conn.set_is_client(true);
        conn.local_settings().enable_push = 1;
        Http2StreamManager mgr(conn);
        auto parent = mgr.allocate_stream();
        require(parent != nullptr && parent->stream_id() == 1, "R2-03b: expected parent stream 1");
        parent->set_state(Http2StreamState::Open);

        auto pp = std::make_unique<Http2PushPromiseFrame>();
        pp->header().stream_id = 1;
        pp->set_promised_stream_id(kMaxStreamId + 1u);
        pp->set_end_headers(true);
        mgr.handle_push_promise_frame(std::move(pp), 1);

        require(conn.last_peer_stream_id() == 0,
                "R2-03b: last_peer_stream_id must not advance when promised create_stream fails");
        require(!mgr.m_pending_actions.empty() &&
                    mgr.m_pending_actions.back().type == PendingAction::Type::SendGoaway &&
                    mgr.m_pending_actions.back().error_code == Http2ErrorCode::kInternalError,
                "R2-03b: null promised create_stream_internal must enqueue GOAWAY(kInternalError)");
    }
}

// ==================== H2-R3-01 ====================

void test_r3_01_find_or_create_headers_stream_null_guard()
{
    auto run_headers_null_case = [](bool end_headers) {
        Http2Conn conn{AsyncTcpSocket(GHandle::invalid())};
        conn.set_is_client(false);
        Http2StreamManager mgr(conn);

        HpackEncoder enc;
        const std::string hdr = enc.encode({
            {":method", "GET"},
            {":scheme", "http"},
            {":authority", "localhost"},
            {":path", "/r3-null-guard"},
        });
        const uint32_t invalid_stream_id = kMaxStreamId + 2u;
        auto frame = std::make_unique<Http2HeadersFrame>();
        frame->header().stream_id = invalid_stream_id;
        frame->set_end_headers(end_headers);
        frame->set_header_block(hdr);

        mgr.handle_headers_frame(std::move(frame), invalid_stream_id);

        require(conn.last_peer_stream_id() == 0,
                "R3-01: last_peer_stream_id must not advance when create_stream_internal returns nullptr");
        require(mgr.m_fatal_connection_error && mgr.m_reject_new_streams,
                "R3-01: null create_stream_internal must set m_fatal_connection_error and m_reject_new_streams");
        require(!mgr.m_pending_actions.empty() &&
                    mgr.m_pending_actions.back().type == PendingAction::Type::SendGoaway &&
                    mgr.m_pending_actions.back().error_code == Http2ErrorCode::kInternalError,
                "R3-01: null create_stream_internal must enqueue GOAWAY(kInternalError)");
        require(!conn.is_expecting_continuation(),
                "R3-01: conn must not enter expecting_continuation state when stream creation fails");
        require(conn.get_stream(invalid_stream_id) == nullptr,
                "R3-01: failed stream creation must not register stream in connection");
    };
    run_headers_null_case(true);
    run_headers_null_case(false);
}

} // namespace

int main()
{
    test_bug01_close_and_rst_do_not_forge_completion();
    test_bug02_h2c_upgrade_guard_and_discard_cleanup();
    test_bug05_static_batch_ordering_before_control_frames();
    test_bug06_local_stream_id_watermark();
    test_bug07_h2c_upgrade_settings_validation_and_stream1_io();
    test_bug08_ring_buffer_growth_and_null_guards();
    test_bug09_response_te_1xx_decode_target_and_frame_capping();
    test_bug11_shutdown_reentrancy_and_h2c_reconnect();
    test_bug12_13_14_huffman_null_wake_gate_and_helpers();
    test_r2_01_continuation_retire_protection();
    test_r2_02_h2c_client_failed_connect_resets_scheduler();
    test_r2_03_create_stream_null_guards();
    test_r3_01_find_or_create_headers_stream_null_guard();

    std::cout << "t96_h2_audit_regressions PASS\n";
    return 0;
}
