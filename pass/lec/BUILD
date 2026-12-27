# This file is distributed under the BSD 3-Clause License. See LICENSE for details.

load("//tools:regression.bzl", "cc_test", "sh_test")
load("@rules_cc//cc:defs.bzl", "cc_binary", "cc_library")

load("//tools:copt_default.bzl", "COPTS")

cc_library(
    name = "solver_profile",
    srcs = [
        "array_blast.cpp",
        "solver_profile.cpp",
    ],
    hdrs = [
        "array_blast.hpp",
        "fresh_solver.hpp",
        "solver_profile.hpp",
    ],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        "//core",  # work_clock.hpp: deterministic work budgets (rlimit-per)
        "//core:debug_env",
        "@cvc5",
    ],
)

# L0 encoder (LGraph -> cvc5 bit-vector terms) + L1 relational query
# (prove_equal, a direct cvc5 combinational-miter checkSat). The reusable engine
# core; the pass.lec plugin (L3) layers on top.
# The encoder's sources, for the proof salts of the passes whose cached
# verdicts it decides (//pass/satopt:satopt_salt).
filegroup(
    name = "lec_query_srcs",
    srcs = [
        "//core:state_match_srcs",
        "cone_abc.hpp",
        "cone_expand.hpp",
        "cone_digest.cpp",
        "cone_expand.cpp",
        "array_blast.cpp",
        "array_blast.hpp",
        "encode.cpp",
        "encode.hpp",
        "effort.cpp",
        "effort.hpp",
        "fflop_verify.cpp",
        "fflop_verify.hpp",
        "fresh_solver.hpp",
        "solver_profile.cpp",
        "solver_profile.hpp",
        "fork_race.hpp",
        "lib_cell_prep.cpp",
        "lib_cell_prep.hpp",
        "observe.cpp",
        "observe.hpp",
        "phase_sched.cpp",
        "phase_sched.hpp",
        "property_types.hpp",
        "query.cpp",
        "option_labels.hpp",
        "query.hpp",
        "release_align.cpp",
        "release_align.hpp",
        "solve_stats.cpp",
        "solve_stats.hpp",
        "state_classes.cpp",
        "state_classes.hpp",
        "term_sim.cpp",
        "term_sim.hpp",
        "bv_words.hpp",
    ] + select({
        "//:without_abc": ["cone_unavailable.cpp"],
        "//conditions:default": [
            "cone_abc.cpp",
            "//pass/synth:arith.hpp",  # cone_abc's bvmul/bvadd blasting
        ],
    }),
    visibility = ["//visibility:public"],
)

cc_library(
    name = "lec_encode",
    srcs = [
        "encode.cpp",
        "lib_cell_prep.cpp",
        "phase_sched.cpp",
    ],
    hdrs = [
        "encode.hpp",
        "lib_cell_prep.hpp",
        "phase_sched.hpp",
        "property_types.hpp",
    ],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        "//core",
        "//graph",
        "@abseil-cpp//absl/container:node_hash_map",
        "@cvc5",
        "@hhds//hhds:graph",
    ],
)

cc_library(
    name = "lec_query",
    srcs = [
        "cone_digest.cpp",
        "cone_expand.cpp",
        "effort.cpp",
        "observe.cpp",
        "query.cpp",
        "release_align.cpp",
        "solve_stats.cpp",
        "state_classes.cpp",
        "term_sim.cpp",
    ] + select({
        "//:without_abc": ["cone_unavailable.cpp"],
        "//conditions:default": ["cone_abc.cpp"],
    }),
    hdrs = [
        "cone_abc.hpp",
        "cone_expand.hpp",
        "effort.hpp",
        "fork_race.hpp",
        "observe.hpp",
        "option_labels.hpp",
        "query.hpp",
        "release_align.hpp",
        "solve_stats.hpp",
        "state_classes.hpp",
        "term_sim.hpp",
        "bv_words.hpp",
    ],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":lec_encode",
        ":solver_profile",
        "//core",
        "//graph",
        "//pass/cost:host_mem",  # fork_race: cap each racer at its share of the memory budget
        "//pass/cprop:pass_cprop",
        "//pass/synth:arith",
        "@cvc5",  # prebuilt cvc5 (combined+localized) -- the SMT backend
        "@hhds//hhds:graph",
    ] + select({
        "//:without_abc": [],
        "//conditions:default": ["@abc"],
    }),
)

