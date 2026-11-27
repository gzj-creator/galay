// HttpArena homologous HTTP/1.1 benchmark (baseline + pipelined + async_delay).

#include <galay/cpp/galay-http/builder/http_builder.h>
#include <galay/cpp/galay-http/server/http_server.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#if defined(__APPLE__)
#include <mach/mach.h>
#endif

namespace {

std::atomic<bool> g_stop_server{false};

void handle_stop_signal(int)
{
    g_stop_server.store(true, std::memory_order_relaxed);
}

double current_rss_mib()
{
#if defined(__APPLE__)
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(),
                  MACH_TASK_BASIC_INFO,
                  reinterpret_cast<task_info_t>(&info),
                  &count) == KERN_SUCCESS) {
        return static_cast<double>(info.resident_size) / (1024.0 * 1024.0);
    }
    return 0.0;
#elif defined(__linux__)
    FILE* file = std::fopen("/proc/self/statm", "r");
    if (file == nullptr) {
        return 0.0;
    }
    unsigned long total_pages = 0;
    unsigned long rss_pages = 0;
    const int scanned = std::fscanf(file, "%lu %lu", &total_pages, &rss_pages);
    (void)std::fclose(file);
    if (scanned != 2) {
        return 0.0;
    }
    const long page_size = ::sysconf(_SC_PAGESIZE);
    if (page_size <= 0) {
        return 0.0;
    }
    return static_cast<double>(rss_pages) * static_cast<double>(page_size) / (1024.0 * 1024.0);
#else
    return 0.0;
#endif
}

int64_t parse_i64(std::string_view text) noexcept
{
    int64_t value = 0;
    const char* begin = text.data();
    const char* end = begin + text.size();
    while (begin < end && *begin == ' ') {
        ++begin;
    }
    (void)std::from_chars(begin, end, value);
    return value;
}

int64_t sum_query_view(const galay::http::HttpRequestView& req) noexcept
{
    int64_t sum = 0;
    for (const auto& [key, val] : req.query()) {
        (void)key;
        sum += parse_i64(val);
    }
    return sum;
}

void write_i64_response(galay::http::HttpResponseWriter& writer, int64_t total)
{
    std::array<char, 32> buf{};
    auto [ptr, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), total);
    if (ec != std::errc{}) {
        writer.write_text(galay::http::HttpStatusCode::OK_200, "0");
        return;
    }
    writer.write_text(galay::http::HttpStatusCode::OK_200,
                      std::string_view(buf.data(), static_cast<size_t>(ptr - buf.data())));
}

void handle_root_fast(const galay::http::HttpRequestView&, galay::http::HttpResponseWriter& writer)
{
    writer.write_text(galay::http::HttpStatusCode::OK_200, "OK");
}

void handle_baseline_get_fast(const galay::http::HttpRequestView& req,
                              galay::http::HttpResponseWriter& writer)
{
    write_i64_response(writer, sum_query_view(req));
}

void handle_baseline_post_fast(const galay::http::HttpRequestView& req,
                               galay::http::HttpResponseWriter& writer)
{
    write_i64_response(writer, sum_query_view(req) + parse_i64(req.body()));
}

galay::kernel::Task<galay::http::HttpResponseResult> handle_delay(galay::http::HttpRequest)
{
    co_await galay::kernel::sleep(std::chrono::milliseconds(10));
    co_return galay::http::Http1_1ResponseBuilder::ok().text("OK").build_move();
}

uint16_t pick_ephemeral_port()
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return 0;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        (void)::close(fd);
        return 0;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        (void)::close(fd);
        return 0;
    }
    const uint16_t port = ntohs(addr.sin_port);
    (void)::close(fd);
    return port;
}

std::unique_ptr<galay::http::HttpServer> build_arena_server(const std::string& host,
                                                            uint16_t port,
                                                            size_t io_threads)
{
    galay::http::HttpServerBuilder<> builder;
    builder.host(host)
        .port(port)
        .backlog(4096)
        .io_scheduler_count(io_threads)
        .parallel_scheduler_count(0)
        .sequential_affinity(io_threads, 0);

    if (!builder.add_fast_handler<galay::http::HttpMethod::GET>("/", handle_root_fast)) {
        return nullptr;
    }
    if (!builder.add_fast_handler<galay::http::HttpMethod::GET>("/baseline11", handle_baseline_get_fast)) {
        return nullptr;
    }
    if (!builder.add_fast_handler<galay::http::HttpMethod::POST>("/baseline11", handle_baseline_post_fast)) {
        return nullptr;
    }
    if (!builder.add_request_handler<galay::http::HttpMethod::GET>("/delay", handle_delay)) {
        return nullptr;
    }

    auto built = builder.build();
    if (!built) {
        return nullptr;
    }
    return std::move(*built);
}

