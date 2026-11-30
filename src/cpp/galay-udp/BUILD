load("@rules_cc//cc:defs.bzl", "cc_library")

package(default_visibility = ["//visibility:public"])

cc_library(
    name = "galay-udp",
    srcs = ["protocol/udp.cc"],
    hdrs = ["protocol/udp.h"],
    strip_include_prefix = ".",
    include_prefix = "galay/cpp/galay-udp",
    copts = ["-std=c++23"],
    deps = ["//src/cpp/galay-net:galay-net"],
)
