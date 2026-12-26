# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
# buildifier: disable=load
load("//tools:regression.bzl", "cc_test")
load("@rules_cc//cc:defs.bzl", "cc_library")
load("//tools:copt_default.bzl", "COPTS")

exports_files(["lnast_ranges.hpp", "range_bits.hpp"])
exports_files(["array_dim.hpp"], visibility = ["//sim/tb_llvm:__pkg__"])

# Header-only: the ONE reader of an LNAST array type's `[N]` dim text (see
# array_dim.hpp). Split out like range_bits_hdr so lnast.tolg -- which does not
# link the upass/core plugin -- can share it instead of re-deriving the rule.
cc_library(
    name = "array_dim_hdr",
    hdrs = ["array_dim.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        "//lnast",
        "@hlop//hlop:hlop",
    ],
)

# Header-only: THE attribute-name vocabulary (battr.hpp). Split out like
# array_dim_hdr/range_bits_hdr so the Pyrope front end -- which does not link
# the upass/core plugin -- can share the one list instead of hand-copying it.
# That copy existed in Prp2lnast::reject_common_mistakes_attr_name and had
# drifted apart in both directions; this target is what makes the single
# source of truth enforceable by the compiler rather than by a comment.
cc_library(
    name = "battr_hdr",
    hdrs = ["battr.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
)

cc_library(
    name = "upass",
    srcs = glob(
        ["*.cpp"],
        exclude = ["*test*.cpp"],
    ),
    hdrs = glob(["*.hpp"]),
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":array_dim_hdr",
        ":battr_hdr",
        ":range_bits_hdr",
        "//core",
        "//lnast",
    ],
    alwayslink = True,
)

# Header-only: the loop-index port marker a lifted loop body carries in its
# bw_meta (loop_index_ports.hpp). Shared by the roll planner (upass/runner) and
# lnast.tolg, which does not link the upass/core plugin.
cc_library(
    name = "loop_index_ports_hdr",
    hdrs = ["loop_index_ports.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        "//lnast",
        "@abseil-cpp//absl/strings",
    ],
)

cc_library(
    name = "singleton_range_hdr",
    hdrs = ["singleton_range.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        "//lnast",
        "@abseil-cpp//absl/strings",
    ],
)

# Header-only: canonical (max,min)-from-bits reconstruction. Depends only on
# hlop so lightweight consumers (e.g. the wrap_sat_hdr header) can pull it in
# without linking the full upass/core plugin.
cc_library(
    name = "range_bits_hdr",
    hdrs = ["range_bits.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = ["//core:integer_limits", "@hlop//hlop:hlop"],
)

cc_library(
    name = "lnast_ranges",
    hdrs = ["lnast_ranges.hpp"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [":range_bits_hdr", "//lnast"],
)

# Header-only: the unused comb-input-default prologue (default_prologue.hpp)
# shared by upass.tolg (a comb's own module) and the runner's comb inliner (a
# call that provides the argument), which must drop the same statements.
cc_library(
    name = "default_prologue_hdr",
    hdrs = ["default_prologue.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        "//lnast",
        "@abseil-cpp//absl/container:flat_hash_set",
    ],
)

# Header-only: the call-binding rules for a callee's declared inputs
# (clock/reset candidates, declared defaults), shared by the runner's comb
# inliner and lnast.tolg's Sub wiring so both callee kinds agree.
cc_library(
    name = "io_port_rules_hdr",
    hdrs = ["io_port_rules.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        "//lnast",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@hlop//hlop:hlop",
    ],
)

# Header-only: the private-SSA-version demotion (ssa_demote.hpp) shared by
# upass.ssa and the runner's loop roller, which must rename by the same rule.
cc_library(
    name = "ssa_demote_hdr",
    hdrs = ["ssa_demote.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        "//lnast",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/container:flat_hash_set",
    ],
)

# Symbol_table and Bundle unit tests (one binary; the suites are disjoint).
cc_test(
    name = "upass_core_test",
    srcs = [
        "tests/bundle_test.cpp",
        "tests/symbol_table_test.cpp",
    ],
    copts = COPTS,
    deps = [
        ":upass",
        "@googletest//:gtest_main",
    ],
)
