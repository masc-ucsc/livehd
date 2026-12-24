# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
load("@rules_cc//cc:defs.bzl", "cc_library")
load("//tools:copt_default.bzl", "COPTS")
load("//tools:regression.bzl", "cc_test")

# The AND/XOR graph BSYN restructures before mapping. No mapping or ABC dependency.
genrule(
    name = "xag_salt",
    srcs = glob(["*.cpp", "*.hpp"], exclude = ["xag_salt.hpp", "*_test.cpp"]),
    outs = ["xag_salt.hpp"],
    visibility = ["//visibility:public"],
    cmd = "h=$$(cat $(SRCS) | (shasum -a 256 2>/dev/null || sha256sum) | cut -c1-16); " +
          "printf '#pragma once\n#include <cstdint>\n" +
          "namespace livehd::xag { inline constexpr uint64_t kXagSrcSalt = 0x%sULL; }\n' \"$$h\" > $@",
)

# The graph, its cuts and truth tables, and the associative/mux balances. No solver.
cc_library(
    name = "xag",
    srcs = ["and_table.cpp", "budget.cpp", "decomposition.cpp", "sop_factor.cpp", "truth_table.cpp", "xag.cpp", "xag_balance.cpp"],
    hdrs = ["and_table.hpp", "budget.hpp", "decomposition.hpp", "sop_factor.hpp", "truth_table.hpp", "xag.hpp", "xag_balance.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
)

# Import of a blasted region with its registers, and the optimizations that keep its boundary.
cc_library(
    name = "region",
    srcs = [
        "and_rewrite.cpp",
        "live_logic.cpp",
        "region_import.cpp",
        "residual.cpp",
        "xag_cleanup.cpp",
        "xag_lnet.cpp",
        "xag_satsweep.cpp",
        "xag_sweep.cpp",
    ],
    hdrs = [
        "and_rewrite.hpp",
        "live_logic.hpp",
        "region_import.hpp",
        "residual.hpp",
        "xag_cleanup.hpp",
        "xag_lnet.hpp",
        "xag_satsweep.hpp",
        "xag_sweep.hpp",
    ],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":xag",
        "//pass/synth",
        "//pass/synth:lnet",
        "@cvc5//:sat_solver",
    ],
)

cc_test(
    name = "xag_test",
    srcs = [
        "and_table_test.cpp",
        "budget_test.cpp",
        "decomposition_test.cpp",
        "sop_factor_test.cpp",
        "xag_balance_test.cpp",
        "xag_test.cpp",
    ],
    copts = COPTS,
    deps = [":xag", "@googletest//:gtest_main"],
)

cc_test(
    name = "region_test",
    srcs = [
        "and_rewrite_test.cpp",
        "live_logic_test.cpp",
        "region_import_test.cpp",
        "residual_test.cpp",
        "xag_cleanup_test.cpp",
        "xag_lnet_test.cpp",
        "xag_satsweep_test.cpp",
        "xag_sweep_test.cpp",
    ],
    copts = COPTS,
    deps = [
        ":region",
        ":xag",
        "//core",
        "//pass/synth",
        "//pass/synth:lnet",
        "@googletest//:gtest_main",
    ],
)
