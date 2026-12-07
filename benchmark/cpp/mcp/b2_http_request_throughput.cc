/**
 * @file b2_http_request_throughput.cc
 * @brief HTTP MCP v2 performance benchmark (concurrent, lock-free per-worker metrics).
 */

#include "../common/benchmark_environment.h"

#include <galay/cpp/galay-mcp/v2/client/client.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace galay::mcp;
using namespace galay::kernel;
using namespace std::chrono;

enum class Operation {
    kDiscover,
    kToolCall,
    kResourceRead,
    kToolsList,
    kResourcesList,
    kPromptsList
};

static const char* operation_name(Operation op) {
    switch (op) {
        case Operation::kDiscover: return "HTTP Discover";
        case Operation::kToolCall: return "HTTP Tool Call";
        case Operation::kResourceRead: return "HTTP Resource Read";
        case Operation::kToolsList: return "HTTP List Tools";
        case Operation::kResourcesList: return "HTTP List Resources";
        case Operation::kPromptsList: return "HTTP List Prompts";
    }
    return "HTTP Unknown";
}

struct WorkerStats {
    std::vector<double> latencies;
    size_t success_count = 0;
    size_t error_count = 0;
};

static void print_aggregated_report(const std::string& test_name,
                                    const std::vector<WorkerStats>& worker_stats,
                                    double total_test_time_ms,
                                    size_t expected_requests) {
    std::vector<double> all_latencies;
    size_t success_count = 0;
    size_t error_count = 0;
    double total_time_ms = 0.0;
    double min_latency_ms = std::numeric_limits<double>::max();
    double max_latency_ms = 0.0;

    for (const auto& ws : worker_stats) {
        success_count += ws.success_count;
        error_count += ws.error_count;
        for (double lat : ws.latencies) {
            all_latencies.push_back(lat);
            total_time_ms += lat;
            min_latency_ms = std::min(min_latency_ms, lat);
            max_latency_ms = std::max(max_latency_ms, lat);
        }
    }

    const size_t total_completed = success_count + error_count;
    const size_t total_requests = expected_requests > 0 ? expected_requests : total_completed;

    std::cout << "\n=== " << test_name << " Concurrent Performance Report ===" << std::endl;
    std::cout << std::fixed << std::setprecision(2);
    std::cout << "Total Requests:    " << total_requests << std::endl;
    std::cout << "Successful:        " << success_count << std::endl;
    std::cout << "Failed:            " << error_count << std::endl;
    std::cout << "Test Duration:     " << total_test_time_ms << " ms" << std::endl;

    if (!all_latencies.empty()) {
        std::sort(all_latencies.begin(), all_latencies.end());
        const size_t mid = all_latencies.size() / 2;
        const double median = (all_latencies.size() % 2 == 0)
            ? (all_latencies[mid - 1] + all_latencies[mid]) / 2.0
            : all_latencies[mid];
        const size_t p95_idx = std::min(static_cast<size_t>(all_latencies.size() * 0.95), all_latencies.size() - 1);
        const size_t p99_idx = std::min(static_cast<size_t>(all_latencies.size() * 0.99), all_latencies.size() - 1);
        std::cout << "Avg Latency:       " << (total_time_ms / static_cast<double>(success_count)) << " ms" << std::endl;
        std::cout << "Min Latency:       " << min_latency_ms << " ms" << std::endl;
        std::cout << "Max Latency:       " << max_latency_ms << " ms" << std::endl;
        std::cout << "Median Latency:    " << median << " ms" << std::endl;
        std::cout << "P95 Latency:       " << all_latencies[p95_idx] << " ms" << std::endl;
        std::cout << "P99 Latency:       " << all_latencies[p99_idx] << " ms" << std::endl;
    }

    if (total_test_time_ms > 0.0) {
        std::cout << "QPS:               "
                  << (static_cast<double>(total_completed) * 1000.0 / total_test_time_ms)
                  << " req/s" << std::endl;
    }
}

