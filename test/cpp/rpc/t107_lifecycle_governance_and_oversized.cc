/**
 * @file t107_lifecycle_governance_and_oversized.cc
 * @brief 覆盖 galay-rpc 生命周期与自停止无死锁(RPC-B1/B2)、外部取消 PendingWaitGuard 清理(RPC-B4)、
 *        超大帧与 StreamMessage.end 复位及流持有通道生命周期(RPC-B5/B6)、治理半开探针防死锁(RPC-B7)、
 *        注册表按 instance_id 原地更新(RPC-B8)、localhost 异步解析(RPC-B9)及饱和截止时间与拦截器错误载荷(RPC-B10)。
 */

#include <galay/cpp/galay-rpc/kernel/rpc_call.h>
#include <galay/cpp/galay-rpc/kernel/rpc_client.h>
#include <galay/cpp/galay-rpc/kernel/rpc_discovery.h>
#include <galay/cpp/galay-rpc/kernel/rpc_policy.h>
#include <galay/cpp/galay-rpc/kernel/rpc_server.h>
#include <galay/cpp/galay-rpc/kernel/rpc_stream.h>
#include <galay/cpp/galay-rpc/kernel/streamsvc.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace galay::async;
using namespace galay::kernel;
using namespace galay::rpc;

namespace {

bool require_cond(bool cond, const char* msg)
{
    if (!cond) {
        std::cerr << "[FAIL] " << msg << '\n';
        return false;
    }
    return true;
}

uint16_t pick_free_port()
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return 0;
    }
    int one = 1;
    (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    uint16_t port = 0;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
        socklen_t len = sizeof(addr);
        if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
            port = ntohs(addr.sin_port);
        }
    }
    (void)::close(fd);
    return port;
}

std::string response_payload_str(const RpcResponse& resp)
{
    const auto& vec = resp.payload();
    return std::string(vec.begin(), vec.end());
}

bool test_saturating_deadline_and_governance_half_open()
{
    // RPC-B10: Duration::max() 必须饱和到 RpcClock::time_point::max() 而非有符号溢出回绕。
    const auto now = RpcClock::now();
    RpcCallOptions opts;
    opts.timeout(RpcCallOptions::Duration::max());
    const auto deadline = opts.effective_deadline(now);
    if (!require_cond(deadline.has_value() && *deadline == RpcClock::time_point::max(),
                      "effective_deadline(Duration::max()) did not saturate")) {
        return false;
    }

    // RPC-B7: 限流器先于熔断器半开探针判定，避免半开唯一探针槽位被限流拒绝永久吞没。
    RpcGovernancePolicy policy;
    policy.rate_limit.enabled = true;
    policy.rate_limit.capacity = 1;
    policy.rate_limit.refill_per_second = 0.0;
    policy.circuit_breaker.enabled = true;
    policy.circuit_breaker.failure_threshold = 1;
    policy.circuit_breaker.success_threshold = 1;
    policy.circuit_breaker.reset_timeout = std::chrono::seconds(0);
    policy.circuit_breaker.half_open_max_requests = 1;

    RpcGovernanceController gov(policy);

    auto first = gov.try_acquire();
    if (!require_cond(first.has_value(), "initial acquire failed")) {
        return false;
    }
    gov.on_failure();
    gov.release();

    // 首次观测到 Open 状态返回 kCircuitOpen。
    auto open_obs = gov.try_acquire();
    if (!require_cond(!open_obs.has_value() && open_obs.error().code() == RpcErrorCode::kCircuitOpen,
                      "expected kCircuitOpen on initial open observation")) {
        return false;
    }

    RpcGovernancePolicy rate_policy = policy;
    rate_policy.rate_limit.capacity = 1;
    rate_policy.rate_limit.refill_per_second = 10.0;
    RpcGovernanceController gov_rate(rate_policy);

    auto first_rate = gov_rate.try_acquire();
    if (!require_cond(first_rate.has_value(), "gov_rate initial acquire failed")) {
        return false;
    }
    gov_rate.on_failure();
    gov_rate.release();
    (void)gov_rate.try_acquire(); // 首次观测 Open

    // 令牌尚未补满时立即调用：必须返回 kRateLimited，且不得消耗 HalfOpen 唯一探针机会！
    auto rate_blocked = gov_rate.try_acquire();
    if (!require_cond(!rate_blocked.has_value() &&
                          rate_blocked.error().code() == RpcErrorCode::kRateLimited,
                      "expected kRateLimited before token refill")) {
        return false;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(130));
    auto probe = gov_rate.try_acquire();
    if (!require_cond(probe.has_value(), "HalfOpen probe was permanently blocked")) {
        return false;
    }
    gov_rate.on_success();
    gov_rate.release();

    std::this_thread::sleep_for(std::chrono::milliseconds(130));
    auto closed_again = gov_rate.try_acquire();
    if (!require_cond(closed_again.has_value(), "breaker did not recover to Closed")) {
        return false;
    }
    gov_rate.on_success();
    gov_rate.release();
    return true;
}

