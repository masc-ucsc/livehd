# This file is distributed under the BSD 3-Clause License. See LICENSE for details.

load("//tools:regression.bzl", "cc_test", "sh_test")
load("@rules_cc//cc:defs.bzl", "cc_binary", "cc_library")

load("//tools:copt_default.bzl", "COPTS")

# LHD_LOG (core/log.hpp) is developer trace logging. It compiles to a no-op in
# -c opt and stays active everywhere else, so the macro define is OFF under the
# `opt` compilation mode and ON otherwise. `defines` (not local_defines)
# propagate to every dependent so the macro vanishes in opt across the tree.
config_setting(
    name = "opt_build",
    values = {"compilation_mode": "opt"},
)

# The generated-file long-name policy (livehd::shorten_file_name /
# unit_file_stem). Its OWN target, not part of `:core`: it needs llvm's SHA-256
# and `:core` is linked by nearly everything, so the dependency stays with the
# three emitters that name files after a graph or LNAST unit.
cc_library(
    name = "file_name",
    srcs = ["file_name.cpp"],
    hdrs = ["file_name.hpp"],
    copts = ["-std=c++23"] + COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = ["@llvm-project//llvm:Support"],
)

filegroup(
    name = "debug_env_srcs",
    srcs = ["debug_env.hpp"],
    visibility = ["//visibility:public"],
)

cc_library(
    name = "debug_env",
    hdrs = ["debug_env.hpp"],
    includes = ["."],
    visibility = ["//visibility:public"],
)

exports_files(["integer_limits.hpp", "sim_llvm_object.hpp", "sim_llvm_target.hpp", "sim_native_abi.hpp"])

cc_library(
    name = "integer_limits",
    hdrs = ["integer_limits.hpp"],
    includes = ["."],
    visibility = ["//visibility:public"],
)

