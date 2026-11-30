load("@rules_cc//cc:defs.bzl", "cc_library")

package(default_visibility = ["//visibility:public"])

cc_library(
    name = "galay-tcp",
    srcs = glob(["protocol/*.cc", "stack/*.cc"]),
    hdrs = glob(["protocol/*.h", "stack/*.h"]),
    strip_include_prefix = ".",
    include_prefix = "galay/cpp/galay-tcp",
    copts = ["-std=c++23"],
    deps = ["//src/cpp/galay-net:galay-net"],
)
