# This file is distributed under the BSD 3-Clause License. See LICENSE for details.

load("//tools:regression.bzl", "sh_test")
load("@rules_cc//cc:defs.bzl", "cc_binary", "cc_library")
load("@rules_shell//shell:sh_library.bzl", "sh_library")

load("//tools:copt_default.bzl", "COPTS")
load("//inou/prp:tests/equiv/fixtures.bzl", "LEGACY_YOSYS_PAIRS")

cc_library(
    name = "lgyosys",
    srcs = glob(
        ["*.cpp"],
        exclude = [
            "*test*.cpp",
        ],
    ),
    hdrs = glob(["*.hpp"]),
    copts = COPTS,
    visibility = ["//visibility:public"],
    deps = [
        "//graph",
        "//inou/cgen:inou_cgen",
        "//pass/common:pass",
        "@at_clifford_yosys2//:kernel",
        "@at_clifford_yosys2//:version",
        "@mustache//:headers",
    ],
    alwayslink = True,
)

sh_library(
    name = "scripts",
    srcs = [
        "lgcheck",
        ":inou_yosys_scripts",
        ":yosys2",
    ],
    data = [
        "clock_domains.py",
        "event_model.py",
        "power_on.py",
        "rtlil_children.py",
        "rtlil_split_port_adapter.py",
        "x_operators.py",
        "//tech:cgen_memory_rtl",
    ],
    visibility = ["//visibility:public"],
)

filegroup(
    name = "inou_yosys_scripts",
    srcs = glob([
        "inou_yosys_*.ys",
    ]),
    visibility = ["//visibility:public"],
)

config_setting(
    name = "dbg_macos",
    constraint_values = ["@platforms//os:macos"],
    values = {"compilation_mode": "dbg"},
)

cc_binary(
    name = "yosys2",
    srcs = [],
    additional_linker_inputs = select({
        ":dbg_macos": ["yosys2_dbg_exports.txt"],
        "//conditions:default": [],
    }),
    copts = COPTS,
    features = ["-use_header_modules"],
    # -rdynamic exports the Yosys API for user plugins. A -c dbg macOS build
    # exports nothing instead (same as //lhd:lhd): dyld otherwise spends ~4 s
    # coalescing the unoptimized binary's weak C++ exports at every start, which
    # alone exhausted lgcheck's short shared equivalence budgets in debug tests.
    # Yosys user plugins need an optimized build there.
    linkopts = [
        "-rdynamic",
    ] + select({
        ":dbg_macos": ["-Wl,-exported_symbols_list,$(location yosys2_dbg_exports.txt)"],
        "//conditions:default": [],
    }),
    visibility = ["//visibility:public"],
    deps = [
        ":lgyosys",
        "@at_clifford_yosys2//:driver",
    ],
)

# General HDL round trips are covered by the canonical Pyrope/HDL pairs.
# Keep dedicated regressions for importer-specific operand and memory lowering.
[sh_test(
    name = "yosys_import-" + stem,
    srcs = ["//inou/prp:tests/yvr_test.py"],
    args = ["--yosys-oracle", "-i", "$(location //inou/slang:tests/reader/%s.v)" % stem],
    data = [
        "//inou/slang:tests/reader/%s.v" % stem,
        "//inou/prp:tests/lec.py",
        "//lhd",
    ],
    deps = [":scripts"],
) for stem in ["bitwise_extension", "packed_byte_ram_write", "memory_mixed_read_latency"]]

# Compatibility names reuse the canonical paired tests; no duplicate actions.
[test_suite(
    name = "yosys_compile-" + old,
    tests = ["//inou/prp:prp-equiv-" + pair],
) for old, pair in LEGACY_YOSYS_PAIRS.items()]

filegroup(
    name = "memory_import_srcs",
    srcs = [
        "inou_yosys_api.cpp",
        "lgyosys_tolg.cpp",
    ],
    visibility = ["//visibility:public"],
)

# State-name recovery and budget scheduling belong to the external solver;
# the lhd CLI equivalence test covers the default CVC5 driver separately.
_STATE_MATCH_GROUPS = ["temporary", "packed", "encoding", "memory", "rtl", "bank", "loop", "init_names", "poweron", "unreset", "budget"]

[
    sh_test(
        name = "lgcheck_state_" + group,
        srcs = ["tests/yosys_state_match_test.sh"],
        args = [group],
        shard_count = 3 if group in ["poweron", "rtl"] else None,
        data = [":scripts"],
    )
    for group in _STATE_MATCH_GROUPS
]

test_suite(
    name = "lgcheck_state_test",
    tests = [":lgcheck_state_" + group for group in _STATE_MATCH_GROUPS],
)

