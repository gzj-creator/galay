load("@rules_cc//cc:defs.bzl", "cc_library")

package(default_visibility = ["//visibility:public"])

cc_library(
    name = "galay-rpc",
    srcs = glob(["**/*.cc"]),
    # RPC headers include sibling kernel and utils headers by relative path.
    hdrs = glob([
        "**/*.h",
        "**/*.hpp",
        "**/*.inl",
    ]) + [
        "//src/cpp/galay-kernel:headers",
        "//src/cpp/galay-utils:headers",
    ],
    strip_include_prefix = "/src/cpp",
    include_prefix = "galay/cpp",
    copts = ["-std=c++23"],
    deps = [
        "//src/cpp/galay-kernel:galay-kernel",
        "//src/cpp/galay-utils:galay-utils",
        "@serde//:serde",
    ],
)
