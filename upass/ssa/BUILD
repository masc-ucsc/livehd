# This file is distributed under the BSD 3-Clause License. See LICENSE for details.

load("//tools:regression.bzl", "cc_test")
load("@rules_cc//cc:defs.bzl", "cc_library")
load("//tools:copt_default.bzl", "COPTS")

cc_library(
    name = "upass_ssa",
    srcs = [
        "program_order.cpp",
        "upass_ssa.cpp",
    ],
    hdrs = [
        "program_order.hpp",
        "upass_ssa.hpp",
    ],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        "//core",
        "//lnast",
        "//upass/core:array_dim_hdr",
        "//upass/core:io_port_rules_hdr",
        "//upass/core:range_bits_hdr",
        "//upass/core:ssa_demote_hdr",
        "@abseil-cpp//absl/container:btree",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@abseil-cpp//absl/strings",
    ],
)

cc_test(
    name = "upass_ssa_test",
    srcs = ["upass_ssa_test.cpp"],
    copts = COPTS,
    deps = [
        ":upass_ssa",
        "//lnast",
        "@googletest//:gtest_main",
    ],
)