sh_test(
    name = "lgcheck_memory_poweron_smoke",
    srcs = ["tests/yosys_memory_poweron_smoke.sh"],
    data = [":scripts"],
)

sh_test(
    name = "lgcheck_input_adapter_smoke",
    srcs = ["tests/yosys_input_adapter_smoke.sh"],
    data = [":scripts"],
)

# A multi-chunk SIGNED operand is assembled from finite selections and signed
# ONCE, on the completed result. Signing the top chunk too made a 1-bit chunk
# the 1-bit signed {-1, 0}; mixed with unsigned 1-bit values in a selection the
# union [-1..1] needs two SIGNED bits, which concat_lane_violation then refused
# for driving a 1-bit lane (CORE-ET minion_dcache_top). The width inference and
# the refusal are both correct and stay as they are; a single-chunk signed read
# keeps its sign (tests/issue_047.v).
sh_test(
    name = "yosys_concat_lane_sign_test",
    srcs = ["tests/yosys_concat_lane_sign_test.sh"],
    data = ["//lhd"],
    deps = [":scripts"],
)

# A signed `%` keeps its sign. The remainder's sign follows the dividend, but the RTLIL wire that
# receives it carries none, and the Rem pin used to take that wire's unsigned width; bitwidth keeps
# a Rem's stamp, so `r >= 0` was compared unsigned once aegraph's sext_fits dropped the reader's
# Sext. The Rem now carries a signed range and the cell's result is its unsigned Y_WIDTH selection,
# the $add/$sub shape.
sh_test(
    name = "yosys_rem_sign_test",
    srcs = ["tests/yosys_rem_sign_test.sh"],
    data = [
        "tests/rem_sign.sv",
        "tests/rem_sign_ref.sv",
        "//lhd",
    ],
    deps = [":scripts"],
)

# A minimal non-power-of-two memory (3 entries, a 2-bit address) compiles through
# the yosys readers. pass.bitwidth must prove every Memory address inside the array; the reader gave
# the cell the decoded index, [0..3], and now gives it `index < depth ? index : 0`, the clamp the
# slang reader generates. A write past the end is still dropped and a read past the end still 0.
sh_test(
    name = "yosys_mem_past_depth_test",
    srcs = ["tests/yosys_mem_past_depth_test.sh"],
    data = [
        "tests/mem_past_depth.sv",
        "tests/mem_past_depth_ref.sv",
        "//lhd",
        "//tech:cgen_memory_rtl",
    ],
    deps = [":scripts"],
)

# A case that lists every selector value has no unmatched path. read_slang --no-proc leaves the block's "hold
# the previous value" start in front of it and proc_mux wires that into the dead path, which was a false
# combinational loop (Vortex FPU/ALU). lhd_full_case marks such cases full_case before proc; cases that miss a
# value are left alone and keep their latch.
sh_test(
    name = "yosys_full_case_test",
    srcs = ["tests/yosys_full_case_test.sh"],
    data = [
        "tests/full_case_dontcare.sv",
        "tests/full_case_hold.sv",
        "tests/full_case_incomplete.sv",
        "//lhd",
    ],
    deps = [":scripts"],
)

# A combinational block that leaves a variable unassigned on some path is a latch
# (IEEE keeps the value). read_slang --no-proc starts the block from a hold, which
# made it a combinational loop; lhd_comb_latch builds the latch (SoomRV SoC).
sh_test(
    name = "yosys_comb_latch_test",
    srcs = ["tests/yosys_comb_latch_test.sh"],
    data = [
        "tests/comb_latch.sv",
        "tests/comb_latch_ref.sv",
        "//lhd",
    ],
    deps = [":scripts"],
)

# Overlapping items of a plain case/casez/casex keep first-match priority through
# `proc -ifx` (packages/yosys.patch, proc_mux): the netlist is equivalent to the
# source read by the native reader.
sh_test(
    name = "yosys_casez_priority_test",
    srcs = ["tests/yosys_casez_priority_test.sh"],
    data = [
        "tests/casez_priority.sv",
        "//lhd",
    ],
    deps = [":scripts"],
)

# A variable written by several clocked processes keeps every write; the later
# process in the source wins in a cycle where several write (the native slang
# reader's rule), with a warning. Writers on different clocks are refused
# (lhd_ff_merge).
sh_test(
    name = "yosys_ff_merge_test",
    srcs = ["tests/yosys_ff_merge_test.sh"],
    data = [
        "tests/ff_merge.sv",
        "tests/ff_merge_two_clocks.sv",
        "tests/ff_merge_unread.sv",
        "tests/ff_merge_unread_bad.sv",
        "//lhd",
    ],
    deps = [":scripts"],
)

