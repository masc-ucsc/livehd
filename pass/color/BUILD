# This file is distributed under the BSD 3-Clause License. See LICENSE for details.

load("//tools:regression.bzl", "cc_test")
load("@rules_cc//cc:defs.bzl", "cc_library")
load("//tools:copt_default.bzl", "COPTS")

cc_library(
    name = "pass_color",
    srcs = glob(
        ["*.cpp"],
        exclude = [
            "*test*.cpp",
            "floorplan_color.cpp",
        ],
    ),
    hdrs = glob(
        ["*.hpp"],
        exclude = ["floorplan_color.hpp"],
    ),
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        "//core",
        "//graph",
        "//pass/liberty:liberty_dff",
        # Virtual flattening: the synth algorithms color the FLAT view of the
        # hierarchy so a region can cross module boundaries.
        "//pass/partition:flatten",
        "//pass/common:pass",
        "//pass/synth:affine_amount",
        "//pass/synth:memory_policy",
        "//third_party/viecut",
        "@rapidjson",
    ],
    alwayslink = True,  # static Pass_plugin registration
)

filegroup(
    name = "floorplan_color_srcs",
    srcs = [
        "floorplan_color.cpp",
        "floorplan_color.hpp",
    ],
    visibility = ["//visibility:public"],
)

cc_library(
    name = "floorplan_color",
    srcs = ["floorplan_color.cpp"],
    hdrs = ["floorplan_color.hpp"],
    copts = COPTS,
    visibility = ["//visibility:public"],
)

cc_test(
    name = "floorplan_color_test",
    srcs = ["floorplan_color_test.cpp"],
    copts = COPTS,
    deps = [
        ":floorplan_color",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "shared_definitions_test",
    srcs = ["shared_definitions_test.cpp"],
    copts = COPTS,
    deps = [
        ":pass_color",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "color_test",
    srcs = [
        "color_acyclic_test.cpp",
        "color_cgen_test.cpp",
        "color_flat_test.cpp",
        "color_mincut_test.cpp",
        "color_path_test.cpp",
        "color_synth_test.cpp",
    ],
    copts = COPTS,
    deps = [
        ":pass_color",
        "//core",
        "//graph",
        "@googletest//:gtest_main",
    ],
)
