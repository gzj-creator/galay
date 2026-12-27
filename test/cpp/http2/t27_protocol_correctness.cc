/**
 * @file t27_protocol_correctness.cc
 * @brief HTTP/2 protocol boundary regressions for flow control and frame sizes
 */

#include "../common/test_socket.h"
#include <array>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include <galay/cpp/galay-http2/builder/http2_frame_builder.h>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <sstream>
#define private public
#include <galay/cpp/galay-http2/kernel/stream_manager.h>
#undef private
#include <galay/cpp/galay-http2/client/h2c_client.h>
#include <galay/cpp/galay-http2/server/http2_server.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace galay::http2;
using namespace galay::async;

namespace
{

void require(bool condition, const char* message)
{
    if (!condition) {
        std::cerr << message << std::endl;
        std::exit(1);
    }
}

std::string frame_bytes(Http2FrameType type,
                       uint8_t flags,
                       uint32_t stream_id,
                       std::string_view payload)
{
    std::string bytes(kHttp2FrameHeaderLength + payload.size(), '\0');
    Http2FrameHeader header;
    header.length = static_cast<uint32_t>(payload.size());
    header.type = type;
    header.flags = flags;
    header.stream_id = stream_id;
    header.serialize(reinterpret_cast<uint8_t*>(bytes.data()));
    bytes.replace(kHttp2FrameHeaderLength, payload.size(), payload);
    return bytes;
}

Http2DataFrame make_data(uint32_t stream_id, std::string payload, bool end_stream = false)
{
    Http2DataFrame frame;
    frame.header().stream_id = stream_id;
    frame.set_data(std::move(payload));
    frame.set_end_stream(end_stream);
    return frame;
}

Http2WindowUpdateFrame make_window_update(uint32_t stream_id, uint32_t increment)
{
    Http2WindowUpdateFrame frame;
    frame.header().stream_id = stream_id;
    frame.set_window_size_increment(increment);
    return frame;
}

void expect_pending_action(const std::deque<PendingAction>& actions,
                         PendingAction::Type type,
                         uint32_t stream_id,
                         Http2ErrorCode code)
{
    assert(!actions.empty());
    const auto& action = actions.back();
    assert(action.type == type);
    assert(action.stream_id == stream_id);
    assert(action.error_code == code);
}

void test_fragmented_push_promise()
{
    Http2Conn conn{AsyncTcpSocket(GHandle::invalid())};
    conn.set_is_client(true);
    conn.local_settings().enable_push = 1;
    Http2StreamManager manager(conn);
    auto parent = conn.create_stream(1);
    parent->set_state(Http2StreamState::HalfClosedLocal);
    HpackEncoder peer;
    const auto block = peer.encode({{":method", "GET"}, {":scheme", "https"}, {":path", "/asset"}});
    auto promise = std::make_unique<Http2PushPromiseFrame>();
    promise->header().stream_id = 1;
    promise->set_promised_stream_id(2);
    promise->set_header_block(block.substr(0, 1));
    manager.dispatch_stream_frame(std::move(promise));
    auto pushed = conn.get_stream(2);
    require(pushed && conn.is_expecting_continuation() && conn.continuation_stream_id() == 1,
            "PUSH_PROMISE continuation belongs to the parent stream");
    require(manager.m_pending_spawns.empty(), "handler must wait for the complete promised request");
    std::vector<Http2Frame::uptr> frames;
    for (size_t i = 1; i < 3; ++i) {
        auto continuation = std::make_unique<Http2ContinuationFrame>();
        continuation->header().stream_id = 1;
        continuation->set_header_block(block.substr(i, i == 1 ? 1 : std::string::npos));
        continuation->set_end_headers(i == 2);
        frames.push_back(std::move(continuation));
    }
    require(manager.process_parsed_frame_batch(frames) && !conn.is_expecting_continuation(),
            "parent stream continuation rejected");
    require(pushed->is_request_completed() && pushed->request().path == "/asset" &&
            pushed->state() == Http2StreamState::ReservedRemote &&
            manager.m_pending_spawns.size() == 1 && manager.m_pending_spawns.top() == pushed &&
            parent->state() == Http2StreamState::HalfClosedLocal, "promised request was not delivered once");
    manager.dispatch_stream_frame(Http2FrameBuilder::headers(2, peer.encode({{":status", "200"}})));
    manager.dispatch_stream_frame(Http2FrameBuilder::data(2, "ok", true));
    require(pushed->is_response_completed() && pushed->response().body == "ok" &&
            pushed->state() == Http2StreamState::Closed && manager.m_pending_actions.empty(),
            "pushed response did not finish cleanly");
}

void test_unavailable_file_worker_preserves_table_update()
{
    Http2Conn conn{AsyncTcpSocket(GHandle::invalid())};
    Http2StreamManager manager(conn);
    conn.encoder().set_max_table_size(1024);
    const auto block = std::make_shared<const std::string>(1, static_cast<char>(0x88));
    require(!manager.send_resolved_static_file(1, true, 0, 5, block, {}, false, {}, "missing"),
            "file IO outside a runtime cannot be scheduled");
    require(conn.encoder().has_pending_table_size_update() && manager.m_send_channel.empty(),
            "an unscheduled file must not consume a connection's pending HPACK update");
    require(manager.send_resolved_static_file(3, false, 0, 0, block, {}, false, {}, "cached"),
            "cached static headers should be sent");
    manager.flush_static_response_batch();
    const auto sent = manager.m_send_channel.try_recv();
    require(sent && !conn.encoder().has_pending_table_size_update() &&
            (static_cast<unsigned char>(sent->flatten().at(kHttp2FrameHeaderLength)) & 0xe0) == 0x20,
            "next published HEADERS must carry the pending table update");
}

void test_outbound_data_waits_for_stream_window()
{
    AsyncTcpSocket socket(GHandle{-1});
    Http2Conn conn(std::move(socket));
    Http2StreamManager manager(conn);

    auto stream = conn.create_stream(1);
    stream->set_state(Http2StreamState::Open);
    manager.attach_stream_io(stream);
    stream->adjust_send_window(-stream->send_window());

    auto wait = stream->reply_data(std::string("abc"), true);
    assert(!wait.m_waiter->is_ready());
    assert(manager.m_send_channel.empty());

    auto update = std::make_unique<Http2WindowUpdateFrame>(make_window_update(1, 3));
    manager.handle_window_update_frame(std::move(update), 1);

    auto sent = manager.m_send_channel.try_recv();
    assert(sent.has_value());
    assert(sent->flatten() == Http2FrameBuilder::data_bytes(1, "abc", true));
    assert(sent->waiter == wait.m_waiter);
    assert(!wait.m_waiter->is_ready());
    assert(stream->send_window() == 0);
    assert(stream->is_end_stream_sent());
}

void test_outbound_data_waits_for_connection_window()
{
    AsyncTcpSocket socket(GHandle{-1});
    Http2Conn conn(std::move(socket));
    Http2StreamManager manager(conn);

    auto stream = conn.create_stream(17);
    stream->set_state(Http2StreamState::Open);
    manager.attach_stream_io(stream);
    conn.adjust_conn_send_window(-conn.conn_send_window());

    auto wait = stream->reply_data(std::string("abc"), false);
    assert(!wait.m_waiter->is_ready());
    assert(manager.m_send_channel.empty());

    manager.handle_connection_frame(std::make_unique<Http2WindowUpdateFrame>(
        make_window_update(0, 3)));

    auto sent = manager.m_send_channel.try_recv();
    assert(sent.has_value());
    assert(sent->flatten() == Http2FrameBuilder::data_bytes(17, "abc", false));
    assert(sent->waiter == wait.m_waiter);
    assert(!wait.m_waiter->is_ready());
    assert(conn.conn_send_window() == 0);
    assert(stream->send_window() == static_cast<int32_t>(kDefaultInitialWindowSize - 3));
}

void test_pending_data_waiter_notified_on_close()
{
    auto stream = Http2Stream::create(3);
    auto send_channel = std::make_shared<galay::mpsc::UnboundedChannel<Http2OutgoingFrame>>();
    stream->attach_io(send_channel, nullptr, nullptr);
    stream->set_state(Http2StreamState::Open);
    stream->adjust_send_window(-stream->send_window());

    auto wait = stream->reply_data(std::string("blocked"), true);
    assert(!wait.m_waiter->is_ready());
    assert(send_channel->empty());

    stream->close_frame_queue();
    assert(wait.m_waiter->is_ready());

    // R1-66: send_static_file_fast_lookup takes H2StaticFileFastLookup&& and moves encoded_headers
    Http2Conn conn{AsyncTcpSocket(GHandle::invalid())};
    Http2StreamManager manager(conn);
    H2StaticFileFastLookup fast_lookup;
    fast_lookup.encoded_headers = std::make_shared<const std::string>("\x88");
    fast_lookup.body = std::make_shared<const std::string>("ok");
    fast_lookup.content_length = 2;
    require(fast_lookup.encoded_headers.use_count() == 1,
            "fast_lookup.encoded_headers initial refcount must be 1");
    require(manager.send_static_file_fast_lookup(1, "GET", std::move(fast_lookup)),
            "send_static_file_fast_lookup must succeed on cached fast lookup");
    require(fast_lookup.encoded_headers == nullptr,
            "R1-66: send_static_file_fast_lookup must move encoded_headers out of H2StaticFileFastLookup&&");
}

void test_reader_closes_send_channel_without_receiving()
{
    Http2Conn conn{AsyncTcpSocket(GHandle::invalid())};
    Http2StreamManager manager(conn);
    auto queued = std::make_shared<Http2OutgoingFrame::Waiter>();
    manager.enqueue_send_bytes("already published", queued);

    manager.finish_io_owner_queues();
    require(!queued->is_ready(), "reader must leave published messages to the writer");

    auto late = std::make_shared<Http2OutgoingFrame::Waiter>();
    manager.enqueue_send_bytes("after close", late);
    require(late->is_ready(), "a sender rejected during shutdown must be released");
    auto rejection = late->wait().await_resume();
    require(!rejection && rejection.error().code() == galay::kernel::kClosed,
            "a rejected send must report that the channel is closed");

    auto item = manager.m_send_channel.try_recv();
    require(item && item->waiter == queued, "writer must receive previously accepted messages");
    require(!manager.m_send_channel.try_recv(), "writer must not receive a rejected message");
}

void test_retained_streams_after_removal_and_connection_destruction()
{
    Http2Stream::ptr retained;
    {
        Http2Conn conn{AsyncTcpSocket(GHandle::invalid())};
        conn.set_is_client(true);
        conn.init_stream_manager();
        auto* manager = conn.stream_manager();
        auto removed = manager->allocate_stream();
        conn.remove_stream(removed->stream_id());
        require(!removed->try_send_headers({{":method", "GET"}}),
                "removing a stream must detach its send path");

        retained = manager->allocate_stream();
        retained->set_state(Http2StreamState::Open);
        conn.adjust_conn_send_window(-conn.conn_send_window());
        auto blocked = retained->reply_data(std::string("blocked"));
        require(!blocked.m_waiter->is_ready(), "DATA must wait for connection window credit");
        manager->finish_io_owner_queues();
        require(blocked.m_waiter->is_ready(), "connection teardown must release blocked DATA");
    }
    require(retained->decode_headers(std::string(1, static_cast<char>(0x88))).empty(),
            "retained stream must no longer access the connection decoder");
    require(!retained->try_send_data(std::string("after close")),
            "retained stream must reject new DATA");

    Http2Conn conn{AsyncTcpSocket(GHandle::invalid())};
    conn.set_is_client(true);
    {
        Http2StreamManager manager(conn);
        retained = manager.allocate_stream();
    }
    require(!retained->try_send_headers({{":method", "GET"}}),
            "destroying a standalone manager must detach its streams");
}

void test_owner_serializes_hpack_and_flow_control()
{
    using namespace galay::kernel;
    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    require(runtime.start().has_value(), "could not start I/O scheduler");
    auto result = runtime.block_on_io([]() -> Task<bool> {
        Http2Conn conn{AsyncTcpSocket(GHandle::invalid())};
        Http2StreamManager manager(conn);
        auto first = manager.allocate_stream();
        auto second = manager.allocate_stream();
        const std::vector<Http2HeaderField> headers{{"x-shared", "some shared value"}};
        bool rejected = false;
        std::thread worker([&] { rejected = !second->try_send_headers(headers); });
        worker.join();
        if (!rejected || !first->try_send_headers(headers) || !second->try_send_headers(headers)) {
            co_return false;
        }
        HpackDecoder peer;
        size_t first_block_size = 0;
        for (const auto& stream : {first, second}) {
            const auto frame = manager.m_send_channel.try_recv();
            if (!frame) {
                co_return false;
            }
            const auto wire = frame->flatten();
            const auto header = Http2FrameHeader::deserialize(reinterpret_cast<const uint8_t*>(wire.data()));
            auto decoded = peer.decode(wire.substr(kHttp2FrameHeaderLength));
            if (header.stream_id != stream->stream_id() ||
                !decoded || decoded->size() != 1 || decoded->front().value != headers.front().value) {
                co_return false;
            }
            if (stream == first) {
                first_block_size = header.length;
            } else if (header.length >= first_block_size) {
                co_return false;
            }
        }
        conn.adjust_conn_send_window(3 - conn.conn_send_window());
        if (!first->try_send_data(std::string("abc")) || !second->try_send_data(std::string("d")) ||
            conn.conn_send_window() != 0) {
            co_return false;
        }
        auto data = manager.m_send_channel.try_recv();
        if (!data || data->flatten() != Http2FrameBuilder::data_bytes(first->stream_id(), "abc", false) ||
            manager.m_send_channel.try_recv()) {
            co_return false;
        }
        manager.handle_connection_frame(std::make_unique<Http2WindowUpdateFrame>(make_window_update(0, 1)));
        data = manager.m_send_channel.try_recv();
        co_return data && data->flatten() == Http2FrameBuilder::data_bytes(second->stream_id(), "d", false);
    }());
    runtime.stop();
    require(result && *result, "HPACK and flow control must be serialized on the I/O owner");
}

void test_stream_pool_cross_thread_release()
{
    constexpr size_t capacity = 16;
    Http2StreamPool pool(capacity);
    std::vector<Http2Stream::ptr> streams;
    for (uint32_t id = 1; id <= 512; ++id) {
        streams.push_back(pool.acquire(id));
    }
    std::thread releaser([&] { streams.clear(); });
    for (uint32_t id = 513; id <= 1024; ++id) {
        auto stream = pool.acquire(id);
        require(stream->stream_id() == id, "pool must assign requested ID");
    }
    releaser.join();
    require(pool.available() > 0 && pool.available() <= capacity, "pool must stay within its configured capacity");
}

void test_trailers_do_not_spawn_second_handler()
{
    AsyncTcpSocket socket(GHandle{-1});
    Http2Conn conn(std::move(socket));
    Http2StreamManager manager(conn);
    auto stream = conn.create_stream(3);
    stream->on_headers_received(false);
    stream->set_decoded_headers({{":method", "POST"}, {":scheme", "http"}, {":path", "/values/8"},
        {"content-type", "application/json"}});
    manager.complete_decoded_headers(stream, false);
    assert(manager.m_pending_spawns.size() == 1);
    assert(!stream->is_request_completed());
    stream->append_request_data(std::string("{}"));
    stream->on_headers_received(true);
    stream->set_decoded_headers({{"x-trailer", "complete"}});
    manager.complete_decoded_headers(stream, true);
    assert(stream->is_request_completed());
    assert(stream->request().get_header("x-trailer") == "complete");
    assert(manager.m_pending_spawns.size() == 1);
}

void test_incoming_data_checks_connection_recv_window_first()
{
    AsyncTcpSocket socket(GHandle{-1});
    Http2Conn conn(std::move(socket));
    Http2StreamManager manager(conn);
    auto stream = conn.create_stream(5);
    stream->set_state(Http2StreamState::Open);
    stream->adjust_recv_window(100);
    conn.adjust_conn_recv_window(-conn.conn_recv_window() + 1);

    manager.handle_data_frame(std::make_unique<Http2DataFrame>(make_data(5, "xx")), 5);

    expect_pending_action(manager.m_pending_actions,
                        PendingAction::Type::SendGoaway,
                        0,
                        Http2ErrorCode::kFlowControlError);
    assert(conn.conn_recv_window() == 1);
    assert(stream->recv_window() > 1);
    assert(stream->request().body.empty());
}

void test_incoming_data_checks_stream_recv_window()
{
    AsyncTcpSocket socket(GHandle{-1});
    Http2Conn conn(std::move(socket));
    Http2StreamManager manager(conn);
    auto stream = conn.create_stream(7);
    stream->set_state(Http2StreamState::Open);
    stream->adjust_recv_window(-stream->recv_window() + 1);

    manager.handle_data_frame(std::make_unique<Http2DataFrame>(make_data(7, "xx")), 7);

    expect_pending_action(manager.m_pending_actions,
                        PendingAction::Type::SendRstStream,
                        7,
                        Http2ErrorCode::kFlowControlError);
    assert(stream->recv_window() == 1);
    assert(stream->request().body.empty());
}

void test_window_update_overflow()
{
    AsyncTcpSocket socket(GHandle{-1});
    Http2Conn conn(std::move(socket));
    Http2StreamManager manager(conn);

    conn.adjust_conn_send_window(kMaxStreamId - conn.conn_send_window());
    manager.handle_connection_frame(std::make_unique<Http2WindowUpdateFrame>(
        make_window_update(0, 1)));

    expect_pending_action(manager.m_pending_actions,
                        PendingAction::Type::SendGoaway,
                        0,
                        Http2ErrorCode::kFlowControlError);
    assert(conn.conn_send_window() == static_cast<int32_t>(kMaxStreamId));

    auto stream = conn.create_stream(9);
    stream->set_state(Http2StreamState::Open);
    stream->adjust_send_window(kMaxStreamId - stream->send_window());
    manager.handle_window_update_frame(std::make_unique<Http2WindowUpdateFrame>(
        make_window_update(9, 1)), 9);

    expect_pending_action(manager.m_pending_actions,
                        PendingAction::Type::SendRstStream,
                        9,
                        Http2ErrorCode::kFlowControlError);
    assert(stream->send_window() == static_cast<int32_t>(kMaxStreamId));
}

void test_settings_initial_window_delta_applies_to_existing_streams()
{
    AsyncTcpSocket socket(GHandle{-1});
    Http2Conn conn(std::move(socket));
    Http2StreamManager manager(conn);

    auto stream1 = conn.create_stream(11);
    auto stream2 = conn.create_stream(13);
    stream1->adjust_send_window(-100);
    stream2->adjust_send_window(-200);

    Http2SettingsFrame settings;
    settings.add_setting(Http2SettingsId::InitialWindowSize,
                        kDefaultInitialWindowSize + 1000);
    manager.handle_connection_frame(std::make_unique<Http2SettingsFrame>(settings.clone()));

    assert(stream1->send_window() == static_cast<int32_t>(kDefaultInitialWindowSize + 900));
    assert(stream2->send_window() == static_cast<int32_t>(kDefaultInitialWindowSize + 800));

    stream1->adjust_send_window(kMaxStreamId - stream1->send_window());
    Http2SettingsFrame overflow;
    overflow.add_setting(Http2SettingsId::InitialWindowSize,
                        kDefaultInitialWindowSize + 1001);
    manager.handle_connection_frame(std::make_unique<Http2SettingsFrame>(overflow.clone()));

    expect_pending_action(manager.m_pending_actions,
                        PendingAction::Type::SendGoaway,
                        0,
                        Http2ErrorCode::kFlowControlError);
    assert(conn.peer_settings().initial_window_size == kDefaultInitialWindowSize + 1000);
}

void test_new_streams_use_negotiated_windows()
{
    AsyncTcpSocket socket(GHandle{-1});
    Http2Conn conn(std::move(socket));
    Http2StreamPool pool;
    Http2SettingsFrame local;
    local.add_setting(Http2SettingsId::InitialWindowSize, 16384);
    assert(conn.apply_local_settings(local) == Http2ErrorCode::kNoError);
    for (const uint32_t window : {0u, 4096u, 6291456u, kMaxStreamId}) {
        Http2SettingsFrame peer;
        peer.add_setting(Http2SettingsId::InitialWindowSize, window);
        assert(conn.apply_peer_settings(peer) == Http2ErrorCode::kNoError);
        auto fresh = conn.create_stream(1);
        auto reused = conn.create_stream(3, pool.acquire(3));
        assert(fresh->send_window() == static_cast<int32_t>(window));
        assert(reused->send_window() == static_cast<int32_t>(window));
        assert(fresh->recv_window() == 16384 && reused->recv_window() == 16384);
        fresh->adjust_send_window(-1);
        assert(conn.create_stream(1) == fresh);
        assert(fresh->send_window() == static_cast<int32_t>(window) - 1);
        conn.remove_stream(1);
        conn.remove_stream(3);
    }
}

void test_unknown_extension_frame_is_consumed_and_ignored()
{
    AsyncTcpSocket socket(GHandle{-1});
    Http2Conn conn(std::move(socket));

    const auto unknown = frame_bytes(static_cast<Http2FrameType>(0x0b), 0, 1, "ext");
    const auto settings = frame_bytes(Http2FrameType::Settings, 0, 0, "");
    conn.feed_data(unknown.data(), unknown.size());
    conn.feed_data(settings.data(), settings.size());

    auto parsed = conn.parse_buffered_frames(4);
    assert(parsed.has_value());
    assert(parsed->size() == 1);
    assert(parsed->front()->is_settings());
    assert(conn.ring_buffer().readable() == 0);
}

void test_data_builder_splits_payload_at_default_max_frame_size()
{
    const std::string payload(kDefaultMaxFrameSize + 3, 'x');
    const auto bytes = Http2FrameBuilder::data_bytes(15, payload, true);

    AsyncTcpSocket socket(GHandle{-1});
    Http2Conn conn(std::move(socket));
    conn.feed_data(bytes.data(), bytes.size());

    auto parsed = conn.parse_buffered_frames(4);
    assert(parsed.has_value());
    assert(parsed->size() == 2);
    assert(parsed->at(0)->is_data());
    assert(parsed->at(0)->as_data()->data().size() == kDefaultMaxFrameSize);
    assert(!parsed->at(0)->as_data()->is_end_stream());
    assert(parsed->at(1)->is_data());
    assert(parsed->at(1)->as_data()->data().size() == 3);
    assert(parsed->at(1)->as_data()->is_end_stream());
}

void test_send_data_frame_rejects_insufficient_send_window()
{
    AsyncTcpSocket socket(GHandle{-1});
    Http2Conn conn(std::move(socket));
    auto stream = conn.create_stream(19);
    stream->set_state(Http2StreamState::Open);
    conn.adjust_conn_send_window(-conn.conn_send_window() + 1);

    const int32_t conn_window_before = conn.conn_send_window();
    const int32_t stream_window_before = stream->send_window();
    auto write = conn.send_data_frame(19, std::string("xx"), false);

    require(conn.conn_send_window() == conn_window_before,
            "connection window must not change on rejected DATA");
    require(stream->send_window() == stream_window_before,
            "stream window must not change on rejected DATA");
    require(write.await_ready(), "flow-control rejection must be an immediate awaitable");
    auto result = write.await_resume();
    require(!result.has_value(), "flow-control rejection must return an error");
    require(result.error() == Http2ErrorCode::kFlowControlError,
            "flow-control rejection must preserve FlowControlError");
}

void test_invalid_headers_retire_stream_in_non_active_mode()
{
    AsyncTcpSocket socket(GHandle{-1});
    Http2Conn conn(std::move(socket));
    Http2StreamManager manager(conn);
    conn.local_settings().max_concurrent_streams = 2;

    // Invalid header blocks (uppercase name, forbidden te, missing :scheme, duplicate :path, CR/LF value)
    const std::vector<std::vector<Http2HeaderField>> bad_cases = {
        {{":method", "GET"}, {":scheme", "http"}, {":path", "/"}, {"X-Bad", "1"}},
        {{":method", "GET"}, {":scheme", "http"}, {":path", "/"}, {"te", "gzip"}},
        {{":method", "GET"}, {":path", "/"}},
        {{":method", "GET"}, {":scheme", "http"}, {":path", "/a"}, {":path", "/b"}},
        {{":method", "GET"}, {":scheme", "http"}, {":path", "/"}, {"x-val", "a\r\nb"}},
        {{":method", "GET"}, {":scheme", "http"}, {":path", "/"}, {"x-val", " leading"}},
    };

    uint32_t sid = 1;
    for (const auto& fields : bad_cases) {
        auto stream = conn.create_stream(sid);
        stream->on_headers_received(true);
        stream->set_decoded_headers(fields);
        manager.complete_decoded_headers(stream, true);
        require(conn.stream_count() == 0,
                "invalid initial headers must retire stream immediately in non-active mode");
        require(manager.m_pending_spawns.empty(),
                "invalid initial headers must not spawn a handler");
        sid += 2;
    }

    // Pseudo-header in trailers must also be rejected with RST_STREAM
    auto ok_stream = conn.create_stream(sid);
    ok_stream->on_headers_received(false);
    ok_stream->set_decoded_headers({{":method", "POST"}, {":scheme", "http"}, {":path", "/t"}});
    manager.complete_decoded_headers(ok_stream, false);
    require(manager.m_pending_spawns.size() == 1, "valid initial headers should spawn handler");
    ok_stream->on_headers_received(true);
    ok_stream->set_decoded_headers({{":status", "200"}});
    manager.complete_decoded_headers(ok_stream, true);
    require(conn.stream_count() == 0, "invalid trailer pseudo-header must retire stream");
}

void test_buffered_hpack_decode_error_sends_goaway()
{
    AsyncTcpSocket socket(GHandle{-1});
    Http2Conn conn(std::move(socket));
    Http2StreamManager manager(conn);
    auto stream = conn.create_stream(1);
    stream->on_headers_received(true);
    // 0x80 = indexed header index 0 (RFC 7541 invalid -> COMPRESSION_ERROR)
    stream->append_header_block(std::string(1, static_cast<char>(0x80)));

    const bool ok = manager.complete_received_headers(stream, true);
    require(!ok, "buffered HPACK decode error must abort header completion");
    require(manager.m_pending_spawns.empty(), "HPACK decode error must not spawn handler");
    require(conn.stream_count() == 0, "buffered HPACK decode error must retire broken stream");
    require(stream->is_frame_queue_closed() && stream->state() == Http2StreamState::Closed,
            "buffered HPACK decode error must close stream frame queue and mark Closed");
    require(!manager.m_pending_actions.empty() &&
            manager.m_pending_actions.back().type == PendingAction::Type::SendGoaway &&
            manager.m_pending_actions.back().error_code == Http2ErrorCode::kCompressionError,
            "buffered HPACK decode error must enqueue GOAWAY(COMPRESSION_ERROR)");
    require(manager.find_or_create_headers_stream(3) == nullptr,
            "new streams must be refused after HPACK compression error");
}

void test_padded_data_frame_counts_padding_in_flow_control()
{
    AsyncTcpSocket socket(GHandle{-1});
    Http2Conn conn(std::move(socket));
    Http2StreamManager manager(conn);
    auto stream = conn.create_stream(1);
    stream->set_state(Http2StreamState::Open);

    const int32_t conn_before = conn.conn_recv_window();
    const int32_t stream_before = stream->recv_window();

    // DATA frame with 3 bytes payload + 1 pad-length byte + 10 bytes padding = 14 bytes total
    std::string raw_payload;
    raw_payload.push_back(static_cast<char>(10));
    raw_payload.append("abc");
    raw_payload.append(10, '\0');
    const std::string wire = frame_bytes(
        Http2FrameType::Data, Http2FrameFlags::kPadded, 1, raw_payload);
    auto parsed = Http2FrameParser::parse_frame(
        reinterpret_cast<const uint8_t*>(wire.data()), wire.size());
    require(parsed.has_value(), "padded DATA frame should parse");
    require((*parsed)->header().length == 14, "padded DATA frame header length should be 14");

    manager.handle_data_frame(std::move(*parsed), 1);
    require(conn_before - conn.conn_recv_window() == 14,
            "connection recv window must debit full DATA payload including padding");
    require(stream_before - stream->recv_window() == 14,
            "stream recv window must debit full DATA payload including padding");
}

void test_h2c_server_ipv6_listener()
{
    // R1-25: H2cServer must bind and accept IPv6 connections on "::1" / "[::1]"
    const int probe = ::socket(AF_INET6, SOCK_STREAM, 0);
    if (probe < 0) {
        return;
    }
    sockaddr_in6 addr{};
    addr.sin6_family = AF_INET6;
    addr.sin6_port = 0;
    (void)::inet_pton(AF_INET6, "::1", &addr.sin6_addr);
    if (::bind(probe, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(probe);
        return;
    }
    socklen_t len = sizeof(addr);
    require(::getsockname(probe, reinterpret_cast<sockaddr*>(&addr), &len) == 0,
            "R1-25 H2cServer IPv6 probe getsockname failed");
    const uint16_t port = ntohs(addr.sin6_port);
    ::close(probe);

    H2cServer server(H2cServerBuilder<>()
        .host("[::1]")
        .port(port)
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .ping_enabled(false)
        .stream_handler([](Http2Stream::ptr stream) -> galay::kernel::Task<void> {
            while (!stream->is_request_completed() && !stream->is_frame_queue_closed()) {
                auto f = co_await stream->get_frame();
                if (!f) break;
            }
            (void)co_await stream->reply_header({{":status", "200"}}, false);
            (void)co_await stream->reply_data("h2c-ipv6-ok", true);
            co_return;
        })
        .build_config());

    require(server.start().has_value(), "R1-25 H2cServer failed to start on [::1]");

    galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    require(rt.start().has_value(), "R1-25 H2cClient runtime start failed");

    auto ok = rt.block_on_io([port]() -> galay::kernel::Task<bool> {
        H2cClient client(H2cClientBuilder().build());
        auto c = co_await client.connect("::1", port, true);
        if (!c || !*c) {
            co_return false;
        }
        auto s1 = client.get("/ipv6");
        if (!s1) {
            (void)co_await client.shutdown();
            co_return false;
        }
        auto done = co_await s1->wait_response_complete();
        const bool match = done.has_value() &&
                           s1->response().status == 200 &&
                           s1->response().body == "h2c-ipv6-ok";
        (void)co_await client.shutdown();
        co_return match;
    }());

    rt.stop();
    server.stop();
    require(ok.has_value() && *ok, "R1-25 H2cClient must round-trip against H2cServer on [::1]");
}

void test_r1_28_async_static_mid_read_rst_and_settings_window_reduction()
{
    namespace fs = std::filesystem;
    const auto base = fs::temp_directory_path() /
        ("galay-r1-28-midread-" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(base, ec);
    fs::create_directories(base, ec);
    {
        std::ofstream(base / "data16k.bin") << std::string(16384, 'W');
    }

    galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    require(rt.start().has_value(), "R1-28 runtime start failed");

    // 1. Mid-read RST_STREAM: stream is tracked in m_streams without pre-debiting conn_send_window,
    //    and RST_STREAM arriving before finish_static_file_read suppresses all HEADERS/DATA frames.
    auto rst_ok = rt.block_on_io([&base]() -> galay::kernel::Task<bool> {
        Http2Conn conn{AsyncTcpSocket(GHandle::invalid())};
        Http2StreamManager mgr(conn);
        mgr.m_io_owner = galay::kernel::detail::current_scheduler();
        const int32_t initial_conn_win = conn.conn_send_window();

        H2StaticFileCache cache(H2StaticFileConfig{.root = base, .small_file_threshold = 64 * 1024});
        auto lookup = cache.lookup(H2StaticFileRequest{.path = "/data16k.bin"});
        if (lookup.status != 200 || lookup.body != nullptr) {
            co_return false;
        }

        if (!mgr.send_static_file_lookup(1, "GET", lookup)) {
            co_return false;
        }
        // Before finish_static_file_read runs on this single IO thread:
        // stream 1 MUST be tracked in m_streams and conn_send_window MUST NOT be pre-debited!
        if (conn.get_stream(1) == nullptr || conn.conn_send_window() != initial_conn_win) {
            co_return false;
        }

        // Inject peer RST_STREAM(1, kCancel) while disk read is in flight
        auto rst = std::make_unique<Http2RstStreamFrame>();
        rst->header().stream_id = 1;
        rst->set_error_code(Http2ErrorCode::kCancel);
        mgr.handle_rst_stream_frame(std::move(rst), 1);
        mgr.drain_retired_streams();

        // Wait for finish_static_file_read to complete on IO owner
        for (int i = 0; i < 100 && mgr.m_active_handlers.load(std::memory_order_acquire) > 0; ++i) {
            co_await galay::kernel::sleep(std::chrono::milliseconds(5));
        }
        co_return mgr.m_active_handlers.load(std::memory_order_acquire) == 0 &&
                  mgr.m_send_channel.empty() &&
                  conn.stream_count() == 0 &&
                  conn.conn_send_window() == initial_conn_win;
    }());
    require(rst_ok.has_value() && *rst_ok,
            "R1-28 mid-read RST_STREAM must suppress outbound frames and keep conn_send_window intact");

    // 2. Mid-read SETTINGS_INITIAL_WINDOW_SIZE reduction: reducing window to 4096 before finish_static_file_read
    //    must cap initial DATA to 4096 bytes and flush remaining 12288 bytes only after WINDOW_UPDATE.
    auto win_ok = rt.block_on_io([&base]() -> galay::kernel::Task<bool> {
        Http2Conn conn{AsyncTcpSocket(GHandle::invalid())};
        Http2StreamManager mgr(conn);
        mgr.m_io_owner = galay::kernel::detail::current_scheduler();

        H2StaticFileCache cache(H2StaticFileConfig{.root = base, .small_file_threshold = 0});
        auto lookup = cache.lookup(H2StaticFileRequest{.path = "/data16k.bin"});
        if (lookup.status != 200 || lookup.body != nullptr) {
            co_return false;
        }
        if (!mgr.send_static_file_lookup(3, "GET", lookup)) {
            co_return false;
        }

        // Peer reduces INITIAL_WINDOW_SIZE from 65535 -> 4096 while disk read is in flight
        Http2SettingsFrame reduce;
        reduce.add_setting(Http2SettingsId::InitialWindowSize, 4096);
        mgr.handle_connection_frame(std::make_unique<Http2SettingsFrame>(reduce.clone()));

        for (int i = 0; i < 100 && mgr.m_active_handlers.load(std::memory_order_acquire) > 0; ++i) {
            co_await galay::kernel::sleep(std::chrono::milliseconds(5));
        }

        size_t data_bytes_before_wu = 0;
        bool saw_headers = false;
        bool saw_end_stream = false;
        while (auto item = mgr.m_send_channel.try_recv()) {
            const std::string raw = item->flatten();
            const auto fh = Http2FrameHeader::deserialize(reinterpret_cast<const uint8_t*>(raw.data()));
            if (fh.stream_id == 3 && fh.type == Http2FrameType::Headers) {
                saw_headers = true;
            } else if (fh.stream_id == 3 && fh.type == Http2FrameType::Data) {
                data_bytes_before_wu += fh.length;
                if ((fh.flags & Http2FrameFlags::kEndStream) != 0) {
                    saw_end_stream = true;
                }
            }
        }
        if (!saw_headers || data_bytes_before_wu != 4096 || saw_end_stream || conn.get_stream(3) == nullptr) {
            co_return false;
        }

        // Grant remaining 12288 bytes via stream WINDOW_UPDATE -> remaining DATA + END_STREAM must flush & retire
        mgr.handle_window_update_frame(
            std::make_unique<Http2WindowUpdateFrame>(make_window_update(3, 12288)), 3);
        mgr.drain_retired_streams();

        size_t data_bytes_after_wu = 0;
        while (auto item = mgr.m_send_channel.try_recv()) {
            const std::string raw = item->flatten();
            const auto fh = Http2FrameHeader::deserialize(reinterpret_cast<const uint8_t*>(raw.data()));
            if (fh.stream_id == 3 && fh.type == Http2FrameType::Data) {
                data_bytes_after_wu += fh.length;
                if ((fh.flags & Http2FrameFlags::kEndStream) != 0) {
                    saw_end_stream = true;
                }
            }
        }
        co_return data_bytes_after_wu == 12288 && saw_end_stream && conn.stream_count() == 0;
    }());
    rt.stop();
    fs::remove_all(base, ec);
    require(win_ok.has_value() && *win_ok,
            "R1-28 mid-read SETTINGS_INITIAL_WINDOW_SIZE reduction must bound emitted DATA to reduced window");
}

void test_r1_29_shutdown_rst_waiter_flush_and_r1_31_stream_table_bounds()
{
    // 1. R1-31: FlatStreamTable kEmptyKey guard & create_stream 31-bit bounds & initial peer max_concurrent_streams
    {
        galay::http2::detail::FlatStreamTable table;
        auto [bad_entry, bad_inserted] =
            table.try_emplace(galay::http2::detail::FlatStreamTable::kEmptyKey);
        require(bad_entry == nullptr && !bad_inserted && table.empty(),
                "R1-31 FlatStreamTable::try_emplace(UINT32_MAX) must fail cleanly without corruption");

        Http2Conn conn{AsyncTcpSocket(GHandle::invalid())};
        require(conn.peer_settings().max_concurrent_streams == std::numeric_limits<uint32_t>::max(),
                "R1-31 initial peer_settings().max_concurrent_streams must be UINT32_MAX per RFC 9113 §6.5.2");
        require(conn.create_stream(0) == nullptr &&
                conn.create_stream(kMaxStreamId + 1u) == nullptr &&
                conn.create_stream(std::numeric_limits<uint32_t>::max()) == nullptr,
                "R1-31 create_stream must reject stream_id 0 and > 0x7FFFFFFF");

        // Client 31-bit stream ID saturation at kMaxStreamId (0x7FFFFFFF)
        conn.set_is_client(true);
        Http2StreamManager client_mgr(conn);
        client_mgr.set_next_local_stream_id(kMaxStreamId);
        auto last_odd = client_mgr.allocate_stream();
        require(last_odd != nullptr && last_odd->stream_id() == kMaxStreamId,
                "R1-31 client must allocate final valid odd stream ID 0x7FFFFFFF");
        require(client_mgr.next_local_stream_id_value() == kMaxStreamId + 1u &&
                client_mgr.allocate_stream() == nullptr &&
                client_mgr.next_local_stream_id_value() == kMaxStreamId + 1u,
                "R1-31 client stream ID must saturate at kMaxStreamId + 1 and reject wraparound");

        // Server 31-bit stream ID saturation at kMaxStreamId - 1 (0x7FFFFFFE)
        Http2Conn srv_conn{AsyncTcpSocket(GHandle::invalid())};
        Http2StreamManager srv_mgr(srv_conn);
        srv_mgr.set_next_local_stream_id(kMaxStreamId - 1u);
        auto last_even = srv_mgr.allocate_stream();
        require(last_even != nullptr && last_even->stream_id() == kMaxStreamId - 1u,
                "R1-31 server must allocate final valid even stream ID 0x7FFFFFFE");
        require(srv_mgr.next_local_stream_id_value() == kMaxStreamId + 1u &&
                srv_mgr.allocate_stream() == nullptr,
                "R1-31 server stream ID must saturate at kMaxStreamId + 1 and reject wraparound");
    }

    // 2. R1-31: peer_settings().max_concurrent_streams and GOAWAY / draining enforcement
    {
        Http2Conn conn{AsyncTcpSocket(GHandle::invalid())};
        conn.set_is_client(true);
        Http2SettingsFrame peer_cap;
        peer_cap.add_setting(Http2SettingsId::MaxConcurrentStreams, 2);
        require(conn.apply_peer_settings(peer_cap) == Http2ErrorCode::kNoError,
                "R1-31 apply_peer_settings(MaxConcurrentStreams=2) failed");
        Http2StreamManager mgr(conn);
        auto s1 = mgr.allocate_stream();
        auto s3 = mgr.allocate_stream();
        auto s5_blocked = mgr.allocate_stream();
        require(s1 != nullptr && s1->stream_id() == 1 &&
                s3 != nullptr && s3->stream_id() == 3 &&
                s5_blocked == nullptr,
                "R1-31 allocate_stream must enforce peer_settings().max_concurrent_streams=2");

        // Closing s1 frees one slot immediately so s5 succeeds with stream ID 5
        s1->set_state(Http2StreamState::Closed);
        conn.remove_stream(1);
        auto s5 = mgr.allocate_stream();
        require(s5 != nullptr && s5->stream_id() == 5,
                "R1-31 retiring a closed stream must free a concurrent stream slot without skipping ID 5");

        // Receiving GOAWAY must block all new outbound stream allocations
        conn.mark_goaway_received(3, Http2ErrorCode::kNoError);
        require(mgr.allocate_stream() == nullptr,
                "R1-31 allocate_stream must refuse new streams after GOAWAY");
    }

    // 3. R1-29: shutdown() flushes batch RST_STREAM via Waiter before closing transport
    {
        galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
            .io_scheduler_count(1)
            .parallel_scheduler_count(0)
            .build();
        require(rt.start().has_value(), "R1-29 runtime start failed");

        auto ok = rt.block_on_io([]() -> galay::kernel::Task<bool> {
            int fds[2]{-1, -1};
            if (test_socket_pair(fds) != 0) {
                co_return false;
            }
            Http2Conn conn((AsyncTcpSocket(GHandle{fds[0]})));
            conn.runtime_config().graceful_shutdown_rtt = std::chrono::milliseconds(0);
            conn.runtime_config().graceful_shutdown_timeout = std::chrono::milliseconds(15);
            conn.init_stream_manager();
            auto* mgr = conn.stream_manager();

            auto open_s1 = conn.create_stream(1);
            open_s1->set_state(Http2StreamState::Open);

            auto done = std::make_shared<galay::kernel::AsyncWaiter<void>>();
            const bool started = co_await start_detached_task(
                [](Http2StreamManager* m, std::shared_ptr<galay::kernel::AsyncWaiter<void>> d)
                    -> galay::kernel::Task<void> {
                    co_await m->start([](Http2ConnContext& ctx) -> galay::kernel::Task<void> {
                        while (auto batch = co_await ctx.get_active_streams(16)) {
                            (void)batch;
                        }
                        co_return;
                    });
                    (void)d->notify();
                }(mgr, done));
            if (!started) {
                ::close(fds[1]);
                (void)co_await conn.close();
                co_return false;
            }
            co_await galay::kernel::sleep(std::chrono::milliseconds(5));

            const auto shut = co_await mgr->shutdown(Http2ErrorCode::kNoError);
            co_await done->wait();

            std::string wire;
            char buf[4096];
            while (true) {
                const ssize_t n = ::recv(fds[1], buf, sizeof(buf), MSG_DONTWAIT);
                if (n <= 0) {
                    break;
                }
                wire.append(buf, static_cast<size_t>(n));
            }
            ::close(fds[1]);

            bool saw_rst_s1 = false;
            size_t off = 0;
            while (off + kHttp2FrameHeaderLength <= wire.size()) {
                const auto fh = Http2FrameHeader::deserialize(
                    reinterpret_cast<const uint8_t*>(wire.data() + off));
                if (fh.type == Http2FrameType::RstStream && fh.stream_id == 1) {
                    saw_rst_s1 = true;
                }
                off += kHttp2FrameHeaderLength + fh.length;
            }
            co_return shut.has_value() && saw_rst_s1;
        }());
        rt.stop();
        require(ok.has_value() && *ok, "R1-29 shutdown must flush RST_STREAM on wire before close");
    }
}

void test_client_continuation_end_headers_retires_closed_stream()
{
    Http2Conn conn{AsyncTcpSocket(GHandle::invalid())};
    conn.set_is_client(true);
    Http2StreamManager manager(conn);

    auto stream = manager.allocate_stream();
    require(stream != nullptr && stream->stream_id() == 1 && conn.stream_count() == 1,
            "R8-02 client stream allocation failed");
    stream->set_state(Http2StreamState::HalfClosedLocal);

    HpackEncoder peer;
    const auto block = peer.encode({{":status", "200"}, {"x-test", "continuation"}});
    require(block.size() >= 2, "R8-02 encoded response header block must be splittable");
    const size_t split = block.size() / 2;

    auto headers = std::make_unique<Http2HeadersFrame>();
    headers->header().stream_id = 1;
    headers->set_end_stream(true);
    headers->set_end_headers(false);
    headers->set_header_block(block.substr(0, split));
    manager.dispatch_stream_frame(std::move(headers));

    require(conn.is_expecting_continuation() && conn.continuation_stream_id() == 1,
            "R8-02 HEADERS(END_HEADERS=0) must enter continuation state");
    require(!stream->is_response_completed(),
            "R8-02 response must not be completed before final CONTINUATION");
    require(stream->state() == Http2StreamState::Closed,
            "R8-02 HEADERS(END_STREAM=1) on HalfClosedLocal must transition stream to Closed");
    require(conn.stream_count() == 1,
            "R8-02 stream must remain tracked until final CONTINUATION completes headers");

    auto continuation = std::make_unique<Http2ContinuationFrame>();
    continuation->header().stream_id = 1;
    continuation->set_end_headers(true);
    continuation->set_header_block(block.substr(split));
    manager.dispatch_stream_frame(std::move(continuation));

    require(!conn.is_expecting_continuation(),
            "R8-02 CONTINUATION(END_HEADERS=1) must clear continuation state");
    require(stream->is_response_completed(),
            "R8-02 CONTINUATION(END_HEADERS=1) must complete response");
    require(stream->state() == Http2StreamState::Closed,
            "R8-02 completed client stream must remain Closed");
    require(stream->response().status == 200,
            "R8-02 decoded response status must be 200");
    require(conn.stream_count() == 0,
            "R8-02 CONTINUATION(END_HEADERS=1) must retire completed Closed client stream");
    require(manager.m_pending_actions.empty(),
            "R8-02 valid HEADERS+CONTINUATION sequence must not enqueue error actions");
}

} // namespace

int main()
{
    Http2StreamPool pool;
    auto pushed = pool.acquire(2);
    pushed->set_state(Http2StreamState::ReservedRemote);
    pushed->on_headers_received(false);
    require(pushed->state() == Http2StreamState::HalfClosedLocal && pushed->can_receive_data(),
            "a promised response opens the remote side only");
    pushed->on_data_received(true);
    require(pushed->state() == Http2StreamState::Closed, "final pushed data closes the stream");
    auto empty = pool.acquire(4);
    empty->set_state(Http2StreamState::ReservedRemote);
    empty->on_headers_received(true);
    require(empty->state() == Http2StreamState::Closed, "promised headers with END_STREAM close both sides");
    test_fragmented_push_promise();
    test_unavailable_file_worker_preserves_table_update();
    test_outbound_data_waits_for_stream_window();
    test_outbound_data_waits_for_connection_window();
    test_pending_data_waiter_notified_on_close();
    test_reader_closes_send_channel_without_receiving();
    test_retained_streams_after_removal_and_connection_destruction();
    test_owner_serializes_hpack_and_flow_control();
    test_stream_pool_cross_thread_release();
    test_trailers_do_not_spawn_second_handler();
    test_incoming_data_checks_connection_recv_window_first();
    test_incoming_data_checks_stream_recv_window();
    test_window_update_overflow();
    test_settings_initial_window_delta_applies_to_existing_streams();
    test_new_streams_use_negotiated_windows();
    test_unknown_extension_frame_is_consumed_and_ignored();
    test_data_builder_splits_payload_at_default_max_frame_size();
    test_send_data_frame_rejects_insufficient_send_window();
    test_invalid_headers_retire_stream_in_non_active_mode();
    test_buffered_hpack_decode_error_sends_goaway();
    test_padded_data_frame_counts_padding_in_flow_control();
    test_h2c_server_ipv6_listener();
    test_r1_28_async_static_mid_read_rst_and_settings_window_reduction();
    test_r1_29_shutdown_rst_waiter_flush_and_r1_31_stream_table_bounds();
    test_client_continuation_end_headers_retires_closed_stream();

    std::cout << "t27_protocol_correctness PASS\n";
    return 0;
}
