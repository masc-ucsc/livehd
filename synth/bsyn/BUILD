# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
load("@rules_cc//cc:defs.bzl", "cc_library")
load("//tools:copt_default.bzl", "COPTS")
load("//tools:regression.bzl", "cc_test", "py_test")

exports_files(["compare_spef.py"], visibility = ["//synth/ware:__pkg__"])

genrule(
    name = "bsyn_salt",
    srcs = glob(["*.cpp", "*.hpp"], exclude = ["bsyn_salt.hpp", "*_test.cpp", "*_smoke.cpp"]) + ["//core:critical_path.hpp"],
    outs = ["bsyn_salt.hpp"],
    visibility = ["//visibility:public"],
    cmd = "h=$$(cat $(SRCS) | (shasum -a 256 2>/dev/null || sha256sum) | cut -c1-16); " +
          "printf '#pragma once\n#include <cstdint>\n" +
          "namespace livehd::bsyn { inline constexpr uint64_t kBsynSrcSalt = 0x%sULL; }\n' \"$$h\" > $@",
)

cc_library(
    name = "backseed",
    srcs = ["backchoice.cpp", "backfactor.cpp", "backseed.cpp", "seed_proof.cpp"],
    hdrs = ["backchoice.hpp", "backfactor.hpp", "backseed.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        "@abseil-cpp//absl/container:flat_hash_map",
        "//pass/tmap:mapper",
        "//pass/synth",
        "//synth/xag:xag",
        "@cvc5//:sat_solver",
        "//synth/xag:region",
    ],
)

# The pass.bsyn registration: options, the mapping of a colored design and its report.
cc_library(
    name = "pass_bsyn",
    srcs = ["pass_bsyn.cpp"],
    hdrs = ["pass_bsyn.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":backseed",
        "//core",
        "//graph",
        "//inou/lefdef:inou_lefdef",
        "//pass/common:pass",
        "//pass/cost:host_mem",
        "//pass/lec:lec_query",
        "//pass/partition:pass_partition",
        "//pass/synth",
        "//pass/tmap:pass_tmap",
        "//synth/ware:generator",
        "@rapidjson",
    ],
    alwayslink = True,  # static Pass_plugin registration
)

cc_test(
    name = "backfactor_test",
    srcs = ["backfactor_test.cpp"],
    copts = COPTS,
    deps = [":backseed", "@googletest//:gtest_main"],
)

cc_test(
    name = "backseed_test",
    srcs = ["backseed_test.cpp"],
    copts = COPTS,
    deps = [":backseed", "//pass/tmap:mapper", "//pass/tmap:test_library", "@googletest//:gtest_main"],
)

cc_library(
    name = "backrequest",
    srcs = ["backforms.cpp", "backrequest.cpp"],
    hdrs = ["backforms.hpp", "backrequest.hpp", "backwire.hpp"],
    copts = COPTS,
    includes = ["."],
    deps = [
        "//core:debug_env",
        "//pass/tmap:mapper",
        "//pass/tmap:paired_cells",
        "//synth/xag:xag",
        "@abseil-cpp//absl/container:flat_hash_map",
    ],
)

cc_test(
    name = "backrequest_test",
    srcs = ["backrequest_test.cpp"],
    copts = COPTS,
    deps = [":backrequest", "//pass/tmap:mapper", "//pass/tmap:test_library", "@googletest//:gtest_main"],
)

cc_library(
    name = "backpath",
    srcs = ["backpath.cpp"],
    hdrs = ["backpath.hpp"],
    copts = COPTS,
    includes = ["."],
    deps = [":backrequest", "//core:debug_env", "//pass/tmap:mapper", "//synth/xag:xag", "@abseil-cpp//absl/container:flat_hash_map"],
)

cc_test(
    name = "backpath_test",
    srcs = ["backpath_test.cpp"],
    copts = COPTS,
    deps = [":backpath", ":backrequest", "//pass/tmap:mapper", "//pass/tmap:test_library", "@googletest//:gtest_main"],
)