static Task<void> worker_task(v2::McpHttpClient& client,
                              Operation op,
                              size_t requests_per_worker,
                              WorkerStats& stats,
                              std::atomic<int>& ready_workers,
                              std::atomic<int>& finished_workers,
                              std::atomic<int>& disconnected_workers,
                              std::atomic<int>& startup_failures,
                              std::atomic<bool>& benchmark_started,
                              std::atomic<bool>& benchmark_aborted) {
    auto connect_task = client.connect();
    if (!connect_task) {
        stats.error_count++;
        startup_failures.fetch_add(1, std::memory_order_release);
        finished_workers.fetch_add(1, std::memory_order_release);
        disconnected_workers.fetch_add(1, std::memory_order_release);
        co_return;
    }
    auto connected = co_await std::move(*connect_task);
    if (!connected || !*connected) {
        stats.error_count++;
        startup_failures.fetch_add(1, std::memory_order_release);
        finished_workers.fetch_add(1, std::memory_order_release);
        disconnected_workers.fetch_add(1, std::memory_order_release);
        co_return;
    }

    stats.latencies.reserve(requests_per_worker);
    ready_workers.fetch_add(1, std::memory_order_release);

    while (!benchmark_started.load(std::memory_order_acquire) &&
           !benchmark_aborted.load(std::memory_order_acquire)) {
        co_await sleep(std::chrono::milliseconds(1));
    }

    if (!benchmark_aborted.load(std::memory_order_acquire)) {
        for (size_t i = 0; i < requests_per_worker; ++i) {
            const auto start = high_resolution_clock::now();
            bool ok = false;
            switch (op) {
                case Operation::kDiscover: {
                    std::expected<v2::DiscoverResult, McpError> res;
                    (void)co_await client.discover(res);
                    ok = res.has_value();
                    break;
                }
                case Operation::kToolCall: {
                    std::expected<std::string, McpError> res;
                    (void)co_await client.call_tool(
                        "echo",
                        "{\"message\":\"Benchmark test message " + std::to_string(i) + "\"}",
                        res);
                    ok = res.has_value();
                    break;
                }
                case Operation::kResourceRead: {
                    std::expected<std::string, McpError> res;
                    (void)co_await client.read_resource("example://hello", res);
                    ok = res.has_value();
                    break;
                }
                case Operation::kToolsList: {
                    std::expected<std::vector<v2::Tool>, McpError> res;
                    (void)co_await client.list_tools(res);
                    ok = res.has_value();
                    break;
                }
                case Operation::kResourcesList: {
                    std::expected<std::vector<v2::Resource>, McpError> res;
                    (void)co_await client.list_resources(res);
                    ok = res.has_value();
                    break;
                }
                case Operation::kPromptsList: {
                    std::expected<std::vector<v2::Prompt>, McpError> res;
                    (void)co_await client.list_prompts(res);
                    ok = res.has_value();
                    break;
                }
            }
            const auto end = high_resolution_clock::now();
            if (ok) {
                stats.latencies.push_back(
                    static_cast<double>(duration_cast<microseconds>(end - start).count()) / 1000.0);
                stats.success_count++;
            } else {
                stats.error_count++;
            }
        }
    }

    finished_workers.fetch_add(1, std::memory_order_release);
    if (auto close_task = client.close()) {
        (void)co_await std::move(*close_task);
    }
    disconnected_workers.fetch_add(1, std::memory_order_release);
}

