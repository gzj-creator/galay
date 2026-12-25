#include <galay/cpp/galay-kernel/core/timer_scheduler.h>

#include <cassert>
#include <chrono>
#include <thread>

using namespace std::chrono_literals;

int main()
{
    galay::kernel::detail::TimerWakeSemaphore wake;

    assert(!wake.wait_until(std::chrono::steady_clock::now() + 1ms));
    // An expired wait or a skipped wait can leave a signal pending when a producer
    // submits another timer and a stop request arrives.
    wake.signal();
    wake.signal();
    wake.signal();
    assert(wake.wait_until(std::chrono::steady_clock::now() + 1s));
    assert(!wake.wait_until(std::chrono::steady_clock::now() + 1ms));

    for (int round = 0; round < 32; ++round) {
        std::thread producer([&] { wake.signal(); });
        wake.wait();
        producer.join();
        assert(!wake.wait_until(std::chrono::steady_clock::now() + 1ms));
    }
}
