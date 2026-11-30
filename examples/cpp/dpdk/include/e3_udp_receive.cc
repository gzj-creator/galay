#include <galay/cpp/galay-dpdk/core/app.h>
#include <galay/cpp/galay-dpdk/stack/udp_receiver.h>

#include <arpa/inet.h>
#include <charconv>
#include <cinttypes>
#include <cstdio>
#include <string_view>

#include "../udp_receive.h"

int main(int argc, char** argv) { return galay::dpdk::example::run_udp_receiver(argc, argv); }
