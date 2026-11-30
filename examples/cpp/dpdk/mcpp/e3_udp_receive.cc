#include <arpa/inet.h>
#include <array>
#include <charconv>
#include <cinttypes>
#include <concepts>
#include <cstddef>
#include <cstdio>
#include <expected>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

import galay.net;
import galay.dpdk;

#include "../udp_receive.h"

int main(int argc, char** argv) { return galay::dpdk::example::run_udp_receiver(argc, argv); }
