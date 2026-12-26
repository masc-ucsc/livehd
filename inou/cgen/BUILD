# This file is distributed under the BSD 3-Clause License. See LICENSE for details.

load("//tools:regression.bzl", "cc_test", "sh_test")
load("@rules_cc//cc:defs.bzl", "cc_binary", "cc_library")

load("//tools:copt_default.bzl", "COPTS")

cc_library(
    name = "inou_cgen",
    srcs = ["cgen_verilog.cpp", "cgen_verilog_pads.cpp", "cgen_verilog_structural.cpp", "inou_cgen.cpp"],
    hdrs = ["cgen_verilog.hpp", "inou_cgen.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        "//core",
        "//core:file_name",
        "//core:file_utils",
        "//core:sim_program",
        "//graph",
        "//pass/common:pass",
        "//pass/specialize",
    ],
    alwayslink = True,
)

# A cgen Memory becomes `<wrapper instance>.data` when its Verilog is read
# back. Two same-shaped uninitialized memories pin the reversible instance
# provenance used by native LEC to retain exact state correspondence.
sh_test(
    name = "cgen_memory_state_roundtrip",
    size = "large",
    srcs = ["tests/memory_state_roundtrip_test.sh"],
    data = [
        "tests/memory_state_roundtrip.sv",
        "tests/memory_whole_state_roundtrip.prp",
        "tests/memory_whole_state_roundtrip.sv",
        "//lhd",
    ],
)

sh_test(
    name = "cgen_release_pair",
    size = "small",
    srcs = ["tests/release_pair_test.sh"],
    data = [
        "tests/release_pair.prp",
        "tests/release_pair_ref.v",
        "//lhd",
    ],
)

filegroup(
    name = "memory_generator_srcs",
    srcs = ["cgen_verilog.cpp", "cgen_verilog.hpp", "cgen_verilog_pads.cpp", "cgen_verilog_structural.cpp", "inou_cgen.cpp"],
    visibility = ["//visibility:public"],
)

cc_test(
    name = "cgen_verilog_test",
    srcs = ["cgen_verilog_test.cpp"],
    copts = COPTS,
    deps = [
        ":inou_cgen",
        "//graph",
        "//pass/common:pass",
        "@googletest//:gtest_main",
        "@hhds//hhds:graph",
    ],
)

sh_test(
    name = "structural_verilog",
    size = "small",
    srcs = ["tests/structural_verilog.sh"],
    args = ["$(location :cgen_verilog_test)", "$(location //lhd:lhd)"],
    data = [":cgen_verilog_test", "//lhd:lhd"],
)

sh_test(
    name = "variadic_eq",
    size = "small",
    srcs = ["tests/variadic_eq.sh"],
    args = [
        "$(location :cgen_verilog_test)",
        "$(location //lhd:lhd)",
        "$(location tests/variadic_eq_ref.v)",
        "$(location //tools:native_sim.py)",
    ],
    data = [
        ":cgen_verilog_test",
        "tests/variadic_eq_ref.v",
        "//lhd:lhd",
        "//tools:native_sim.py",
    ],
)
