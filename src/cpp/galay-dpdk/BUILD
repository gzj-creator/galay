load("@rules_cc//cc:defs.bzl", "cc_library")

package(default_visibility = ["//visibility:public"])

cc_library(
    name = "galay-dpdk",
    srcs = glob(["protocol/*.cc"]),
    hdrs = glob(["protocol/*.h"]) + ["common/binary.h", "common/checksum.h"],
    strip_include_prefix = ".",
    include_prefix = "galay/cpp/galay-dpdk",
    copts = ["-std=c++23"],
)
