load("@rules_cc//cc:defs.bzl", "cc_library")

package(default_visibility = ["//visibility:public"])

cc_library(
    name = "concurrentqueue",
    hdrs = glob(["moodycamel/*.h"]),
    strip_include_prefix = ".",
    include_prefix = "galay/thirdparty/concurrentqueue",
)