cc_library(
    name = "wire_profile",
    srcs = ["wire_profile.cpp"],
    hdrs = ["wire_profile.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [":backrequest", "//inou/lefdef:inou_lefdef", "//pass/place:technology_rc", "@rapidjson"],
)

cc_test(
    name = "wire_profile_test",
    srcs = ["wire_profile_test.cpp"],
    copts = COPTS,
    deps = [":wire_profile", "//inou/lefdef:inou_lefdef", "//pass/place:technology_rc", "@googletest//:gtest_main"],
)

cc_library(
    name = "bsyn",
    srcs = ["backcache.cpp", "backcontrol.cpp", "backcross.cpp", "backedit.cpp", "backsynth.cpp", "backtiming.cpp", "backtrial.cpp", "clock_aim.cpp", "color_groups.cpp", "cone_record.cpp", "cover_cache.cpp", "cross_wires.cpp", "finished.cpp", "gate_view.cpp", "geometry.cpp", "kept_logic.cpp"],
    hdrs = ["backcache.hpp", "backcontrol.hpp", "backcross.hpp", "backedit.hpp", "backsynth.hpp", "backtiming.hpp", "backtrial.hpp", "clock_aim.hpp", "color_groups.hpp", "cone_record.hpp", "cover_cache.hpp", "cross_wires.hpp", "finished.hpp", "gate_view.hpp", "geometry.hpp", "kept_logic.hpp", "region_edits.hpp", ":bsyn_salt", "//pass/tmap:tmap_salt", "//synth/xag:xag_salt"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":backpath",
        ":backrequest",
        ":backseed",
        "//core",
        "//synth/xag:region",
        "//pass/tmap:design_fanout",
        "//pass/tmap:mapper",
        "//pass/tmap:paired_cells",
        "//graph",
        "//pass/cost:host_mem",
        "//pass/semdiff",
        "//pass/synth",
        "//pass/timing:bind_graph",
        "//pass/timing:fast_timing",
        "//pass/timing:timing_report",
        "//pass/timing:tree_plan",
        "//pass/timing:virtual_tree",
        "//synth/ware:identity",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@hhds//hhds:graph",
    ],
)

cc_test(
    name = "color_groups_test",
    srcs = ["color_groups_test.cpp"],
    copts = COPTS,
    deps = [":bsyn", "@googletest//:gtest_main"],
)

cc_test(
    name = "clock_aim_test",
    srcs = ["clock_aim_test.cpp"],
    copts = COPTS,
    deps = [":bsyn", "@googletest//:gtest_main"],
)

cc_test(
    name = "cone_record_test",
    srcs = ["cone_record_test.cpp"],
    copts = COPTS,
    deps = [":bsyn", "@googletest//:gtest_main"],
)

cc_test(
    name = "cover_cache_test",
    srcs = ["cover_cache_test.cpp"],
    copts = COPTS,
    deps = [":bsyn", "@googletest//:gtest_main"],
)

cc_test(
    name = "kept_logic_test",
    srcs = ["kept_logic_test.cpp"],
    copts = COPTS,
    deps = [":bsyn", "//graph", "//pass/tmap:test_library", "@googletest//:gtest_main"],
)

cc_test(
    name = "finished_test",
    srcs = ["finished_test.cpp"],
    copts = COPTS,
    deps = [":bsyn", "//graph", "//pass/tmap:test_library", "@googletest//:gtest_main"],
)

cc_test(
    name = "backsynth_test",
    srcs = ["backsynth_test.cpp"],
    copts = COPTS,
    deps = [":bsyn", "//pass/tmap:mapper", "//graph", "//pass/tmap:test_library", "@googletest//:gtest_main"],
)

py_test(
    name = "mapper_smoke",
    srcs = ["mapper_smoke.py"],
    data = [
        "//lhd",
        "//tech/lhdfake2n:base",
    ],
    legacy_create_init = 0,
)

py_test(
    name = "buffer_boundary_smoke",
    srcs = ["buffer_boundary_smoke.py"],
    data = ["//lhd", "//tech/lhdfake2n:base"],
    legacy_create_init = 0,
)

py_test(
    name = "cross_color_smoke",
    srcs = ["cross_color_smoke.py"],
    data = ["//inou/prp:abc_tests", "//lhd"],
    legacy_create_init = 0,
)

py_test(
    name = "architecture_smoke",
    srcs = ["architecture_smoke.py"],
    data = ["//inou/lefdef:test_data", "//lhd"],
    legacy_create_init = 0,
)

py_test(
    name = "clock_aim_smoke",
    srcs = ["clock_aim_smoke.py"],
    data = ["//lhd", "//tech/lhdfake2n:base"],
    legacy_create_init = 0,
)

py_test(
    name = "join_smoke",
    srcs = ["join_smoke.py"],
    data = ["//lhd", "//tech/lhdfake2n:base"],
    legacy_create_init = 0,
)

py_test(
    name = "edit_smoke",
    srcs = ["edit_smoke.py"],
    shard_count = 2,
    data = ["//lhd", "//tech/lhdfake2n:base"],
    legacy_create_init = 0,
)

py_test(
    name = "cone_selection_smoke",
    srcs = ["cone_selection_smoke.py"],
    data = ["//inou/lefdef:test_data", "//lhd"],
    legacy_create_init = 0,
)

py_test(
    name = "cover_smoke",
    srcs = ["cover_smoke.py"],
    shard_count = 2,
    data = ["//lhd", "//tech/lhdfake2n:base"],
    legacy_create_init = 0,
)

py_test(
    name = "option_change_smoke",
    srcs = ["option_change_smoke.py"],
    data = ["//lhd", "//tech/lhdfake2n:base"],
    legacy_create_init = 0,
)

py_test(
    name = "rewritten_smoke",
    srcs = ["rewritten_smoke.py"],
    data = ["//lhd", "//tech/lhdfake2n:base"],
    legacy_create_init = 0,
)

py_test(
    name = "virtual_buffer_smoke",
    srcs = ["virtual_buffer_smoke.py"],
    data = ["//inou/lefdef:test_data", "//lhd"],
    legacy_create_init = 0,
)

py_test(
    name = "fit_ware_smoke",
    srcs = [
        "compare_spef.py",
        "fit_ware.py",
        "fit_ware_smoke.py",
    ],
    data = [
        "//lhd",
        "//tech/lhdfake2n:base",
    ],
    imports = ["."],
    legacy_create_init = 0,
)
