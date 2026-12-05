# This file is distributed under the BSD 3-Clause License. See LICENSE for details.

load("@rules_cc//cc:defs.bzl", "cc_library")
load("//tools:copt_default.bzl", "COPTS")

cc_library(
    name = "observe",
    srcs = ["lhd_sim_observe.cpp"],
    hdrs = ["lhd_sim_observe.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//sim/runtime:__pkg__"],
    deps = ["@rapidjson"],
)
