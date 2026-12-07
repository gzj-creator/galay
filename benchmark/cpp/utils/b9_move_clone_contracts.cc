#include "../common/benchmark_environment.h"

#include <galay/cpp/galay-utils/algorithm/bloom_filter.hpp>
#include <galay/cpp/galay-utils/encoding/huffman.hpp>
#include <galay/cpp/galay-utils/buffer/bytes.hpp>
#include <galay/cpp/galay-utils/buffer/ring_buffer.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace {

volatile std::size_t g_sink = 0;

struct Result {
    std::string name;
    double nsPerOp;
    std::size_t checksum;
};

std::size_t parse_arg(int argc, char** argv, int index, std::size_t fallback) {
    if (argc <= index) {
        return fallback;
    }

    char* end = nullptr;
    const unsigned long long value = std::strtoull(argv[index], &end, 10);
    if (end == argv[index] || *end != '\0' || value == 0) {
        return fallback;
    }
    return static_cast<std::size_t>(value);
}

uint64_t stable_hash(uint64_t value) {
    value += 0x9e3779b97f4a7c15ULL;
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
    return value ^ (value >> 31);
}

template<typename Fn>
Result measure(std::string name, std::size_t iterations, Fn&& fn) {
    std::size_t checksum = 0;
    const auto start = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < iterations; ++i) {
        checksum += fn(i);
    }
    const auto end = std::chrono::steady_clock::now();

    g_sink = checksum;
    const auto elapsedNs =
        std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count();
    const double nsPerOp = static_cast<double>(elapsedNs) / static_cast<double>(iterations);
    return Result{std::move(name), nsPerOp, checksum};
}

void print_result(const Result& result) {
    std::cout << std::left << std::setw(32) << result.name
              << std::right << std::setw(14) << std::fixed << std::setprecision(2)
              << result.nsPerOp
              << "  checksum=" << result.checksum << '\n';
}

galay::utils::BloomFilter<uint64_t> make_bloom(std::size_t items) {
    auto filter_res = galay::utils::BloomFilter<uint64_t>::from_expected_items(items, 0.01);
    auto filter = std::move(*filter_res);
    for (std::size_t i = 0; i < items; ++i) {
        filter.add_hash(stable_hash(i));
    }
    return filter;
}

std::vector<char> make_huffman_data(std::size_t items) {
    std::vector<char> data;
    data.reserve(items);
    for (std::size_t i = 0; i < items; ++i) {
        data.push_back(static_cast<char>('a' + (i % 8)));
    }
    return data;
}

bool prepare_ring(galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>& buffer,
                 std::string_view prefix,
                 std::string_view suffix) {
    const std::size_t prefix_written =
        buffer.try_write_batch(prefix.data(), prefix.size());
    if (prefix_written != prefix.size()) {
        return false;
    }
    buffer.consume(prefix.size() / 2);
    const std::size_t suffix_written =
        buffer.try_write_batch(suffix.data(), suffix.size());
    return suffix_written == suffix.size();
}

} // namespace

