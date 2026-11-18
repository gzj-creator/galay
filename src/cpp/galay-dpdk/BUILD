load("@rules_cc//cc:defs.bzl", "cc_library")

package(default_visibility = ["//visibility:public"])

cc_library(
    name = "galay-dpdk",
    srcs = glob(["protocol/*.cc"]) + ["stack/arp.cc", "stack/icmp.cc"],
    hdrs = glob(["protocol/*.h"]) + ["common/binary.h", "common/checksum.h", "stack/arp.h", "stack/icmp.h"],
    strip_include_prefix = ".",
    include_prefix = "galay/cpp/galay-dpdk",
    copts = ["-std=c++23"],
)
