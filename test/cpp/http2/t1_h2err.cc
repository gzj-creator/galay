/**
 * @file T30-H2ErrorModel.cc
 * @brief HTTP/2 runtime error model contract test
 */

#include <galay/cpp/galay-http2/protoc/http2_error.h>
#include <cassert>
#include <iostream>

using namespace galay::http2;

int main() {
    Http2RuntimeError err = Http2RuntimeError::kProtocolViolation;
    std::string err_text = http2_runtime_error_to_string(err);
    assert(!err_text.empty());

    assert(http2_is_connection_fatal(Http2RuntimeError::kProtocolViolation));
    assert(http2_is_connection_fatal(Http2RuntimeError::kFlowControlViolation));
    assert(!http2_is_connection_fatal(Http2RuntimeError::kStreamReset));
    assert(!http2_is_connection_fatal(Http2RuntimeError::kStreamClosed));
    assert(!http2_is_connection_fatal(Http2RuntimeError::kTimeout));
    assert(!http2_is_connection_fatal(Http2RuntimeError::kPeerClosed));

    H2CoreError protocol_error{
        .kind = H2CoreError::Kind::Protocol,
        .h2_code = Http2ErrorCode::kProtocolError
    };
    assert(protocol_error.kind == H2CoreError::Kind::Protocol);
    assert(protocol_error.h2_code == Http2ErrorCode::kProtocolError);

    H2CoreError timeout_error{
        .kind = H2CoreError::Kind::Timeout,
        .h2_code = Http2ErrorCode::kNoError
    };
    assert(timeout_error.kind == H2CoreError::Kind::Timeout);
    assert(!timeout_error.io_error.has_value());

    std::cout << "T30-H2ErrorModel PASS\n";
    return 0;
}