# The behaviour check of a fluid-flop candidate (graph/fflop.hpp): proven against
# fflop.v before it becomes an Fflop cell.
cc_library(
    name = "fflop_verify",
    srcs = ["fflop_verify.cpp"],
    hdrs = ["fflop_verify.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":lec_query",
        "//core",
        "//graph",
        "@hhds//hhds:graph",
    ],
)

# L3 plugin: pass.lec (the lec.* set-option registry + lhd lec entry point).
cc_library(
    name = "pass_lec",
    srcs = ["pass_lec.cpp"],
    hdrs = ["pass_lec.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":lec_query",
        "//core",
        "//pass/common:pass",
    ],
    alwayslink = True,  # static Pass_plugin registration
)

cc_test(
    name = "phase_sched_test",
    srcs = ["phase_sched_test.cpp"],
    copts = COPTS,
    deps = [
        ":lec_encode",
        ":lec_query",
        "//graph",
        "@googletest//:gtest_main",
        "@hhds//hhds:graph",
    ],
)

# cvc5 link smoke check: both vendored CaDiCaL copies coexist and QF_ABV queries run
# through cvc5's own C++ API (the API pass/lec is built directly on). Standalone
# (no corresponding cvc5_link.cpp), so no _test suffix.
cc_test(
    name = "cvc5_link_smoke",
    srcs = ["tests/cvc5_link_smoke.cpp"],
    copts = COPTS,
    linkstatic = True,  # Exercise COMDAT coalescing in the final executable.
    deps = [
        "@abc",
        "@cvc5",
        "@googletest//:gtest_main",
    ],
)

# M1 acceptance: encode + prove_equal (the query.cpp API) on tiny combinational
# graphs.
cc_test(
    name = "query_test",
    # Compact-loop certificates keep even the million-ordinal cases compact.
    size = "small",
    srcs = ["tests/query_test.cpp"],
    copts = COPTS,
    deps = [
        "//pass/aegraph:pass_aegraph",
        ":lec_query",
        "//graph",
        "//pass/bitwidth:pass_bitwidth",
        "//pass/enableopt:pass_enableopt",
        "//pass/legalize",  # make_acyclic: LEC inputs are legalized, never loop-repaired here
        "//pass/partition:flatten",  # transparent-hierarchy LecNames cases
        "//pass/semdiff",
        "//pass/single_edge:pass_single_edge",  # proof_prep: the kernel's absent-hierarchy inline
        "@googletest//:gtest_main",
        "@hhds//hhds:graph",
    ],
)

# fork_race wall deadline: a racer stuck past formal.work_budget (cvc5 preprocessing
# is not covered by tlimit-per) is SIGKILLed, reaped and reported with no
# result; a normal race and the trusted-winner early cancel are unchanged.
cc_test(
    name = "fork_race_test",
    size = "small",  # ~8 s: three 1.5-2 s deadline cases + two orphan checks
    srcs = ["tests/fork_race_test.cpp"],
    copts = COPTS,
    deps = [
        ":lec_query",
        "@googletest//:gtest_main",
    ],
)

# One binary for the cvc5-side unit suites:
#  - effort_test: packed toggle coverage, legal traces, and bounded effort;
#  - term_sim_test: the sampled-effort simulator (native evaluation of random
#    QF_ABV terms must match cvc5's own evaluation, and reduce() must keep the
#    formula equisatisfiable);
#  - observe_test: bit-demand (observability) transfer functions behind the
#    inductive miter's unobservable-state reduction (observe.cpp);
#  - solver_profile_test: the solver-profile helpers;
#  - state_classes_test: registers that always hold the same value, against the
#    definition by substitution;
#  - array_blast_test: small-array elimination (array_blast.hpp), whose
#    per-entry bit-vector rewrite must agree with cvc5's array theory and whose
#    models must read back through it.
cc_test(
    name = "lec_unit_test",
    size = "medium",
    srcs = [
        "tests/array_blast_test.cpp",
        "tests/effort_test.cpp",
        "tests/observe_test.cpp",
        "tests/solver_profile_test.cpp",
        "tests/state_classes_test.cpp",
        "tests/term_sim_test.cpp",
    ],
    copts = COPTS,
    deps = [
        ":lec_query",
        ":solver_profile",
        "@cvc5",
        "@googletest//:gtest_main",
    ],
)

