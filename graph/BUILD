# This file is distributed under the BSD 3-Clause License. See LICENSE for details.

load("//tools:regression.bzl", "cc_test")
load("@rules_cc//cc:defs.bzl", "cc_library")
load("//tools:copt_default.bzl", "COPTS")

exports_files(["node_util.hpp", "split_selfref.cpp", "split_selfref.hpp"])

# LiveHD-side graph helpers that ride on top of hhds::Graph:
#   - cell.{hpp,cpp}  → Ntype_op enum + cell-type metadata (sink/driver names,
#     loop_first/loop_last classification, multi-driver/sink predicates).
#     Used as the Type payload on hhds::NodeEntry.
#   - attrs.hpp       → All LiveHD per-node / per-pin attribute tags backed
#     by hhds::flat_storage (bits, pin_name, pin_delay, pin_signed, color, loc, place,
#     source, subid, const_value, lut, etc.). Replaces the dense maps that
#     used to live on Lgraph_attributes.
#   - ann_place.hpp   → Ann_place value type used by livehd::attrs::place.
#
# Consumers should depend on //graph + @hhds//hhds:graph directly.
cc_library(
    name = "graph",
    srcs = [
        "cell.cpp",
        "fflop.cpp",
        "register_lanes.cpp",
        "synth_groups.cpp",
        "latch_contract.cpp",
        "clock_gate.cpp",
        "graph_library_singleton.cpp",
        "inherit_colors.cpp",
        "inline_sub.cpp",
        "port_influence.cpp",
        "port_reach.cpp",
        "reduce_lower.cpp",
        "occurrence_materialize.cpp",
        "split_selfref.cpp",
        "loop_split.cpp",
        "width_validation.cpp",
    ],
    hdrs = [
        "ann_place.hpp",
        "attr_carry.hpp",
        "attrs.hpp",
        "cell.hpp",
        "fflop.hpp",
        "register_lanes.hpp",
        "shared_text.hpp",
        "synth_groups.hpp",
        "graph_library_singleton.hpp",
        "latch_contract.hpp",
        "clock_gate.hpp",
        "coloring_info.hpp",
        "definition_order.hpp",
        "inherit_colors.hpp",
        "inline_sub.hpp",
        "io_decls.hpp",
        "loop_split.hpp",
        "mask_tracer.hpp",
        "memory_ports.hpp",
        "memory_view.hpp",
        "width_validation.hpp",
        "node_util.hpp",
        "register_replica.hpp",
        "release_pair.hpp",
        "same_value.hpp",
        "port_influence.hpp",
        "port_reach.hpp",
        "port_reach_step.hpp",
        "reduce_lower.hpp",
        "predict_abc_size.hpp",
        "occurrence_materialize.hpp",
        "split_selfref.hpp",
        "synthesis_cost.hpp",
    ],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        "//core",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/container:inlined_vector",
        "@hhds//hhds:graph",
        "@rapidjson",
    ],
    alwayslink = True,  # static-init registers attribute tags
)

# The names `lhd sim` gives a module's state (pass/lg2lnast declares them; the Lean exporter
# records them in `<top>_io.json` as `sim`). Its own target, header only, so that the rules can
# change without touching //graph's headers.
cc_library(
    name = "sim_names",
    hdrs = ["sim_names.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":graph",
        "@hhds//hhds:graph",
    ],
)

[cc_test(
    name = test_name,
    srcs = [test_name + ".cpp"],
    copts = COPTS,
    deps = [
        ":graph",
        "@googletest//:gtest_main",
        "@hhds//hhds:graph",
    ],
) for test_name in [
    "attr_carry_test",
    "clock_gate_test",
    "shared_text_test",
    "graph_library_singleton_test",
    "inherit_colors_test",
    "inline_sub_test",
    "loop_split_test",
    "node_count_test",
    "predict_abc_size_smoke",
    "latch_contract_test",
    "latch_window_smoke",
    "occurrence_materialize_test",
    "port_influence_test",
    "port_reach_test",
    "width_validation_test",
]]

# Small header-level graph helper checks in one binary (disjoint gtest suites,
# each test opens its own uniquely named Hhds_graph_library): cell_test (Ntype
# sink/name metadata), node_util_smoke (hotmux/mask/hier-name helpers),
# const_pool_smoke (create_const pooling), ge_weight_smoke (node_util ge_weight),
# memory_ports_smoke (memory port numbering and fwd/undef matrix rows),
# memory_view_smoke (one reading of a Memory cell, its declared spec and sites).
cc_test(
    name = "graph_util_test",
    srcs = [
        "cell_test.cpp",
        "const_pool_smoke.cpp",
        "ge_weight_smoke.cpp",
        "memory_ports_smoke.cpp",
        "memory_view_smoke.cpp",
        "node_util_smoke.cpp",
    ],
    copts = COPTS,
    deps = [
        ":graph",
        "@googletest//:gtest_main",
        "@hhds//hhds:graph",
    ],
)

cc_test(
    name = "attribute_persistence_smoke",
    size = "small",
    srcs = ["attribute_persistence_smoke.cpp"],
    copts = COPTS,
    deps = ["@hhds//hhds:graph"],
)
