#include "rpc_config_loader.h"

#include <serde/toml/toml.hpp>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <exception>
#include <fcntl.h>
#include <optional>
#include <system_error>
#include <tuple>
#include <unistd.h>
#include <utility>

namespace galay::rpc
{
namespace {

// 显式列出可配置字段，避免把运行时结构的新成员自动暴露给配置文件。
// 先保留 TOML 的有符号整数，校验后再窄化，以区分类型错误和值越界。
struct Server {
    std::optional<std::string> host;
    std::optional<int64_t> port;
    std::optional<int64_t> max_in_flight_per_connection;

    friend constexpr auto reflect_fields(const Server&) {
        return std::tuple{
            toml::make_field("host", &Server::host),
            toml::make_field("port", &Server::port),
            toml::make_field("max_in_flight_per_connection", &Server::max_in_flight_per_connection)};
    }
};

struct Client {
    std::optional<int64_t> default_timeout_ms;

    friend constexpr auto reflect_fields(const Client&) {
        return std::tuple{toml::make_field("default_timeout_ms", &Client::default_timeout_ms)};
    }
};

struct Pool {
    std::optional<int64_t> max_connections_per_endpoint;
    std::optional<int64_t> max_in_flight_per_connection;

    friend constexpr auto reflect_fields(const Pool&) {
        return std::tuple{
            toml::make_field("max_connections_per_endpoint", &Pool::max_connections_per_endpoint),
            toml::make_field("max_in_flight_per_connection", &Pool::max_in_flight_per_connection)};
    }
};

struct Retry {
    std::optional<int64_t> max_attempts;
    std::optional<bool> require_idempotent;

    friend constexpr auto reflect_fields(const Retry&) {
        return std::tuple{toml::make_field("max_attempts", &Retry::max_attempts),
                          toml::make_field("require_idempotent", &Retry::require_idempotent)};
    }
};

struct RateLimit {
    std::optional<bool> enabled;
    std::optional<int64_t> capacity;

    friend constexpr auto reflect_fields(const RateLimit&) {
        return std::tuple{toml::make_field("enabled", &RateLimit::enabled),
                          toml::make_field("capacity", &RateLimit::capacity)};
    }
};

struct Governance {
    std::optional<RateLimit> rate_limit;

    friend constexpr auto reflect_fields(const Governance&) {
        return std::tuple{toml::make_field("rate_limit", &Governance::rate_limit)};
    }
};

struct Discovery {
    std::optional<std::string> kind;
    std::optional<std::string> prefix;

    friend constexpr auto reflect_fields(const Discovery&) {
        return std::tuple{toml::make_field("kind", &Discovery::kind),
                          toml::make_field("prefix", &Discovery::prefix)};
    }
};

struct Stream {
    std::optional<int64_t> max_frame_bytes;

    friend constexpr auto reflect_fields(const Stream&) {
        return std::tuple{toml::make_field("max_frame_bytes", &Stream::max_frame_bytes)};
    }
};

struct ConfigFile {
    std::optional<Server> server;
    std::optional<Client> client;
    std::optional<Pool> pool;
    std::optional<Retry> retry;
    std::optional<Governance> governance;
    std::optional<Discovery> discovery;
    std::optional<Stream> stream;

