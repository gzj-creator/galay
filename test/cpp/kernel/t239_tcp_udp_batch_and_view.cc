#include "../common/test_socket.h"
/**
 * @file t239_tcp_udp_batch_and_view.cc
 * @brief 验证 AsyncTcpSocket 与 AsyncUdpSocket 的视图重载及底层批量收发原语。
 */

#include <galay/cpp/galay-kernel/async/async_tcp.h>
#include <galay/cpp/galay-kernel/async/async_udp.h>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-kernel/core/when_all.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <netinet/in.h>
#include <span>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#include <vector>

using namespace galay::async;
using namespace galay::kernel;
using namespace std::chrono_literals;

static_assert(AsyncBatchByteStream<AsyncTcpSocket>);
static_assert(!std::is_copy_constructible_v<UdpRecvBatchAwaitable>);
static_assert(!std::is_copy_constructible_v<UdpSendBatchAwaitable>);
static_assert(std::is_nothrow_move_constructible_v<UdpRecvBatchAwaitable>);
static_assert(std::is_nothrow_move_constructible_v<UdpSendBatchAwaitable>);

namespace {

uint16_t query_bound_port(int fd) {
    sockaddr_in addr{};
    socklen_t len = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        return 0;
    }
    return ntohs(addr.sin_port);
}

Task<void> tcp_view_reader_coro(AsyncTcpSocket* reader,
                                const std::string* expected,
                                bool* reader_ok) {
    // 1. 单段视图 read_exact(span)
    std::array<char, 9> greet_buf{};
    auto r0 = co_await reader->read_exact(std::span<char>(greet_buf));
    if (!r0 || *r0 != greet_buf.size() ||
        std::string_view(greet_buf.data(), greet_buf.size()) != "view-ping") {
        co_return;
    }

    // 2. 读取 write_all(span<const string_view>) 的全量数据
    std::string got1(expected->size(), '\0');
    auto r1 = co_await reader->read_exact(std::span<char>(got1.data(), got1.size()));
    if (!r1 || *r1 != expected->size() || got1 != *expected) {
        co_return;
    }

    // 3. 读取 writev_all(span<const iovec>) 的全量数据
    std::string got2(expected->size(), '\0');
    auto r2 = co_await reader->read_exact(std::span<char>(got2.data(), got2.size()));
    if (!r2 || *r2 != expected->size() || got2 != *expected) {
        co_return;
    }

    *reader_ok = true;
    (void)co_await reader->close();
}

Task<void> tcp_view_writer_coro(AsyncTcpSocket* writer,
                                const std::vector<std::string_view>* views,
                                const std::vector<struct iovec>* iovecs,
                                size_t expected_size,
                                bool* writer_ok) {
    auto w0 = co_await writer->write_all(std::string_view("view-ping"));
    auto w1 = co_await writer->write_all(std::span<const std::string_view>(*views));
    auto w2 = co_await writer->writev_all(std::span<const struct iovec>(*iovecs));

    *writer_ok = w0.has_value() && *w0 == 9 &&
                 w1.has_value() && *w1 == expected_size &&
                 w2.has_value() && *w2 == expected_size;

    (void)co_await writer->close();
}

Task<bool> run_tcp_view_and_batch_coro(int writer_fd,
                                       int reader_fd,
                                       const std::string* expected,
                                       const std::vector<std::string_view>* views,
                                       const std::vector<struct iovec>* iovecs,
                                       bool* writer_ok,
                                       bool* reader_ok) {
    AsyncTcpSocket writer(GHandle{.fd = writer_fd});
    AsyncTcpSocket reader(GHandle{.fd = reader_fd});

    auto [r_done, w_done] = co_await when_all(
        tcp_view_reader_coro(&reader, expected, reader_ok),
        tcp_view_writer_coro(&writer, views, iovecs, expected->size(), writer_ok));
    co_return r_done.has_value() && w_done.has_value() && *writer_ok && *reader_ok;
}

