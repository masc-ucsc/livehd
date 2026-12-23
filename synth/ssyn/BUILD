# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
load("@rules_cc//cc:defs.bzl", "cc_library")
load("//tools:copt_default.bzl", "COPTS")
load("//tools:regression.bzl", "cc_test")

filegroup(
    name = "sources",
    srcs = glob(
        [
            "*.cpp",
            "*.hpp",
        ],
        exclude = [
            "*_test.cpp",
            "*_smoke.cpp",
        ],
    ),
    visibility = ["//lhd:__pkg__"],
)

cc_library(
    name = "ssyn",
    srcs = glob(
        ["*.cpp"],
        exclude = [
            "*_test.cpp",
            "*_smoke.cpp",
        ],
    ),
    hdrs = glob(["*.hpp"]),
    copts = COPTS,
    visibility = ["//visibility:public"],
    deps = [
        "//core",
        "//graph",
        "//pass/synth",
        "//pass/timing:bind_graph",
        "//pass/timing:fast_timing",
        "//pass/timing:timing_report",
        "//pass/timing:virtual_tree",
        "//pass/tmap:design_fanout",
        "//pass/tmap:mapper",
        "//pass/tmap:paired_cells",
        "//synth/ware:identity",
        "@cvc5//:sat_solver",
        "@hhds//hhds:graph",
    ],
)

cc_test(
    name = "solve_test",
    srcs = ["solve_test.cpp"],
    copts = COPTS,
    data = ["//tech/lhdfake2n:base"],
    deps = [
        ":ssyn",
        "//graph",
        "//pass/synth",
        "//pass/tmap:mapper",
        "@googletest//:gtest_main",
    ],
)
