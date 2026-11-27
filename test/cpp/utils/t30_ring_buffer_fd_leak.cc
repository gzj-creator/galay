#include <galay/cpp/galay-utils/buffer/ring_buffer.hpp>

#include <cassert>
#include <cstddef>
#include <filesystem>
#include <iostream>
#include <string_view>
#include <type_traits>
#include <vector>

namespace {

size_t count_open_fds() {
#if defined(__APPLE__)
    const char* fd_dir = "/dev/fd";
#elif defined(__linux__)
    const char* fd_dir = "/proc/self/fd";
#else
    return 0;
#endif
    size_t count = 0;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(fd_dir, ec)) {
        (void)entry;
        ++count;
    }
    return count;
}

} // namespace

int main() {
    using galay::utils::RingBuffer;
    using galay::utils::RingBufferBackendStrategy;

    // 默认策略必须为 Vector，消除默认构造的 mmap/fd 开销与 variant 分派
    RingBuffer default_sized(1024);
    static_assert(std::is_same_v<decltype(default_sized),
                                 RingBuffer<RingBufferBackendStrategy::Vector, std::dynamic_extent>>);
    assert(default_sized.capacity() == 1024);

    RingBuffer default_fixed;
    static_assert(std::is_same_v<decltype(default_fixed),
                                 RingBuffer<RingBufferBackendStrategy::Vector, 4096>>);
    assert(default_fixed.capacity() == 4096);

#if defined(__APPLE__) || defined(__linux__)
    // 连续持有 200 个显式 Mmap RingBuffer，验证创建后立即关闭 shm fd、无 fd 泄漏且双映射仍正常工作
    const size_t baseline_fds = count_open_fds();
    std::vector<RingBuffer<RingBufferBackendStrategy::Mmap, std::dynamic_extent>> rings;
    rings.reserve(200);
    for (int i = 0; i < 200; ++i) {
        rings.emplace_back(4096);
    }
    const size_t after_fds = count_open_fds();
    assert(after_fds <= baseline_fds + 4);

    // 验证关闭 fd 后双映射环形环绕读写依然完整有效
    auto& ring = rings.back();
    const size_t cap = ring.capacity();
    std::vector<char> fill(cap - 8, 'M');
    assert(ring.try_write_batch(fill.data(), fill.size()) == fill.size());
    ring.consume(cap - 16);
    assert(ring.try_write_batch("0123456789ABCDEF", 16) == 16);
    std::array<std::span<const std::byte>, 2> spans{};
    assert(ring.read_spans(spans) == 1);
    assert(spans[0].size() == 24);
    assert(std::string_view(reinterpret_cast<const char*>(spans[0].data()) + 8, 16) ==
           "0123456789ABCDEF");
#endif

    std::cout << "t30_ring_buffer_fd_leak PASSED" << std::endl;
    return 0;
}