constexpr std::array<std::string_view, 3> kBaselineTemplates = {
    "GET /baseline11?a=1&b=2 HTTP/1.1\r\nHost: localhost:8080\r\n\r\n",
    "GET /baseline11?a=10&b=20 HTTP/1.1\r\nHost: localhost:8080\r\n\r\n",
    "POST /baseline11?a=5&b=7 HTTP/1.1\r\nHost: localhost:8080\r\nContent-Length: 3\r\n\r\n100",
};

constexpr std::string_view kDelayTemplate =
    "GET /delay HTTP/1.1\r\nHost: localhost:8080\r\n\r\n";

struct ClientConn {
    int fd = -1;
    size_t write_offset = 0;
    std::string write_buf;
    std::array<char, 16384> read_buf{};
    size_t read_len = 0;
    size_t inflight = 0;
    size_t template_idx = 0;
    std::chrono::steady_clock::time_point batch_sent_at{};
};

size_t count_complete_http_responses(std::string_view data, size_t& consumed_bytes) noexcept
{
    size_t responses = 0;
    size_t pos = 0;
    while (pos < data.size()) {
        const size_t header_end = data.find("\r\n\r\n", pos);
        if (header_end == std::string_view::npos) {
            break;
        }
        const std::string_view headers = data.substr(pos, header_end - pos);
        size_t content_len = 0;
        size_t line_pos = headers.find("\r\n");
        while (line_pos != std::string_view::npos) {
            const size_t line_start = line_pos + 2;
            const size_t next_rn = headers.find("\r\n", line_start);
            const std::string_view line = next_rn == std::string_view::npos
                ? headers.substr(line_start)
                : headers.substr(line_start, next_rn - line_start);
            if (line.size() >= 15) {
                bool match = true;
                constexpr std::string_view kCl = "content-length:";
                for (size_t i = 0; i < kCl.size(); ++i) {
                    char c = line[i];
                    if (c >= 'A' && c <= 'Z') {
                        c = static_cast<char>(c + ('a' - 'A'));
                    }
                    if (c != kCl[i]) {
                        match = false;
                        break;
                    }
                }
                if (match) {
                    content_len = static_cast<size_t>(parse_i64(line.substr(kCl.size())));
                }
            }
            line_pos = next_rn;
        }
        const size_t total_end = header_end + 4 + content_len;
        if (total_end > data.size()) {
            break;
        }
        pos = total_end;
        ++responses;
    }
    consumed_bytes = pos;
    return responses;
}

struct WorkerStats {
    uint64_t completed_responses = 0;
    uint64_t errors = 0;
    std::vector<uint32_t> latencies_us;
};

