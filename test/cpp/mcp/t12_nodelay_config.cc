#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-mcp/v2/client/client.h>
#include <galay/cpp/galay-mcp/v2/server/http_server.h>

#ifndef GALAY_PROJECT_SOURCE_DIR
#define GALAY_PROJECT_SOURCE_DIR "."
#endif

namespace {

[[noreturn]] void fail(const char* message)
{
    std::cerr << "[T12] " << message << "\n";
    std::abort();
}

void require(bool condition, const char* message)
{
    if (!condition) {
        fail(message);
    }
}

std::string read_source_file(const std::filesystem::path& path)
{
    std::ifstream input(path);
    if (!input) {
        std::cerr << "[T12] failed to open " << path << "\n";
        std::abort();
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    return buffer.str();
}

bool contains(const std::string& haystack, const std::string& needle)
{
    return haystack.find(needle) != std::string::npos;
}

void test_client_config_surface()
{
    galay::mcp::v2::ClientConfig default_config;
    require(default_config.tcpNoDelay, "ClientConfig should enable TCP_NODELAY by default");
    require(default_config.verifyPeer, "ClientConfig should verify TLS peer by default");

    galay::mcp::v2::ClientConfig disabled_config;
    disabled_config.tcpNoDelay = false;
    require(!disabled_config.tcpNoDelay, "ClientConfig should support disabling TCP_NODELAY");
}

void test_http_client_passes_config()
{
    galay::kernel::Runtime runtime =
        galay::kernel::RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();

    galay::mcp::v2::ClientConfig default_config;
    [[maybe_unused]] galay::mcp::v2::McpHttpClient default_client(
        runtime, "http://127.0.0.1:8080/mcp", default_config);

    galay::mcp::v2::ClientConfig disabled_config;
    disabled_config.tcpNoDelay = false;
    [[maybe_unused]] galay::mcp::v2::McpHttpClient disabled_client(
        runtime, "http://127.0.0.1:8080/mcp", disabled_config);
}

void test_http_server_config_surface()
{
    [[maybe_unused]] galay::mcp::v2::McpHttpServer default_server("127.0.0.1", 8080, 1, 0);
    [[maybe_unused]] galay::mcp::v2::McpHttpServer disabled_server("127.0.0.1", 8081, 1, 0, false);
}

void test_passthrough_source_boundaries()
{
    const std::filesystem::path source_root = GALAY_PROJECT_SOURCE_DIR;
    const auto client_source = read_source_file(source_root / "src/cpp/galay-mcp/v2/client/client.cc");
    const auto server_source = read_source_file(source_root / "src/cpp/galay-mcp/v2/server/http_server.cc");

    require(contains(client_source, ".tcp_no_delay("),
            "v2::McpHttpClient should pass TCP_NODELAY into HttpClientBuilder/HttpsClientBuilder");
    require(contains(server_source, ".tcp_no_delay(tcpNoDelay)"),
            "v2::McpHttpServer should pass TCP_NODELAY into HttpServerBuilder");
}

} // namespace

int main()
{
    test_client_config_surface();
    test_http_client_passes_config();
    test_http_server_config_surface();
    test_passthrough_source_boundaries();

    std::cout << "T12-McpNoDelayConfig PASS\n";
    return 0;
}
