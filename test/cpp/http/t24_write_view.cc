#include <array>
#include <chrono>
#include <cstring>
#include <iostream>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

#define private public
#include <galay/cpp/galay-http/kernel/http_writer.h>
#undef private

#include <galay/cpp/galay-http/kernel/http_conn.h>
#include <galay/cpp/galay-http/kernel/http_reader.h>
#include <galay/cpp/galay-kernel/async/async_tcp.h>
#include <galay/cpp/galay-kernel/core/runtime.h>

namespace {

void require(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[T24] " << msg << "\n";
        std::exit(1);
    }
}

std::string flatten_iovecs(const galay::http::HttpWriter& writer) {
    std::string out;
    const auto* iovs = writer.get_iovecs_data();
    const size_t n = writer.get_iovecs_count();
    for (size_t i = 0; i < n; ++i) {
        out.append(static_cast<const char*>(iovs[i].iov_base), iovs[i].iov_len);
    }
    return out;
}

void test_writer_unified_send_and_batch() {
    using namespace galay::http;
    using namespace galay::async;

    AsyncTcpSocket socket(IPType::IPV4);
    HttpWriterImpl<AsyncTcpSocket> writer(HttpWriterSetting(), socket);

    static constexpr std::string_view kPayload =
        "HTTP/1.1 200 OK\r\n"
        "Content-Length: 2\r\n"
        "\r\n"
        "OK";

    // 1. send(std::string_view) 零拷贝借用外部存储
    (void) writer.send(kPayload);
    require(writer.get_remaining_bytes() == kPayload.size(), "send(string_view) full length mismatch");
    require(writer.sent_bytes() == 0, "send(string_view) initial sent_bytes must be 0");
    require(writer.buffer_data() == kPayload.data(), "send(string_view) must borrow caller storage directly");

    writer.update_remaining(5);
    require(writer.get_remaining_bytes() == kPayload.size() - 5, "partial progress remaining mismatch");
    require(writer.sent_bytes() == 5, "partial progress sent_bytes mismatch");
    require(writer.buffer_data() == kPayload.data(), "partial progress must keep borrowed view");

    writer.update_remaining(writer.get_remaining_bytes());
    require(writer.get_remaining_bytes() == 0 && writer.sent_bytes() == 0, "completed send must reset state");
    require(writer.m_external_buffer == nullptr && writer.m_external_buffer_size == 0,
            "completed send must clear external buffer bookkeeping");

    // 2. send(const std::string&) 拷贝持有
    std::string owned = "owned-buffer";
    (void) writer.send(owned);
    require(writer.buffer_data() != owned.data(), "send(const string&) must own independent copy");
    require(std::string_view(writer.buffer_data(), writer.get_remaining_bytes()) == owned,
            "send(const string&) content mismatch");
    writer.update_remaining(writer.get_remaining_bytes());

    // 3. send(std::span<const std::string_view>) 批量零拷贝 writev
    static constexpr std::string_view kPart1 = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\n";
    static constexpr std::string_view kPart2 = "world";
    std::array<std::string_view, 2> raw_views{{kPart1, kPart2}};
    (void) writer.send(std::span<const std::string_view>(raw_views));
    require(writer.get_iovecs_count() == 2, "batch send(span<string_view>) must emit 2 iovecs");
    require(writer.get_iovecs_data()[0].iov_base == kPart1.data() &&
                writer.get_iovecs_data()[1].iov_base == kPart2.data(),
            "batch send(span<string_view>) must borrow both views directly");
    writer.update_remaining_writev(writer.get_remaining_bytes());

    // 4. send_chunk(std::string_view) 零拷贝 3 段 writev + send_chunks 混合聚合/零拷贝
    static constexpr std::string_view kChunkView = "chunk-view-payload";
    (void) writer.send_chunk(kChunkView, false);
    require(writer.get_iovecs_count() == 3, "send_chunk(string_view) must build [hex\\r\\n, data, \\r\\n]");
    require(writer.get_iovecs_data()[1].iov_base == kChunkView.data(),
            "send_chunk(string_view) must borrow chunk payload directly");
    require(flatten_iovecs(writer) == Chunk::to_chunk(std::string(kChunkView), false),
            "send_chunk(string_view) wire format mismatch");
    writer.update_remaining_writev(writer.get_remaining_bytes());

    const std::string small_chunk = "small";
    const std::string big_chunk(1024, 'C');
    std::array<std::string_view, 2> chunks{{small_chunk, big_chunk}};
    (void) writer.send_chunks(std::span<const std::string_view>(chunks), true);
    require(writer.get_iovecs_count() == 3, "send_chunks must coalesce small chunk and borrow large chunk");
    require(writer.get_iovecs_data()[1].iov_base == big_chunk.data(),
            "send_chunks must borrow >512B chunk without copying");
    const std::string expected_chunks =
        Chunk::to_chunk(small_chunk, false) +
        Chunk::to_chunk(big_chunk, false) +
        Chunk::to_chunk(std::string{}, true);
    require(flatten_iovecs(writer) == expected_chunks, "send_chunks wire output mismatch");
    writer.update_remaining_writev(writer.get_remaining_bytes());

    // 5. send_responses(std::span<HttpResponse>) 流水线批量回包
    std::array<HttpResponse, 2> responses{};
    responses[0].header().code() = HttpStatusCode::OK_200;
    responses[0].header().version() = HttpVersion::HttpVersion_1_1;
    responses[0].set_body_str("resp-1");
    responses[1].header().code() = HttpStatusCode::OK_200;
    responses[1].header().version() = HttpVersion::HttpVersion_1_1;
    responses[1].set_body_str(std::string(1024, 'R'));
    const char* resp2_body_ptr = responses[1].body_str().data();

    (void) writer.send_responses(std::span<HttpResponse>(responses));
    require(writer.get_iovecs_count() == 2, "send_responses should coalesce resp[0]+hdr[1] and borrow body[1]");
    require(writer.get_iovecs_data()[1].iov_base == resp2_body_ptr,
            "send_responses must borrow large response body directly");
    writer.update_remaining_writev(writer.get_remaining_bytes());

    // 6. R1-22: Un-awaited send*(string_view) followed by a new send*() must discard stale
    // external pointer / remaining_bytes, and empty/invalid segment errors must reset staging.
    {
        std::string ephemeral = "HTTP/1.1 200 OK\r\nContent-Length: 9\r\n\r\nephemeral";
        (void)writer.send(std::string_view(ephemeral));
        require(writer.get_remaining_bytes() == ephemeral.size() &&
                    writer.m_external_buffer == ephemeral.data(),
                "R1-22 precondition: borrowed view staged");
        ephemeral.assign(ephemeral.size(), 'X');

        const std::string replacement = "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nsafe";
        (void)writer.send(replacement);
        require(writer.m_external_buffer == nullptr && writer.m_external_buffer_size == 0,
                "R1-22 new send() must clear stale m_external_buffer from un-awaited send");
        require(std::string_view(writer.buffer_data(), writer.get_remaining_bytes()) == replacement,
                "R1-22 new send() must replace stale un-awaited payload instead of keeping old remaining_bytes");

        // Force inconsistent empty iovec cursor with non-zero m_remaining_bytes on TCP writev machine
        writer.m_writev_cursor.clear();
        writer.m_remaining_bytes = 16;
        galay::http::detail::HttpTcpWriteMachine<AsyncTcpSocket, true> bad_tcp_writev(&writer);
        auto tcp_act = bad_tcp_writev.advance();
        require(tcp_act.signal == galay::kernel::MachineSignal::kComplete &&
                    tcp_act.result.has_value() && !tcp_act.result->has_value() &&
                    writer.get_remaining_bytes() == 0,
                "R1-22 HttpTcpWriteMachine empty iovec error must reset pending write state");

#ifdef GALAY_SSL_FEATURE_ENABLED
        galay::ssl::SslSocket ssl_sock(nullptr);
        HttpWriterImpl<galay::ssl::SslSocket> ssl_writer(HttpWriterSetting(), ssl_sock);
        std::array<iovec, 1> invalid_iov{{{nullptr, 12}}};
        ssl_writer.m_writev_cursor.reset(invalid_iov, 1);
        ssl_writer.m_remaining_bytes = 12;
        galay::http::detail::HttpSslSendMachine<galay::ssl::SslSocket> bad_ssl_send(&ssl_writer);
        auto ssl_act = bad_ssl_send.advance();
        require(ssl_act.signal == galay::ssl::SslMachineSignal::kComplete &&
                    ssl_act.result.has_value() && !ssl_act.result->has_value() &&
                    ssl_writer.get_remaining_bytes() == 0 &&
                    ssl_writer.get_iovecs_count() == 0,
                "R1-22 HttpSslSendMachine invalid_segment error must reset pending write state");
#endif
    }
}

