/**
 * @file t108_batch_and_view_io.cc
 * @brief RPC 连接与双向流批量/视图 IO 测试
 */

#include "result_writer.h"
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-rpc/kernel/rpc_conn.h>
#include <galay/cpp/galay-rpc/kernel/rpc_stream.h>

#include <array>
#include <cstring>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

using namespace galay::rpc;
using galay::async::AsyncTcpSocket;

namespace {

std::string flatten_write_state(const galay::rpc::detail::RpcWriteStateBase<>& state)
{
    std::string out;
    const auto* iovs = state.write_iovecs_data();
    const size_t n = state.write_iovecs_count();
    for (size_t i = 0; i < n; ++i) {
        out.append(static_cast<const char*>(iovs[i].iov_base), iovs[i].iov_len);
    }
    return out;
}

void test_batch_write_states_zero_copy_layout(test::TestResultWriter& result)
{
    // 1. RpcWriter::send_raw 视图重载直接复用底层 Socket::write_all（零堆分配值类型等待体）
    static constexpr std::string_view kRawA = "raw-part-A|";
    static constexpr std::string_view kRawB = "raw-part-B";
    std::array<std::string_view, 2> raw_batch{{kRawA, kRawB}};
    AsyncTcpSocket dummy_sock(GHandle::invalid());
    RpcWriterSetting dummy_setting{};
    RpcWriter dummy_writer(dummy_setting, dummy_sock);
    static_assert(std::is_same_v<
                  decltype(dummy_writer.send_raw(kRawA)),
                  SendRpcExactWriteAwaitable<AsyncTcpSocket::ExactWriteAwaitable>>);
    static_assert(std::is_same_v<
                  decltype(dummy_writer.send_raw(std::span<const std::string_view>(raw_batch))),
                  SendRpcExactWriteAwaitable<AsyncTcpSocket::ExactViewsWriteAwaitable>>);
    result.write_test_case(
        "RpcWriter::send_raw view overloads wrap Socket::write_all without shared_ptr allocation",
        true);

    // 2. RpcBatchRequestsWriteState 小请求聚合 + 大请求零拷贝借用
    const std::string big_req_payload(1024, 'Q');
    std::array<RpcRequest, 2> reqs{
        RpcRequest(101, "EchoSvc", "fast"),
        RpcRequest(102, "EchoSvc", "large"),
    };
    const std::string small_req_payload = "tiny";
    reqs[0].payload(small_req_payload.data(), small_req_payload.size());
    (void)reqs[0].metadata().insert("x-trace", "t-101");
    reqs[1].payload_view(RpcPayloadView{big_req_payload.data(), big_req_payload.size(), nullptr, 0});

    galay::rpc::detail::RpcBatchRequestsWriteState batch_req_state{
        std::span<const RpcRequest>(reqs)};
    result.write_test_case(
        "RpcBatchRequestsWriteState coalesces small request and borrows >512B payload",
        batch_req_state.write_iovecs_count() == 2 &&
            batch_req_state.write_iovecs_data()[1].iov_base == big_req_payload.data() &&
            batch_req_state.write_iovecs_data()[1].iov_len == big_req_payload.size());

    // 3. 用 RpcRequestsReadState 在连续 + 环绕 RingBuffer 上零拷贝解析该批次
    const std::string req_wire = flatten_write_state(batch_req_state);
    galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>
        rb(2048);
    std::string pad(1900, 'P');
    (void)rb.try_write_batch(pad.data(), pad.size());
    rb.consume(pad.size());
    (void)rb.try_write_batch(req_wire.data(), req_wire.size());

    RpcReaderSetting setting;
    std::vector<uint32_t> seen_ids;
    std::vector<std::string> seen_payloads;
    std::string seen_trace;
    galay::rpc::detail::RpcRequestsReadState req_read_state(
        rb, setting, [&](const RpcRequestView& v) {
            seen_ids.push_back(v.request_id);
            seen_payloads.emplace_back(v.payload);
            if (v.request_id == 101) {
                seen_trace = std::string(v.find_metadata("x-trace"));
            }
        });
    const bool parsed_ok = req_read_state.parse_from_ring_buffer();
    const auto parsed_cnt = req_read_state.take_result();
    result.write_test_case(
        "RpcRequestsReadState parses wrapped batch requests and metadata views",
        parsed_ok && parsed_cnt.has_value() && *parsed_cnt == 2 &&
            seen_ids.size() == 2 && seen_ids[0] == 101 && seen_ids[1] == 102 &&
            seen_trace == "t-101" &&
            seen_payloads[0] == small_req_payload &&
            seen_payloads[1] == big_req_payload &&
            rb.readable() == 0);

    // 4. RpcBatchResponsesWriteState + RpcResponsesReadState 零拷贝指针验证
    const std::string big_resp_payload(1024, 'R');
    std::array<RpcResponse, 2> resps{
        RpcResponse(101, RpcErrorCode::kOk),
        RpcResponse(102, RpcErrorCode::kResourceExhausted),
    };
    resps[0].payload("ok", 2);
    resps[1].payload_view(RpcPayloadView{big_resp_payload.data(), big_resp_payload.size(), nullptr, 0});

    galay::rpc::detail::RpcBatchResponsesWriteState batch_resp_state{
        std::span<const RpcResponse>(resps)};
    result.write_test_case(
        "RpcBatchResponsesWriteState borrows >512B response payload",
        batch_resp_state.write_iovecs_count() == 2 &&
            batch_resp_state.write_iovecs_data()[1].iov_base == big_resp_payload.data());

    const std::string resp_wire = flatten_write_state(batch_resp_state);
    galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>
        contig_rb(4096);
    (void)contig_rb.try_write_batch(resp_wire.data(), resp_wire.size());
    std::array<struct iovec, 2> read_win{};
    (void)contig_rb.get_read_iovecs(read_win);
    const auto ring_begin = reinterpret_cast<std::uintptr_t>(read_win[0].iov_base);
    const auto ring_end = ring_begin + read_win[0].iov_len;

    bool all_zero_copy_in_ring = true;
    std::vector<RpcErrorCode> codes;
    galay::rpc::detail::RpcResponsesReadState resp_read_state(
        contig_rb, setting, [&](const RpcResponseView& v) {
            codes.push_back(v.error_code);
            if (!v.payload.empty()) {
                const auto p = reinterpret_cast<std::uintptr_t>(v.payload.data());
                if (p < ring_begin || p + v.payload.size() > ring_end) {
                    all_zero_copy_in_ring = false;
                }
            }
        });
    const bool resp_done = resp_read_state.parse_from_ring_buffer();
    const auto resp_cnt = resp_read_state.take_result();
    result.write_test_case(
        "RpcResponsesReadState delivers contiguous views pointing directly into RingBuffer",
        resp_done && resp_cnt.has_value() && *resp_cnt == 2 &&
            all_zero_copy_in_ring &&
            codes.size() == 2 &&
            codes[0] == RpcErrorCode::kOk &&
            codes[1] == RpcErrorCode::kResourceExhausted);
}

void test_socket_rpc_and_stream_batch_roundtrip(test::TestResultWriter& result)
{
    int fds[2]{-1, -1};
    const bool pair_ok = (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    if (!pair_ok) {
        result.write_test_case("socketpair for RPC batch e2e", false);
        return;
    }

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
                                         .io_scheduler_count(1)
                                         .parallel_scheduler_count(0)
                                         .build();
    if (!runtime.start().has_value()) {
        ::close(fds[0]);
        ::close(fds[1]);
        result.write_test_case("runtime start for RPC batch e2e", false);
        return;
    }

    const std::string oversized_payload(8192, 'X');
    const std::string big_stream_chunk(1024, 'S');

    auto client_fn = [fd = fds[0], &oversized_payload, &big_stream_chunk]() -> galay::kernel::Task<bool> {
        RpcConn conn(::GHandle{.fd = fd}, RpcReaderSetting{}, RpcWriterSetting{}, 4096);
        auto writer = conn.get_writer();
        auto reader = conn.get_reader();

        std::array<RpcRequest, 3> reqs{
            RpcRequest(1, "BatchSvc", "m1"),
            RpcRequest(2, "BatchSvc", "m2"),
            RpcRequest(3, "BatchSvc", "oversized"),
        };
        reqs[0].payload("p1", 2);
        reqs[1].payload("p2", 2);
        reqs[2].payload_view(RpcPayloadView{oversized_payload.data(), oversized_payload.size(), nullptr, 0});

        auto s_req = co_await writer.send_requests(std::span<const RpcRequest>(reqs));
        if (!s_req || !*s_req) {
            (void)co_await conn.close();
            co_return false;
        }

        std::vector<std::string> resp_payloads;
        while (resp_payloads.size() < 3) {
            auto n = co_await reader.get_responses([&](const RpcResponseView& v) {
                resp_payloads.emplace_back(v.payload);
            });
            if (!n) {
                (void)co_await conn.close();
                co_return false;
            }
        }

        // 接着在同一连接测试 RpcStream 批量 send_data + get_messages
        RpcStream stream(conn.socket(), conn.ring_buffer(), 77, "StreamSvc", "Bidirectional");
        auto s_init = co_await stream.send_init();
        std::array<std::string_view, 3> stream_batch{{"chunk-1", big_stream_chunk, "chunk-3"}};
        auto s_batch = co_await stream.send_data(std::span<const std::string_view>(stream_batch));
        auto s_single = co_await stream.send_data(std::string_view("chunk-4-view"));
        auto s_end = co_await stream.send_end();
        if (!s_init || !s_batch || !s_single || !s_end) {
            (void)co_await conn.close();
            co_return false;
        }

        std::vector<std::string> echoed_stream;
        bool got_end = false;
        while (!got_end) {
            auto n = co_await stream.get_messages([&](const StreamMessageView& mv) {
                if (mv.is_end) {
                    got_end = true;
                } else {
                    echoed_stream.emplace_back(mv.payload);
                }
            });
            if (!n) {
                (void)co_await conn.close();
                co_return false;
            }
        }

        (void)co_await conn.close();
        co_return resp_payloads.size() == 3 &&
                  resp_payloads[0] == "r:p1" &&
                  resp_payloads[1] == "r:p2" &&
                  resp_payloads[2] == oversized_payload &&
                  echoed_stream.size() == 4 &&
                  echoed_stream[0] == "chunk-1" &&
                  echoed_stream[1] == big_stream_chunk &&
                  echoed_stream[2] == "chunk-3" &&
                  echoed_stream[3] == "chunk-4-view";
    };

    auto server_fn = [fd = fds[1]]() -> galay::kernel::Task<bool> {
        RpcConn conn(::GHandle{.fd = fd}, RpcReaderSetting{}, RpcWriterSetting{}, 4096);
        auto reader = conn.get_reader();
        auto writer = conn.get_writer();

        std::vector<std::pair<uint32_t, std::string>> got_reqs;
        while (got_reqs.size() < 3) {
            auto n = co_await reader.get_requests([&](const RpcRequestView& v) {
                got_reqs.emplace_back(v.request_id, std::string(v.payload));
            });
            if (!n) {
                (void)co_await conn.close();
                co_return false;
            }
        }

        std::array<RpcResponse, 3> replies{
            RpcResponse(got_reqs[0].first, RpcErrorCode::kOk),
            RpcResponse(got_reqs[1].first, RpcErrorCode::kOk),
            RpcResponse(got_reqs[2].first, RpcErrorCode::kOk),
        };
        const std::string r0 = "r:" + got_reqs[0].second;
        const std::string r1 = "r:" + got_reqs[1].second;
        replies[0].payload(r0.data(), r0.size());
        replies[1].payload(r1.data(), r1.size());
        replies[2].payload_view(
            RpcPayloadView{got_reqs[2].second.data(), got_reqs[2].second.size(), nullptr, 0});

        auto s_resp = co_await writer.send_responses(std::span<const RpcResponse>(replies));
        if (!s_resp || !*s_resp) {
            (void)co_await conn.close();
            co_return false;
        }

        RpcStream stream(conn.socket(), conn.ring_buffer(), 77);
        std::string init_svc;
        std::string init_mth;
        std::vector<std::string> stream_in;
        bool stream_done = false;
        while (!stream_done) {
            auto n = co_await stream.get_messages([&](const StreamMessageView& mv) {
                if (mv.message_type == RpcMessageType::STREAM_INIT) {
                    std::string_view s;
                    std::string_view m;
                    if (mv.try_parse_init_route(s, m)) {
                        init_svc.assign(s);
                        init_mth.assign(m);
                    }
                } else if (mv.is_end) {
                    stream_done = true;
                } else if (mv.message_type == RpcMessageType::STREAM_DATA) {
                    stream_in.emplace_back(mv.payload);
                }
            });
            if (!n) {
                (void)co_await conn.close();
                co_return false;
            }
        }

        std::vector<std::string_view> echo_views;
        echo_views.reserve(stream_in.size());
        for (const auto& item : stream_in) {
            echo_views.emplace_back(item);
        }
        auto s_echo = co_await stream.send_data(std::span<const std::string_view>(echo_views));
        auto s_end = co_await stream.send_end();
        (void)co_await conn.close();
        co_return s_echo && *s_echo && s_end && *s_end &&
                  init_svc == "StreamSvc" && init_mth == "Bidirectional" &&
                  stream_in.size() == 4;
    };

    auto j1 = runtime.spawn_io(client_fn());
    auto j2 = runtime.spawn_io(server_fn());
    bool ok = false;
    if (j1.has_value() && j2.has_value()) {
        auto r1 = j1->join();
        auto r2 = j2->join();
        ok = r1.has_value() && *r1 && r2.has_value() && *r2;
    }
    runtime.stop();
    result.write_test_case("Socket e2e RpcConn + RpcStream batch & view roundtrip", ok);
}

} // namespace

int main()
{
    test::TestResultWriter writer("t108_batch_and_view_io.result");
    test_batch_write_states_zero_copy_layout(writer);
    test_socket_rpc_and_stream_batch_roundtrip(writer);
    writer.write_summary();
    return writer.failed() > 0 ? 1 : 0;
}