Task<bool> run_udp_view_and_batch_coro() {
    auto server_created = AsyncUdpSocket::create(IPType::IPV4);
    auto client_created = AsyncUdpSocket::create(IPType::IPV4);
    if (!server_created || !client_created) {
        std::cerr << "[t239] UDP create failed\n";
        co_return false;
    }
    AsyncUdpSocket server = std::move(*server_created);
    AsyncUdpSocket client = std::move(*client_created);

    if (!server.bind(Host(IPType::IPV4, "127.0.0.1", 0)) ||
        !client.bind(Host(IPType::IPV4, "127.0.0.1", 0))) {
        std::cerr << "[t239] UDP bind failed\n";
        co_return false;
    }

    const uint16_t server_port = query_bound_port(server.handle().fd);
    const uint16_t client_port = query_bound_port(client.handle().fd);
    if (server_port == 0 || client_port == 0) {
        std::cerr << "[t239] query_bound_port failed\n";
        co_return false;
    }
    const Host server_host(IPType::IPV4, "127.0.0.1", server_port);

    // 1. 空批次与非法地址校验
    auto empty_send = co_await client.send_batch({});
    auto empty_recv = co_await server.recv_batch({});
    if (!empty_send || *empty_send != 0 || !empty_recv || *empty_recv != 0) {
        std::cerr << "[t239] empty UDP batch failed\n";
        co_return false;
    }

    const std::array<UdpSendPacket, 1> bad_pkt{{
        UdpSendPacket{"bad", Host(IPType::IPV4, "not-an-ip", 0)},
    }};
    auto bad_send = co_await client.send_batch(bad_pkt);
    if (bad_send.has_value() ||
        !IOError::contains(bad_send.error().code(), kParamInvalid)) {
        std::cerr << "[t239] invalid Host should fail with kParamInvalid\n";
        co_return false;
    }

    // 2. 单条视图 sendto(string_view) + recvfrom(span)
    auto s_one = co_await client.sendto(std::string_view("udp-view-1"), server_host);
    std::array<char, 64> single_buf{};
    Host single_from{};
    auto r_one = co_await server.recvfrom(std::span<char>(single_buf), &single_from);
    if (!s_one || *s_one != 10 || !r_one || *r_one != 10 ||
        std::string_view(single_buf.data(), *r_one) != "udp-view-1" ||
        single_from.port() != client_port) {
        std::cerr << "[t239] single UDP view roundtrip failed\n";
        co_return false;
    }

    // 3. 批量发送 32 条不同长度数据报（含第 5 条合法 0 字节空数据报）并用 recv_batch 排空
    static constexpr size_t kBatchCount = 32;
    std::vector<std::string> payloads;
    std::vector<UdpSendPacket> send_pkts;
    payloads.reserve(kBatchCount);
    send_pkts.reserve(kBatchCount);
    for (size_t i = 0; i < kBatchCount; ++i) {
        if (i == 5) {
            payloads.emplace_back(); // 合法 0 字节 UDP 数据报
        } else {
            payloads.push_back("dgram#" + std::to_string(i) + ":" + std::string(i + 1, 'X'));
        }
        send_pkts.push_back(UdpSendPacket{payloads.back(), server_host});
    }

    auto batch_sent = co_await client.send_batch(send_pkts);
    if (!batch_sent || *batch_sent != kBatchCount) {
        std::cerr << "[t239] send_batch failed\n";
        co_return false;
    }

    std::array<std::array<char, 128>, kBatchCount> recv_storage{};
    std::vector<UdpRecvPacket> recv_pkts(kBatchCount);
    for (size_t i = 0; i < kBatchCount; ++i) {
        recv_pkts[i].buffer = std::span<char>(recv_storage[i]);
    }

    size_t total_got = 0;
    size_t wakeups = 0;
    while (total_got < kBatchCount) {
        auto span_left = std::span<UdpRecvPacket>(recv_pkts).subspan(total_got);
        auto batch_got = co_await server.recv_batch(span_left).timeout(500ms);
        if (!batch_got || *batch_got == 0) {
            std::cerr << "[t239] recv_batch failed or returned 0\n";
            co_return false;
        }
        total_got += *batch_got;
        ++wakeups;
    }

    for (size_t i = 0; i < kBatchCount; ++i) {
        const std::string_view got_view(recv_pkts[i].buffer.data(), recv_pkts[i].bytes);
        if (got_view != payloads[i] || recv_pkts[i].from.port() != client_port) {
            std::cerr << "[t239] UDP datagram boundary or sender mismatch at " << i << "\n";
            co_return false;
        }
    }
    if (wakeups >= kBatchCount) {
        std::cerr << "[t239] expected recv_batch to coalesce multiple datagrams (wakeups="
                  << wakeups << ")\n";
        co_return false;
    }

    // 4. 空闲超时验证
    auto idle_res = co_await server.recv_batch(std::span<UdpRecvPacket>(recv_pkts.data(), 4)).timeout(30ms);
    if (idle_res.has_value() || !IOError::contains(idle_res.error().code(), kTimeout)) {
        std::cerr << "[t239] idle recv_batch should time out\n";
        co_return false;
    }
    if (server.controller()->m_awaitable[IOController::READ] != nullptr ||
        (server.controller()->m_type & RECVFROM) != 0) {
        std::cerr << "[t239] timed-out recv_batch still owns the read slot\n";
        co_return false;
    }

    auto sent_after_timeout = co_await client.sendto("next", server_host);
    auto next = co_await server.recv_batch(recv_pkts).timeout(500ms);
    auto client_closed = co_await client.close();
    auto server_closed = co_await server.close();
    co_return sent_after_timeout && *sent_after_timeout == 4 &&
              next && *next == 1 && recv_pkts[0].from.port() == client_port &&
              std::string_view(recv_pkts[0].buffer.data(), recv_pkts[0].bytes) == "next" &&
              client_closed && server_closed;
}

