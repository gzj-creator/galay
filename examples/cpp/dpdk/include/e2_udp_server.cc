#include <galay/cpp/galay-dpdk/core/eal.h>
#include <galay/cpp/galay-dpdk/core/poll_loop.h>
#include <galay/cpp/galay-dpdk/stack/ipv4_router.h>
#include "../udp_server.h"

int main() { return galay::dpdk::example::run_udp_server(); }
