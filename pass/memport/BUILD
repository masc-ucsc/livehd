# This file is distributed under the BSD 3-Clause License. See LICENSE for details.

load("//tools:regression.bzl", "cc_test")
load("@rules_cc//cc:defs.bzl", "cc_library")
load("//tools:copt_default.bzl", "COPTS")

filegroup(
    name = "memport_srcs",
    srcs = [
        "memport.cpp",
        "memport.hpp",
    ],
    visibility = ["//lhd:__pkg__"],
)

# The port structure of a clocked Memory: writes of one row become one masked
# port, and a declared port spec (`ports`, `lat`, whole write lanes) is proven
# on the design and given to the netlist, or reported.
cc_library(
    name = "memport",
    srcs = ["memport.cpp"],
    hdrs = ["memport.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        "//core",
        "//graph",
        "//pass/formal",
        "//pass/lec:lec_encode",  # is_assume_kind
        "@abseil-cpp//absl/container:flat_hash_set",
        "@hhds//hhds:graph",
    ],
)

cc_test(
    name = "memport_test",
    srcs = ["memport_test.cpp"],
    copts = COPTS,
    deps = [
        ":memport",
        "//core",
        "//graph",
        "@googletest//:gtest_main",
        "@hhds//hhds:graph",
    ],
)