int main(int argc, char** argv) {
    if (!galay::benchmark::initialize_benchmark_environment()) {
        return 1;
    }

    const std::size_t iterations = parse_arg(argc, argv, 1, 1000);
    const std::size_t items = parse_arg(argc, argv, 2, 4096);
    const std::size_t ringCapacity = std::max<std::size_t>(parse_arg(argc, argv, 3, 8192), 128);

    std::cout << "Move/clone contract benchmark\n";
    std::cout << "Build with -O3 -DNDEBUG. iterations=" << iterations
              << ", items=" << items
              << ", ring_capacity=" << ringCapacity << '\n';
    std::cout << std::left << std::setw(32) << "Scenario"
              << std::right << std::setw(14) << "ns/op" << '\n';

    const auto bloom = make_bloom(items);
    print_result(measure("Bloom clone", iterations, [&](std::size_t i) {
        auto copy = bloom.clone();
        return copy.insertion_count() + (copy.possibly_contains_hash(stable_hash(i % items)) ? 1u : 0u);
    }));

    {
        std::vector<galay::utils::BloomFilter<uint64_t>> copies;
        copies.reserve(iterations);
        for (std::size_t i = 0; i < iterations; ++i) {
            copies.emplace_back(bloom.clone());
        }
        print_result(measure("Bloom move", iterations, [&](std::size_t i) {
            galay::utils::BloomFilter<uint64_t> moved(std::move(copies[i]));
            return moved.bit_count() + moved.insertion_count();
        }));
    }

    print_result(measure("Bloom construct", iterations, [&](std::size_t i) {
        auto filter_res = galay::utils::BloomFilter<uint64_t>::from_expected_items(items, 0.01);
        filter_res->add_hash(stable_hash(i));
        return filter_res->bit_count() + filter_res->insertion_count();
    }));

    const auto huffmanData = make_huffman_data(items);
    const auto huffman_res = galay::utils::HuffmanBuilder<char>::build_from_data(huffmanData);
    const auto& huffman = *huffman_res;
    print_result(measure("Huffman clone", iterations, [&](std::size_t i) {
        auto copy = huffman.clone();
        return copy.size() + (copy.has_symbol(static_cast<char>('a' + (i % 8))) ? 1u : 0u);
    }));

    {
        std::vector<galay::utils::HuffmanTable<char>> copies;
        copies.reserve(iterations);
        for (std::size_t i = 0; i < iterations; ++i) {
            copies.emplace_back(huffman.clone());
        }
        print_result(measure("Huffman move", iterations, [&](std::size_t i) {
            galay::utils::HuffmanTable<char> moved(std::move(copies[i]));
            return moved.size();
        }));
    }

    print_result(measure("Huffman build", iterations, [&](std::size_t) {
        auto table = galay::utils::HuffmanBuilder<char>::build_from_data(huffmanData);
        return table ? table->size() : 0u;
    }));

    const std::string payload(items, 'x');
    const auto bytes_res = galay::utils::Bytes::create(payload.data(), payload.size());
    const auto& bytes = *bytes_res;
    print_result(measure("Bytes clone", iterations, [&](std::size_t) {
        auto copy = bytes.clone();
        return copy ? (copy->size() + copy->capacity()) : 0u;
    }));

    {
        std::vector<galay::utils::Bytes> copies;
        copies.reserve(iterations);
        for (std::size_t i = 0; i < iterations; ++i) {
            copies.emplace_back(std::move(*bytes.clone()));
        }
        print_result(measure("Bytes move", iterations, [&](std::size_t i) {
            galay::utils::Bytes moved(std::move(copies[i]));
            return moved.size();
        }));
    }

    print_result(measure("Bytes construct", iterations, [&](std::size_t) {
        auto constructed = galay::utils::Bytes::create(payload.data(), payload.size());
        return constructed ? (constructed->size() + constructed->capacity()) : 0u;
    }));

    const std::string prefix(ringCapacity / 2, 'a');
    const std::string suffix(ringCapacity / 4, 'b');
    galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> ring(ringCapacity);
    if (!prepare_ring(ring, prefix, suffix)) {
        std::cerr << "failed to prepare ring buffer workload\n";
        return 1;
    }

    print_result(measure("RingBuffer clone", iterations, [&](std::size_t) {
        auto copy = ring.clone();
        return copy.readable() + copy.capacity();
    }));

    {
        std::vector<galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>> copies;
        copies.reserve(iterations);
        for (std::size_t i = 0; i < iterations; ++i) {
            copies.emplace_back(ring.clone());
        }
        print_result(measure("RingBuffer move", iterations, [&](std::size_t i) {
            galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> moved(
                std::move(copies[i]));
            return moved.readable() + moved.capacity();
        }));
    }

    print_result(measure("RingBuffer construct+write", iterations, [&](std::size_t) {
        galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> constructed(ringCapacity);
        const std::size_t written =
            constructed.try_write_batch(prefix.data(), prefix.size());
        return written + constructed.capacity();
    }));

    return static_cast<int>(g_sink == static_cast<std::size_t>(-1));
}