static void run_concurrent_test(std::vector<std::unique_ptr<v2::McpHttpClient>>& clients,
                                Operation op,
                                size_t requests_per_worker) {
    const size_t num_workers = clients.size();
    const size_t total_requests = num_workers * requests_per_worker;

    std::vector<WorkerStats> worker_stats(num_workers);
    std::atomic<int> ready_workers{0};
    std::atomic<int> finished_workers{0};
    std::atomic<int> disconnected_workers{0};
    std::atomic<int> startup_failures{0};
    std::atomic<bool> benchmark_started{false};
    std::atomic<bool> benchmark_aborted{false};

    for (size_t i = 0; i < num_workers; ++i) {
        auto* scheduler = clients[i]->owner();
        if (!scheduler ||
            !schedule_task(scheduler,
                           worker_task(*clients[i],
                                       op,
                                       requests_per_worker,
                                       worker_stats[i],
                                       ready_workers,
                                       finished_workers,
                                       disconnected_workers,
                                       startup_failures,
                                       benchmark_started,
                                       benchmark_aborted))) {
            worker_stats[i].error_count++;
            startup_failures.fetch_add(1, std::memory_order_release);
            finished_workers.fetch_add(1, std::memory_order_release);
            disconnected_workers.fetch_add(1, std::memory_order_release);
        }
    }

    const auto deadline = high_resolution_clock::now() + std::chrono::seconds(30);
    while (ready_workers.load(std::memory_order_acquire) + startup_failures.load(std::memory_order_acquire) <
               static_cast<int>(num_workers) &&
           high_resolution_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    if (ready_workers.load(std::memory_order_acquire) < static_cast<int>(num_workers) ||
        startup_failures.load(std::memory_order_acquire) != 0) {
        benchmark_aborted.store(true, std::memory_order_release);
        while (disconnected_workers.load(std::memory_order_acquire) < static_cast<int>(num_workers) &&
               high_resolution_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::cerr << "Benchmark startup failed for " << operation_name(op) << std::endl;
        return;
    }

    benchmark_started.store(true, std::memory_order_release);
    const auto test_start = high_resolution_clock::now();

    while (finished_workers.load(std::memory_order_acquire) < static_cast<int>(num_workers) &&
           high_resolution_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    const auto test_end = high_resolution_clock::now();
    const double total_test_time_ms =
        static_cast<double>(duration_cast<microseconds>(test_end - test_start).count()) / 1000.0;

    while (disconnected_workers.load(std::memory_order_acquire) < static_cast<int>(num_workers) &&
           high_resolution_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    print_aggregated_report(operation_name(op), worker_stats, total_test_time_ms, total_requests);
}

static bool parse_size_arg(std::string_view text, size_t& out) noexcept {
    size_t val = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), val);
    if (ec != std::errc{} || ptr != text.data() + text.size()) {
        return false;
    }
    out = val;
    return true;
}

int main(int argc, char* argv[]) {
    if (!galay::benchmark::initialize_benchmark_environment()) {
        return 1;
    }

    std::string url = "http://127.0.0.1:8080/mcp";
    size_t connections = 8;
    size_t requests_per_conn = 2000;
    size_t io_schedulers = 2;
    size_t parallel_schedulers = 0;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--url" && i + 1 < argc) {
            url = argv[++i];
        } else if ((arg == "--connections" || arg == "--workers") && i + 1 < argc) {
            if (!parse_size_arg(argv[++i], connections) || connections == 0) return 2;
        } else if (arg == "--requests" && i + 1 < argc) {
            if (!parse_size_arg(argv[++i], requests_per_conn) || requests_per_conn == 0) return 2;
        } else if (arg == "--io" && i + 1 < argc) {
            if (!parse_size_arg(argv[++i], io_schedulers) || io_schedulers == 0) return 2;
        } else if (arg == "--parallel" && i + 1 < argc) {
            if (!parse_size_arg(argv[++i], parallel_schedulers)) return 2;
        } else if (arg == "--help") {
            return 0;
        }
    }

    Runtime runtime = RuntimeBuilder()
        .io_scheduler_count(io_schedulers)
        .parallel_scheduler_count(parallel_schedulers)
        .build();
    runtime.start();

    std::vector<std::unique_ptr<v2::McpHttpClient>> clients;
    clients.reserve(connections);
    for (size_t i = 0; i < connections; ++i) {
        v2::ClientConfig cfg;
        cfg.clientName = "benchmark-http-client-" + std::to_string(i);
        clients.push_back(std::make_unique<v2::McpHttpClient>(
            runtime.get_next_io_scheduler(), url, std::move(cfg)));
    }

    run_concurrent_test(clients, Operation::kDiscover, requests_per_conn);
    run_concurrent_test(clients, Operation::kToolCall, requests_per_conn);
    run_concurrent_test(clients, Operation::kResourceRead, requests_per_conn);
    run_concurrent_test(clients, Operation::kToolsList, requests_per_conn);
    run_concurrent_test(clients, Operation::kResourcesList, requests_per_conn);
    run_concurrent_test(clients, Operation::kPromptsList, requests_per_conn);

    runtime.stop();
    return 0;
}
