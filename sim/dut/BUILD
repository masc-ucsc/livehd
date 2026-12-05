# This file is distributed under the BSD 3-Clause License. See LICENSE for details.

load("//tools:regression.bzl", "cc_test")
load("@rules_cc//cc:defs.bzl", "cc_library")
load("//tools:copt_default.bzl", "COPTS")

cc_library(
    name = "descriptor",
    srcs = ["descriptor.cpp"],
    hdrs = ["descriptor.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = ["//core:file_name", "//core:file_utils", "//core:sim_native_abi", "@rapidjson"],
)

cc_test(
    name = "descriptor_test",
    srcs = ["descriptor_test.cpp"],
    copts = COPTS,
    deps = [":descriptor", "@googletest//:gtest_main"],
)

cc_library(
    name = "dut",
    srcs = ["lnast_sim.cpp"],
    hdrs = ["lnast_sim.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":descriptor",
        "//core",
        "//core:file_name",
        "//graph",
        "//lnast",
        "//pass/lg2lnast:pass_lg2lnast",
        "//pass/lnast_llvm",
        "//upass/aeg:upass_aeg",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@abseil-cpp//absl/strings",
    ],
)

# Root selection, pruning, scheduling and the shared emitter all shape a saved sim artifact.
filegroup(
    name = "artifact_srcs",
    srcs = [
        "descriptor.cpp",
        "descriptor.hpp",
        "lnast_sim.cpp",
        "lnast_sim.hpp",
        "//pass/lg2lnast:pass_lg2lnast",
        "//pass/lnast_llvm:cgen_salt",
    ],
    visibility = ["//lhd:__pkg__"],
)

filegroup(
    name = "descriptor_schema_srcs",
    srcs = ["descriptor.cpp", "descriptor.hpp"],
    visibility = ["//sim/tb_llvm:__pkg__"],
)