void test_reader_batch_requests_and_chunks() {
    using namespace galay::http;
    using namespace galay::async;

    // 1. 连续 + 环绕的 HTTP/1.1 Pipelined get_requests 零拷贝视图解析
    {
        galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> rb(256);
        // 推进读写指针制造物理环绕
        std::string pad(210, 'P');
        (void)rb.try_write_batch(pad.data(), pad.size());
        rb.consume(pad.size());

        const std::string req1 =
            "GET /a?x=1 HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n";
        const std::string req2 =
            "POST /b HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n\r\nhello";
        const std::string wire = req1 + req2;
        require(rb.try_write_batch(wire.data(), wire.size()) == wire.size(), "seed pipelined requests failed");

        HttpReaderSetting setting;
        std::vector<std::pair<std::string, std::string>> seen;
        galay::http::detail::HttpRequestsReadState state(rb, setting, [&](const HttpRequestView& v) {
            seen.emplace_back(std::string(v.path()), std::string(v.body()));
        });
        require(state.parse_from_ring_buffer(), "HttpRequestsReadState should parse wrapped pipeline batch");
        auto res = state.take_result();
        require(res.has_value() && *res == 2, "expected 2 pipelined requests");
        require(seen.size() == 2 && seen[0].first == "/a" && seen[0].second.empty() &&
                    seen[1].first == "/b" && seen[1].second == "hello",
                "pipelined request views mismatch");
        require(rb.readable() == 0, "all pipelined request bytes must be consumed");
    }

    // 2. 连续 + 环绕 + Trailer 的 get_chunks 零拷贝视图解析
    {
        galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> rb(128);
        std::string pad(100, 'Q');
        (void)rb.try_write_batch(pad.data(), pad.size());
        rb.consume(pad.size());

        const std::string wire =
            "5\r\nhello\r\n"
            "6;ext=1\r\n-world\r\n"
            "0\r\nX-Checksum: ok\r\n\r\n";
        require(rb.try_write_batch(wire.data(), wire.size()) == wire.size(), "seed chunks failed");

        HttpReaderSetting setting;
        std::string joined;
        bool saw_last = false;
        galay::http::detail::HttpChunksReadState state(rb, setting, [&](const HttpChunkView& c) {
            if (c.is_last) {
                saw_last = true;
            } else {
                joined.append(c.data.data(), c.data.size());
            }
        });
        require(state.parse_from_ring_buffer(), "HttpChunksReadState should parse wrapped chunks");
        auto res = state.take_result();
        require(res.has_value() && *res && saw_last, "get_chunks should report terminal chunk");
        require(joined == "hello-world" && rb.readable() == 0, "decoded chunks mismatch");
    }

    // 3. 真实 socketpair 端到端：send_chunks -> get_chunks 与 Pipeline get_requests -> send_responses
    int fds[2]{-1, -1};
    require(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair failed");

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
                                         .io_scheduler_count(1)
                                         .parallel_scheduler_count(0)
                                         .build();
    require(runtime.start().has_value(), "runtime start failed");

    auto client_fn = [fd = fds[0]]() -> galay::kernel::Task<bool> {
        AsyncTcpSocket sock(::GHandle{.fd = fd});
        if (!sock.option().handle_non_block()) {
            (void)co_await sock.close();
            co_return false;
        }
        HttpConn conn(std::move(sock));
        auto writer = conn.get_writer();
        auto reader = conn.get_reader();

        static constexpr std::string_view kReq1 =
            "GET /p1 HTTP/1.1\r\nHost: test\r\n\r\n";
        static constexpr std::string_view kReq2 =
            "POST /p2 HTTP/1.1\r\nHost: test\r\nContent-Length: 4\r\n\r\nping";
        std::array<std::string_view, 2> reqs{{kReq1, kReq2}};
        auto sent = co_await writer.send(std::span<const std::string_view>(reqs));
        if (!sent || !*sent) {
            (void)co_await conn.close();
            co_return false;
        }

        HttpResponse r1;
        auto g1 = co_await reader.get_response(r1);
        HttpResponseHeader chunk_hdr;
        auto gh = co_await reader.get_response_header(chunk_hdr);
        if (!g1 || !*g1 || !gh || !*gh) {
            (void)co_await conn.close();
            co_return false;
        }
        std::string streamed;
        while (true) {
            auto done = co_await reader.get_chunks([&](const HttpChunkView& c) {
                streamed.append(c.data.data(), c.data.size());
            });
            if (!done) {
                (void)co_await conn.close();
                co_return false;
            }
            if (*done) {
                break;
            }
        }
        (void)co_await conn.close();
        co_return r1.body_str() == "pong-1" && streamed == "part-A|part-B|" + std::string(1024, 'D');
    };

    auto server_fn = [fd = fds[1]]() -> galay::kernel::Task<bool> {
        AsyncTcpSocket sock(::GHandle{.fd = fd});
        if (!sock.option().handle_non_block()) {
            (void)co_await sock.close();
            co_return false;
        }
        HttpConn conn(std::move(sock));
        auto reader = conn.get_reader();
        auto writer = conn.get_writer();

        std::vector<std::string> paths;
        while (paths.size() < 2) {
            auto n = co_await reader.get_requests([&](const HttpRequestView& req) {
                paths.emplace_back(std::string(req.path()) + ":" + std::string(req.body()));
            });
            if (!n) {
                (void)co_await conn.close();
                co_return false;
            }
        }

        HttpResponse first_resp;
        first_resp.header().code() = HttpStatusCode::OK_200;
        first_resp.header().version() = HttpVersion::HttpVersion_1_1;
        first_resp.set_body_str("pong-1");
        std::array<HttpResponse, 1> resp_batch{{std::move(first_resp)}};
        auto s1 = co_await writer.send_responses(std::span<HttpResponse>(resp_batch));

        static constexpr std::string_view kChunkRespHdr =
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
        auto s2 = co_await writer.send(kChunkRespHdr);
        const std::string big_part(1024, 'D');
        std::array<std::string_view, 3> out_chunks{{"part-A|", "part-B|", big_part}};
        auto s3 = co_await writer.send_chunks(std::span<const std::string_view>(out_chunks), true);
        (void)co_await conn.close();
        co_return s1 && *s1 && s2 && *s2 && s3 && *s3 &&
                  paths.size() == 2 && paths[0] == "/p1:" && paths[1] == "/p2:ping";
    };

    auto j1 = runtime.spawn_io(client_fn());
    auto j2 = runtime.spawn_io(server_fn());
    require(j1.has_value() && j2.has_value(), "spawn_io failed");
    auto r1 = j1->join();
    auto r2 = j2->join();
    runtime.stop();
    require(r1.has_value() && *r1 && r2.has_value() && *r2, "HTTP batch/view e2e failed");
}

galay::kernel::Task<bool> check_partial_batch_timeout(int fd, bool drained_to_scratch) {
    using namespace galay::http;
    galay::async::AsyncTcpSocket socket(GHandle{.fd = fd});
    if (!socket.option().handle_non_block()) {
        co_return false;
    }
    galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> ring(64);
    HttpReader reader(ring, HttpReaderSetting{}, socket);
    size_t delivered = 0;
    auto read = reader.get_requests([&](const HttpRequestView&) { ++delivered; });
    const auto result = co_await read.timeout(std::chrono::milliseconds(15));
    co_return !result && result.error().code() == kRecvTimeOut &&
        delivered == 0 && (socket.handle() == GHandle::invalid()) == drained_to_scratch;
}

void test_batch_timeout_closes_only_after_draining_ring() {
    using namespace galay::kernel;
    auto runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    require(runtime.start().has_value(), "start batch timeout runtime");
    for (bool drained_to_scratch : {false, true}) {
        int fds[2]{};
        require(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "batch timeout socketpair");
        const std::string fragment = drained_to_scratch
            ? "POST / HTTP/1.1\r\nHost: test\r\nContent-Length: 200\r\n\r\n" + std::string(80, 'x')
            : "GET / HTTP/1.1\r\n";
        require(::send(fds[0], fragment.data(), fragment.size(), 0) ==
                    static_cast<ssize_t>(fragment.size()),
                "send partial batch before timeout");
        const auto result = runtime.block_on_io(check_partial_batch_timeout(fds[1], drained_to_scratch));
        require(result && *result, "timeout must close a socket whose partial frame was drained");
        require(::close(fds[0]) == 0, "close batch timeout peer");
    }
    runtime.stop();
}

} // namespace

int main() {
    test_writer_unified_send_and_batch();
    test_reader_batch_requests_and_chunks();
    test_batch_timeout_closes_only_after_draining_ring();
    std::cout << "T68-HttpWriterSendView PASS\n";
    return 0;
}
