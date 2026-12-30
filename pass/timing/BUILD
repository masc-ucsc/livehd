# This file is distributed under the BSD 3-Clause License. See LICENSE for details.

load("//tools:regression.bzl", "cc_test", "py_test")
load("@rules_cc//cc:defs.bzl", "cc_binary", "cc_library")
load("//tools:copt_default.bzl", "COPTS")

exports_files(["test_library.hpp"], visibility = ["//pass/place:__pkg__"])

filegroup(
    name = "target_sources",
    srcs = [
        "arrival_schedule.cpp",
        "arrival_schedule.hpp",
        "bind_graph.cpp",
        "bind_graph.hpp",
        "cell_types.cpp",
        "cell_types.hpp",
        "critical_targets.cpp",
        "critical_targets.hpp",
        "engine.cpp",
        "engine.hpp",
        "logic_depth.cpp",
        "logic_depth.hpp",
        "netlist.cpp",
        "netlist.hpp",
        "pi_response.cpp",
        "pi_response.hpp",
        "report.cpp",
        "report.hpp",
        "wire_check.cpp",
        "wire_check.hpp",
        "placed_wire.cpp",
        "placed_wire.hpp",
        "physical_rank.cpp",
        "physical_rank.hpp",
        ":sdc_srcs",
        "sdc_resolve.cpp",
        "si.cpp",
        "si.hpp",
        "virtual_tree.hpp",
        "window.hpp",
        "wire.cpp",
        "wire.hpp",
    ],
    visibility = [
        "//lhd:__pkg__",
        "//pass/tmap:__pkg__",
    ],
)

cc_library(
    name = "virtual_tree",
    hdrs = ["virtual_tree.hpp"],
    visibility = ["//visibility:public"],
)

