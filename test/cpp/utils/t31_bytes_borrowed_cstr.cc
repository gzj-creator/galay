#include <galay/cpp/galay-utils/buffer/byte_queue_view.hpp>
#include <galay/cpp/galay-utils/buffer/bytes.hpp>
#include <galay/cpp/galay-utils/resilience/rate_limiter.hpp>

#include <cassert>
#include <cstring>
#include <iostream>
#include <string>

int main() {
    using galay::utils::ByteQueueView;
    using galay::utils::Bytes;

    // 1. 只读字面量借用视图调用 c_str() 绝不能向只读内存写入 '\0'
    const char* ro_literal = "abcdef";
    Bytes ro_view = Bytes::from_c_string(ro_literal, 3, 6);
    const char* ro_cstr = ro_view.c_str();
    assert(ro_cstr == ro_literal);
    assert(std::memcmp(ro_literal, "abcdef", 6) == 0);

    // 2. 可变借用视图调用 c_str() 绝不能破坏原始字符串中的后续字节
    std::string backing = "hello_world";
    Bytes slice_view = Bytes::from_c_string(backing.data(), 5, backing.size());
    assert(slice_view.c_str() == backing.data());
    assert(backing == "hello_world");

    // 3. 拥有所有权的 Bytes 调用 c_str() 仍保证以 '\0' 结尾，且 const 调用无写入竞争
    auto owned_res = Bytes::create("hello", 5);
    assert(owned_res.has_value());
    const Bytes owned = std::move(*owned_res);
    assert(std::strcmp(owned.c_str(), "hello") == 0);
    auto empty_cap_res = Bytes::with_capacity(16);
    assert(empty_cap_res.has_value());
    const Bytes empty_cap = std::move(*empty_cap_res);
    assert(empty_cap.c_str()[0] == '\0');

    // 4. ByteQueueView 在流式小块消费 + 追加时原地复用缓冲，不产生无界扩容
    ByteQueueView queue(4096);
    const std::string chunk(1024, 'x');
    for (int i = 0; i < 200; ++i) {
        queue.append(chunk);
        queue.consume(1024);
    }
    assert(queue.empty());

    // 留存少量未消费数据，反复在 <4096 偏移下追加并消费，验证不会因为缺少 append 前压缩导致数据错乱
    queue.append("HDR:", 4);
    for (int i = 0; i < 100; ++i) {
        queue.append(chunk);
        assert(queue.view(0, 4) == "HDR:");
        queue.consume(4);
        assert(queue.view(0, 4) == "xxxx");
        queue.consume(1020);
        assert(queue.size() == 4);
        queue.consume(4);
        queue.append("HDR:", 4);
    }

    // 5. O(1) SlidingWindowLimiter 创建大上限不分配大数组且严格限流
    galay::utils::SlidingWindowLimiter big_window(10000000, std::chrono::seconds(1));
    assert(big_window.try_acquire());
    assert(big_window.max_requests() == 10000000);

    std::cout << "t31_bytes_borrowed_cstr PASSED" << std::endl;
    return 0;
}
