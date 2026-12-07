/**
 * @file t19_document_lifetime_and_allocation.cc
 * @brief 锁定 json::Json 返回后的 DOM 生命周期与稳态解析分配边界。
 */

#include <serde/json/json.hpp>

#include <atomic>
#include <cstdlib>
#include <iostream>
#include <new>
#include <string>
#include <string_view>

namespace {

std::atomic<bool> g_count_allocations{false};
std::atomic<std::size_t> g_allocations{0};

bool require(bool condition, std::string_view message)
{
    if (!condition) {
        std::cerr << message << '\n';
        return false;
    }
    return true;
}

std::size_t take_allocation_count()
{
    return g_allocations.exchange(0, std::memory_order_relaxed);
}

bool read_string(const json::Json& doc, const char* key, std::string_view expected)
{
    auto value = doc.at(key).as_string();
    if (!value) {
        std::cerr << "failed to read key " << key << ": " << value.error() << '\n';
        return false;
    }
    return require(*value == expected, "unexpected string value");
}

bool external_element_survives_document_move()
{
    auto parsed = json::parse(R"({"params":{"name":"before-move"}})");
    if (!require(parsed.has_value(), "failed to parse move-alias document")) {
        return false;
    }
    json::Json paramsAlias = parsed.value().at("params");
    if (!require(paramsAlias.is_object(), "failed to read params before document move")) {
        return false;
    }

    json::Json moved = std::move(parsed.value());
    auto name = paramsAlias.at("name").as_string();
    if (!name) {
        std::cerr << "failed to read aliased element after document move: "
                  << name.error() << '\n';
        return false;
    }
    return require(*name == "before-move", "aliased element changed after document move") &&
           require(moved.is_object(), "moved document lost its root value");
}

} // namespace

void* operator new(std::size_t size)
{
    if (g_count_allocations.load(std::memory_order_relaxed)) {
        g_allocations.fetch_add(1, std::memory_order_relaxed);
    }
    if (void* ptr = std::malloc(size == 0 ? 1 : size)) {
        return ptr;
    }
    std::abort();
}

void* operator new[](std::size_t size)
{
    if (g_count_allocations.load(std::memory_order_relaxed)) {
        g_allocations.fetch_add(1, std::memory_order_relaxed);
    }
    if (void* ptr = std::malloc(size == 0 ? 1 : size)) {
        return ptr;
    }
    std::abort();
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept
{
    if (g_count_allocations.load(std::memory_order_relaxed)) {
        g_allocations.fetch_add(1, std::memory_order_relaxed);
    }
    return std::malloc(size == 0 ? 1 : size);
}

void* operator new[](std::size_t size, const std::nothrow_t&) noexcept
{
    if (g_count_allocations.load(std::memory_order_relaxed)) {
        g_allocations.fetch_add(1, std::memory_order_relaxed);
    }
    return std::malloc(size == 0 ? 1 : size);
}

void* operator new(std::size_t size, std::align_val_t alignment)
{
    if (g_count_allocations.load(std::memory_order_relaxed)) {
        g_allocations.fetch_add(1, std::memory_order_relaxed);
    }
    const std::size_t align_val = static_cast<std::size_t>(alignment);
    const std::size_t effective_align = align_val < sizeof(void*) ? sizeof(void*) : align_val;
    const std::size_t rounded = ((size == 0 ? 1 : size) + effective_align - 1) & ~(effective_align - 1);
    if (void* ptr = std::aligned_alloc(effective_align, rounded)) {
        return ptr;
    }
    std::abort();
}

void* operator new[](std::size_t size, std::align_val_t alignment)
{
    return ::operator new(size, alignment);
}

void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
    if (g_count_allocations.load(std::memory_order_relaxed)) {
        g_allocations.fetch_add(1, std::memory_order_relaxed);
    }
    const std::size_t align_val = static_cast<std::size_t>(alignment);
    const std::size_t effective_align = align_val < sizeof(void*) ? sizeof(void*) : align_val;
    const std::size_t rounded = ((size == 0 ? 1 : size) + effective_align - 1) & ~(effective_align - 1);
    return std::aligned_alloc(effective_align, rounded);
}

void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t& tag) noexcept
{
    return ::operator new(size, alignment, tag);
}

void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, const std::nothrow_t&) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::align_val_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t, std::align_val_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::align_val_t, const std::nothrow_t&) noexcept { std::free(ptr); }
void operator delete[](void* ptr) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, const std::nothrow_t&) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::align_val_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t, std::align_val_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::align_val_t, const std::nothrow_t&) noexcept { std::free(ptr); }

int main()
{
    const auto first = json::parse(R"({"name":"first","payload":[1,2,3]})");
    if (!require(first.has_value(), "failed to parse first document")) {
        return 1;
    }

    const auto second = json::parse(R"({"name":"second","payload":[4,5,6]})");
    if (!require(second.has_value(), "failed to parse second document")) {
        return 1;
    }

    if (!read_string(first.value(), "name", "first")) {
        return 1;
    }
    if (!read_string(second.value(), "name", "second")) {
        return 1;
    }
    if (!external_element_survives_document_move()) {
        return 1;
    }

    constexpr std::string_view json = R"({"jsonrpc":"2.0","id":7,"method":"tools/list","params":{"cursor":"abc"}})";
    constexpr std::size_t warmup_iterations = 16;
    constexpr std::size_t short_window = 8;
    constexpr std::size_t long_window = 32;

    for (std::size_t i = 0; i < warmup_iterations; ++i) {
        auto doc = json::parse(json);
        if (!require(doc.has_value(), "warmup parse failed")) {
            return 1;
        }
    }

    const auto discarded_allocations = take_allocation_count();
    (void)discarded_allocations;
    g_count_allocations.store(true, std::memory_order_relaxed);
    for (std::size_t i = 0; i < short_window; ++i) {
        auto doc = json::parse(json);
        if (!require(doc.has_value(), "short-window parse failed")) {
            g_count_allocations.store(false, std::memory_order_relaxed);
            return 1;
        }
    }
    g_count_allocations.store(false, std::memory_order_relaxed);
    const auto short_allocations = take_allocation_count();

    g_count_allocations.store(true, std::memory_order_relaxed);
    for (std::size_t i = 0; i < long_window; ++i) {
        auto doc = json::parse(json);
        if (!require(doc.has_value(), "measured parse failed")) {
            g_count_allocations.store(false, std::memory_order_relaxed);
            return 1;
        }
    }
    g_count_allocations.store(false, std::memory_order_relaxed);
    const auto long_allocations = take_allocation_count();

    if (!require(long_allocations == short_allocations * (long_window / short_window),
                 "json::parse steady-state allocation count is not constant per parse")) {
        std::cerr << "short_window_allocations=" << short_allocations
                  << ", long_window_allocations=" << long_allocations << '\n';
        return 1;
    }
    if (!require(short_allocations >= short_window,
                 "json::parse stopped allocating its per-document state per parse")) {
        std::cerr << "short_window_allocations=" << short_allocations
                  << ", iterations=" << short_window << '\n';
        return 1;
    }

    std::cout << "T19-DocumentLifetimeAndAllocation PASS\n";
    return 0;
}