int connect_nonblocking_loopback(uint16_t port)
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        (void)::close(fd);
        return -1;
    }
    int one = 1;
    (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#if defined(SO_NOSIGPIPE)
    (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    const int rc = ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    if (rc != 0 && errno != EINPROGRESS) {
        (void)::close(fd);
        return -1;
    }
    return fd;
}

void refill_client_batch(ClientConn& conn, size_t pipeline, bool delay_mode)
{
    conn.write_buf.clear();
    conn.write_offset = 0;
    for (size_t i = 0; i < pipeline; ++i) {
        if (delay_mode) {
            conn.write_buf.append(kDelayTemplate);
        } else {
            conn.write_buf.append(kBaselineTemplates[conn.template_idx % kBaselineTemplates.size()]);
            ++conn.template_idx;
        }
    }
    conn.inflight = pipeline;
    conn.batch_sent_at = std::chrono::steady_clock::now();
}

void run_client_worker(uint16_t port,
                       size_t conns_per_thread,
                       size_t pipeline,
                       bool delay_mode,
                       std::chrono::milliseconds duration,
                       WorkerStats& stats)
{
    std::vector<ClientConn> conns(conns_per_thread);
    std::vector<pollfd> pfds(conns_per_thread);
    stats.latencies_us.reserve(250000);

    for (size_t i = 0; i < conns_per_thread; ++i) {
        conns[i].fd = connect_nonblocking_loopback(port);
        conns[i].template_idx = i;
        if (conns[i].fd >= 0) {
            refill_client_batch(conns[i], pipeline, delay_mode);
        } else {
            ++stats.errors;
        }
    }

    const auto deadline = std::chrono::steady_clock::now() + duration;
    while (std::chrono::steady_clock::now() < deadline) {
        size_t active = 0;
        for (size_t i = 0; i < conns_per_thread; ++i) {
            if (conns[i].fd < 0) {
                pfds[i].fd = -1;
                pfds[i].events = 0;
                pfds[i].revents = 0;
                continue;
            }
            ++active;
            pfds[i].fd = conns[i].fd;
            short ev = POLLIN;
            if (conns[i].write_offset < conns[i].write_buf.size()) {
                ev |= POLLOUT;
            }
            pfds[i].events = ev;
            pfds[i].revents = 0;
        }
        if (active == 0) {
            break;
        }

        const int ready = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 5);
        if (ready <= 0) {
            continue;
        }

        for (size_t i = 0; i < conns_per_thread; ++i) {
            auto& c = conns[i];
            const short rev = pfds[i].revents;
            if (c.fd < 0 || rev == 0) {
                continue;
            }
            if ((rev & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                (void)::close(c.fd);
                c.fd = -1;
                ++stats.errors;
                continue;
            }
            if ((rev & POLLOUT) != 0 && c.write_offset < c.write_buf.size()) {
                int send_flags = 0;
#if defined(MSG_NOSIGNAL)
                send_flags |= MSG_NOSIGNAL;
#endif
                const ssize_t n = ::send(c.fd,
                                         c.write_buf.data() + c.write_offset,
                                         c.write_buf.size() - c.write_offset,
                                         send_flags);
                if (n > 0) {
                    c.write_offset += static_cast<size_t>(n);
                } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    (void)::close(c.fd);
                    c.fd = -1;
                    ++stats.errors;
                    continue;
                }
            }
            if ((rev & POLLIN) != 0) {
                const ssize_t n = ::recv(c.fd,
                                         c.read_buf.data() + c.read_len,
                                         c.read_buf.size() - c.read_len,
                                         0);
                if (n > 0) {
                    c.read_len += static_cast<size_t>(n);
                    size_t consumed = 0;
                    const size_t got = count_complete_http_responses(
                        std::string_view(c.read_buf.data(), c.read_len), consumed);
                    if (consumed > 0) {
                        if (consumed < c.read_len) {
                            std::memmove(c.read_buf.data(),
                                         c.read_buf.data() + consumed,
                                         c.read_len - consumed);
                        }
                        c.read_len -= consumed;
                    }
                    if (got > 0) {
                        stats.completed_responses += got;
                        if (got >= c.inflight) {
                            const auto now = std::chrono::steady_clock::now();
                            const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                                now - c.batch_sent_at).count();
                            if (stats.latencies_us.size() < 500000) {
                                stats.latencies_us.push_back(static_cast<uint32_t>(
                                    std::max<int64_t>(1, us)));
                            }
                            c.inflight = 0;
                            if (now < deadline) {
                                refill_client_batch(c, pipeline, delay_mode);
                                int send_flags = 0;
#if defined(MSG_NOSIGNAL)
                                send_flags |= MSG_NOSIGNAL;
#endif
                                const ssize_t sent = ::send(c.fd,
                                                            c.write_buf.data(),
                                                            c.write_buf.size(),
                                                            send_flags);
                                if (sent > 0) {
                                    c.write_offset = static_cast<size_t>(sent);
                                }
                            }
                        } else {
                            c.inflight -= got;
                        }
                    }
                } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                    (void)::close(c.fd);
                    c.fd = -1;
                    ++stats.errors;
                }
            }
        }
    }

    for (auto& c : conns) {
        if (c.fd >= 0) {
            (void)::close(c.fd);
            c.fd = -1;
        }
    }
}

uint32_t percentile_us(std::vector<uint32_t>& samples, double pct)
{
    if (samples.empty()) {
        return 0;
    }
    const size_t idx = std::min(
        samples.size() - 1,
        static_cast<size_t>(static_cast<double>(samples.size() - 1) * pct));
    return samples[idx];
}

