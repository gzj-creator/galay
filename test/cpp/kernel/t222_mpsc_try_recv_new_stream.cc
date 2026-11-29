/**
 * @file t222_mpsc_try_recv_new_stream.cc
 * @brief try_recv() 在上一次取到值、配额未用完时，仍须接入新激活的 producer 流。
 */

#include <galay/cpp/galay-kernel/concurrency/mpsc/unbounded_channel.h>

#include <iostream>
#include <latch>
#include <string>
#include <thread>

namespace {

// Stream A yields one value (quota counter becomes 1), then a second live
// thread activates stream B. The next try_recv() must return B's value.
// Producers stay alive so B cannot reuse A's thread-local stream.
bool new_stream_after_partial_quota()
{
    galay::mpsc::UnboundedChannel<int> channel;
    std::latch firstSent(1);
    std::latch secondSent(1);
    std::latch release(1);
    bool firstOk = false;
    bool secondOk = false;
    std::thread first([&] {
        firstOk = channel.send(1);
        firstSent.count_down();
        release.wait();
    });
    firstSent.wait();
    auto value1 = channel.try_recv();
    std::thread second([&] {
        secondOk = channel.send(2);
        secondSent.count_down();
        release.wait();
    });
    secondSent.wait();
    auto value2 = channel.try_recv();
    release.count_down();
    first.join();
    second.join();
    std::cout << "new_stream_after_partial_quota second="
              << (value2 ? std::to_string(*value2) : std::string("empty")) << std::endl;
    return firstOk && secondOk && value1 && *value1 == 1 && value2 && *value2 == 2;
}

} // namespace

int main()
{
    if (!new_stream_after_partial_quota()) {
        std::cerr << "MPSC try_recv new stream pickup FAIL" << std::endl;
        return 1;
    }
    std::cout << "MPSC try_recv new stream pickup PASS" << std::endl;
}