# A net with several writers, or one that a cell can release, is refused instead
# of losing a writer (lhd_net_writers).
sh_test(
    name = "yosys_net_writers_test",
    srcs = ["tests/yosys_net_writers_test.sh"],
    data = ["//lhd"],
    deps = [":scripts"],
)

# Several registers in one asynchronously reset process (packages/sv_elab.patch).
sh_test(
    name = "yosys_async_reset_test",
    srcs = ["tests/yosys_async_reset_test.sh"],
    data = ["//lhd"],
    deps = [":scripts"],
)

# A register that separate processes write in slices: one flop per bit, or one per
# slice with yosys.split_registers=false (the Lean exports use it).
sh_test(
    name = "yosys_split_registers_test",
    srcs = ["tests/yosys_split_registers_test.sh"],
    data = ["//lhd"],
    deps = [":scripts"],
)

# A flop with an initializer AND a reset keeps one value (the reset value): the
# reader warns when the initializer differs and is dropped, and stays quiet when
# nothing is lost (same value, x bits, or a sync reset that stays a data mux).
sh_test(
    name = "yosys_init_reset_warning_test",
    srcs = ["tests/yosys_init_reset_warning_test.sh"],
    data = ["//lhd"],
    deps = [":scripts"],
)

# Bounded-check reset protocol: the reset window must clock the design and
# un-reset power-on state is X (a don't-care on gold), so a QN-flop netlist of
# a synchronous-reset design is not falsely refuted while real post-reset
# divergences still are.
sh_test(
    name = "lgcheck_qn_reset_test",
    srcs = ["tests/yosys_qn_reset_test.sh"],
    data = [":scripts"],
)

# A resetless, init-less register written only with a constant may be folded
# by synthesis; the bounded check must not refute that refinement, while a
# wrong constant or a data-loaded register still refutes.
sh_test(
    name = "lgcheck_const_fold_init_test",
    srcs = ["tests/yosys_const_fold_init_test.sh"],
    data = [":scripts"],
)

# The temporal-induction stage must not constrain a conventionally named reset
# inside its checked window (a vacuous base case PROVED f^d == f+d when the
# port was named rst). Non-equivalent pairs refute with and without the name.
sh_test(
    name = "yosys_reset_soundness_test",
    srcs = ["tests/yosys_reset_soundness_test.sh"],
    data = [":scripts"],
)

# The structural/induction engines ignore which clock and edge drive a
# register; lgcheck runs them only on single-clock-edge designs. Clock/edge
# mismatches (edge flip, another clock, gated clock, mixed edges, latch
# polarity, memory port edge) must never be proven; mapped netlists with
# inverted/buffered clocks, QN state and an ICG vs an enable must still prove.
sh_test(
    name = "yosys_clock_domain_test",
    srcs = ["tests/yosys_clock_domain_test.sh"],
    data = [":scripts"],
)

# A mapped netlist with clock gates and mapper-style register names proves by
# induction on the clock-event model; a changed clock gate, clock, edge, reset
# or power-on value never does.
sh_test(
    name = "yosys_clock_event_test",
    srcs = ["tests/yosys_clock_event_test.sh"],
    data = [":scripts"],
)

# No lgcheck stage may prove a design whose equations have no 0/1 solution, an
# implementation that is x where the reference has a value, or a pair that only
# shares names; the correct relatives of these designs must still prove. Each
# reader names the nets in its own way, and then another stage has to refuse.
_SOUNDNESS_MODES = ["split", "slang", "verilog"]

[
    sh_test(
        name = "yosys_proof_soundness_" + mode,
        srcs = ["tests/yosys_proof_soundness_test.sh"],
        args = [mode],
        data = [":scripts"],
        shard_count = 8,
    )
    for mode in _SOUNDNESS_MODES
]

test_suite(
    name = "yosys_proof_soundness_test",
    tests = [":yosys_proof_soundness_" + mode for mode in _SOUNDNESS_MODES],
)

# Lower large designs once before the proof budget; changed inputs in the same
# work directory must still refute rather than reuse stale prepared designs.
sh_test(
    name = "lgcheck_prepared_inputs_smoke",
    srcs = ["tests/yosys_prepared_inputs_smoke.sh"],
    data = [":scripts"],
)

# Escaped SV instance delimiters must not become illegal RTLIL characters or
# collide with nested instance paths and literal occurrence-encoding markers.
sh_test(
    name = "yosys_escaped_hierarchy_smoke",
    srcs = ["tests/yosys_escaped_hierarchy_smoke.sh"],
    data = [":scripts"],
)
