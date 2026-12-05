# This file is distributed under the BSD 3-Clause License. See LICENSE for details.

load("//tools:regression.bzl", "cc_test")
load("@rules_cc//cc:defs.bzl", "cc_library")
load("//tools:copt_default.bzl", "COPTS")

# The profile-guided sim tuner's model (sim_profile.md §5-§8): the JSONL tune
# store, the workdir lock and CoW retention (lhd_tune), and the pure sim policy
# (lhd_sim_tune). Its own small library so lhd_sim_tune_test pins the policy
# without linking the engine, and deliberately OUTSIDE :compile_salt -- no tune
# change can touch a cached LNAST/LGraph, so none may cold-start a compile scope.
cc_library(
    name = "lhd_tune",
    srcs = [
        "lhd_sim_tune.cpp",
        "lhd_tune.cpp",
    ],
    hdrs = [
        "lhd_sim_tune.hpp",
        "lhd_tune.hpp",
        "sim_tune_vector.hpp",
    ],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        "//core:file_utils",
        "//core:option_text",
        "//core:serialization_hdrs",
        "@rapidjson",
    ],
)

cc_test(
    name = "lhd_sim_tune_test",
    srcs = ["lhd_sim_tune_test.cpp"],
    copts = COPTS,
    deps = [
        ":lhd_tune",
        "@googletest//:gtest_main",
    ],
)

cc_library(
    name = "driver",
    srcs = ["lhd_sim_fuzz.cpp", "run.cpp"],
    hdrs = ["lhd_sim_fuzz.hpp", "run.hpp", "sim_driver_error.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//lhd:__pkg__"],
    deps = [
        "//core:file_utils",
        "//core:option_text",
        "//sim/dut:descriptor",
        "//sim/runtime:tb_abi",
        "@rapidjson",
    ],
)
