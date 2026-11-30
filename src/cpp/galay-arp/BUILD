load("@rules_cc//cc:defs.bzl", "cc_library")

package(default_visibility = ["//visibility:public"])

cc_library(
    name = "galay-arp",
    srcs = ["protocol/arp.cc"],
    hdrs = ["protocol/arp.h"],
    strip_include_prefix = ".",
    include_prefix = "galay/cpp/galay-arp",
    copts = ["-std=c++23"],
    deps = ["//src/cpp/galay-net:galay-net"],
)
