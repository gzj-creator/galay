#include "result_writer.h"

#include <galay/cpp/galay-rpc/protoc/rpc_codec.h>
#include <galay/cpp/galay-rpc/protoc/rpc_error.h>

#include <string>

using namespace galay::rpc;

namespace {

void expect(test::TestResultWriter& writer, const std::string& name, bool passed) {
    writer.write_test_case(name, passed);
}

bool round_trip_error(RpcErrorCode code) {
    RpcResponse response(77, code);
    response.payload("error-payload", 13);
    auto serialized = response.serialize();
    auto decoded = RpcCodec::decode_response(serialized.data(), serialized.size());
    return decoded.has_value() &&
           decoded->request_id() == 77 &&
           decoded->error_code() == code &&
           std::string(decoded->payload().data(), decoded->payload().size()) == "error-payload";
}

}  // namespace

int main() {
    test::TestResultWriter writer("rpc_t11_error_surface_results.txt");

    expect(writer, "existing numeric error codes stay stable",
           static_cast<uint16_t>(RpcErrorCode::kOk) == 0 &&
           static_cast<uint16_t>(RpcErrorCode::kUnknownError) == 1 &&
           static_cast<uint16_t>(RpcErrorCode::kServiceNotFound) == 2 &&
           static_cast<uint16_t>(RpcErrorCode::kMethodNotFound) == 3 &&
           static_cast<uint16_t>(RpcErrorCode::kInvalidRequest) == 4 &&
           static_cast<uint16_t>(RpcErrorCode::kInvalidResponse) == 5 &&
           static_cast<uint16_t>(RpcErrorCode::kRequestTimeout) == 6 &&
           static_cast<uint16_t>(RpcErrorCode::kConnectionClosed) == 7 &&
           static_cast<uint16_t>(RpcErrorCode::kSerializationError) == 8 &&
           static_cast<uint16_t>(RpcErrorCode::kDeserializationError) == 9 &&
           static_cast<uint16_t>(RpcErrorCode::kInternalError) == 10);

    expect(writer, "existing error strings stay stable",
           std::string(rpc_error_code_to_string(RpcErrorCode::kOk)) == "OK" &&
           std::string(rpc_error_code_to_string(RpcErrorCode::kUnknownError)) == "Unknown error" &&
           std::string(rpc_error_code_to_string(RpcErrorCode::kServiceNotFound)) == "Service not found" &&
           std::string(rpc_error_code_to_string(RpcErrorCode::kMethodNotFound)) == "Method not found" &&
           std::string(rpc_error_code_to_string(RpcErrorCode::kInvalidRequest)) == "Invalid request" &&
           std::string(rpc_error_code_to_string(RpcErrorCode::kInvalidResponse)) == "Invalid response" &&
           std::string(rpc_error_code_to_string(RpcErrorCode::kRequestTimeout)) == "Request timeout" &&
           std::string(rpc_error_code_to_string(RpcErrorCode::kConnectionClosed)) == "Connection closed" &&
           std::string(rpc_error_code_to_string(RpcErrorCode::kSerializationError)) == "Serialization error" &&
           std::string(rpc_error_code_to_string(RpcErrorCode::kDeserializationError)) == "Deserialization error" &&
           std::string(rpc_error_code_to_string(RpcErrorCode::kInternalError)) == "Internal error");

    expect(writer, "new error strings are stable",
           std::string(rpc_error_code_to_string(RpcErrorCode::kCancelled)) == "Cancelled" &&
           std::string(rpc_error_code_to_string(RpcErrorCode::kDeadlineExceeded)) == "Deadline exceeded" &&
           std::string(rpc_error_code_to_string(RpcErrorCode::kResourceExhausted)) == "Resource exhausted" &&
           std::string(rpc_error_code_to_string(RpcErrorCode::kRateLimited)) == "Rate limited" &&
           std::string(rpc_error_code_to_string(RpcErrorCode::kCircuitOpen)) == "Circuit open" &&
           std::string(rpc_error_code_to_string(RpcErrorCode::kUnauthenticated)) == "Unauthenticated" &&
           std::string(rpc_error_code_to_string(RpcErrorCode::kPermissionDenied)) == "Permission denied" &&
           std::string(rpc_error_code_to_string(RpcErrorCode::kUnavailable)) == "Unavailable");

    expect(writer, "new error codes round trip through response codec",
           round_trip_error(RpcErrorCode::kCancelled) &&
           round_trip_error(RpcErrorCode::kDeadlineExceeded) &&
           round_trip_error(RpcErrorCode::kResourceExhausted) &&
           round_trip_error(RpcErrorCode::kRateLimited) &&
           round_trip_error(RpcErrorCode::kCircuitOpen) &&
           round_trip_error(RpcErrorCode::kUnauthenticated) &&
           round_trip_error(RpcErrorCode::kPermissionDenied) &&
           round_trip_error(RpcErrorCode::kUnavailable));

    RpcError timeout = RpcError(RpcErrorCode::kDeadlineExceeded);
    expect(writer, "deadline error default message uses new error string",
           timeout.message() == "Deadline exceeded");

    writer.write_summary();
    return writer.failed() == 0 ? 0 : 1;
}
