#include "../ring_prelude.h"

import galay.dpdk;
#include "../udp_echo.h"

int main() {
    galay::dpdk::example::ManualEcho handler;
    return galay::dpdk::example::run_udp_echo(handler);
}
