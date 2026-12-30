#  This file is distributed under the BSD 3-Clause License. See LICENSE for details.

load("//tools:regression.bzl", "cc_test")
load("@rules_cc//cc:defs.bzl", "cc_library")
load("//tools:copt_default.bzl", "COPTS")

# Folded into //lhd:compile_salt: a change here changes the compiled graphs.
filegroup(
    name = "sweep_srcs",
    srcs = glob(
        [
            "*.cpp",
            "*.hpp",
        ],
        exclude = [
            "*_smoke.cpp",
            "*_test.cpp",
        ],
    ),
    visibility = ["//visibility:public"],
)

cc_library(
    name = "sweep",
    srcs = glob(
        ["*.cpp"],
        exclude = [
            "*_smoke.cpp",
            "*_test.cpp",
        ],
    ),
    hdrs = glob(["*.hpp"]),
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        "//core",
        "//graph",
        "//pass/synth:affine_amount",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@hhds//hhds:graph",
        "@hlop//hlop",
    ],
)

cc_test(
    name = "sweep_smoke",
    srcs = ["sweep_smoke.cpp"],
    copts = COPTS,
    deps = [
        ":sweep",
        "//graph",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@googletest//:gtest_main",
        "@hhds//hhds:graph",
    ],
)

# The state sweep against simulation: random registers and memories.
cc_test(
    name = "state_test",
    srcs = ["state_test.cpp"],
    copts = COPTS,
    deps = [
        ":sweep",
        "//graph",
        "//pass/specialize:random_graphs_test_lib",
        "@googletest//:gtest_main",
        "@hhds//hhds:graph",
    ],
)
