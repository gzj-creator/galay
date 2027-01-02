/**
 * @file t93_h2_move_only_surface.cc
 * @brief HTTP/2 owning state must move by default and clone explicitly.
 */

#include <cassert>
#include <chrono>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#define private public
#include <galay/cpp/galay-http2/client/h2c_client.h>
#include <galay/cpp/galay-http2/client/h2_client.h>
#include <galay/cpp/galay-http2/kernel/http2_conn.h>
#include <galay/cpp/galay-http2/kernel/http2_stream.h>
#include <galay/cpp/galay-http2/protoc/http2_frame.h>
#include <galay/cpp/galay-http2/protoc/http2_hpack.h>
#undef private

using namespace galay::http2;

namespace {

#ifdef GALAY_SSL_FEATURE_ENABLED
struct SslReadContractState {
    using ResultType = std::expected<int, Http2ErrorCode>;

    bool has_result() const { return true; }
    ResultType take_result() { return 0; }
    bool parse_from_ring_buffer() { return false; }
    bool complete_if_closing() { return false; }
    bool prepare_recv_window(char*& buffer, size_t& length) {
        buffer = nullptr;
        length = 0;
        return false;
    }
    void set_ssl_recv_error(const galay::ssl::SslError&) {}
    void set_protocol_error(Http2ErrorCode, std::string_view) {}
    void on_bytes_received(size_t) {}
};
#endif

template<typename T>
concept HasClone = requires(const T& value) {
    value.clone();
};

template<typename T>
concept HasConcreteClone = requires(const T& value) {
    { value.clone() } -> std::same_as<T>;
};

void assert_frame_clone_preserves_dynamic_type_and_payload()
{
    Http2HeadersFrame headers;
    headers.header().stream_id = 3;
    headers.set_end_headers(true);
    headers.set_header_block("encoded-headers");

    Http2HeadersFrame cloned_headers = headers.clone();
    assert(&cloned_headers != &headers);
    assert(cloned_headers.is_headers());
    assert(cloned_headers.stream_id() == 3);
    assert(cloned_headers.is_end_headers());
    assert(cloned_headers.header_block() == "encoded-headers");

    headers.set_header_block("mutated");
    assert(cloned_headers.header_block() == "encoded-headers");
}

const std::string* find_header(const std::vector<Http2HeaderField>& headers,
                              const std::string& name)
{
    for (const auto& header : headers) {
        if (header.name == name) {
            return &header.value;
        }
    }
    return nullptr;
}

void assert_body_request_response_clone_deep_copies()
{
    Http2ChunkedBody body;
    body.append(std::string("first"));
    body.append(std::string("-second"));

    auto body_clone = body.clone();
    assert(body_clone.coalesce() == "first-second");
    body.append(std::string("-original"));
    body_clone.append(std::string("-clone"));
    assert(body.coalesce() == "first-second-original");
    assert(body_clone.coalesce() == "first-second-clone");

    Http2Request request;
    request.method = "POST";
    request.scheme = "https";
    request.authority = "example.test";
    request.path = "/clone";
    request.headers.push_back({"x-request", "one"});
    request.set_common_header(galay::http2::detail::Http2RequestCommonHeaderIndex::ContentType,
                            "text/plain");
    request.body.append(std::string("body"));

    auto request_clone = request.clone();
    assert(request_clone.method == "POST");
    assert(request_clone.get_header("content-type") == "text/plain");
    assert(request_clone.coalesced_body() == "body");

    request.headers[0].value = "mutated";
    request.body.append(std::string("-original"));
    request_clone.headers[0].value = "clone";
    request_clone.body.append(std::string("-clone"));
    assert(request.headers[0].value == "mutated");
    assert(request_clone.headers[0].value == "clone");
    assert(request.coalesced_body() == "body-original");
    assert(request_clone.coalesced_body() == "body-clone");

    Http2Response response;
    response.set_status(201);
    response.set_header("x-response", "one");
    response.set_body("payload");

    auto response_clone = response.clone();
    response.set_header("x-response", "mutated");
    response.set_body("original");
    response_clone.set_header("x-response", "clone");
    response_clone.body.append("-copy");
    assert(response.status == 201);
    const std::string* response_header = find_header(response.headers, "x-response");
    const std::string* response_clone_header = find_header(response_clone.headers, "x-response");
    assert(response_header != nullptr);
    assert(response_clone_header != nullptr);
    assert(*response_header == "mutated");
    assert(response.body == "original");
    assert(response_clone.status == 201);
    assert(*response_clone_header == "clone");
    assert(response_clone.body == "payload-copy");
}

void assert_hpack_state_clone_deep_copies()
{
    HpackDynamicTable table;
    table.add({"x-one", "1"});

    auto table_clone = table.clone();
    assert(table_clone.count() == table.count());
    assert(table_clone.current_size() == table.current_size());
    assert(table_clone.get(0) != nullptr);
    assert(table_clone.get(0)->value == "1");

    table.add({"x-two", "2"});
    assert(table.count() == 2);
    assert(table_clone.count() == 1);
    assert(table_clone.get(0)->name == "x-one");

    HpackEncoder encoder;
    encoder.dynamic_table().add({"x-encoder", "1"});
    encoder.set_max_table_size(128);

    auto encoder_clone = encoder.clone();
    assert(encoder_clone.dynamic_table().count() == encoder.dynamic_table().count());
    assert(encoder_clone.dynamic_table().max_size() == encoder.dynamic_table().max_size());
    encoder.dynamic_table().add({"x-encoder-original", "2"});
    assert(encoder.dynamic_table().count() == 2);
    assert(encoder_clone.dynamic_table().count() == 1);

    HpackDecoder decoder;
    decoder.dynamic_table().add({"x-decoder", "1"});
    decoder.set_max_header_list_size(64);

    auto decoder_clone = decoder.clone();
    assert(decoder_clone.dynamic_table().count() == decoder.dynamic_table().count());
    assert(decoder_clone.max_header_list_size() == 64);
    decoder.dynamic_table().add({"x-decoder-original", "2"});
    assert(decoder.dynamic_table().count() == 2);
    assert(decoder_clone.dynamic_table().count() == 1);
}

void assert_hpack_moved_from_state_is_safe_and_reusable()
{
    HpackDynamicTable table(256);
    table.add({"x-a", "1"});
    table.add({"x-b", "2"});
    assert(table.count() == 2);
    assert(table.find("x-a", "1").first != SIZE_MAX);

    HpackDynamicTable moved_table(std::move(table));
    assert(moved_table.count() == 2);
    assert(table.count() == 0);
    assert(table.current_size() == 0);
    assert(table.get(0) == nullptr);
    assert(table.find("x-a", "1").first == SIZE_MAX);
    table.set_max_size(128);
    table.add({"x-reused", "ok"});
    assert(table.count() == 1);
    assert(table.get(0) != nullptr && table.get(0)->name == "x-reused");

    HpackDynamicTable assigned_table;
    assigned_table = std::move(moved_table);
    assert(assigned_table.count() == 2);
    assert(moved_table.count() == 0);
    assert(moved_table.get(0) == nullptr);
    assert(moved_table.find("x-b", "2").first == SIZE_MAX);

    HpackEncoder encoder;
    encoder.set_max_table_size(256);
    assert(encoder.has_pending_table_size_update());
    auto encoded_before = encoder.encode({{"x-enc", "v1"}});
    assert(!encoded_before.empty());
    encoder.set_max_table_size(128);

    HpackEncoder moved_encoder(std::move(encoder));
    assert(moved_encoder.has_pending_table_size_update());
    assert(!encoder.has_pending_table_size_update());
    assert(encoder.dynamic_table().count() == 0);
    auto encoded_from_moved = encoder.encode({{":method", "GET"}, {"x-after-move", "1"}});
    assert(!encoded_from_moved.empty());

    HpackEncoder assigned_encoder;
    assigned_encoder = std::move(moved_encoder);
    assert(assigned_encoder.has_pending_table_size_update());
    assert(!moved_encoder.has_pending_table_size_update());

    HpackDecoder decoder(256);
    decoder.set_max_header_list_size(128);
    decoder.dynamic_table().add({"x-dec", "v1"});
    HpackDecoder moved_decoder(std::move(decoder));
    assert(moved_decoder.dynamic_table().count() == 1);
    assert(moved_decoder.max_header_list_size() == 128);
    assert(decoder.dynamic_table().count() == 0);
    assert(decoder.dynamic_table().get(0) == nullptr);
    assert(!decoder.last_decode_exceeded_header_list_size());
    auto decoded_after_move = decoder.decode(encoded_from_moved);
    assert(decoded_after_move.has_value());
    assert(decoded_after_move->size() == 2);
}

void assert_owning_types_reset_scalar_state_on_move()
{
    auto payload = std::make_shared<const std::string>("payload-bytes");
    Http2OutgoingFrame out = Http2OutgoingFrame::segmented_shared(
        Http2FrameBuilder::data_header_bytes(1, payload->size(), true),
        payload,
        2,
        5);
    Http2OutgoingFrame out_moved(std::move(out));
    assert(out_moved.is_segmented());
    assert(!out.is_segmented());
    assert(out.inline_size == 0);
    assert(out.shared_payload_offset == 0);
    assert(out.is_empty());

    Http2ChunkedBody body;
    body.append(std::string("abc"));
    body.append(std::string("def"));
    Http2ChunkedBody body_moved(std::move(body));
    assert(body_moved.size() == 6 && body_moved.chunk_count() == 2);
    assert(body.empty() && body.size() == 0 && body.chunk_count() == 0);
    assert(body.coalesce().empty());

    Http2Request req;
    req.method = "POST";
    req.set_common_header(galay::http2::detail::Http2RequestCommonHeaderIndex::ContentType,
                          "application/json");
    Http2Request req_moved(std::move(req));
    assert(req_moved.get_header_view("content-type") == "application/json");
    assert(!req.common_header_view(
        galay::http2::detail::Http2RequestCommonHeaderIndex::ContentType).has_value());
    assert(req.get_header_view("content-type").empty());

    Http2Conn conn1((galay::async::AsyncTcpSocket(::GHandle{-1})));
    conn1.set_is_client(true);
    conn1.set_last_peer_stream_id(7);
    conn1.mark_goaway_received(5, Http2ErrorCode::kNoError, "bye");
    Http2Conn conn2(std::move(conn1));
    assert(conn2.is_client());
    assert(conn2.last_peer_stream_id() == 7);
    assert(conn2.is_goaway_received());
    assert(!conn1.is_client());
    assert(conn1.last_peer_stream_id() == 0);
    assert(!conn1.is_goaway_received());
    assert(!conn1.is_draining());

    H2cClient h2c_a;
    h2c_a.m_port = 8080;
    h2c_a.m_upgraded = true;
    h2c_a.m_next_stream_id = 5;
    H2cClient h2c_b(std::move(h2c_a));
    assert(h2c_b.is_upgraded() && h2c_b.next_stream_id() == 5);
    assert(!h2c_a.is_upgraded() && h2c_a.m_port == 0 && h2c_a.m_scheduler == nullptr);

#ifdef GALAY_SSL_FEATURE_ENABLED
    H2Client h2_a(H2ClientBuilder().verify_peer(false).build());
    assert(h2_a.m_ssl_context_ready);
    h2_a.m_connected = true;
    h2_a.m_port = 443;
    H2Client h2_b(std::move(h2_a));
    assert(h2_b.m_ssl_context_ready && h2_b.is_connected());
    assert(!h2_a.m_ssl_context_ready && !h2_a.is_connected() && h2_a.m_port == 0);
    assert(h2_a.m_scheduler == nullptr);

    H2Client h2_c(H2ClientBuilder().verify_peer(false).build());
    h2_c = std::move(h2_b);
    assert(h2_c.m_ssl_context_ready && h2_c.is_connected());
    assert(!h2_b.m_ssl_context_ready && !h2_b.is_connected() && h2_b.m_scheduler == nullptr);
#endif
}

void assert_h2c_upgrade_awaitable_move_preserves_timer_and_handles_moved_from()
{
    H2cClient client;
    auto timer = galay::kernel::TimeoutTimer::create(std::chrono::seconds(5));
    const auto is_pending = [&timer]() {
        return timer->m_completion.load(std::memory_order_acquire) ==
               galay::kernel::TimeoutTimer::Completion::kPending;
    };
    assert(is_pending());

    H2cUpgradeAwaitable dst(client, "/dst");
    {
        H2cUpgradeAwaitable src(client, "/src");
        src.bind_timeout_timer(timer.get());

        H2cUpgradeAwaitable mid(std::move(src));
        assert(src.m_controller == nullptr);
        assert(src.m_client == nullptr);
        // 对 moved-from H2cUpgradeAwaitable 调用 await_resume() 必须安全返回错误而不崩溃。
        auto moved_from_res = src.await_resume();
        assert(!moved_from_res.has_value());
        assert(is_pending());

        dst = std::move(mid);
        assert(mid.m_controller == nullptr);
        assert(mid.m_client == nullptr);
    }
    // 源对象 src 与 mid 析构后，不得误取消已转移给 dst 的定时器。
    assert(is_pending());

    dst.cancel_bound_timeout_timer();
    assert(!is_pending());
}

} // namespace