# The common setup window rule as two pure functions, for the selector and for any client that
# keeps raw slacks. Header only, no dependency.
cc_library(
    name = "window",
    hdrs = ["window.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
)

cc_library(
    name = "annotated_arcs",
    hdrs = ["annotated_arcs.hpp"],
    visibility = ["//visibility:public"],
)

# The fast timing engine: Liberty corners as pooled tables, a numeric
# netlist, and a levelized propagation of all corners in one walk. No OpenTimer, no placement, no hhds.
cc_library(
    name = "fast_timing",
    srcs = [
        "arrival_schedule.cpp",
        "cell_types.cpp",
        "engine.cpp",
        "logic_depth.cpp",
        "netlist.cpp",
        "pi_response.cpp",
        "sdc.cpp",
        "sdc_resolve.cpp",
        "sdc_tcl.cpp",
        "sdc_tcl.hpp",
        "si.cpp",
        "wire.cpp",
    ],
    hdrs = [
        "arrival_schedule.hpp",
        "cell_types.hpp",
        "engine.hpp",
        "logic_depth.hpp",
        "netlist.hpp",
        "pi_response.hpp",
        "sdc.hpp",
        "si.hpp",
        "wire.hpp",
    ],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [":virtual_tree", ":window", "@abseil-cpp//absl/container:flat_hash_set", "@abseil-cpp//absl/container:inlined_vector", "//core", "//pass/liberty:timing_model", "//pass/liberty:clock_function"],
)

# The constraint reader also feeds pass.opentimer, whose reuse cache is salted by these sources.
filegroup(
    name = "sdc_srcs",
    srcs = [
        "sdc.cpp",
        "sdc.hpp",
        "sdc_tcl.cpp",
        "sdc_tcl.hpp",
    ],
    visibility = ["//pass/opentimer:__pkg__"],
)

# The wires of a placement on a bound netlist.
cc_library(
    name = "placed_wire",
    srcs = ["placed_wire.cpp"],
    hdrs = ["placed_wire.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":bind_graph",
        ":fast_timing",
        "//core",
        "@abseil-cpp//absl/container:flat_hash_map",
    ],
)

cc_test(
    name = "placed_wire_test",
    size = "small",
    srcs = [
        "placed_wire_test.cpp",
        "test_library.hpp",
    ],
    copts = COPTS,
    deps = [
        ":placed_wire",
        "//graph",
        "@googletest//:gtest_main",
        "@hhds//hhds:graph",
    ],
)

# The binding of a flat mapped graph to the numeric netlist.
cc_library(
    name = "bind_graph",
    srcs = ["bind_graph.cpp"],
    hdrs = ["bind_graph.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":fast_timing",
        "//graph",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@hhds//hhds:graph",
    ],
)

cc_test(
    name = "fast_timing_test",
    size = "small",
    srcs = [
        "arrival_schedule_test.cpp",
        "cell_types_test.cpp",
        "engine_test.cpp",
        "pi_response_test.cpp",
        "sdc_test.cpp",
        "si_test.cpp",
        "test_library.hpp",
        "wire_test.cpp",
    ],
    copts = COPTS,
    deps = [
        ":fast_timing",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "bind_graph_test",
    size = "small",
    srcs = [
        "bind_graph_test.cpp",
        "test_library.hpp",
    ],
    copts = COPTS,
    deps = [
        ":bind_graph",
        ":fast_timing",
        "//graph",
        "//pass/partition:flatten",
        "@googletest//:gtest_main",
        "@hhds//hhds:graph",
    ],
)

# Load Liberty corners and report size, load time, what was left out, and the agreement with the model.
cc_binary(
    name = "cell_types_probe",
    srcs = ["cell_types_probe.cpp"],
    copts = COPTS,
    tags = ["manual"],
    deps = [":fast_timing", "//pass/liberty:liberty_text"],
)

# Time a mapped design with the fast engine and report its cost; --opentimer-json prints OpenTimer beside it.
cc_binary(
    name = "fast_timing_probe",
    srcs = ["fast_timing_probe.cpp"],
    copts = COPTS,
    tags = ["manual"],
    deps = [
        ":bind_graph",
        ":fast_timing",
        "//graph",
        "//pass/liberty:liberty_text",
        "@rapidjson",
    ],
)

py_test(
    name = "timing_probes_smoke",
    size = "small",
    srcs = ["timing_probes_smoke.py"],
    data = [
        ":cell_types_probe",
        ":fast_timing_probe",
        "//lhd",
        "//tech/lhdfake2n:base",
    ],
)

cc_binary(
    name = "sdc_survey",
    srcs = ["sdc_survey.cpp"],
    copts = COPTS,
    tags = ["manual"],
    deps = [":fast_timing"],
)

# The planned buffer trees of an unplaced netlist, as attributes of the graph.
cc_library(
    name = "tree_plan",
    srcs = ["tree_plan.cpp"],
    hdrs = ["tree_plan.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":bind_graph",
        ":fast_timing",
        "//graph",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@hhds//hhds:graph",
    ],
)

cc_test(
    name = "tree_plan_test",
    size = "small",
    srcs = [
        "test_library.hpp",
        "tree_plan_test.cpp",
    ],
    copts = COPTS,
    deps = [
        ":timing_report",
        ":tree_plan",
        "//graph",
        "@googletest//:gtest_main",
        "@hhds//hhds:graph",
    ],
)

# lhd synth's timing.json from the fast engine, synth.timing.engine=fast: the mapped hierarchy bound in place
# (bind_hier, no flattened copy) and evaluated once; a placed design goes through the Physical_ranker (pin labels).
cc_library(
    name = "timing_report",
    srcs = [
        "report.cpp",
        "wire_check.cpp",
    ],
    hdrs = [
        "report.hpp",
        "wire_check.hpp",
    ],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":bind_graph",
        ":physical_rank",
        ":placed_wire",
        ":critical_targets",
        ":fast_timing",
        ":tree_plan",
        "//core",
        "//graph",
        "//inou/lefdef:inou_lefdef",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@hhds//hhds:graph",
        "@rapidjson",
    ],
)

cc_test(
    name = "timing_report_test",
    size = "small",
    srcs = [
        "report_test.cpp",
        "test_library.hpp",
        "wire_check_test.cpp",
    ],
    copts = COPTS,
    deps = [
        ":timing_report",
        "//graph",
        "@googletest//:gtest_main",
        "@hhds//hhds:graph",
    ],
)

cc_library(
    name = "critical_targets",
    srcs = ["critical_targets.cpp"],
    hdrs = ["critical_targets.hpp"],
    copts = COPTS,
    visibility = ["//visibility:public"],
    deps = [":bind_graph", ":fast_timing", "//graph", "@hhds//hhds:graph"],
)

# The fast engine behind the placement rank callback: placed graph + RC snapshot in, Feedback::Ranking out.
cc_library(
    name = "physical_rank",
    srcs = ["physical_rank.cpp"],
    hdrs = ["physical_rank.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":bind_graph",
        ":placed_wire",
        ":critical_targets",
        ":fast_timing",
        "//core",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@hhds//hhds:graph",
    ],
)

cc_test(
    name = "physical_rank_test",
    size = "small",
    srcs = [
        "physical_rank_test.cpp",
        "test_library.hpp",
    ],
    copts = COPTS,
    deps = [
        ":critical_targets",
        ":physical_rank",
        "//graph",
        "@googletest//:gtest_main",
        "@hhds//hhds:graph",
    ],
)
