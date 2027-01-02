#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#ifndef GALAY_MONGO_SOURCE_DIR
#define GALAY_MONGO_SOURCE_DIR "."
#endif

namespace
{

std::string read_file(const std::filesystem::path& path)
{
    std::ifstream input(path);
    if (!input) {
        std::cerr << "failed to open " << path << "\n";
        std::exit(1);
    }

    std::ostringstream buffer;
    buffer << input.rdbuf();
    return buffer.str();
}

bool contains(const std::string& haystack, const std::string& needle)
{
    return haystack.find(needle) != std::string::npos;
}

} // namespace

int main()
{
    const std::filesystem::path source_root = GALAY_MONGO_SOURCE_DIR;
    const auto socket_options_path = source_root / "galay-mongo" / "base" / "socket_options.h";
    const auto mongo_config = read_file(source_root / "galay-mongo" / "base" / "mongo_config.h");
    const auto connection = read_file(source_root / "galay-mongo" / "protoc" / "connection.cc");
    const auto connection_header = read_file(source_root / "galay-mongo" / "protoc" / "connection.h");
    const auto async_client = read_file(source_root / "galay-mongo" / "async" / "client.cc");

    if (std::filesystem::exists(socket_options_path)) {
        std::cerr << "local socket_options.h wrapper must not exist\n";
        return 1;
    }

    if (contains(mongo_config, "socket_timeout_ms") ||
        contains(mongo_config, "kDefaultSocketTimeoutMs") ||
        contains(connection_header, "socket_timeout_ms")) {
        std::cerr << "socket-level timeout config must not be exposed\n";
        return 1;
    }

    if (contains(connection, "trySetTcpNoDelay") ||
        contains(connection, "trySetSocketTimeoutMs") ||
        contains(connection, "SO_RCVTIMEO") ||
        contains(connection, "SO_SNDTIMEO")) {
        std::cerr << "sync connection must not use local socket option helpers or socket timeouts\n";
        return 1;
    }

    if (contains(async_client, "trySetTcpNoDelay") ||
        contains(async_client, "trySetSocketTimeoutMs") ||
        contains(async_client, "SO_RCVTIMEO") ||
        contains(async_client, "SO_SNDTIMEO")) {
        std::cerr << "async client must not use local socket option helpers or socket timeouts\n";
        return 1;
    }

    if (!contains(connection, "galay::kernel::HandleOption") ||
        !contains(connection, "::GHandle") ||
        !contains(connection, "handle_tcp_no_delay()")) {
        std::cerr << "sync TCP_NODELAY must use galay-kernel HandleOption directly\n";
        return 1;
    }

    if (contains(connection, "(void)::galay::kernel::HandleOption")) {
        std::cerr << "sync TCP_NODELAY must handle HandleOption errors\n";
        return 1;
    }

    if (!contains(async_client, "client.m_socket.option().handle_tcp_no_delay()")) {
        std::cerr << "async TCP_NODELAY must use AsyncTcpSocket HandleOption directly\n";
        return 1;
    }

    if (contains(async_client, "(void)client.m_socket.option().handle_tcp_no_delay()")) {
        std::cerr << "async TCP_NODELAY must handle HandleOption errors\n";
        return 1;
    }

    if (!contains(async_client, "config.connect_timeout_ms") ||
        !contains(async_client, "client.m_socket.connect(host).timeout(")) {
        std::cerr << "async client connect_socket must honor config.connect_timeout_ms\n";
        return 1;
    }

    if (contains(async_client, "std::vector<struct iovec>")) {
        std::cerr << "async client send path must avoid per-write std::vector<struct iovec> allocation\n";
        return 1;
    }

    if (contains(async_client, "writev_once") ||
        contains(async_client, "readv_once") ||
        !contains(async_client, "encode_scratch")) {
        std::cerr << "R1-61: async client must inline writev/readv awaitables and reuse session encode_scratch\n";
        return 1;
    }

    // R6-01 / MONGO-R2-05: Connection::connect() must capture errno before close_socket_fd(m_socket_fd)
    // in both fcntl(F_GETFL) and fcntl(F_SETFL) error branches.
    for (const std::string anchor : {
             std::string("::fcntl(m_socket_fd, F_GETFL, 0)"),
             std::string("::fcntl(m_socket_fd, F_SETFL, flags | O_NONBLOCK)")}) {
        const auto anchor_pos = connection.find(anchor);
        if (anchor_pos == std::string::npos) {
            std::cerr << "R6-01: missing expected fcntl call: " << anchor << "\n";
            return 1;
        }
        const auto close_pos = connection.find("close_socket_fd(m_socket_fd)", anchor_pos);
        const auto return_pos = connection.find("return std::unexpected(", anchor_pos);
        const auto branch_end = connection.find('}', return_pos);
        if (close_pos == std::string::npos || return_pos == std::string::npos ||
            branch_end == std::string::npos || !(anchor_pos < close_pos && close_pos < return_pos)) {
            std::cerr << "R6-01: unexpected fcntl error branch structure for: " << anchor << "\n";
            return 1;
        }
        const std::string before_close = connection.substr(anchor_pos, close_pos - anchor_pos);
        const std::string after_close = connection.substr(close_pos, branch_end - close_pos);
        if (!contains(before_close, "= errno;") || contains(after_close, "std::strerror(errno)")) {
            std::cerr << "R6-01: must capture errno before close_socket_fd(m_socket_fd) for: "
                      << anchor << "\n";
            return 1;
        }
    }

    // MONGO-R2-03: non-blocking ::connect() must treat EINTR like EINPROGRESS.
    if (!contains(connection, "errno != EINPROGRESS && errno != EINTR")) {
        std::cerr << "MONGO-R2-03: Connection::connect() must check errno != EINPROGRESS && errno != EINTR\n";
        return 1;
    }

    // MONGO-R2-04: large-frame chunk comparisons must not underflow unsigned size_t.
    if (contains(async_client, "frame_size - kLargeFrameInitialChunkBytes") ||
        contains(connection, "expected_len - kLargeRecvChunkBytes")) {
        std::cerr << "MONGO-R2-04: unsigned underflow expression found in large-frame receive path\n";
        return 1;
    }

    std::cout << "T9-SocketOptionsSource PASS\n";
    return 0;
}
