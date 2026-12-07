/**
 * @file b1_stdio_request_throughput.cc
 * @brief Stdio MCP v2 performance benchmark.
 */

#include "../common/benchmark_environment.h"

#include <galay/cpp/galay-mcp/v2/client/client.h>
#include <galay/cpp/galay-mcp/v2/server/stdio_server.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

using namespace galay::mcp;
using namespace std::chrono;

struct PerformanceStats {
    size_t total_requests = 0;
    double total_time_ms = 0.0;
    double min_latency_ms = std::numeric_limits<double>::max();
    double max_latency_ms = 0.0;
    std::vector<double> latencies;

    void add_latency(double latency_ms) {
        latencies.push_back(latency_ms);
        total_time_ms += latency_ms;
        min_latency_ms = std::min(min_latency_ms, latency_ms);
        max_latency_ms = std::max(max_latency_ms, latency_ms);
        total_requests++;
    }

    double get_avg_latency_ms() const {
        return total_requests > 0 ? total_time_ms / static_cast<double>(total_requests) : 0.0;
    }

    void print_report(const std::string& test_name) const {
        std::cerr << "\n=== " << test_name << " Performance Report ===" << std::endl;
        std::cerr << std::fixed << std::setprecision(2);
        std::cerr << "Total Requests:  " << total_requests << std::endl;
        std::cerr << "Total Time:      " << total_time_ms << " ms" << std::endl;
        if (!latencies.empty()) {
            std::vector<double> sorted = latencies;
            std::sort(sorted.begin(), sorted.end());
            const size_t mid = sorted.size() / 2;
            const double median = (sorted.size() % 2 == 0)
                ? (sorted[mid - 1] + sorted[mid]) / 2.0
                : sorted[mid];
            const size_t p95_idx = std::min(static_cast<size_t>(sorted.size() * 0.95), sorted.size() - 1);
            const size_t p99_idx = std::min(static_cast<size_t>(sorted.size() * 0.99), sorted.size() - 1);
            std::cerr << "Avg Latency:     " << get_avg_latency_ms() << " ms" << std::endl;
            std::cerr << "Median Latency:  " << median << " ms" << std::endl;
            std::cerr << "Min Latency:     " << min_latency_ms << " ms" << std::endl;
            std::cerr << "Max Latency:     " << max_latency_ms << " ms" << std::endl;
            std::cerr << "P95 Latency:     " << sorted[p95_idx] << " ms" << std::endl;
            std::cerr << "P99 Latency:     " << sorted[p99_idx] << " ms" << std::endl;
        }
        if (total_time_ms > 0.0) {
            std::cerr << "Throughput:      "
                      << (static_cast<double>(total_requests) * 1000.0 / total_time_ms)
                      << " req/s" << std::endl;
        }
    }
};

static void benchmark_discover(v2::McpStdioClient& client, size_t iterations) {
    PerformanceStats stats;
    for (size_t i = 0; i < iterations; ++i) {
        const auto start = high_resolution_clock::now();
        auto result = client.discover();
        const auto end = high_resolution_clock::now();
        if (!result) continue;
        stats.add_latency(static_cast<double>(duration_cast<microseconds>(end - start).count()) / 1000.0);
    }
    stats.print_report("Discover");
}

static void benchmark_tool_call(v2::McpStdioClient& client, size_t iterations) {
    PerformanceStats stats;
    for (size_t i = 0; i < iterations; ++i) {
        std::string args = "{\"a\":" + std::to_string(i) + ",\"b\":" + std::to_string(i + 1) + "}";
        const auto start = high_resolution_clock::now();
        auto result = client.call_tool("add", args);
        const auto end = high_resolution_clock::now();
        if (!result) continue;
        stats.add_latency(static_cast<double>(duration_cast<microseconds>(end - start).count()) / 1000.0);
    }
    stats.print_report("Tool Call");
}

static void benchmark_resource_read(v2::McpStdioClient& client, size_t iterations) {
    PerformanceStats stats;
    for (size_t i = 0; i < iterations; ++i) {
        const auto start = high_resolution_clock::now();
        auto result = client.read_resource("file:///test.txt");
        const auto end = high_resolution_clock::now();
        if (!result) continue;
        stats.add_latency(static_cast<double>(duration_cast<microseconds>(end - start).count()) / 1000.0);
    }
    stats.print_report("Resource Read");
}

static void benchmark_list_operations(v2::McpStdioClient& client, size_t iterations) {
    PerformanceStats tools_stats;
    PerformanceStats resources_stats;
    PerformanceStats prompts_stats;

    for (size_t i = 0; i < iterations; ++i) {
        {
            const auto start = high_resolution_clock::now();
            auto res = client.list_tools();
            const auto end = high_resolution_clock::now();
            if (res) tools_stats.add_latency(static_cast<double>(duration_cast<microseconds>(end - start).count()) / 1000.0);
        }
        {
            const auto start = high_resolution_clock::now();
            auto res = client.list_resources();
            const auto end = high_resolution_clock::now();
            if (res) resources_stats.add_latency(static_cast<double>(duration_cast<microseconds>(end - start).count()) / 1000.0);
        }
        {
            const auto start = high_resolution_clock::now();
            auto res = client.list_prompts();
            const auto end = high_resolution_clock::now();
            if (res) prompts_stats.add_latency(static_cast<double>(duration_cast<microseconds>(end - start).count()) / 1000.0);
        }
    }
    tools_stats.print_report("List Tools");
    resources_stats.print_report("List Resources");
    prompts_stats.print_report("List Prompts");
}

int main(int argc, char* argv[]) {
    if (!galay::benchmark::initialize_benchmark_environment()) {
        return 1;
    }

    size_t iterations = 1000;
    if (argc > 1) {
        const std::string_view text(argv[1]);
        size_t parsed = 0;
        const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), parsed);
        if (ec == std::errc{} && ptr == text.data() + text.size() && parsed > 0) {
            iterations = parsed;
        }
    }

    v2::ClientConfig config;
    config.clientName = "benchmark-client";
    config.clientVersion = "2.0.0";
    v2::McpStdioClient client(std::cin, std::cout, std::move(config));

    auto discovered = client.discover();
    if (!discovered) {
        std::cerr << "Failed to discover server: " << discovered.error().to_string() << std::endl;
        return 1;
    }

    benchmark_discover(client, iterations);
    benchmark_tool_call(client, iterations);
    benchmark_resource_read(client, iterations);
    benchmark_list_operations(client, iterations);
    return 0;
}
