# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
load("@rules_cc//cc:defs.bzl", "cc_library")
load("//tools:copt_default.bzl", "COPTS")
load("//tools:regression.bzl", "cc_test", "py_test")

package(default_visibility = ["//visibility:public"])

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
)

filegroup(
    name = "rtl",
    srcs = glob(["rtl/*.v"]),
)

# One technology catalog for cuts, direct generators and paired-cell rewrites.
cc_library(
    name = "technology",
    srcs = [
        "match_library.cpp",
        "paired_cells.cpp",
    ],
    hdrs = [
        "match_library.hpp",
        "paired_cells.hpp",
        "truth.hpp",
    ],
    copts = COPTS,
    deps = [
        "//pass/liberty:clock_function",
        "//pass/liberty:liberty_dff",
        "//pass/liberty:liberty_text",
        "//pass/liberty:timing_model",
        "//pass/synth",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@hhds//hhds:graph",
    ],
)

cc_library(
    name = "generator",
    srcs = ["generator.cpp"],
    hdrs = ["generator.hpp"],
    copts = COPTS,
    deps = [
        ":identity",
        ":technology",
        "//core",
        "//graph",
        "//pass/liberty:liberty_dff",
        "//pass/partition:pass_partition",
        "//pass/synth",
        "@hhds//hhds:graph",
    ],
)

cc_library(
    name = "layout",
    hdrs = ["layout.hpp"],
)

cc_library(
    name = "identity",
    hdrs = ["identity.hpp"],
)

exports_files([
    "layout.hpp",
    "match_library_test.cpp",
])

py_test(
    name = "generator_smoke",
    srcs = [
        "compare.py",
        "generator_smoke.py",
    ],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
    imports = ["."],
    legacy_create_init = 0,
)

cc_test(
    name = "identity_smoke",
    srcs = ["identity_smoke.cpp"],
    copts = COPTS,
    deps = [
        ":identity",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "layout_smoke",
    srcs = ["layout_smoke.cpp"],
    copts = COPTS,
    deps = [
        ":layout",
        "@googletest//:gtest_main",
    ],
)

py_test(
    name = "placement_smoke",
    srcs = [
        "compare.py",
        "placement_smoke.py",
    ],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
    imports = ["."],
    legacy_create_init = 0,
)
