#ifndef GALAY_RPC_DETAILS_CLIENT_AWAITABLE_INL
#define GALAY_RPC_DETAILS_CLIENT_AWAITABLE_INL

namespace galay::rpc::detail
{

template<RingBufferBackendStrategy Strategy>
ExpectedRpcResponseReadState<Strategy>::ExpectedRpcResponseReadState(
    RingBuffer<Strategy, std::dynamic_extent>& ring_buffer,
    const RpcReaderSetting& setting,
    uint32_t expected_request_id,
    RpcResponse& response)
    : Base(ring_buffer)
    , m_setting(&setting)
    , m_response(&response)
    , m_expected_request_id(expected_request_id)
{
}

template<RingBufferBackendStrategy Strategy>
bool ExpectedRpcResponseReadState<Strategy>::parse_from_ring_buffer()
{
    auto& rb = this->ring_buffer();
    if (m_reading_oversized) {
        if (this->direct_read_remaining() > 0) {
            return false;
        }
        m_reading_oversized = false;
        m_response->request_id(m_oversized_header.m_request_id);
        m_response->call_mode(rpc_decode_call_mode(m_oversized_header.m_flags));
        m_response->end_of_stream(rpc_is_end_stream(m_oversized_header.m_flags));
        if (!m_response->deserialize_body(m_oversized_body.data(), m_oversized_body.size())) {
            this->set_read_error(RpcError(RpcErrorCode::kDeserializationError, "Invalid response body"));
            return true;
        }
        m_oversized_body.clear();
        return true;
    }

    if (rb.readable() == 0) {
        return false;
    }

    std::array<struct iovec, 2> read_iovecs{};
    const size_t read_iovecs_count = rb.get_read_iovecs(read_iovecs);
    if (read_iovecs_count == 0) {
        return false;
    }

    const std::span<const iovec> read_span(read_iovecs.data(), read_iovecs_count);
    const size_t readable = iovecs_readable_bytes(read_span);
    auto parse_result = try_parse_response_message(read_span,
                                                readable,
                                                m_setting->max_message_size,
                                                *m_response);
    if (!parse_result.has_value()) {
        this->set_read_error(parse_result.error());
        return true;
    }
    if (parse_result.value() > 0) {
        if (m_response->request_id() != m_expected_request_id) {
            this->set_read_error(RpcError(RpcErrorCode::kInvalidResponse,
                                        "Mismatched response request id"));
            return true;
        }
        // 在 consume 释放 RingBuffer 区间前实体化响应负载，防止悬空视图。
        m_response->materialize_payload();
        rb.consume(parse_result.value());
        return true;
    }

    if (readable >= RPC_HEADER_SIZE) {
        char header_buf[RPC_HEADER_SIZE];
        copy_from_iovecs(read_span, 0, header_buf, RPC_HEADER_SIZE);
        if (m_oversized_header.deserialize(header_buf)) {
            const size_t msg_len = RPC_HEADER_SIZE + static_cast<size_t>(m_oversized_header.m_body_length);
            if (msg_len > rb.capacity() &&
                static_cast<size_t>(m_oversized_header.m_body_length) <= m_setting->max_message_size) {
                if (m_oversized_header.m_request_id != m_expected_request_id) {
                    this->set_read_error(RpcError(RpcErrorCode::kInvalidResponse,
                                                "Mismatched response request id"));
                    return true;
                }
                if (m_oversized_header.m_body_length < sizeof(uint16_t)) {
                    this->set_read_error(RpcError(RpcErrorCode::kDeserializationError, "Response body too short"));
                    return true;
                }
                rb.consume(RPC_HEADER_SIZE);
                const size_t body_len = m_oversized_header.m_body_length;
                const size_t buffered = std::min(rb.readable(), body_len);
                prepare_progressive_oversized_buffer(m_oversized_body, body_len, buffered);
                if (buffered > 0) {
                    const size_t rem_iov_cnt = rb.get_read_iovecs(read_iovecs);
                    copy_from_iovecs(std::span<const iovec>(read_iovecs.data(), rem_iov_cnt),
                                     0, m_oversized_body.data(), buffered);
                    rb.consume(buffered);
                }
                m_reading_oversized = true;
                this->begin_progressive_direct_read(m_oversized_body, body_len, buffered);
                if (buffered == body_len) {
                    return parse_from_ring_buffer();
                }
            }
        }
    }
    return false;
}

} // namespace galay::rpc::detail

namespace galay::rpc
{

template<typename SocketType, RingBufferBackendStrategy Strategy>
RecvRpcResponseChainAwaitable<SocketType, Strategy>::RecvRpcResponseChainAwaitable(
    RingBuffer<Strategy, std::dynamic_extent>& ring_buffer,
    const RpcReaderSetting& setting,
    uint32_t expected_request_id,
    RpcResponse& response)
    : m_inner(AwaitableBuilder<Result>::from_state_machine(
                  nullptr,
                  detail::RpcRingBufferReadMachine<ReadState>(
                      ring_buffer,
                      setting,
                      expected_request_id,
                      response))
                  .build())
{
}

} // namespace galay::rpc

#endif // GALAY_RPC_DETAILS_CLIENT_AWAITABLE_INL