int main()
{
    static_assert(!std::is_copy_constructible_v<Http2Frame>);
    static_assert(!std::is_copy_assignable_v<Http2Frame>);
    static_assert(!HasClone<Http2Frame>);

    static_assert(HasConcreteClone<Http2DataFrame>);
    static_assert(HasConcreteClone<Http2HeadersFrame>);
    static_assert(HasConcreteClone<Http2PriorityFrame>);
    static_assert(HasConcreteClone<Http2RstStreamFrame>);
    static_assert(HasConcreteClone<Http2SettingsFrame>);
    static_assert(HasConcreteClone<Http2PushPromiseFrame>);
    static_assert(HasConcreteClone<Http2PingFrame>);
    static_assert(HasConcreteClone<Http2GoAwayFrame>);
    static_assert(HasConcreteClone<Http2WindowUpdateFrame>);
    static_assert(HasConcreteClone<Http2ContinuationFrame>);

    static_assert(!std::is_copy_constructible_v<Http2DataFrame>);
    static_assert(!std::is_copy_constructible_v<Http2HeadersFrame>);
    static_assert(!std::is_copy_constructible_v<Http2PriorityFrame>);
    static_assert(!std::is_copy_constructible_v<Http2RstStreamFrame>);
    static_assert(!std::is_copy_constructible_v<Http2SettingsFrame>);
    static_assert(!std::is_copy_constructible_v<Http2PushPromiseFrame>);
    static_assert(!std::is_copy_constructible_v<Http2PingFrame>);
    static_assert(!std::is_copy_constructible_v<Http2GoAwayFrame>);
    static_assert(!std::is_copy_constructible_v<Http2WindowUpdateFrame>);
    static_assert(!std::is_copy_constructible_v<Http2ContinuationFrame>);

    static_assert(!std::is_copy_constructible_v<Http2OutgoingFrame>);
    static_assert(!std::is_copy_assignable_v<Http2OutgoingFrame>);
    static_assert(std::is_move_constructible_v<Http2OutgoingFrame>);
    static_assert(std::is_move_assignable_v<Http2OutgoingFrame>);
    static_assert(!HasClone<Http2OutgoingFrame>);

    static_assert(!std::is_copy_constructible_v<Http2ChunkedBody>);
    static_assert(!std::is_copy_assignable_v<Http2ChunkedBody>);
    static_assert(std::is_move_constructible_v<Http2ChunkedBody>);
    static_assert(std::is_move_assignable_v<Http2ChunkedBody>);
    static_assert(HasClone<Http2ChunkedBody>);

    static_assert(!std::is_copy_constructible_v<Http2Request>);
    static_assert(!std::is_copy_assignable_v<Http2Request>);
    static_assert(std::is_move_constructible_v<Http2Request>);
    static_assert(std::is_move_assignable_v<Http2Request>);
    static_assert(HasClone<Http2Request>);

    static_assert(!std::is_copy_constructible_v<Http2Response>);
    static_assert(!std::is_copy_assignable_v<Http2Response>);
    static_assert(std::is_move_constructible_v<Http2Response>);
    static_assert(std::is_move_assignable_v<Http2Response>);
    static_assert(HasClone<Http2Response>);

    static_assert(!std::is_copy_constructible_v<HpackDynamicTable>);
    static_assert(!std::is_copy_assignable_v<HpackDynamicTable>);
    static_assert(std::is_move_constructible_v<HpackDynamicTable>);
    static_assert(std::is_move_assignable_v<HpackDynamicTable>);
    static_assert(HasClone<HpackDynamicTable>);

    static_assert(!std::is_copy_constructible_v<HpackEncoder>);
    static_assert(!std::is_copy_assignable_v<HpackEncoder>);
    static_assert(std::is_move_constructible_v<HpackEncoder>);
    static_assert(std::is_move_assignable_v<HpackEncoder>);
    static_assert(HasClone<HpackEncoder>);

    static_assert(!std::is_copy_constructible_v<HpackDecoder>);
    static_assert(!std::is_copy_assignable_v<HpackDecoder>);
    static_assert(std::is_move_constructible_v<HpackDecoder>);
    static_assert(std::is_move_assignable_v<HpackDecoder>);
    static_assert(HasClone<HpackDecoder>);

    static_assert(std::is_copy_constructible_v<Http2HeaderField>);
    static_assert(std::is_copy_assignable_v<Http2HeaderField>);
    static_assert(std::is_copy_constructible_v<Http2FrameHeader>);
    static_assert(std::is_copy_assignable_v<Http2FrameHeader>);
    static_assert(std::is_copy_constructible_v<Http2ErrorCode>);
    static_assert(std::is_copy_assignable_v<Http2ErrorCode>);
    static_assert(std::is_copy_constructible_v<Http2Error>);
    static_assert(std::is_copy_assignable_v<Http2Error>);
#ifdef GALAY_SSL_FEATURE_ENABLED
    static_assert(std::is_constructible_v<Http2Error, const galay::ssl::SslError&>);
    static_assert(std::same_as<
                  galay::http2::detail::Http2SslReadMachine<SslReadContractState>::result_type,
                  std::expected<int, Http2Error>>);
    static_assert(std::same_as<
                  galay::http2::detail::Http2SslWriteMachine::result_type,
                  std::expected<bool, Http2Error>>);
#endif
    static_assert(std::is_copy_constructible_v<Http2Settings>);
    static_assert(std::is_copy_assignable_v<Http2Settings>);
    static_assert(std::is_copy_constructible_v<Http2RuntimeConfig>);
    static_assert(std::is_copy_assignable_v<Http2RuntimeConfig>);

    assert_frame_clone_preserves_dynamic_type_and_payload();
    assert_body_request_response_clone_deep_copies();
    assert_hpack_state_clone_deep_copies();
    assert_hpack_moved_from_state_is_safe_and_reusable();
    assert_owning_types_reset_scalar_state_on_move();
    assert_h2c_upgrade_awaitable_move_preserves_timer_and_handles_moved_from();

    std::cout << "t93_h2_move_only_surface PASS\n";
    return 0;
}
