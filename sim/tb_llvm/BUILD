# This file is distributed under the BSD 3-Clause License. See LICENSE for details.

load("//tools:regression.bzl", "cc_test")
load("@rules_cc//cc:defs.bzl", "cc_library")
load("//tools:copt_default.bzl", "COPTS")

# Support for emitting native testbench objects.
cc_library(
    name = "module",
    srcs = ["sim_tb_module.cpp"],
    hdrs = ["sim_tb_module.hpp"],
    copts = COPTS,
    includes = ["."],
    deps = [
        "//core:file_utils",
        "//core:sim_llvm_object",
        "//core:sim_llvm_target",
        "//sim/runtime:sim_events",
        "//sim/dut:descriptor",
        "@llvm-project//llvm:Core",
        "@llvm-project//llvm:Passes",
        "@llvm-project//llvm:Support",
    ] + select({
        "@platforms//cpu:aarch64": [
            "@llvm-project//llvm:AArch64AsmParser",
            "@llvm-project//llvm:AArch64CodeGen",
        ],
        "@platforms//cpu:x86_64": [
            "@llvm-project//llvm:X86AsmParser",
            "@llvm-project//llvm:X86CodeGen",
        ],
        "//conditions:default": [
            "@llvm-project//llvm:AllTargetsAsmParsers",
            "@llvm-project//llvm:AllTargetsCodeGens",
        ],
    }),
)

cc_library(
    name = "elaborated",
    srcs = ["elaborated.cpp"],
    hdrs = ["elaborated.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//lhd:__pkg__"],
    deps = [
        ":module",
        "//core:file_utils",
        "//core:serialization_hdrs",
        "//core:sim_native_abi",
        "//lnast",
        "//sim/dut:descriptor",
        "//sim/runtime:tb_abi",
        "//sim/runtime:tb_integer",
        "//upass/bitwidth:integer_transfer",
        "//upass/bitwidth:test_ranges",
        "//upass/core:array_dim_hdr",
        "//upass/core:lnast_ranges",
        "@rapidjson",
    ],
)

genrule(
    name = "elaborated_salt",
    srcs = [
        "elaborated.cpp",
        "elaborated.hpp",
        "sim_tb_module.cpp",
        "sim_tb_module.hpp",
        "//:MODULE.bazel",
        "//core:integer_limits.hpp",
        "//core:sim_llvm_object.hpp",
        "//core:sim_llvm_target.hpp",
        "//sim/dut:descriptor_schema_srcs",
        "//sim/runtime:tb_abi.hpp",
        "//sim/runtime:tb_integer.hpp",
        "//upass/bitwidth:integer_transfer.hpp",
        "//upass/bitwidth:test_range_sources",
        "//upass/core:array_dim.hpp",
        "//upass/core:lnast_ranges.hpp",
        "//upass/core:range_bits.hpp",
    ],
    outs = ["elaborated_salt.hpp"],
    visibility = ["//lhd:__pkg__"],
    cmd = "h=$$(cat $(SRCS) | (shasum -a 256 2>/dev/null || sha256sum) | cut -c1-16); " +
          "printf '#pragma once\n#include <cstdint>\nnamespace livehd::sim::tb_llvm { inline constexpr uint64_t kSourceSalt = 0x%sULL; }\n' \"$$h\" > $@",
)

cc_test(
    name = "elaborated_test",
    srcs = ["elaborated_test.cpp"],
    copts = COPTS,
    deps = [
        ":elaborated",
        ":module",
        "//core:sim_native_rt",
        "//sim/runtime:tb_abi",
        "//upass/attributes:upass_attributes",
        "//upass/bitwidth:upass_bitwidth",
        "//upass/constprop:upass_constprop",
        "//upass/runner:upass_runner",
        "//upass/typecheck:upass_typecheck",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "frontend_smoke",
    srcs = ["frontend_smoke.cpp"],
    copts = COPTS,
    data = ["//lhd:lhd_simrt"],
    deps = [
        ":elaborated",
        "//core",
        "//core:file_utils",
        "//graph",
        "//inou/prp:inou_prp",
        "//pass/common:pass",
        "//pass/upass:pass_upass",
        "//sim/dut",
        "@googletest//:gtest_main",
    ],
)