Task<bool> check_async_registry_upsert()
{
    AsyncLocalServiceRegistry reg;
    ServiceEndpoint ep1{"127.0.0.1", 9101, "OrderSvc", "inst-1", 100};
    ServiceEndpoint ep2{"127.0.0.1", 9102, "OrderSvc", "inst-1", 200};

    int added_count = 0;
    int updated_count = 0;
    co_await reg.watch_service_async("OrderSvc", [&](const ServiceEvent& ev) {
        if (ev.type == ServiceEventType::ADDED) ++added_count;
        if (ev.type == ServiceEventType::UPDATED) ++updated_count;
    });
    co_await reg.register_service_async(ep1);
    co_await reg.register_service_async(ep2);
    co_await reg.discover_service_async("OrderSvc");

    const auto& eps = reg.last_endpoints();
    co_return eps.size() == 1 && eps.front().port == 9102 && eps.front().weight == 200 &&
              added_count == 1 && updated_count == 1;
}

bool test_local_registry_upsert()
{
    LocalServiceRegistry sync_reg;
    ServiceEndpoint ep1{"127.0.0.1", 9001, "UserSvc", "node-a", 100};
    ServiceEndpoint ep2{"127.0.0.1", 9002, "UserSvc", "node-a", 150};

    if (!require_cond(sync_reg.register_service(ep1).has_value() &&
                          sync_reg.register_service(ep2).has_value(),
                      "LocalServiceRegistry register_service failed")) {
        return false;
    }
    auto discovered = sync_reg.discover_service("UserSvc");
    if (!require_cond(discovered.has_value() && discovered->size() == 1 &&
                          discovered->front().port == 9002 && discovered->front().weight == 150,
                      "LocalServiceRegistry did not upsert duplicate instance_id")) {
        return false;
    }

    Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    auto async_ok = rt.block_on_io(check_async_registry_upsert());
    rt.stop();
    return require_cond(async_ok.has_value() && *async_ok,
                        "AsyncLocalServiceRegistry did not upsert duplicate instance_id");
}

class RegressionUnaryService final : public RpcService {
public:
    explicit RegressionUnaryService(RpcServer** server_slot)
        : RpcService("RegSvc")
        , m_server_slot(server_slot)
    {
        register_method("echo", &RegressionUnaryService::echo);
        register_method("slow", &RegressionUnaryService::slow);
        register_method("self_stop", &RegressionUnaryService::self_stop);
    }

    Task<void> echo(RpcContext& ctx)
    {
        ctx.set_payload(ctx.request().payload_view());
        co_return;
    }

    Task<void> slow(RpcContext& ctx)
    {
        co_await sleep(std::chrono::milliseconds(150));
        ctx.set_payload("late");
        co_return;
    }

    Task<void> self_stop(RpcContext& ctx)
    {
        ctx.set_payload("stopping");
        if (m_server_slot != nullptr && *m_server_slot != nullptr) {
            // RPC-B2: 在 m_runtime 内部协程直接调用 stop() 不得自死锁或 std::terminate()。
            (*m_server_slot)->stop();
        }
        co_return;
    }

private:
    RpcServer** m_server_slot = nullptr;
};