cc_library(
    name = "sim_native_abi",
    hdrs = ["sim_native_abi.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
)

cc_library(
    name = "sim_llvm_target",
    hdrs = ["sim_llvm_target.hpp"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        "@llvm-project//llvm:Core",
        "@llvm-project//llvm:MC",
        "@llvm-project//llvm:Support",
        "@llvm-project//llvm:Target",
        "@llvm-project//llvm:TargetParser",
    ],
)

cc_library(
    name = "sim_llvm_object",
    hdrs = ["sim_llvm_object.hpp"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        "@llvm-project//llvm:BitWriter",
        "@llvm-project//llvm:Core",
        "@llvm-project//llvm:Support",
        "@llvm-project//llvm:Target",
    ],
)

cc_library(
    name = "sim_native_rt",
    srcs = ["sim_native_rt.cpp"],
    hdrs = ["sim_native_rt.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":sim_native_abi",
        ":sim_llvm_target",
        "@llvm-project//llvm:OrcJIT",
        "@llvm-project//llvm:Support",
    ] + select({
        "@platforms//cpu:aarch64": ["@llvm-project//llvm:AArch64CodeGen", "@llvm-project//llvm:AArch64AsmParser"],
        "@platforms//cpu:x86_64": ["@llvm-project//llvm:X86CodeGen", "@llvm-project//llvm:X86AsmParser"],
        "//conditions:default": ["@llvm-project//llvm:AllTargetsCodeGens", "@llvm-project//llvm:AllTargetsAsmParsers"],
    }),
)

# The simulation-only initialization IR (`initial` blocks with $display / $value$plusargs / $fatal), header-only: the
# simulator runtime interprets it without linking the rest of core.
cc_library(
    name = "sim_program",
    hdrs = ["sim_program.hpp"],
    includes = ["."],
    visibility = ["//visibility:public"],
)

cc_library(
    name = "sim_values",
    hdrs = ["pyrope_literal.hpp", "wide_decimal.hpp"],
    includes = ["."],
    visibility = ["//visibility:public"],
)

cc_library(
    name = "pyrope_ident",
    hdrs = ["pyrope_ident.hpp"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [":core", "@abseil-cpp//absl/container:flat_hash_set", "@prpparse//:prp_keywords"],
)

cc_library(
    name = "option_text",
    hdrs = ["option_text.hpp"],
    includes = ["."],
    visibility = ["//visibility:public"],
)

cc_library(
    name = "serialization_hdrs",
    hdrs = ["fnv1a.hpp", "json_util.hpp"],
    includes = ["."],
    visibility = ["//visibility:public"],
)

cc_library(
    name = "file_utils",
    srcs = ["file_utils.cpp"],
    hdrs = ["file_utils.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = ["@iassert"],
)

cc_library(
    name = "core",
    srcs = glob(
        ["*.cpp"],
        exclude = [
            "*test*.cpp",
            "file_name.cpp",
            "file_utils.cpp",
            "sim_native_rt.cpp",
        ],
    ),
    hdrs = glob(
        ["*.hpp"],
        exclude = [
            "debug_env.hpp",
            "file_name.hpp",
            "file_utils.hpp",
            "fnv1a.hpp",
            "json_util.hpp",
            "option_text.hpp",
            "pyrope_ident.hpp",
            "pyrope_literal.hpp",
            "sim_llvm_object.hpp",
            "sim_llvm_target.hpp",
            "sim_native_abi.hpp",
            "sim_native_rt.hpp",
            "wide_decimal.hpp",
        ],
    ),
    copts = ["-std=c++23"] + COPTS,
    defines = select({
        ":opt_build": [],
        "//conditions:default": ["LIVEHD_LOGGING=1"],
    }),
    includes = ["."],
    linkopts = ["-lpthread"],
    visibility = ["//visibility:public"],
    deps = [
        ":debug_env",
        ":file_utils",
        ":option_text",
        ":serialization_hdrs",
        "//pass/cost:host_mem",  # Job_manager admits within the host-wide lhd.ram_max_gb allowance
        "@hhds//hhds:core",  # diag Span/excerpts ride the hhds source locator
        "@hlop//hlop:hlop",
        "@abseil-cpp//absl/container:btree",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@abseil-cpp//absl/container:node_hash_map",
        "@abseil-cpp//absl/container:node_hash_set",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/types:span",
        "@iassert",
        "@rapidjson",
    ],
)

# Core headers whose semantics feed the formal verdict cache without changing
# the design digests (canonical_entity_name decides box PAIRING, and
# reset_name_polarity decides which inputs the reset harness drives). Hashed
# into //lhd:formal_salt so a future edit here invalidates cached verdicts —
# the same rule that keeps pass/lec + pass/semdiff inside the salt.
# hash_util.hpp rides along for free (its edits change digest values and thus
# keys anyway, but keeping it salted removes the need to re-audit that).
filegroup(
    name = "state_match_srcs",
    srcs = ["state_match.hpp"],
    visibility = ["//visibility:public"],
)

filegroup(
    name = "formal_srcs",
    srcs = [
        ":bus_name_srcs",
        ":debug_env_srcs",
        "hash_util.hpp",
        "option_text.hpp",
        "state_match.hpp",
        "str_tools.hpp",
    ],
    visibility = ["//visibility:public"],
)

# The bus-expansion naming standard: synthesis mints per-bit register names
# with it and state pairing parses them back, so both the synthesis salt
# (//pass/synth:synth_salt) and the formal salt hash it.
filegroup(
    name = "bus_name_srcs",
    srcs = [
        "bus_name.cpp",
        "bus_name.hpp",
    ],
    visibility = ["//visibility:public"],
)

cc_binary(
    name = "vcd_sample",
    srcs = [
        "tests/vcd_sample.cpp", "tests/vcd_sample.hpp"
    ],
    deps = [
        ":core",
    ],
)

# Vcd_reader smoke test: parse a small VCD ($scope/$var headers, timestamps,
# vector + scalar samples) and check the per-signal parity table vcd_sample
# derives from the value-change counts.
sh_test(
    name = "vcd_sample_test",
    srcs = ["tests/vcd_sample_test.sh"],
    data = [
        "tests/vcd_sample_signals.vcd",
        ":vcd_sample",
    ],
)

# Exact serialized physical RC checkpoint round trips.
cc_test(
    name = "physical_rc_test",
    size = "small",
    srcs = ["physical_rc_test.cpp"],
    copts = COPTS,
    deps = [":core", "@googletest//:gtest_main"],
)

# Stateless pure-function unit tests in one binary (disjoint gtest suites):
#   - worker_pool_test: livehd::run_workers
#   - bench_test:       livehd::bench, the `lhd --bench` recorder
#   - util_smoke:       str_tools / json_util / hash_util / canonical_entity_name
#   - bus_name_test:    the bus-expansion naming standard (`x[i]`, `m[i][j]`) and
#                       its parser, which semdiff / LEC state pairing use to
#                       regroup per-bit cells into a bus
#   - file_name_test:   livehd::shorten_file_name (links :file_name, not :core)
#   - interned_name_test: livehd::Name and Pin_label, names held once that read like strings
cc_test(
    name = "core_unit_test",
    srcs = [
        "tests/bench_test.cpp",
        "tests/bus_name_test.cpp",
        "tests/debug_env_smoke.cpp",
        "tests/file_name_test.cpp",
        "tests/interned_name_test.cpp",
        "tests/source_path_test.cpp",
        "tests/util_smoke.cpp",
        "tests/worker_pool_test.cpp",
    ],
    tags = ["cpu:8"],  # bench measures eight busy worker threads concurrently
    deps = [
        ":core",
        ":file_name",
        "@googletest//:gtest_main",
        "@rapidjson",
    ],
)

# File_output is write-if-different: an unchanged emission must leave the file
# AND its mtime alone, because that mtime is what the generated build.ninja keys
# on. A false "same" would leave a stale artifact behind a green run, so both
# directions are pinned, including payloads that straddle the 64 KiB compare
# buffer.
cc_test(
    name = "file_output_test",
    srcs = [
        "tests/file_output_test.cpp",
    ],
    deps = [
        ":core",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "pin_tracker_smoke",
    srcs = [
        "tests/pin_tracker_smoke.cpp",
    ],
    deps = [
        ":core",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "diag_test",
    srcs = [
        "tests/diag_test.cpp",
    ],
    deps = [
        ":core",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "log_test",
    srcs = [
        "tests/log_test.cpp",
    ],
    deps = [
        ":core",
        "@googletest//:gtest_main",
    ],
)

# lconst tests removed; equivalent coverage lives in @hlop//hlop:dlop_test

cc_test(
    name = "job_manager_test",
    srcs = ["tests/job_manager_test.cpp"],
    copts = COPTS,
    deps = [":core", "@googletest//:gtest_main"],
)

cc_test(
    name = "metadata_test",
    srcs = ["tests/metadata_test.cpp"],
    copts = COPTS,
    deps = [":core", "@googletest//:gtest_main"],
)

filegroup(
    name = "metadata_srcs",
    srcs = ["metadata.cpp", "metadata.hpp"],
    visibility = ["//visibility:public"],
)
