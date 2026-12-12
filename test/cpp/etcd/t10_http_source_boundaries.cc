#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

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

bool contains(const std::string& text, const std::string& needle)
{
    return text.find(needle) != std::string::npos;
}

std::filesystem::path repo_root()
{
    std::filesystem::path file = __FILE__;
    return file.parent_path().parent_path().parent_path().parent_path();
}

} // namespace

int main()
{
    const auto root = repo_root();
    const auto sync_client = read_file(root / "src/cpp/galay-etcd/sync/etcd_client.cc");
    const auto async_client = read_file(root / "src/cpp/galay-etcd/async/client.cc");
    const auto async_header = read_file(root / "src/cpp/galay-etcd/async/client.h");
    const auto awaitable_header =
        read_file(root / "src/cpp/galay-etcd/details/awaitable.h");
    const auto awaitable_implementation =
        read_file(root / "src/cpp/galay-etcd/details/awaitable.inl");
    const auto internal_header = read_file(root / "src/cpp/galay-etcd/base/etcd_internal.h");

    if (!contains(awaitable_header, "namespace galay::etcd::details")) {
        std::cerr << "etcd awaitable types must live in the details namespace\n";
        return 1;
    }
    if (!contains(async_client, "#include \"../details/awaitable.inl\"") ||
        !contains(awaitable_implementation, "details::ConnectAwaitable::") ||
        contains(async_client, "details::ConnectAwaitable::")) {
        std::cerr << "etcd awaitable implementations must stay in details/awaitable.inl\n";
        return 1;
    }
    for (const auto* awaitable_type : {
             "class ConnectAwaitable\n{",
             "class CloseAwaitable :",
             "class PostJsonAwaitable\n{",
             "class PutAwaitable :",
             "class GetAwaitable :",
             "class DeleteAwaitable :",
             "class GrantLeaseAwaitable :",
             "class KeepAliveAwaitable :",
             "class PipelineAwaitable :",
         }) {
        if (!contains(awaitable_header, awaitable_type) ||
            contains(async_header, awaitable_type)) {
            std::cerr << "etcd awaitable definition must stay in details/awaitable.h: "
                      << awaitable_type << '\n';
            return 1;
        }
    }

    for (const auto* required : {
             "chunk size overflows buffer bounds",
             "std::numeric_limits<size_t>::max() - 2",
         }) {
        if (!contains(internal_header, required)) {
            std::cerr << "etcd chunk decoder must guard overflow: " << required << "\n";
            return 1;
        }
    }
    if (!contains(sync_client, "ChunkStreamDecoder") ||
        !contains(async_client, "ChunkStreamDecoder") ||
        contains(sync_client, "class SyncChunkStreamDecoder") ||
        contains(async_client, "class AsyncChunkStreamDecoder")) {
        std::cerr << "etcd sync/async clients must share ChunkStreamDecoder from etcd_internal.h\n";
        return 1;
    }

    if (!contains(internal_header, "kMaxWatchHeaderBytes") ||
        !contains(async_client, "watch response header too large")) {
        std::cerr << "etcd watch worker must enforce a hard response-header limit\n";
        return 1;
    }

    if (!contains(internal_header, "contains_ascii_token_ignore_case")) {
        std::cerr << "etcd HTTP parser token helper must live in shared internal header\n";
        return 1;
    }
    if (contains(sync_client, "bool contains_ascii_token_ignore_case") ||
        contains(async_client, "bool contains_ascii_token_ignore_case")) {
        std::cerr << "etcd HTTP parser token helper must not be duplicated in clients\n";
        return 1;
    }
    if (!contains(internal_header, "parse_http_headers") ||
        !contains(sync_client, "parse_http_headers") ||
        !contains(async_client, "parse_http_headers")) {
        std::cerr << "etcd HTTP parser must recognize comma-separated header tokens case-insensitively\n";
        return 1;
    }
    if (contains(sync_client, "value.find(\"chunked\")") ||
        contains(async_client, "value.find(\"chunked\")")) {
        std::cerr << "etcd transfer-encoding parser must not use case-sensitive substring matching\n";
        return 1;
    }

    if (contains(async_client, "thread.join()") || contains(async_client, "std::thread(")) {
        std::cerr << "etcd async watch must run on coroutines without blocking OS threads\n";
        return 1;
    }

    std::cout << "T10-EtcdHttpSourceBoundaries PASS\n";
    return 0;
}
