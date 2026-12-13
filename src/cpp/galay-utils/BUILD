load("@rules_cc//cc:defs.bzl", "cc_library")

package(default_visibility = ["//visibility:public"])

filegroup(
    name = "headers",
    srcs = glob([
        "**/*.hpp",
        "**/*.inl",
    ]),
    visibility = ["//src/cpp/galay-rpc:__pkg__"],
)

cc_library(
    name = "galay-utils",
    srcs = [
        "system/cpu.cc",
        "system/rdtsc.cc",
    ],
    hdrs = [":headers"],
    strip_include_prefix = ".",
    include_prefix = "galay/cpp/galay-utils",
    copts = ["-std=c++23"],
)
