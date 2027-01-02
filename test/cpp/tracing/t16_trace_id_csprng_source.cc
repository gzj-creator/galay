/**
 * @file t16_trace_id_csprng_source.cc
 * @brief 锁定 trace/span id 随机生成必须使用系统 CSPRNG。
 */

#include <galay/cpp/galay-tracing/common/span_id.h>
#include <galay/cpp/galay-tracing/common/trace_id.h>

#include <array>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <utility>

#if defined(__unix__) || defined(__APPLE__)
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

std::filesystem::path project_root()
{
    return std::filesystem::path(__FILE__).parent_path().parent_path().parent_path().parent_path();
}

std::string read_all(const std::filesystem::path& path)
{
    std::ifstream input(path);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

void random_ids_stay_valid()
{
    for (int i = 0; i < 128; ++i) {
        assert(galay::tracing::TraceId::random().is_valid());
        assert(galay::tracing::SpanId::random().is_valid());
    }
}

void id_generator_uses_system_csprng()
{
    const auto source = read_all(project_root() / "src/cpp/galay-tracing/common/id_format.cc");
    assert(source.find("RAND_bytes") != std::string::npos ||
           source.find("RAND_priv_bytes") != std::string::npos);
    assert(source.find("#include <random>") == std::string::npos);
    assert(source.find("std::random_device") == std::string::npos);
    assert(source.find("SplitMix64") == std::string::npos);
}

#if defined(__unix__) || defined(__APPLE__)
void forked_children_generate_distinct_ids()
{
    // Initialize parent ThreadLocalRng before fork.
    assert(galay::tracing::TraceId::random().is_valid());
    assert(galay::tracing::SpanId::random().is_valid());

    auto spawn_child_ids = []() -> std::pair<std::string, std::string> {
        int pipefd[2]{-1, -1};
        assert(::pipe(pipefd) == 0);
        const pid_t pid = ::fork();
        assert(pid >= 0);
        if (pid == 0) {
            ::close(pipefd[0]);
            const std::string trace_hex = galay::tracing::TraceId::random().to_hex();
            const std::string span_hex = galay::tracing::SpanId::random().to_hex();
            const std::string payload = trace_hex + span_hex;
            const ssize_t written = ::write(pipefd[1], payload.data(), payload.size());
            ::close(pipefd[1]);
            _exit(written == static_cast<ssize_t>(payload.size()) ? 0 : 1);
        }

        ::close(pipefd[1]);
        std::array<char, 48> buf{};
        std::size_t total = 0;
        while (total < buf.size()) {
            const ssize_t n = ::read(pipefd[0], buf.data() + total, buf.size() - total);
            if (n <= 0) {
                break;
            }
            total += static_cast<std::size_t>(n);
        }
        ::close(pipefd[0]);

        int status = 0;
        assert(::waitpid(pid, &status, 0) == pid);
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        assert(total == buf.size());
        return {std::string(buf.data(), 32), std::string(buf.data() + 32, 16)};
    };

    const auto child1 = spawn_child_ids();
    const auto child2 = spawn_child_ids();
    const std::string parent_trace = galay::tracing::TraceId::random().to_hex();
    const std::string parent_span = galay::tracing::SpanId::random().to_hex();

    assert(galay::tracing::TraceId::from_hex(child1.first).is_valid());
    assert(galay::tracing::TraceId::from_hex(child2.first).is_valid());
    assert(galay::tracing::SpanId::from_hex(child1.second).is_valid());
    assert(galay::tracing::SpanId::from_hex(child2.second).is_valid());
    assert(child1.first != child2.first);
    assert(child1.first != parent_trace);
    assert(child2.first != parent_trace);
    assert(child1.second != child2.second);
    assert(child1.second != parent_span);
    assert(child2.second != parent_span);
}
#endif

} // namespace

int main()
{
    random_ids_stay_valid();
    id_generator_uses_system_csprng();
#if defined(__unix__) || defined(__APPLE__)
    forked_children_generate_distinct_ids();
#endif
    std::cout << "T16-TraceIdCspRngSource PASS\n";
    return 0;
}