# Cone bit-blaster vs cvc5, differentially: the blaster's own semantics are the
# soundness boundary of lec.cones (a Proven cut is SUBTRACTED from the cvc5
# obligation), so every case is cross-checked against the SMT solver itself.
cc_test(
    name = "cone_abc_test",
    srcs = ["tests/cone_abc_test.cpp"],
    copts = COPTS,
    # The ABC-free build answers every cone Unsupported.
    target_compatible_with = select({
        "//:without_abc": ["@platforms//:incompatible"],
        "//conditions:default": [],
    }),
    deps = [
        ":lec_query",
        "@cvc5",
        "@googletest//:gtest_main",
    ],
)

# M1 cross-check oracle: `lhd lec --set lec.cross=true` must agree with lgcheck
# on an equal and a different Verilog pair. lhd finds lgcheck/yosys via its own
# runfiles (//lhd already deps //inou/yosys:scripts).
sh_test(
    name = "lec_cross_test",
    srcs = ["tests/lec_cross_test.sh"],
    data = ["//lhd"],
    tags = [
        "cpu:4",  # independent sections run concurrently
        "no-sandbox",  # invokes the lgcheck yosys subprocess
    ],
)

sh_test(
    name = "lec_phase_test",
    srcs = ["tests/lec_phase_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # invokes the in-process cvc5 BMC engine
)

sh_test(
    name = "lec_second_reset_test",
    srcs = ["tests/lec_second_reset_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # invokes the in-process cvc5 BMC engine
)

sh_test(
    name = "lec_packed_array_test",
    srcs = ["tests/lec_packed_array_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # invokes the in-process cvc5 BMC engine
)

sh_test(
    name = "lec_gated_preview_test",
    srcs = ["tests/lec_gated_preview_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

sh_test(
    name = "lec_gated_window_test",
    srcs = ["tests/lec_gated_window_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

sh_test(
    name = "lec_box_reader_test",
    srcs = ["tests/lec_box_reader_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

sh_test(
    name = "lec_folded_gate_test",
    srcs = ["tests/lec_folded_gate_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

sh_test(
    name = "lec_gated_high_window_test",
    srcs = ["tests/lec_gated_high_window_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

# A reset's NAME carries no polarity (docs 04b): an active-high `if (rst_n)`
# (sync or async) stays active-high through the slang reader, so LEC proves a
# Pyrope `rst_n:Reset` against its twin and refutes a mutated golden.
sh_test(
    name = "lec_reset_n_polarity_test",
    srcs = ["tests/lec_reset_n_polarity_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # invokes the in-process cvc5 engine
)

sh_test(
    name = "lec_mem_test",
    srcs = ["tests/lec_mem_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # compiles RTL + runs the in-process cvc5 array engine
)

# A memory port clocked by a CONSTANT never commits (multi-clock, single-clock
# and single-root phase schedule); with a live enable the encoder refuses
# (REFUTED-unsupported) instead of committing it every step.
# Reached through the yosys readers (the slang flow warns and idles the port).
sh_test(
    name = "lec_mem_dead_clock_test",
    size = "small",
    srcs = ["tests/lec_mem_dead_clock_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # yosys reader + in-process cvc5
)

# A collapsed STATELESS child must not blind the ABC cone pass. It used to: the
# `Comb_box` branch emitted NO `bbin:` obligations and modelled the child's
# outputs as APPLY_UF, which ABC abstracts to unrelated free inputs, so every cut
# downstream of a comb box was undecidable. PROMOTED out of `fixme` by the
# sequence-transducer box model (formal.lec.box_model=seq, the default): a proven
# child is now inputs-proven + outputs-shared with no UF at all, so the query
# stays in QF_BV and the cone pass discharges the cut.
sh_test(
    name = "lec_comb_box_cone_test",
    srcs = ["tests/lec_comb_box_cone_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # compiles RTL + runs the in-process cvc5/ABC cone pass
)

sh_test(
    name = "lec_mem_whole_test",
    srcs = ["tests/lec_mem_whole_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # whole-array bulk update: cone decomposition + the array-SELECT abstraction
)

sh_test(
    name = "lec_mem_init_test",
    srcs = ["tests/lec_mem_init_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # type==2 init-contents tie via the in-process cvc5 array engine
)

sh_test(
    name = "lec_budget_test",
    size = "medium",  # runs a few short freezing miters under a wall-clock budget
    srcs = ["tests/lec_budget_test.sh"],
    args = ["budget"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # Global budget scheduler: formal.work_budget is a TOTAL, not per-def
)

sh_test(
    name = "lec_min_timeout_test",
    size = "medium",
    srcs = ["tests/lec_budget_test.sh"],
    args = ["floor"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # floor A/B is intentionally solver-time based
)

sh_test(
    name = "lec_cache_flat_test",
    srcs = ["tests/lec_cache_flat_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # verdict cache on the flat (non-hierarchical) lec path
)

sh_test(
    name = "lec_stats_test",
    size = "small",  # ~4s: the fixture is proven in ms; the report, not the solve, is under test
    srcs = ["tests/lec_stats_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # lhd.stats: the cvc5 solve-insight report must cross the fork/wire codec
)

sh_test(
    name = "lec_sign_slot_test",
    size = "small",
    srcs = ["tests/lec_sign_slot_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # in-process cvc5 on both the inductive and BMC input-seeding paths
)

sh_test(
    name = "cex_debug_test",
    srcs = ["tests/cex_debug_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # in-process cvc5 BMC + first-diverging-cut readback
)

sh_test(
    name = "lec_arrfield_test",
    srcs = ["tests/lec_arrfield_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # compiles RTL via both readers + lgcheck
)

sh_test(
    name = "lec_combarray_test",
    srcs = ["tests/lec_combarray_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # compiles RTL via both readers + lgcheck
)

# lec.partitions / lec.split: parallel input-space case-split. Auto-picks the
# control selector, forks cube-workers, folds the datapath per cube; PROVEN/REFUTED
# via case-split, disabled by partitions=1, graceful fallback with no selector.
sh_test(
    name = "lec_partitions_test",
    srcs = ["tests/lec_partitions_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # forks in-process cvc5 cube-workers
)

# lec.timeout regression: nonlinear-multiplier miters that freeze cvc5 forever
# must come back promptly as TIMEOUT-budget once a per-query solver time limit is set.
sh_test(
    name = "lec_timeout_test",
    srcs = ["tests/lec_timeout_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # runs the in-process cvc5 solver under a time limit
)

# Verdict -> exit-code policy: PROVEN-* and TIMEOUT-* exit 0 (a TIMEOUT with a
# warning), REFUTED-cex exits 10, every other REFUTED-<why> exits 7.
sh_test(
    name = "lec_verdict_policy_test",
    srcs = ["tests/lec_verdict_policy_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # runs the in-process cvc5 solver
)

# A lec run that compares NOTHING (empty module, no output/state, or a top absent
# on one side) is never a silent PROVEN-full: REFUTED-vacuous (exit 7) when
# neither side exposes anything, REFUTED-interface when a top port exists on one
# side only -- and a real proof / real refutation are unaffected.
sh_test(
    name = "lec_empty_module_test",
    srcs = ["tests/lec_empty_module_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # runs the in-process cvc5 solver
)

# REFUTED-interface vs one-sided INPUTS: an input outside the cone of influence
# of every compared point (only assertions, outputless checker instances, an
# unread instance output, dead state) is ignored and noted; one that reaches a
# top output -- through instances and flops -- or a one-sided output is still
# REFUTED-interface (exit 7).
sh_test(
    name = "lec_interface_observe_test",
    srcs = ["tests/lec_interface_observe_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # runs the in-process cvc5 solver
)

# lecfail witness reproduction (`lhd lec` + --workdir): a REFUTED verdict writes a
# self-contained Pyrope testbench (formal.simfail) driving BOTH designs and runs
# `lhd sim` to dump one VCD (formal.simfail_run). Covers the default-on behavior, the
# three knobs, and the no-workdir / PROVEN gating.
sh_test(
    name = "lec_witness_prpfail_test",
    srcs = ["tests/lec_witness_prpfail_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # in-process cvc5 BMC + shells `lhd compile` / `lhd sim --setup-only`
)

# The same flow taken all the way to the REPLAY: the generated testbench is re-run
# standalone and its values are read back with `lhd sim --query`, so the trace is
# asserted structurally instead of by diffing a waveform. The .prp generation above
# stops at `--setup-only`, so the sim leg had no guard at all — it can go quiet
# while `lhd lec` still exits REFUTED with the right verdict.
sh_test(
    name = "lec_witness_replay_test",
    srcs = ["tests/lec_witness_replay_test.sh"],
    data = ["//lhd"],
    # no-sandbox: in-process cvc5 BMC + shells `lhd compile` / `lhd sim` (host-compiles the driver).
    # cpu:4: the mini and struct chains overlap, so two replay host builds can run at once.
    tags = [
        "cpu:4",
        "no-sandbox",
    ],
)

# Agentic per-block progress: every resolved block emits one machine-parseable
# `info`-severity diagnostic (lec-block-proven / -refuted / -<cause>) with a
# verdict, the winning engine, and duration_ms, without touching the exit code.
sh_test(
    name = "lec_progress_test",
    srcs = ["tests/lec_progress_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # runs the in-process cvc5 solver
)

# auto parallel portfolio (lec.engine=auto): race ind + bmc as forked workers,
# take the first trustworthy verdict (ind-Proven=PASS, bmc-Refuted=FAIL); an
# inductive false-refute on an unreachable state is a HINT, never a hard fail.
sh_test(
    name = "lec_auto_test",
    srcs = ["tests/lec_auto_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # forks the in-process cvc5 solver as race workers
)

# Sampled effort presets simulate their vectors natively and draw decoded
# opcode constants: an equivalent rewrite reaches TESTED-sampled(2048) and a
# bug behind one 16-bit opcode is REFUTED-cex at the default effort.
sh_test(
    name = "lec_effort_sampling_test",
    srcs = ["tests/lec_effort_sampling_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # runs the in-process cvc5 solver
)

# A proven child's input port its body never lets reach an output owes no
# `bbin:` obligation (a synthesized parent may tie it off); a read port still
# refutes, and a trusted child keeps every input obligation.
sh_test(
    name = "lec_box_dead_input_test",
    srcs = ["tests/lec_box_dead_input_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # runs the in-process cvc5 solver
)

# Reserve reachable-trace checking after a wall-killed collapsed attempt.
sh_test(
    name = "lec_bmc_reserve_smoke",
    srcs = ["tests/lec_bmc_reserve_smoke.sh"],
    data = ["//lhd"],
    tags = ["cpu:2", "no-sandbox"],  # account for the test's two formal workers
)

# Trusted-module assume-equal (`lhd lec --trust <def>` / formal.lec.trust): a def
# ASSUMED equal without a proof — the escape hatch for a cell the encoder cannot
# model (a latch). The driver skips proving it and boxes its instances so the
# rest proves; the assumption is disclosed, a real diff OUTSIDE the trusted cone
# still refutes, and trusting the top is refused.
sh_test(
    name = "lec_trust_test",
    srcs = ["tests/lec_trust_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # runs the in-process cvc5 solver on compiled RTL
)

# Bottom-up hierarchical driver (lec.hier=true): topo-order the def DAG,
# LEC leaves-first under auto, collapse proven children into parents, and flatten
# an unprovable child into its parent (CEGAR fallback).
sh_test(
    name = "lec_hier_test",
    srcs = ["tests/lec_hier_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # forks the in-process cvc5 solver per def
)

# TOP-DOWN hierarchical order (formal.lec.hier_order=top_down, the DEFAULT):
# every def proved with every child BOXED, premises discharged afterwards by the
# same pass's other entries. Case 2 is the whole point -- functionality moved
# ACROSS the inner/mid boundary, so both defs refute standalone while the design
# does not, and the refutation must be ABSORBED by the parent without re-solving
# anything above it. Case 8 makes the same targeted parent expansion discharge
# an undecided child in context. Case 3 (a genuine difference still refutes) and
# case 4 (the two orders agree on every fixture) are what keep "absorb" from
# becoming "swallow".
sh_test(
    name = "lec_hier_topdown_test",
    size = "large",
    srcs = ["tests/lec_hier_topdown_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # forks the in-process cvc5 solver per def
)

# A refuted block's counterexample is looked for at the top with random traces
# from reset before the solver confirms it in context. The sample may only refute:
# an unreachable, assumed-away or out-of-range difference stays PROVEN.
sh_test(
    name = "lec_confirm_sample_test",
    size = "medium",
    srcs = ["tests/lec_confirm_sample_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # forks the in-process cvc5 solver per def
)

# Every formal-engine source, hashed at build time into the verdict-cache salt
# (lhd//:formal_salt genrule): a change to the prover auto-invalidates cached
# verdicts with no human in the loop.
filegroup(
    name = "formal_srcs",
    srcs = glob([
        "*.cpp",
        "*.hpp",
    ]),
    visibility = ["//visibility:public"],
)

# Verdict cache (lec.cache, --workdir formal_cache.json): identical
# re-run all-hit; a def edit re-proves that def and (Merkle) its ancestors while
# defs below the edit still hit; option change = key change; a REFUTE is never
# cached; lec.cache=false opts out; strategy hints persisted.
sh_test(
    name = "lec_cache_test",
    srcs = ["tests/lec_cache_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # forks the in-process cvc5 solver per def
)

# A warm run may never report a stronger verdict than a run without a cache: what
# a proof reads besides the two bodies (the clocks the parents drive in, the
# active assumes, memory read addresses, a child's bound) must be in its key.
[sh_test(
    name = "lec_cache_context_test" + suffix,
    args = [group],
    srcs = ["tests/lec_cache_context_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # forks the in-process cvc5 solver per def
) for suffix, group in [("", "clocks"), ("_design", "design"), ("_budget", "budget")]]

# lec.cones register-cone (compare-point) decomposition: ABC discharges each
# name-matched register's next-state cone and lec subtracts it from the cvc5
# obligation. Pins the two properties that matter -- it must not invent a PROVEN,
# and it must not mask a REFUTED -- on the RTL-vs-tech-mapped shape it targets.
sh_test(
    name = "lec_cones_test",
    srcs = ["tests/lec_cones_test.sh"],
    data = [
        "//inou/prp:abc_tests",
        "//lhd",
    ],
    tags = ["no-sandbox"],  # runs pass.abc/gensim + the in-process cvc5+abc engines
)

sh_test(
    name = "lec_struct_array_bank_test",
    srcs = ["tests/lec_struct_array_bank_test.sh"],
    data = ["//lhd"],
)

# A packed struct field loop through a mux instance (word-level only, acyclic
# per bit) proves both when pass.legalize inlines the mux and when lhd lec
# splices an absent stateful one; a wrong impl refutes, a real loop is refused.
sh_test(
    name = "lec_packed_false_loop_test",
    size = "small",
    srcs = ["tests/lec_packed_false_loop_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # compiles RTL + runs the in-process cvc5 engine
)

sh_test(
    name = "lec_observe_test",
    srcs = ["tests/lec_observe_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # unobservable flop bits leave the inductive obligation; live bits never false-PROVE
)

# The observability analysis of a wide child instance costs its body once, not
# once per output: it must not spend the work budget the proofs need. A child
# that is really different, or whose difference is visible, is still refuted.
sh_test(
    name = "lec_observe_budget_test",
    srcs = ["tests/lec_observe_budget_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # runs the in-process cvc5 solver under a work budget
)

# The known-timeout ledger of defs that only had a share of the budget: an
# unchanged warm run solves none of them again; a larger budget does.
sh_test(
    name = "lec_ledger_share_test",
    srcs = ["tests/lec_ledger_share_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # runs the in-process cvc5 solver under a work budget
)

# A known timeout answers only the same attempt: not another budget, another
# reading of the children, other solver options, or a design with a verdict.
sh_test(
    name = "lec_ledger_key_test",
    srcs = ["tests/lec_ledger_key_test.sh"],
    data = ["//lhd"],
    tags = [
        "cpu:5",
        "no-sandbox",  # runs the in-process cvc5 solver under a work budget
    ],
)

# formal.retry=own, the default: an edit inside a boxed child does not re-solve a
# parent that timed out; an edit of the parent, a child that differs, or the
# confirmation of a refuted child does. formal.retry=changed solves it again.
sh_test(
    name = "lec_retry_own_test",
    srcs = ["tests/lec_retry_own_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # runs the in-process cvc5 solver under a work budget
)

# A known timeout under tier-2 state pairs is skipped without running the
# signature pass again; a larger budget, a real difference or a record with
# other pairs is not skipped.
sh_test(
    name = "lec_pairing_replay_test",
    srcs = ["tests/lec_pairing_replay_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # runs the in-process cvc5 solver under a work budget
)

sh_test(
    name = "lec_valid_qualified_test",
    srcs = ["tests/lec_valid_qualified_test.sh"],
    data = [
        "//lhd",
        "//tech/rtl/fluid:fluid_rtl",
    ],
    tags = ["no-sandbox"],  # fluid-flop payloads compared only under their valid; real bugs still refute
)

sh_test(
    name = "lec_mem_diverge_test",
    srcs = ["tests/lec_mem_diverge_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # Diverged-use memory collapse guard (no false PROVEN on crossed mems)
)

sh_test(
    name = "lec_mem_port_addr_order_test",
    srcs = ["tests/lec_mem_port_addr_order_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # constant-address write ports pair by address, not position (opposite emit order proves)
)

# One mapped netlist, one verdict. A latch enabled by a latch-based clock gate,
# mapped onto a clock gate cell (a latch-based one, whose gensim graph numbers its ports differently from
# a Verilog re-read: graph/inline_sub.cpp binds a --lib model by port name) and
# onto a two-input AND cell (which the phase schedule could not see through:
# pass/lec/lib_cell_prep.cpp), proves as lg:, as Verilog and against its own
# Verilog emission; broken twins refute against every representation, and a
# --lib model missing a port the netlist uses refuses the run.
sh_test(
    name = "lib_cell_prep_test",
    srcs = ["tests/lib_cell_prep_test.sh"],
    data = [
        "tests/lib_cell_prep.lib",
        "//lhd",
    ],
    tags = ["no-sandbox"],  # forks the in-process cvc5 solver per def
)

sh_test(
    name = "lec_level_reset_latch_test",
    srcs = ["tests/lec_level_reset_latch_test.sh"],
    data = [
        "tests/lib_cell_prep.lib",
        "//lhd",
    ],
    tags = ["no-sandbox"],  # forks the in-process cvc5 solver per def
)

sh_test(
    name = "lec_mem_unpaired_smoke",
    size = "small",
    srcs = ["tests/lec_mem_unpaired_smoke.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

# A reference memory written through an unknown (reset-less) address: BMC's
# knowledge state must not chain two different constant arrays (a cvc5 abort).
sh_test(
    name = "lec_mem_unknown_addr_smoke",
    size = "small",
    srcs = ["tests/lec_mem_unknown_addr_smoke.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

# One-sided memory power-on contents follow the flop convention: an
# initialized reference against an uninitialized implementation refutes (both
# engines used to tie the two and prove), the reverse is a refinement.
sh_test(
    name = "lec_mem_init_refine_test",
    size = "small",
    srcs = ["tests/lec_mem_init_refine_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

# An uninitialized reference register or memory against an implementation that
# initializes or resets it is a refinement (PROVEN); the reverse direction and
# a real bug behind the refinement refute.
sh_test(
    name = "lec_flop_init_refine_test",
    size = "small",
    srcs = ["tests/lec_flop_init_refine_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

# ordering="none" on the implementation side reads an arbitrary value on a
# write collision: it cannot refine an ordering="old" reference (it used to
# prove while LiveHD's own emitted Verilog of the same design refuted).
sh_test(
    name = "lec_mem_undef_impl_test",
    size = "small",
    srcs = ["tests/lec_mem_undef_impl_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

# Unknown bits: a reference `?` accepts any value, a reset value included, and
# an implementation `?` reads 0 or, with formal.lec.impl_x=free, any value.
sh_test(
    name = "lec_impl_x_test",
    size = "small",
    srcs = ["tests/lec_impl_x_test.sh"],
    data = [
        "//lhd",
        "//tech/lhdfake2n:base",
    ],
    tags = ["no-sandbox"],
)

# Ports that can release: the drive masks pair by attribute, a side without one
# always drives, and a released reference bit is a don't-care.
sh_test(
    name = "lec_release_pair_test",
    size = "small",
    srcs = ["tests/lec_release_pair_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

# The testbench of a refuted pair: compile settings, escaped port names, and the
# reason when a side cannot be written.
sh_test(
    name = "lec_witness_test",
    size = "small",
    srcs = ["tests/lec_witness_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

# A reference `$readmem` image is defined (externally loaded) power-on state:
# it pairs only with an implementation image, so an uninitialized, initialized
# or reset implementation memory refutes; the reverse is a refinement.
sh_test(
    name = "lec_mem_image_test",
    size = "small",
    srcs = ["tests/lec_mem_image_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

# Small memories reach cvc5 as per-entry bit-vectors (array_blast.hpp): a
# two-lane 4x8 design with unknown write addresses finishes BMC bound 2 well
# inside a 15 s budget (it took ~21 s, and bound 3 timed out).
sh_test(
    name = "lec_mem_small_blast_test",
    size = "small",
    srcs = ["tests/lec_mem_small_blast_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

# Loop-built (Pyrope) and generate-built (Verilog) memories pair by leaf name
# plus iteration indices; equivalent lanes prove in either lane order.
sh_test(
    name = "lec_mem_positional_smoke",
    size = "small",
    srcs = ["tests/lec_mem_positional_smoke.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

# Register bits eliminated by mapping leave a projected state relation. Every
# retained next-state bit and all outputs still have to agree.
sh_test(
    name = "lec_sparse_state_smoke",
    srcs = ["tests/lec_sparse_state_smoke.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

# A reference register the implementation merged into its twin shares the twin's state.
sh_test(
    name = "lec_merged_state_smoke",
    srcs = ["tests/lec_merged_state_smoke.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

# Removed bits, registers and memories of the reference that only ever hold one
# constant are held at it and rechecked; state that can change still refutes.
sh_test(
    name = "lec_constant_state_smoke",
    srcs = ["tests/lec_constant_state_smoke.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

cc_test(
    name = "cone_expand_test",
    srcs = ["cone_expand_test.cpp"],
    copts = COPTS,
    deps = [":lec_query", "@cvc5", "@googletest//:gtest_main"],
    target_compatible_with = select({
        "//:without_abc": ["@platforms//:incompatible"],
        "//conditions:default": [],
    }),
)

# Manual experiments, bounded per query; never run as part of bazel test.
cc_binary(
    name = "solver_experiments",
    srcs = ["tests/solver_experiments.cpp"],
    copts = COPTS,
    deps = [":solver_profile", ":lec_query"],
)

cc_binary(
    name = "base_slice_experiment",
    srcs = ["tests/base_slice_experiment.cpp"],
    copts = COPTS,
    deps = [":solver_profile", ":lec_query"],
)