void run_profile(const char* label,
                 uint16_t port,
                 size_t client_threads,
                 size_t total_conns,
                 size_t pipeline,
                 bool delay_mode,
                 std::chrono::milliseconds duration)
{
    const size_t conns_per_thread = std::max<size_t>(1, total_conns / client_threads);
    std::vector<WorkerStats> stats(client_threads);
    std::vector<std::thread> workers;
    workers.reserve(client_threads);

    const auto start = std::chrono::steady_clock::now();
    for (size_t t = 0; t < client_threads; ++t) {
        workers.emplace_back(run_client_worker,
                             port,
                             conns_per_thread,
                             pipeline,
                             delay_mode,
                             duration,
                             std::ref(stats[t]));
    }
    for (auto& w : workers) {
        w.join();
    }
    const auto elapsed_s = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - start).count();

    uint64_t total_reqs = 0;
    uint64_t total_errs = 0;
    std::vector<uint32_t> merged_latencies;
    size_t total_samples = 0;
    for (const auto& s : stats) {
        total_reqs += s.completed_responses;
        total_errs += s.errors;
        total_samples += s.latencies_us.size();
    }
    merged_latencies.reserve(total_samples);
    for (const auto& s : stats) {
        merged_latencies.insert(merged_latencies.end(),
                                s.latencies_us.begin(),
                                s.latencies_us.end());
    }
    std::sort(merged_latencies.begin(), merged_latencies.end());

    const double rps = elapsed_s > 0.0 ? static_cast<double>(total_reqs) / elapsed_s : 0.0;
    const double rss_mib = current_rss_mib();
    std::printf("[%s] conns=%zu pipe=%zu | RPS=%.0f | p50=%uus p90=%uus p99=%uus p99.9=%uus | RSS=%.1f MiB | errs=%llu\n",
                label,
                conns_per_thread * client_threads,
                pipeline,
                rps,
                percentile_us(merged_latencies, 0.50),
                percentile_us(merged_latencies, 0.90),
                percentile_us(merged_latencies, 0.99),
                percentile_us(merged_latencies, 0.999),
                rss_mib,
                static_cast<unsigned long long>(total_errs));
    std::fflush(stdout);
}

} // namespace

int main(int argc, char* argv[])
{
    bool server_only = false;
    uint16_t port = 8080;
    const size_t hw_threads = std::max<size_t>(2, std::thread::hardware_concurrency());
    size_t server_threads = std::max<size_t>(1, hw_threads / 2);
    size_t client_threads = std::max<size_t>(1, hw_threads / 2);
    size_t total_conns = 256;
    int duration_ms = 2000;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--server") {
            server_only = true;
            server_threads = hw_threads;
        } else if (arg == "--port" && i + 1 < argc) {
            port = static_cast<uint16_t>(std::atoi(argv[++i]));
        } else if (arg == "--server-threads" && i + 1 < argc) {
            server_threads = static_cast<size_t>(std::max(1, std::atoi(argv[++i])));
        } else if (arg == "--client-threads" && i + 1 < argc) {
            client_threads = static_cast<size_t>(std::max(1, std::atoi(argv[++i])));
        } else if (arg == "--conns" && i + 1 < argc) {
            total_conns = static_cast<size_t>(std::max(1, std::atoi(argv[++i])));
        } else if (arg == "--duration-ms" && i + 1 < argc) {
            duration_ms = std::max(200, std::atoi(argv[++i]));
        }
    }

    if (!server_only) {
        port = pick_ephemeral_port();
        if (port == 0) {
            std::cerr << "Failed to allocate loopback port\n";
            return 1;
        }
    }

    auto server = build_arena_server(server_only ? "0.0.0.0" : "127.0.0.1", port, server_threads);
    if (!server) {
        std::cerr << "Failed to build HttpArena server\n";
        return 1;
    }

    auto started = server->start();
    if (!started) {
        std::cerr << "Failed to start HttpArena server: " << started.error().message << "\n";
        return 1;
    }

    if (server_only) {
        (void)std::signal(SIGINT, handle_stop_signal);
        (void)std::signal(SIGTERM, handle_stop_signal);
        while (!g_stop_server.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        server->stop();
        return 0;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    std::printf("=== Galay HttpArena Local Suite (server_threads=%zu, client_threads=%zu, rss_init=%.1f MiB) ===\n",
                server_threads, client_threads, current_rss_mib());

    const auto dur = std::chrono::milliseconds(duration_ms);
    run_profile("baseline-run1", port, client_threads, total_conns, 1, false, dur);
    run_profile("baseline-run2", port, client_threads, total_conns, 1, false, dur);
    run_profile("baseline-run3", port, client_threads, total_conns, 1, false, dur);
    run_profile("pipelined-16x", port, client_threads, total_conns, 16, false, dur);
    run_profile("async-delay10", port, client_threads, total_conns, 1, true, dur);

    server->stop();
    return 0;
}
