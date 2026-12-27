#include <galay/cpp/galay-rpc/kernel/rpc_call.h>
#include <galay/cpp/galay-rpc/kernel/rpc_channel.h>
#include <galay/cpp/galay-rpc/kernel/rpc_client.h>
#include <galay/cpp/galay-rpc/kernel/rpc_managed_client.h>
#include <galay/cpp/galay-rpc/protoc/rpc_codec.h>
#include <galay/cpp/galay-rpc/protoc/rpc_message.h>

#include <cstring>
#include <iostream>
#include <string>

using namespace galay::rpc;

namespace {

int expect(bool condition, const char* message)
{
    if (!condition) {
        std::cerr << message << "\n";
        return 1;
    }
    return 0;
}

} // namespace

int main()
{
    RpcRequest empty_route(1, "", "");
    auto empty_wire = empty_route.serialize();
    auto empty_decoded = RpcCodec::decode_request(empty_wire.data(), empty_wire.size());
    if (auto rc = expect(empty_decoded.has_value() &&
                             empty_decoded->service_name().empty() &&
                             empty_decoded->method_name().empty(),
                         "empty service/method did not round trip")) {
        return rc;
    }

    std::string max_name(255, 'a');
    RpcRequest max_route(2, max_name, max_name);
    auto max_wire = max_route.serialize();
    auto max_decoded = RpcCodec::decode_request(max_wire.data(), max_wire.size());
    if (auto rc = expect(max_decoded.has_value() &&
                             max_decoded->service_name() == max_name &&
                             max_decoded->method_name() == max_name,
                         "max service/method length did not round trip")) {
        return rc;
    }

    char header_buf[RPC_HEADER_SIZE]{};
    RpcHeader wrong_magic;
    wrong_magic.m_magic = 0;
    wrong_magic.m_type = static_cast<uint8_t>(RpcMessageType::REQUEST);
    wrong_magic.serialize(header_buf);
    if (auto rc = expect(!RpcCodec::decode_request(header_buf, sizeof(header_buf)).has_value(),
                         "wrong magic header was accepted")) {
        return rc;
    }

    RpcHeader oversized;
    oversized.m_type = static_cast<uint8_t>(RpcMessageType::REQUEST);
    oversized.m_body_length = RPC_MAX_BODY_SIZE + 1;
    oversized.serialize(header_buf);
    if (auto rc = expect(!RpcCodec::decode_request(header_buf, sizeof(header_buf)).has_value(),
                         "oversized body header was accepted")) {
        return rc;
    }

    RpcClient stream_client;
    auto stream_before_connect = stream_client.create_stream(1, "StreamService", "open");
    if (auto rc = expect(!stream_before_connect.has_value() &&
                             stream_before_connect.error().code() == RpcErrorCode::kConnectionClosed,
                         "createStream before connect did not return connection closed")) {
        return rc;
    }

    RpcCallOptions lifetime_options;
    [[maybe_unused]] auto client_task = stream_client.call(std::string("LifetimeService"),
                                                           std::string("Echo"),
                                                           std::string("payload"),
                                                           lifetime_options);
    const char borrowed_payload[] = "borrowed";
    [[maybe_unused]] auto client_buffer_task = stream_client.call(std::string("LifetimeService"),
                                                                  std::string("Echo"),
                                                                  borrowed_payload,
                                                                  sizeof(borrowed_payload) - 1,
                                                                  RpcCallOptions{});

    RpcStaticDiscovery lifetime_discovery;
    RpcManagedClient managed_client(lifetime_discovery);
    [[maybe_unused]] auto managed_task = managed_client.call(std::string("LifetimeService"),
                                                             std::string("Echo"),
                                                             std::string("payload"),
                                                             RpcCallOptions{});

    // R1-60: detail::RpcSmallWireFrame inline (<= 256B) vs heap (> 256B) pre-encoding & clone
    {
        RpcMetadata meta;
        if (auto rc = expect(meta.insert("k", "v").has_value(),
                             "metadata insert failed for RpcSmallWireFrame check")) {
            return rc;
        }
        galay::rpc::detail::RpcSmallWireFrame inline_frame;
        if (auto rc = expect(inline_frame
                                 .encode(0, RpcCallMode::UNARY, true, "Svc", " ping ", meta, "abc", 3)
                                 .has_value(),
                             "inline RpcSmallWireFrame encode failed")) {
            return rc;
        }
        auto inline_cloned = inline_frame.clone();
        if (auto rc = expect(inline_frame.heap_buf.empty() &&
                                 inline_frame.service_view() == "Svc" &&
                                 inline_frame.method_view() == " ping " &&
                                 inline_cloned.heap_buf.empty() &&
                                 inline_cloned.service_view() == "Svc" &&
                                 inline_cloned.method_view() == " ping " &&
                                 inline_cloned.size() == inline_frame.size(),
                             "inline RpcSmallWireFrame views or clone mismatched")) {
            return rc;
        }

        const std::string big_payload(512, 'Z');
        galay::rpc::detail::RpcSmallWireFrame heap_frame;
        if (auto rc = expect(heap_frame
                                 .encode(0,
                                         RpcCallMode::UNARY,
                                         true,
                                         "HeapService",
                                         "echo",
                                         meta,
                                         big_payload.data(),
                                         big_payload.size())
                                 .has_value(),
                             "heap RpcSmallWireFrame encode failed")) {
            return rc;
        }
        auto heap_cloned = heap_frame.clone();
        if (auto rc = expect(!heap_frame.heap_buf.empty() &&
                                 heap_frame.service_view() == "HeapService" &&
                                 heap_frame.method_view() == "echo" &&
                                 !heap_cloned.heap_buf.empty() &&
                                 heap_cloned.service_view() == "HeapService" &&
                                 heap_cloned.method_view() == "echo" &&
                                 heap_cloned.size() == heap_frame.size(),
                             "heap RpcSmallWireFrame views or clone mismatched")) {
            return rc;
        }

        const std::string oversized_svc(70000, 's');
        galay::rpc::detail::RpcSmallWireFrame bad_frame;
        auto bad_encode = bad_frame.encode(0, RpcCallMode::UNARY, true, oversized_svc, "m", meta, nullptr, 0);
        if (auto rc = expect(!bad_encode.has_value() &&
                                 bad_encode.error().code() == RpcErrorCode::kInvalidRequest,
                             "oversized service name was not rejected by RpcSmallWireFrame")) {
            return rc;
        }
    }

    auto truncated = max_wire;
    truncated.resize(truncated.size() - 1);
    if (auto rc = expect(!RpcCodec::decode_request(truncated.data(), truncated.size()).has_value(),
                         "truncated request body was accepted")) {
        return rc;
    }

    RpcChannelOptions options;
    options.max_in_flight = 1;
    options.max_outbound_queue = 1;
    RpcChannelState state(options);
    auto first = state.register_pending(9);
    auto duplicate = state.register_pending(9);
    if (auto rc = expect(first.has_value() && !duplicate.has_value() &&
                             duplicate.error().code() == RpcErrorCode::kResourceExhausted,
                         "duplicate/pressure pending boundary did not reject")) {
        return rc;
    }
    state.fail_pending(9, RpcError(RpcErrorCode::kCancelled, "cleanup"));

    RpcOutboundBackpressure outbound(options);
    auto reserve = outbound.reserve(1);
    auto queued = outbound.reserve(1);
    if (auto rc = expect(reserve.has_value() && !queued.has_value() &&
                             queued.error().code() == RpcErrorCode::kResourceExhausted,
                         "outbound queue boundary did not reject")) {
        return rc;
    }
    outbound.release(1);
    if (auto rc = expect(outbound.reserve(1).has_value(),
                         "outbound rejection poisoned subsequent valid reservation")) {
        return rc;
    }

    RpcCallOptions expired;
    expired.deadline(RpcClock::now());
    if (auto rc = expect(expired.effective_deadline(RpcClock::now()).has_value(),
                         "deadline while queued was not representable")) {
        return rc;
    }

    RpcCancellationSource source;
    auto token = source.token();
    source.cancel();
    if (auto rc = expect(token.cancelled(), "cancellation while queued was not observable")) {
        return rc;
    }

    std::cout << "RPC boundary matrix PASS\n";
    return 0;
}
