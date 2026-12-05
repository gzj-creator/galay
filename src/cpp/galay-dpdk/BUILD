load("@rules_cc//cc:defs.bzl", "cc_library")

package(default_visibility = ["//visibility:public"])

cc_library(
    name = "galay-dpdk",
    srcs = [
        "common/error.cc",
        "core/app.cc",
        "core/eal.cc",
        "core/mempool.cc",
        "core/poll_thread.cc",
        "core/port.cc",
        "core/queue_context.cc",
        "stack/arp_resolver.cc",
        "stack/ipv4_router.cc",
        "tcp/endpoint.cc",
        "tcp/rss.cc",
    ],
    hdrs = glob(
        [
            "common/*.h",
            "core/*.h",
            "stack/*.h",
            "tcp/*.h",
        ],
        exclude = [
            "tcp/async_stream.h",
        ],
    ),
    strip_include_prefix = ".",
    include_prefix = "galay/cpp/galay-dpdk",
    copts = [
        "-std=c++23",
        "-Wall",
        "-Wextra",
        "-I/usr/include/dpdk",
        "-I/usr/include/x86_64-linux-gnu/dpdk",
        "-include",
        "rte_config.h",
    ],
    linkopts = [
        "-lrte_eal",
        "-lrte_ethdev",
        "-lrte_mbuf",
        "-lrte_mempool",
        "-lrte_ring",
        "-lrte_hash",
        "-lrte_net",
        "-lrte_kvargs",
        "-lrte_log",
        "-lrte_telemetry",
    ],
    target_compatible_with = ["@platforms//os:linux"],
    deps = [
        "//src/cpp/galay-arp:galay-arp",
        "//src/cpp/galay-net:galay-net",
        "//src/cpp/galay-tcp:galay-tcp",
        "//src/cpp/galay-udp:galay-udp",
        "//src/cpp/galay-utils:galay-utils",
    ],
)

cc_library(
    name = "galay-dpdk-async",
    hdrs = [
        "tcp/async_stream.h",
    ],
    strip_include_prefix = ".",
    include_prefix = "galay/cpp/galay-dpdk",
    copts = [
        "-std=c++23",
        "-Wall",
        "-Wextra",
        "-I/usr/include/dpdk",
        "-I/usr/include/x86_64-linux-gnu/dpdk",
        "-include",
        "rte_config.h",
    ],
    target_compatible_with = ["@platforms//os:linux"],
    deps = [
        ":galay-dpdk",
        "//src/cpp/galay-kernel:galay-kernel",
        "//thirdparty/concurrentqueue:concurrentqueue",
    ],
)