Task<bool> run_unary_client_checks(uint16_t port)
{
    RpcClientConfig cfg;
    cfg.ring_buffer_size = 4096; // 小环形缓冲，强制 96KB 大包走直读回退路径
    cfg.channel_options.max_in_flight = 8;
    RpcClient client(cfg);

    // RPC-B9: 使用 "localhost" 主机名连接。
    auto connected = co_await client.connect("localhost", port);
    if (!connected.has_value()) {
        std::cerr << "connect to localhost failed: " << connected.error().message() << '\n';
        co_return false;
    }

    // RPC-B5: 96KB 大负载往返（超过 4KB RingBuffer 容量）。
    std::string large_payload(96 * 1024, '\0');
    for (size_t i = 0; i < large_payload.size(); ++i) {
        large_payload[i] = static_cast<char>('a' + (i % 26));
    }
    auto echo_res = co_await client.call("RegSvc", "echo", std::string_view(large_payload));
    if (!echo_res.has_value() || !echo_res->has_value() || !echo_res->value().has_value() ||
        !echo_res->value()->is_ok() ||
        response_payload_str(*echo_res->value()) != large_payload) {
        std::cerr << "96KB oversized unary echo failed\n";
        (void)co_await client.close();
        co_return false;
    }

    // RPC-B10: 拦截器拒绝原因必须保留在响应错误载荷或错误消息中。
    RpcCallOptions denied_opts;
    if (!denied_opts.metadata().insert("x-deny", "1").has_value()) {
        (void)co_await client.close();
        co_return false;
    }
    auto denied_res = co_await client.call("RegSvc", "echo", "hi", denied_opts);
    bool saw_custom_reason = false;
    if (denied_res.has_value()) {
        if (!denied_res->has_value()) {
            saw_custom_reason =
                denied_res->error().message().find("custom-interceptor-denied") != std::string::npos;
        } else if (denied_res->value().has_value() && !denied_res->value()->is_ok()) {
            saw_custom_reason =
                response_payload_str(*denied_res->value()).find("custom-interceptor-denied") !=
                std::string::npos;
        }
    }
    if (!saw_custom_reason) {
        std::cerr << "interceptor rejection message was lost\n";
        (void)co_await client.close();
        co_return false;
    }

    // RPC-B4: 外部超时取消不得泄漏在途槽位，后续请求仍可耗尽并复用全部 max_in_flight。
    RpcCallOptions short_timeout;
    short_timeout.timeout(std::chrono::milliseconds(15));
    auto timed_out = co_await client.call("RegSvc", "slow", "x", short_timeout);
    if (timed_out.has_value() && timed_out->has_value()) {
        std::cerr << "expected slow call to time out\n";
        (void)co_await client.close();
        co_return false;
    }
    for (int i = 0; i < 12; ++i) {
        auto quick = co_await client.call("RegSvc", "echo", "ok");
        if (!quick.has_value() || !quick->has_value() || !quick->value().has_value() ||
            response_payload_str(*quick->value()) != "ok") {
            std::cerr << "pending slot leaked after timeout at iter=" << i << '\n';
            (void)co_await client.close();
            co_return false;
        }
    }

    // RPC-B2: 触发服务端 handler 内部调用 server.stop()。
    [[maybe_unused]] auto stop_call = co_await client.call("RegSvc", "self_stop", "bye");
    (void)co_await client.close();
    co_return true;
}

bool test_unary_oversized_interceptor_cancel_and_self_stop()
{
    const uint16_t port = pick_free_port();
    if (!require_cond(port != 0, "pick_free_port failed")) {
        return false;
    }

    RpcServer* server_ptr = nullptr;
    RegressionUnaryService service(&server_ptr);
    RpcServer server = RpcServerBuilder()
                           .host("localhost")
                           .port(port)
                           .io_scheduler_count(1)
                           .parallel_scheduler_count(0)
                           .ring_buffer_size(4096)
                           .interceptor([](const RpcRequest& req) -> std::expected<void, RpcError> {
                               if (auto v = req.metadata().get("x-deny");
                                   v.has_value() && *v == "1") {
                                   return std::unexpected(
                                       RpcError(RpcErrorCode::kPermissionDenied,
                                                "custom-interceptor-denied"));
                               }
                               return {};
                           })
                           .build();
    server_ptr = &server;

    if (!require_cond(server.register_service(service).has_value(), "register_service failed") ||
        !require_cond(server.start().has_value(), "server.start on localhost failed")) {
        return false;
    }

    Runtime client_rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    auto ok = client_rt.block_on_io(run_unary_client_checks(port));
    client_rt.stop();
    server.stop();

    return require_cond(ok.has_value() && *ok, "unary regression checks failed");
}

class RegressionStreamService final : public RpcService {
public:
    RegressionStreamService()
        : RpcService("StreamRegSvc")
    {
        register_stream_method("burst", &RegressionStreamService::burst);
    }

    Task<void> burst(RpcStream& stream)
    {
        while (true) {
            StreamMessage req_msg;
            auto recvd = co_await stream.read(req_msg);
            if (!recvd.has_value()) {
                co_return;
            }
            if (req_msg.message_type() == RpcMessageType::STREAM_DATA) {
                auto send_res = co_await stream.send_data(req_msg.payload_view());
                if (!send_res.has_value()) {
                    co_return;
                }
                continue;
            }
            if (req_msg.message_type() == RpcMessageType::STREAM_END) {
                (void)co_await stream.send_end();
                co_return;
            }
            co_return;
        }
    }
};

void append_to_ring_buffer(
    galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>& rb,
    const std::vector<char>& data)
{
    size_t offset = 0;
    while (offset < data.size()) {
        std::array<struct iovec, 2> wiov{};
        const size_t cnt = rb.get_write_iovecs(wiov);
        if (cnt == 0) {
            break;
        }
        for (size_t i = 0; i < cnt && offset < data.size(); ++i) {
            const size_t take = std::min(wiov[i].iov_len, data.size() - offset);
            std::memcpy(wiov[i].iov_base, data.data() + offset, take);
            rb.produce(take);
            offset += take;
        }
    }
}

