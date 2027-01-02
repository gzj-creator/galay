#include <galay/cpp/galay-rpc/config/rpc_config_loader.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>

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

std::filesystem::path project_root()
{
    return std::filesystem::path(__FILE__).parent_path().parent_path().parent_path().parent_path();
}

std::filesystem::path temp_path(const std::string& name)
{
    auto dir = std::filesystem::temp_directory_path();
    return dir / ("galay_rpc_" + name + "_" + std::to_string(::getpid()) + ".toml");
}

auto load_text(std::string_view text)
{
    const auto path = temp_path("settings");
    std::ofstream out(path, std::ios::binary);
    out << text;
    out.close();
    if (!out) {
        std::cerr << "cannot write test config\n";
        std::exit(1);
    }
    auto result = load_rpc_config(path);
    std::error_code error;
    if (!std::filesystem::remove(path, error)) {
        std::cerr << "cannot remove test config: " << error.message() << '\n';
        std::exit(1);
    }
    return result;
}

} // namespace

int main()
{
    RpcConfig defaults;
    if (auto rc = expect(defaults.server.host == "0.0.0.0", "server host default changed")) {
        return rc;
    }
    if (auto rc = expect(defaults.server.port == 50051, "server port default changed")) {
        return rc;
    }
    if (auto rc = expect(defaults.client.default_timeout == std::chrono::milliseconds(3000),
                         "client timeout default changed")) {
        return rc;
    }
    if (auto rc = expect(defaults.pool.max_connections_per_endpoint == 4,
                         "pool max connections default changed")) {
        return rc;
    }
    if (auto rc = expect(defaults.retry.max_attempts == 1, "retry max attempts default changed")) {
        return rc;
    }
    if (auto rc = expect(defaults.discovery.kind == RpcDiscoveryKind::Local,
                         "discovery kind default changed")) {
        return rc;
    }

    auto missing = load_rpc_config(temp_path("missing"));
    if (auto rc = expect(!missing.has_value() &&
                             missing.error().code == RpcConfigErrorCode::kMissingFile,
                         "missing config did not return kMissingFile")) {
        return rc;
    }

    const auto directory = load_rpc_config(std::filesystem::temp_directory_path());
    if (auto rc = expect(!directory && directory.error().code == RpcConfigErrorCode::kMalformed &&
                         !directory.error().message.empty(),
                         "unreadable input must not load default settings")) {
        return rc;
    }
    const auto large = load_text("#" + std::string(16384, 'x') + "\nserver.port = 0x1234\n");
    if (auto rc = expect(large && large->server.port == 0x1234,
                         "failed to load config across read boundaries")) {
        return rc;
    }

    const auto overflow = load_text("[retry]\nmax_attempts = 4294967296\n");
    if (auto rc = expect(!overflow && overflow.error().code == RpcConfigErrorCode::kInvalidValue &&
                         overflow.error().message == "retry.max_attempts",
                         "retry.max_attempts must not wrap to zero")) {
        return rc;
    }
    for (const auto text : {"[server\nport = 12\n", "server.port = '7000'",
                            "server.port = 1\nserver.port = 2", "server.unknown = true",
                            "[server]\nport = 1\nport = 2", "server.backlog = 1",
                            "server.port = 12.0", "server = true", "'' = 1",
                            "governance.rate_limit.invalid = 1", "[unknown]\nvalue = 1",
                            "[unknown]", "server.host = \"\\U00110000\"",
                            "retry.require_idempotent = 1", "server.host = \"\\uD800\"",
                            "[benchmark]\nrequests = 1000\n"}) {
        const auto malformed = load_text(text);
        if (malformed || malformed.error().code != RpcConfigErrorCode::kMalformed ||
            malformed.error().message.empty()) {
            std::cerr << "expected malformed config for " << text << '\n';
            return 1;
        }
    }
    for (const auto text : {"[server]\nport = 0\n", "server.port = 65536",
                            "server.max_in_flight_per_connection = 0", "client.default_timeout_ms = -1",
                            "pool.max_in_flight_per_connection = -1", "retry.max_attempts = 0",
                            "pool.max_connections_per_endpoint = 0", "discovery.kind = 'other'",
                            "governance.rate_limit.capacity = 0", "stream.max_frame_bytes = 0"}) {
        const auto invalid = load_text(text);
        if (invalid || invalid.error().code != RpcConfigErrorCode::kInvalidValue ||
            invalid.error().message.empty()) {
            std::cerr << "expected invalid value for " << text << '\n';
            return 1;
        }
    }
    const auto empty = load_text("");
    if (auto rc = expect(empty && empty->server.port == defaults.server.port &&
                         empty->pool.max_connections_per_endpoint == defaults.pool.max_connections_per_endpoint,
                         "empty config changed defaults")) {
        return rc;
    }
    const auto dotted = load_text(
        "server.host = 'local#host' # comment\r\n"
        "server.port = 65_535\r\n"
        "discovery = { prefix = \"/\\u4E2D\" }\r\n"
        "retry.max_attempts = 4_294_967_295\r\n");
    if (auto rc = expect(dotted && dotted->server.host == "local#host" &&
                         dotted->server.port == 65535 && dotted->discovery.prefix == "/中" &&
                         dotted->retry.max_attempts == UINT32_MAX &&
                         dotted->retry.require_idempotent == defaults.retry.require_idempotent &&
                         dotted->client.default_timeout == defaults.client.default_timeout,
                         "TOML syntax or partial defaults mismatch")) {
        return rc;
    }

    auto partial = load_text(
        "[server]\n"
        "host = \"127.0.0.1\"\n"
        "port = 7000\n"
        "max_in_flight_per_connection = 128\n"
        "\n"
        "[client]\n"
        "default_timeout_ms = 250\n"
        "\n"
        "[pool]\n"
        "max_connections_per_endpoint = 8\n"
        "max_in_flight_per_connection = 96\n"
        "\n"
        "[retry]\n"
        "max_attempts = 3\n"
        "require_idempotent = false\n"
        "\n"
        "[governance.rate_limit]\n"
        "enabled = true\n"
        "capacity = 10\n"
        "\n"
        "[discovery]\n"
        "kind = \"etcd\"\n"
        "prefix = \"/galay/rpc\"\n"
        "\n"
        "[stream]\n"
        "max_frame_bytes = 4096\n");
    if (auto rc = expect(partial.has_value(), "partial config did not load")) {
        return rc;
    }
    if (auto rc = expect(partial->server.host == "127.0.0.1" &&
                             partial->server.port == 7000 &&
                             partial->server.max_in_flight_per_connection == 128 &&
                             partial->pool.max_in_flight_per_connection == 96,
                         "server partial overrides not applied")) {
        return rc;
    }
    if (auto rc = expect(partial->client.default_timeout == std::chrono::milliseconds(250),
                         "client timeout override not applied")) {
        return rc;
    }
    if (auto rc = expect(partial->pool.max_connections_per_endpoint == 8 &&
                             partial->pool.min_connections_per_endpoint ==
                                 defaults.pool.min_connections_per_endpoint,
                         "pool partial merge did not preserve defaults")) {
        return rc;
    }
    if (auto rc = expect(partial->retry.max_attempts == 3 && !partial->retry.require_idempotent,
                         "retry overrides not applied")) {
        return rc;
    }
    if (auto rc = expect(partial->governance.rate_limit.enabled &&
                             partial->governance.rate_limit.capacity == 10,
                         "governance rate limit overrides not applied")) {
        return rc;
    }
    if (auto rc = expect(partial->discovery.kind == RpcDiscoveryKind::Etcd &&
                             partial->discovery.prefix == "/galay/rpc",
                         "discovery overrides not applied")) {
        return rc;
    }
    if (auto rc = expect(partial->stream.max_frame_bytes == 4096,
                         "stream override not applied")) {
        return rc;
    }

    const auto example_client_cfg =
        load_rpc_config(project_root() / "examples/cpp/rpc/config/rpc_client.toml");
    if (auto rc = expect(example_client_cfg.has_value() &&
                             example_client_cfg->client.default_timeout == std::chrono::milliseconds(3000) &&
                             example_client_cfg->pool.max_connections_per_endpoint == 4 &&
                             example_client_cfg->pool.max_in_flight_per_connection == 64 &&
                             example_client_cfg->retry.max_attempts == 2 &&
                             example_client_cfg->retry.require_idempotent &&
                             !example_client_cfg->governance.rate_limit.enabled &&
                             example_client_cfg->governance.rate_limit.capacity == 1024 &&
                             example_client_cfg->discovery.kind == RpcDiscoveryKind::Local &&
                             example_client_cfg->discovery.prefix == "/galay/rpc",
                         "examples/cpp/rpc/config/rpc_client.toml failed load_rpc_config()")) {
        return rc;
    }
    const auto example_server_cfg =
        load_rpc_config(project_root() / "examples/cpp/rpc/config/rpc_server.toml");
    if (auto rc = expect(example_server_cfg.has_value() &&
                             example_server_cfg->server.host == "0.0.0.0" &&
                             example_server_cfg->server.port == 50051 &&
                             example_server_cfg->server.max_in_flight_per_connection == 64 &&
                             example_server_cfg->stream.max_frame_bytes == 1048576 &&
                             example_server_cfg->discovery.kind == RpcDiscoveryKind::Local &&
                             example_server_cfg->discovery.prefix == "/galay/rpc",
                         "examples/cpp/rpc/config/rpc_server.toml failed load_rpc_config()")) {
        return rc;
    }

    // RPC-008: Repeated error paths must not leak file descriptors or throw exceptions.
    {
        auto count_open_fds = []() -> size_t {
            std::error_code ec;
            size_t count = 0;
            for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd", ec)) {
                (void)entry;
                ++count;
            }
            return count;
        };
        const size_t fd_before = count_open_fds();
        for (int i = 0; i < 16; ++i) {
            auto r_missing = load_rpc_config(temp_path("missing_loop"));
            if (auto rc = expect(!r_missing.has_value() &&
                                     r_missing.error().code == RpcConfigErrorCode::kMissingFile,
                                 "RPC-008 missing file loop failed")) {
                return rc;
            }
            auto r_bad = load_text("[server\nport = bad\n");
            if (auto rc = expect(!r_bad.has_value() &&
                                     r_bad.error().code == RpcConfigErrorCode::kMalformed,
                                 "RPC-008 malformed loop failed")) {
                return rc;
            }
        }
        const size_t fd_after = count_open_fds();
        if (auto rc = expect(fd_before == fd_after,
                             "RPC-008 load_rpc_config leaked file descriptors")) {
            return rc;
        }
    }

    std::cout << "RPC config PASS\n";
    return 0;
}
