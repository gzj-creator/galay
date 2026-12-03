#include "http2_base.h"

namespace galay::http2
{

std::string http2_frame_type_to_string(Http2FrameType type)
{
    switch (type) {
        case Http2FrameType::Data: return "DATA";
        case Http2FrameType::Headers: return "HEADERS";
        case Http2FrameType::Priority: return "PRIORITY";
        case Http2FrameType::RstStream: return "RST_STREAM";
        case Http2FrameType::Settings: return "SETTINGS";
        case Http2FrameType::PushPromise: return "PUSH_PROMISE";
        case Http2FrameType::Ping: return "PING";
        case Http2FrameType::GoAway: return "GOAWAY";
        case Http2FrameType::WindowUpdate: return "WINDOW_UPDATE";
        case Http2FrameType::Continuation: return "CONTINUATION";
        default: return "UNKNOWN";
    }
}

std::string http2_error_code_to_string(Http2ErrorCode code)
{
    switch (code) {
        case Http2ErrorCode::kNoError: return "NO_ERROR";
        case Http2ErrorCode::kProtocolError: return "PROTOCOL_ERROR";
        case Http2ErrorCode::kInternalError: return "INTERNAL_ERROR";
        case Http2ErrorCode::kFlowControlError: return "FLOW_CONTROL_ERROR";
        case Http2ErrorCode::kSettingsTimeout: return "SETTINGS_TIMEOUT";
        case Http2ErrorCode::kStreamClosed: return "STREAM_CLOSED";
        case Http2ErrorCode::kFrameSizeError: return "FRAME_SIZE_ERROR";
        case Http2ErrorCode::kRefusedStream: return "REFUSED_STREAM";
        case Http2ErrorCode::kCancel: return "CANCEL";
        case Http2ErrorCode::kCompressionError: return "COMPRESSION_ERROR";
        case Http2ErrorCode::kConnectError: return "CONNECT_ERROR";
        case Http2ErrorCode::kEnhanceYourCalm: return "ENHANCE_YOUR_CALM";
        case Http2ErrorCode::kInadequateSecurity: return "INADEQUATE_SECURITY";
        case Http2ErrorCode::kHttp11Required: return "HTTP_1_1_REQUIRED";
        default: return "UNKNOWN_ERROR";
    }
}

std::string http2_stream_state_to_string(Http2StreamState state)
{
    switch (state) {
        case Http2StreamState::Idle: return "idle";
        case Http2StreamState::ReservedLocal: return "reserved (local)";
        case Http2StreamState::ReservedRemote: return "reserved (remote)";
        case Http2StreamState::Open: return "open";
        case Http2StreamState::HalfClosedLocal: return "half-closed (local)";
        case Http2StreamState::HalfClosedRemote: return "half-closed (remote)";
        case Http2StreamState::Closed: return "closed";
        default: return "unknown";
    }
}

} // namespace galay::http2