bool test_tcp_view_and_batch(Runtime& runtime) {
    int sv[2] = {-1, -1};
    if (test_socket_pair(sv, true) != 0) {
        std::cerr << "[t239] socketpair failed\n";
        return false;
    }

    // 缩小发送缓冲以强制触发多段部分写续传
    int sndbuf = 8192;
    (void)::setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

    // 构造 1300 段（超过常见 IOV_MAX=1024）的数据块，覆盖 ExactViewsWriteMachine 与 ExactWritevMachine
    static constexpr size_t kSegments = 1300;
    std::vector<std::string> storage;
    storage.reserve(kSegments);
    std::string expected;
    for (size_t i = 0; i < kSegments; ++i) {
        std::string chunk = "seg-" + std::to_string(i) + "-" + std::string((i % 37) + 16, static_cast<char>('a' + (i % 26))) + "|";
        expected.append(chunk);
        storage.push_back(std::move(chunk));
    }

    std::vector<std::string_view> views;
    std::vector<struct iovec> iovecs;
    views.reserve(kSegments + 2);
    iovecs.reserve(kSegments + 2);
    views.emplace_back(""); // 空视图跳过验证
    iovecs.push_back(iovec{nullptr, 0});
    for (auto& s : storage) {
        views.emplace_back(s);
        iovecs.push_back(iovec{s.data(), s.size()});
    }
    const auto iovecs_snapshot = iovecs;

    bool writer_ok = false;
    bool reader_ok = false;

    auto io_res = runtime.block_on_io(
        run_tcp_view_and_batch_coro(sv[0], sv[1], &expected, &views, &iovecs, &writer_ok, &reader_ok));

    if (!io_res || !*io_res) {
        std::cerr << "[t239] TCP view/batch transfer failed (writer_ok=" << writer_ok
                  << " reader_ok=" << reader_ok << ")\n";
        return false;
    }

    // 验证 writev_all 不原地篡改调用方的 iovec 数组
    for (size_t i = 0; i < iovecs.size(); ++i) {
        if (iovecs[i].iov_base != iovecs_snapshot[i].iov_base ||
            iovecs[i].iov_len != iovecs_snapshot[i].iov_len) {
            std::cerr << "[t239] writev_all mutated caller iovecs at index " << i << "\n";
            return false;
        }
    }
    return true;
}

bool test_udp_view_and_batch(Runtime& runtime) {
    auto res = runtime.block_on_io(run_udp_view_and_batch_coro());
    return res.has_value() && *res;
}

} // namespace

int main() {
    auto runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    const bool tcp_ok = test_tcp_view_and_batch(runtime);
    const bool udp_ok = test_udp_view_and_batch(runtime);
    runtime.stop();

    if (!tcp_ok || !udp_ok) {
        return 1;
    }
    std::cout << "t239_tcp_udp_batch_and_view PASS\n";
    return 0;
}