    friend constexpr auto reflect_fields(const ConfigFile&) {
        return std::tuple{toml::make_field("server", &ConfigFile::server),
                          toml::make_field("client", &ConfigFile::client),
                          toml::make_field("pool", &ConfigFile::pool),
                          toml::make_field("retry", &ConfigFile::retry),
                          toml::make_field("governance", &ConfigFile::governance),
                          toml::make_field("discovery", &ConfigFile::discovery),
                          toml::make_field("stream", &ConfigFile::stream)};
    }
};

template<typename Integer>
bool assign_positive(const std::optional<int64_t>& value, Integer& target)
{
    if (!value) return true;
    if (*value <= 0 || !std::in_range<Integer>(*value)) return false;
    target = static_cast<Integer>(*value);
    return true;
}

std::expected<RpcConfig, RpcConfigError> build_config(ConfigFile&& file)
{
    const auto invalid = [](const char* key) {
        return std::unexpected(RpcConfigError{RpcConfigErrorCode::kInvalidValue, key});
    };
    RpcConfig config;
    if (auto& server = file.server) {
        if (server->host) config.server.host = std::move(*server->host);
        if (!assign_positive(server->port, config.server.port)) {
            return invalid("server.port");
        }
        if (!assign_positive(server->max_in_flight_per_connection,
                             config.server.max_in_flight_per_connection)) {
            return invalid("server.max_in_flight_per_connection");
        }
    }
    if (file.client && file.client->default_timeout_ms) {
        const auto timeout = *file.client->default_timeout_ms;
        if (timeout <= 0) return invalid("client.default_timeout_ms");
        config.client.default_timeout = std::chrono::milliseconds(timeout);
    }
    if (const auto& pool = file.pool) {
        if (!assign_positive(pool->max_connections_per_endpoint,
                             config.pool.max_connections_per_endpoint)) {
            return invalid("pool.max_connections_per_endpoint");
        }
        if (!assign_positive(pool->max_in_flight_per_connection,
                             config.pool.max_in_flight_per_connection)) {
            return invalid("pool.max_in_flight_per_connection");
        }
    }
    if (const auto& retry = file.retry) {
        if (!assign_positive(retry->max_attempts, config.retry.max_attempts)) {
            return invalid("retry.max_attempts");
        }
        config.retry.require_idempotent = retry->require_idempotent.value_or(config.retry.require_idempotent);
    }
    if (file.governance && file.governance->rate_limit) {
        const auto& limit = *file.governance->rate_limit;
        auto& target = config.governance.rate_limit;
        if (!assign_positive(limit.capacity, target.capacity)) {
            return invalid("governance.rate_limit.capacity");
        }
        target.enabled = limit.enabled.value_or(target.enabled);
    }
    if (auto& discovery = file.discovery) {
        if (discovery->kind == "etcd") {
            config.discovery.kind = RpcDiscoveryKind::Etcd;
        } else if (discovery->kind == "local") {
            config.discovery.kind = RpcDiscoveryKind::Local;
        } else if (discovery->kind) {
            return invalid("discovery.kind");
        }
        if (discovery->prefix) config.discovery.prefix = std::move(*discovery->prefix);
    }
    if (file.stream && !assign_positive(file.stream->max_frame_bytes, config.stream.max_frame_bytes)) {
        return invalid("stream.max_frame_bytes");
    }
    return config;
}

struct FdGuard {
    int fd = -1;
    explicit FdGuard(int f) noexcept : fd(f) {}
    ~FdGuard() {
        if (fd >= 0) {
            (void)::close(fd); // 异常退栈兜底释放 fd
        }
    }
    int release() noexcept { return std::exchange(fd, -1); }
    FdGuard(const FdGuard&) = delete;
    FdGuard& operator=(const FdGuard&) = delete;
};

std::expected<std::string, RpcConfigError> read_config(int fd, size_t limit)
{
    std::string content;
    char buffer[8192];
    for (;;) {
        const auto count = ::read(fd, buffer, sizeof(buffer));
        if (count < 0) {
            const std::error_code error(errno, std::generic_category());
            if (error == std::errc::interrupted) continue;
            return std::unexpected(RpcConfigError{RpcConfigErrorCode::kMalformed,
                                                  "cannot read config: " + error.message()});
        }
        if (count == 0) return content;
        if (static_cast<size_t>(count) > limit - content.size()) {
            return std::unexpected(RpcConfigError{RpcConfigErrorCode::kMalformed,
                                                  "TOML input exceeds configured size limit"});
        }
        content.append(buffer, static_cast<size_t>(count));
    }
}

} // namespace

std::expected<RpcConfig, RpcConfigError> load_rpc_config(const std::filesystem::path& path)
{
    try {
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            const std::error_code error(errno, std::generic_category());
            return std::unexpected(RpcConfigError{RpcConfigErrorCode::kMissingFile, error.message()});
        }
        FdGuard fd_guard(fd);

        constexpr toml::ParseOptions options{.unknown_fields = toml::UnknownFieldPolicy::reject};
        auto content = read_config(fd, options.max_input_bytes);
        if (::close(fd_guard.release()) != 0) {
            const std::error_code error(errno, std::generic_category());
            std::string message = "cannot close config: " + error.message();
            if (!content) message = content.error().message + ", " + message;
            return std::unexpected(RpcConfigError{RpcConfigErrorCode::kMalformed, std::move(message)});
        }
        if (!content) return std::unexpected(std::move(content.error()));

        auto file = toml::deserialize<ConfigFile>(*content, options);
        if (!file) {
            return std::unexpected(RpcConfigError{RpcConfigErrorCode::kMalformed, std::move(file.error())});
        }
        return build_config(std::move(*file));
    } catch (const std::exception& ex) {
        return std::unexpected(RpcConfigError{RpcConfigErrorCode::kMalformed, ex.what()});
    } catch (...) {
        return std::unexpected(RpcConfigError{RpcConfigErrorCode::kMalformed,
                                              "unknown error while loading RPC config"});
    }
}

} // namespace galay::rpc
