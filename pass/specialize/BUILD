#  This file is distributed under the BSD 3-Clause License. See LICENSE for details.

load("//tools:regression.bzl", "cc_test")
load("@rules_cc//cc:defs.bzl", "cc_library")
load("//tools:copt_default.bzl", "COPTS")

# Folded into //inou/cgen:cgen_salt and //pass/synth:synth_salt: a change here
# changes what both the simulator and the mapped regions see. Tests are not
# part of what they see, so editing one must not invalidate either cache.
filegroup(
    name = "specialize_srcs",
    srcs = glob(
        [
            "*.cpp",
            "*.hpp",
        ],
        exclude = [
            "*_test.cpp",
            "*_test.hpp",
        ],
    ),
    visibility = ["//visibility:public"],
)

cc_library(
    name = "specialize",
    srcs = [
        "bit_facts.cpp",
        "specialize.cpp",
    ],
    hdrs = [
        "bit_facts.hpp",
        "specialize.hpp",
    ],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        "//core",
        "//graph",
        "//pass/aegraph:fold_engine",
        "//pass/aegraph:pass_aegraph",  # livehd::fold_body
        "//pass/bitwidth:pass_bitwidth",
        "//pass/cprop:pass_cprop",
        "//pass/sweep",
        "//pass/synth:affine_amount",  # header only: the index*scale+bias of a word select (bit_facts)
        "@hhds//hhds:graph",
        "@hlop//hlop",
    ],
)

# Random definitions and the value of their pins by brute force.
cc_library(
    name = "random_graphs_test_lib",
    testonly = True,
    hdrs = ["random_graphs_test.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = [
        "//pass/sweep:__pkg__",
        "//pass/synth:__pkg__",
    ],
    deps = [
        "//graph",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@googletest//:gtest",
        "@hhds//hhds:graph",
    ],
)

# inherit_colors: the O(V + E) coloring equals the sweep-to-fixpoint reference
# and stays linear on a chain colored from its far end.
cc_test(
    name = "specialize_test",
    srcs = ["specialize_test.cpp"],
    copts = COPTS,
    deps = [
        ":random_graphs_test_lib",
        ":specialize",
        "//graph",
        "//pass/aegraph:fold_engine",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@googletest//:gtest_main",
        "@hhds//hhds:graph",
    ],
)

# What bit_facts says about the bits of a value, against every input of random graphs.
cc_test(
    name = "bit_facts_test",
    srcs = ["bit_facts_test.cpp"],
    copts = COPTS,
    deps = [
        ":random_graphs_test_lib",
        ":specialize",
        "//core",
        "//graph",
        "@googletest//:gtest_main",
        "@hhds//hhds:graph",
    ],
)
