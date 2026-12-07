#include <galay/cpp/galay-mcp/v2/client/client.h>
#include <galay/cpp/galay-mcp/common/mcp_error.h>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <iostream>
#include <sstream>

using galay::kernel::Runtime;
using galay::kernel::RuntimeBuilder;
using galay::mcp::McpErrorCode;
using galay::mcp::v2::ClientConfig;
using galay::mcp::v2::McpHttpClient;
using galay::mcp::v2::McpStdioClient;

int main()
{
    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    ClientConfig cfg;
    cfg.bearerToken = "test-token";
    McpHttpClient http_client(runtime, "http://127.0.0.1:8080/mcp", cfg);

    // Calling connect()/close() from non-owner thread must fail immediately with kInvalidParams
    auto wrong_connect = http_client.connect();
    if (wrong_connect || wrong_connect.error().code() != McpErrorCode::kInvalidParams) {
        std::cerr << "HTTP client accepted connect() outside owner thread\n";
        return 1;
    }
    auto wrong_close = http_client.close();
    if (wrong_close || wrong_close.error().code() != McpErrorCode::kInvalidParams) {
        std::cerr << "HTTP client accepted close() outside owner thread\n";
        return 1;
    }

    // Closed EOF stdio input returns kConnectionClosed
    std::istringstream empty_input;
    std::ostringstream output;
    McpStdioClient eof_client(empty_input, output);
    auto eof_res = eof_client.discover();
    if (eof_res || eof_res.error().code() != McpErrorCode::kConnectionClosed) {
        std::cerr << "stdio client did not report kConnectionClosed on EOF\n";
        return 1;
    }

    // Bad/failed output stream returns kWriteError
    std::istringstream input2;
    std::ostringstream bad_output;
    bad_output.setstate(std::ios::badbit);
    McpStdioClient bad_out_client(input2, bad_output);
    auto write_err = bad_out_client.discover();
    if (write_err || write_err.error().code() != McpErrorCode::kWriteError) {
        std::cerr << "stdio client did not report kWriteError on bad output stream\n";
        return 1;
    }

    return 0;
}
