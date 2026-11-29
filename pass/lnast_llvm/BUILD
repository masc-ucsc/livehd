# This file is distributed under the BSD 3-Clause License. See LICENSE for details.

load("@rules_cc//cc:defs.bzl", "cc_binary", "cc_library")
load("//tools:copt_default.bzl", "COPTS")

cc_library(
    name = "lnast_llvm",
    srcs = [
        "lnast_llvm.cpp",
        "lnast_sim.cpp",
    ],
    hdrs = [
        "lnast_llvm.hpp",
        "lnast_sim.hpp",
    ],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        "//core",
        "//core:sim_values",
        "//core:file_name",
        "//graph",
        "//inou/cgen:inou_cgen",
        "//lnast",
        "//pass/lg2lnast:pass_lg2lnast",
        "//upass/aeg:upass_aeg",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@abseil-cpp//absl/strings",
        "@hlop//hlop",
    ],
)

# Runs a generated kernel.o against a deterministic stimulus and prints one
# `TRACE` line per cycle (the same lines the Pyrope testbench prints).
cc_binary(
    name = "lnast_llvm_run",
    srcs = ["lnast_llvm_run.cpp"],
    copts = COPTS,
    visibility = ["//visibility:public"],
    deps = ["//core:sim_values", "//inou/cgen:sim_native_rt"],
)

load("//tools:regression.bzl", "sh_test")

sh_test(
    name = "lnast_llvm_diff_test",
    size = "medium",
    srcs = ["tests/lnast_llvm_diff_test.sh"],
    # Shard the independent designs and kernel variants.
    shard_count = 6,
    data = glob(["tests/*.sv", "tests/*.prp", "tests/gen_tb.py"]) + ["//lhd", ":lnast_llvm_run"],
)

# 3f-fluid TG: token-region kernels (LHD_SIM_LNAST_REGION): traces identical across REGION x GATE x CHUNK,
# idle region kernels never called, the Pyrope testbench and a checkpoint replay agree.
sh_test(
    name = "token_region_test",
    size = "medium",
    srcs = ["tests/token_region_test.sh"],
    shard_count = 3,
    data = [
        "tests/gen_tb.py",
        "tests/token_lanes.prp",
        "tests/token_traps.prp",
        "tests/token_when_zero.sv",
        "//inou/prp:tests/sim/cond_acc_inflight.prp",
        "//inou/prp:tests/sim/fbuf_random_retry.prp",
        "//inou/prp:tests/sim/fluid_pipe_gated.prp",
        "//inou/prp:tests/sim/stage_payload_enable.prp",
        "//lhd",
        ":lnast_llvm_run",
    ],
)
