# This file is distributed under the BSD 3-Clause License. See LICENSE for details.

load("@rules_cc//cc:defs.bzl", "cc_library")
load("//tools:copt_default.bzl", "COPTS")

exports_files(["tb_abi.hpp", "tb_integer.hpp"])

# The header-only ABI shared by the testbench emitter and runtime.
cc_library(
    name = "tb_abi",
    hdrs = ["tb_abi.hpp"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = ["//core:integer_limits"],
)

cc_library(
    name = "tb_integer",
    hdrs = ["tb_integer.hpp"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = ["//core:sim_values", "@llvm-project//llvm:Support"],
)

cc_library(
    name = "sim_events",
    hdrs = ["sim_events.hpp"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = ["//core:debug_env"],
)

cc_library(
    name = "runtime",
    srcs = ["lhd_sim_llvm_rt.cpp", "sv_initial.cpp", "sv_initial.hpp"],
    copts = COPTS,
    visibility = ["//visibility:public"],
    deps = [
        "//core:debug_env",
        "//core:file_utils",
        "//core:serialization_hdrs",
        "//core:integer_limits",
        "//core:sim_program",
        "//core:sim_values",
        "//core:sim_native_abi",
        "//core:sim_native_rt",
        ":sim_events",
        ":tb_abi",
        ":tb_integer",
        "//sim/dut:descriptor",
        "//sim/observe",
        "@hlop//hlop",
        "@rapidjson",
    ],
)
