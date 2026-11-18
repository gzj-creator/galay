#include <galay/cpp/galay-dpdk/core/eal.h>
#include <galay/cpp/galay-dpdk/core/poll_loop.h>
#include <galay/cpp/galay-dpdk/protocol/udp.h>
#include "../udp_echo.h"

int main() {
    galay::dpdk::example::ManualEcho handler;
    return galay::dpdk::example::run_udp_echo(handler);
}