Task<bool> run_stream_checks(uint16_t port)
{
    // 验证同一 StreamMessage 先解析 STREAM_END 帧、再解析 STREAM_DATA 帧时 is_end() 会被正确复位。
    {
        StreamMessage end_wire;
        end_wire.stream_id(7);
        end_wire.set_end(true);
        auto bytes1 = end_wire.serialize(RpcMessageType::STREAM_END);

        StreamMessage data_wire;
        data_wire.stream_id(7);
        data_wire.set_end(false);
        data_wire.payload(std::string("next-chunk"));
        auto bytes2 = data_wire.serialize(RpcMessageType::STREAM_DATA);

        galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> rb(1024);
        append_to_ring_buffer(rb, bytes1);
        append_to_ring_buffer(rb, bytes2);

        StreamMessage reused;
        galay::rpc::detail::StreamMessageReadState<galay::utils::RingBufferBackendStrategy::Vector> state1(rb, reused);
        if (!state1.parse_from_ring_buffer() || !reused.is_end()) {
            co_return false;
        }
        galay::rpc::detail::StreamMessageReadState<galay::utils::RingBufferBackendStrategy::Vector> state2(rb, reused);
        if (!state2.parse_from_ring_buffer() || reused.is_end() ||
            !reused.payload_equals("next-chunk")) {
            std::cerr << "StreamMessage::is_end() was not reset on subsequent frame\n";
            co_return false;
        }
    }

    RpcClientConfig cfg;
    cfg.ring_buffer_size = 4096;
    RpcClient client(cfg);
    auto connected = co_await client.connect("localhost", port);
    if (!connected.has_value()) {
        co_return false;
    }

    auto stream_res = client.create_stream(1, "StreamRegSvc", "burst");
    if (!stream_res.has_value()) {
        (void)co_await client.close();
        co_return false;
    }
    RpcStream stream = std::move(*stream_res);

    auto init_res = co_await stream.send_init();
    if (!init_res.has_value()) {
        (void)co_await client.close();
        co_return false;
    }

    std::string big_chunk(48 * 1024, 'S');
    auto sent = co_await stream.send_data(big_chunk);
    if (!sent.has_value()) {
        (void)co_await client.close();
        co_return false;
    }
    (void)co_await stream.send_end();

    StreamMessage init_ack;
    auto rack = co_await stream.read(init_ack);
    if (!rack.has_value() || init_ack.message_type() != RpcMessageType::STREAM_INIT_ACK) {
        std::cerr << "did not receive STREAM_INIT_ACK before stream data\n";
        (void)co_await client.close();
        co_return false;
    }

    StreamMessage reply;
    auto r1 = co_await stream.read(reply);
    if (!r1.has_value() || !reply.payload_equals(big_chunk) || reply.is_end()) {
        std::cerr << "48KB oversized stream frame over 4KB ring buffer failed\n";
        (void)co_await client.close();
        co_return false;
    }

    // RPC-B6: 关闭 RpcClient 后，已创建的 RpcStream 仍持有底层 channel 生命周期，不得 UAF。
    (void)co_await client.close();
    [[maybe_unused]] auto after_close = co_await stream.read(reply);
    co_return true;
}

bool test_stream_oversized_end_reset_and_owner_lifetime()
{
    const uint16_t port = pick_free_port();
    if (!require_cond(port != 0, "pick_free_port for stream failed")) {
        return false;
    }

    RegressionStreamService svc;
    RpcStreamServer server = RpcStreamServerBuilder()
                                 .host("localhost")
                                 .port(port)
                                 .io_scheduler_count(1)
                                 .parallel_scheduler_count(0)
                                 .ring_buffer_size(4096)
                                 .build();
    if (!require_cond(server.register_service(svc).has_value(), "register stream service failed") ||
        !require_cond(server.start().has_value(), "stream server start failed")) {
        return false;
    }

    Runtime client_rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    auto ok = client_rt.block_on_io(run_stream_checks(port));
    client_rt.stop();
    server.stop();

    return require_cond(ok.has_value() && *ok, "stream regression checks failed");
}

} // namespace

int main()
{
    if (!test_saturating_deadline_and_governance_half_open()) {
        return 1;
    }
    if (!test_local_registry_upsert()) {
        return 1;
    }
    if (!test_unary_oversized_interceptor_cancel_and_self_stop()) {
        return 1;
    }
    if (!test_stream_oversized_end_reset_and_owner_lifetime()) {
        return 1;
    }
    std::cout << "t107_lifecycle_governance_and_oversized PASS\n";
    return 0;
}
