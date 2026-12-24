# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
load("@rules_cc//cc:defs.bzl", "cc_library")
load("//tools:copt_default.bzl", "COPTS")
load("//tools:regression.bzl", "cc_test", "py_test")

package(default_visibility = ["//visibility:public"])

py_test(
    name = "rcx_smoke",
    srcs = [
        "rcx.py",
        "rcx_smoke.py",
        "wire_fit.py",
    ],
    data = [
        "//lhd",
        "//synth/bsyn:compare_spef.py",
        "//tech/lhdfake2n:base",
    ],
    imports = ["."],
    legacy_create_init = 0,
)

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
    srcs = ["//tech:rtl"],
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
    srcs = [
        "generator.cpp",
        "pricing.cpp",
        "pricing.hpp",
    ],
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
        "//pass/timing:virtual_tree",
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

# Keep the independent equivalence sweeps schedulable on their own.
[
    py_test(
        name = name,
        srcs = [
            "compare.py",
            "generator_fixture.py",
            name + ".py",
        ],
        data = ["//lhd"] + (["//tech/lhdfake2n:base"] if name in ("adder_smoke", "architecture_smoke") else []),
        deps = ["//tech/lhdfake2n:catalog"],
        imports = ["."],
        legacy_create_init = 0,
    )
    for name in [
        "adder_smoke",
        "architecture_smoke",
        "cover_smoke",
        "fanout_smoke",
        "generator_smoke",
        "override_smoke",
        "prefix_smoke",
        "product_smoke",
        "recipe_smoke",
        "timing_smoke",
    ]
]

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
    name = "macro_smoke",
    srcs = [
        "memory_map.py",
        "macro_smoke.py",
        "wire_fit.py",
    ],
    data = [
        "memory_map.html",
        "//lhd",
        "//tech/lhdfake2n:base",
    ],
    imports = ["."],
    legacy_create_init = 0,
)

py_test(
    name = "placement_smoke",
    srcs = [
        "compare.py",
        "memory_map.py",
        "placement_smoke.py",
        "wire_fit.py",
    ],
    data = [
        "memory_map.html",
        "//lhd",
        "//tech/lhdfake2n:base",
    ],
    imports = ["."],
    legacy_create_init = 0,
)

py_test(
    name = "memory_smoke",
    srcs = [
        "compare.py",
        "generator_fixture.py",
        "memory_smoke.py",
    ],
    data = [
        "//inou/prp:tests/equiv/async_mem_reset_demoted.prp",
        "//inou/prp:tests/equiv/generic_mem_byte_lanes.prp",
        "//inou/prp:tests/equiv/mem_init_tuple.prp",
        "//inou/prp:tests/equiv/mem_ordering_old.prp",
        "//inou/prp:tests/equiv/mem_ordering_program.prp",
        "//inou/prp:tests/equiv/mem_pending_reset_restore.prp",
        "//inou/prp:tests/equiv/mem_write_during_reset.prp",
        "//inou/prp:tests/equiv/spec_memory_negreset.prp",
        "//lhd",
        "//tech/lhdfake2n:base",
    ],
    deps = ["//tech/lhdfake2n:catalog"],
    imports = ["."],
    legacy_create_init = 0,
)
